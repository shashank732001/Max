#include "app/phone_bridge_impl.hpp"

#include <algorithm>
#include <chrono>
#include <random>

#include "core/log.hpp"

namespace max::app {

namespace {
using Clock = std::chrono::steady_clock;
constexpr size_t kKeepTurns = 4;
constexpr int kMaxWaitMs = 25000;
constexpr const char* kBusyAnswer = "Max is busy with another conversation right now. Please try again in a moment.";

std::string new_id() {
  std::random_device rd;  // the OS CSPRNG on Windows (a seeded mt19937 would be guessable)
  static const char* hex = "0123456789abcdef";
  std::string s;
  for (int i = 0; i < 4; ++i)
    for (uint32_t r = rd(), k = 0; k < 8; ++k, r >>= 4) s += hex[r & 15];
  return s;
}

std::string trim(const std::string& s) {
  const auto b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return {};
  return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

bool contains(const std::string& s, const char* p) { return s.find(p) != std::string::npos; }
// The gate's own wording (gate.cpp): the question, and the line it says before asking again.
bool is_question(const std::string& t) { return contains(t, "Yes or no") || contains(t, "say: ") || contains(t, "repeat: "); }
bool is_retry(const std::string& t) { return t.rfind("Didn't catch that.", 0) == 0 || t.rfind("Please say: ", 0) == 0; }
}  // namespace

std::shared_ptr<PhoneBridgeImpl> PhoneBridgeImpl::create(MaxApp& app, Options opt) {
  return std::shared_ptr<PhoneBridgeImpl>(new PhoneBridgeImpl(app, std::move(opt)));
}

std::shared_ptr<PhoneBridgeImpl::Turn> PhoneBridgeImpl::find_locked(const std::string& id) const {
  for (const auto& t : turns_)
    if (t->v.id == id) return t;
  return nullptr;
}

void PhoneBridgeImpl::bump_locked(Turn& t) {
  ++t.version;
  cv_.notify_all();
}

void PhoneBridgeImpl::append_locked(Turn& t, const std::string& s) {
  if (!t.v.answer.empty()) t.v.answer += ' ';
  t.v.answer += s;
}

void PhoneBridgeImpl::clear_confirm_locked(Turn& t) {
  t.v.confirm_id.clear();
  t.v.confirm_question.clear();
  t.question.clear();
  t.answered = false;
  if (t.v.state == "confirm") t.v.state = "running";
}

std::optional<std::string> PhoneBridgeImpl::submit(const std::string& text, const std::string& device_name, std::string& why) {
  const std::string instruction = trim(text);
  if (instruction.empty()) {
    why = "There was nothing to do.";
    return std::nullopt;
  }
  auto turn = std::make_shared<Turn>();
  turn->v.id = new_id();
  turn->v.state = "queued";
  turn->v.heard = instruction;
  {
    std::lock_guard lk(mu_);
    if (closing_) {
      why = "Max is shutting down.";
      return std::nullopt;
    }
    if (running_locked()) {
      why = "A phone request is already running.";
      return std::nullopt;
    }
    active_ = turn;
    turns_.push_back(turn);
    while (turns_.size() > kKeepTurns) turns_.pop_front();
  }
  std::weak_ptr<PhoneBridgeImpl> w = weak_from_this();
  RemoteTurn rt;
  rt.text = instruction;
  rt.speak = opt_.speak_on_pc;
  rt.on_start = [w, turn] {
    if (auto b = w.lock()) b->started(turn);
  };
  rt.on_reply = [w, turn](const std::string& s) {
    if (auto b = w.lock()) b->replied(turn, s);
  };
  rt.on_done = [w, turn](bool failed) {
    if (auto b = w.lock()) b->finished(turn, failed);
  };
  std::string why_app;
  if (!app_.post_remote_turn(std::move(rt), why_app)) {
    std::lock_guard lk(mu_);
    if (active_ == turn) active_.reset();
    turns_.erase(std::remove(turns_.begin(), turns_.end(), turn), turns_.end());
    why = why_app;
    return std::nullopt;
  }
  log_info("phone", "request queued from \"{}\" ({} characters)", device_name.substr(0, 40), instruction.size());
  return turn->v.id;
}

void PhoneBridgeImpl::started(const std::shared_ptr<Turn>& t) {
  bool cancelled;
  {
    std::lock_guard lk(mu_);
    t->v.state = "running";
    t->started_at = Clock::now();
    gate_on_ = true;
    bump_locked(*t);
    cancelled = t->cancelled;
  }
  if (cancelled) app_.cancel_remote_turn();  // cancelled between being taken from the queue and starting
}

void PhoneBridgeImpl::replied(const std::shared_ptr<Turn>& t, const std::string& s) {
  std::lock_guard lk(mu_);
  clear_confirm_locked(*t);  // the model went on: whatever was asked is settled
  append_locked(*t, s);
  bump_locked(*t);
}

void PhoneBridgeImpl::finished(const std::shared_ptr<Turn>& t, bool failed) {
  std::lock_guard lk(mu_);
  gate_on_ = false;
  t->done = true;
  clear_confirm_locked(*t);
  if (!t->expired.empty()) {
    t->v.state = "error";
    t->v.error = t->expired;
  } else if (t->cancelled) {
    t->v.state = "cancelled";
  } else if (failed && t->v.answer.empty()) {
    t->v.state = "error";
    t->v.error = "Max could not answer that.";
  } else {
    t->v.state = "done";
    t->v.has_audio = opt_.voice_on_phone && static_cast<bool>(opt_.synthesize) && !t->v.answer.empty();
  }
  if (active_ == t) active_.reset();
  bump_locked(*t);
}

void PhoneBridgeImpl::expire_if_due(const std::shared_ptr<Turn>& t) {
  using Secs = std::chrono::duration<double>;
  bool drop = false, cancel = false;
  {
    std::lock_guard lk(mu_);
    if (t->done || !t->expired.empty()) return;
    const auto now = Clock::now();
    if (t->v.state == "queued") {
      if (opt_.queue_timeout_s > 0 && now - t->queued_at > Secs(opt_.queue_timeout_s)) {
        t->expired = kBusyAnswer;
        drop = true;
      }
    } else if (opt_.run_timeout_s > 0 && now - t->started_at > Secs(opt_.run_timeout_s)) {
      t->expired = "That took too long, so Max stopped.";
      t->cancelled = true;
      cancel = true;
      cv_.notify_all();  // a waiting confirmation gives up at once
    }
  }
  if (cancel) {
    log_warn("phone", "a phone turn ran for over {:.0f} s: cancelled", opt_.run_timeout_s);
    app_.cancel_remote_turn();
  } else if (drop) {
    log_warn("phone", "a phone request waited over {:.0f} s behind another conversation: given up", opt_.queue_timeout_s);
    if (!app_.drop_queued_remote()) {  // it started in the meantime: it runs on
      std::lock_guard lk(mu_);
      if (!t->done && t->expired == kBusyAnswer) t->expired.clear();
    }
  }
}

ask::PhoneTurnView PhoneBridgeImpl::poll(const std::string& id, uint64_t since_version, int wait_ms, uint64_t& version) {
  std::shared_ptr<Turn> t;
  {
    std::lock_guard lk(mu_);
    t = find_locked(id);
  }
  if (!t) {
    version = 0;
    ask::PhoneTurnView v;
    v.id = id;
    v.state = "unknown";
    return v;
  }
  expire_if_due(t);
  std::unique_lock lk(mu_);
  if (wait_ms > 0) {
    // Wait in slices so that a turn that is due to be given up is noticed while the phone is parked here.
    const auto end = Clock::now() + std::chrono::milliseconds(std::min(wait_ms, kMaxWaitMs));
    while (!(t->version > since_version || closing_) && Clock::now() < end) {
      cv_.wait_until(lk, std::min(end, Clock::now() + std::chrono::seconds(2)), [&] { return t->version > since_version || closing_; });
      lk.unlock();
      expire_if_due(t);
      lk.lock();
    }
  }
  version = t->version;
  return t->v;
}

bool PhoneBridgeImpl::confirm(const std::string& id, const std::string& confirm_id, bool yes) {
  std::lock_guard lk(mu_);
  auto t = find_locked(id);
  if (!t || t->done || t->v.confirm_id.empty() || t->v.confirm_id != confirm_id || t->answered) return false;
  t->answered = true;
  t->yes = yes;
  cv_.notify_all();
  return true;
}

void PhoneBridgeImpl::cancel(const std::string& id) {
  {
    std::lock_guard lk(mu_);
    auto t = find_locked(id);
    if (!t || t->done) return;
    t->cancelled = true;
    cv_.notify_all();  // a waiting confirmation gives up at once
  }
  app_.cancel_remote_turn();
}

std::optional<std::vector<uint8_t>> PhoneBridgeImpl::answer_audio(const std::string& id) {
  std::string text;
  {
    std::lock_guard lk(mu_);
    auto t = find_locked(id);
    if (!t || !t->v.has_audio) return std::nullopt;
    if (t->audio_tried) return t->audio;
    text = t->v.answer;
  }
  std::lock_guard synth(synth_mu_);
  {
    std::lock_guard lk(mu_);
    auto t = find_locked(id);
    if (!t) return std::nullopt;
    if (t->audio_tried) return t->audio;
  }
  std::optional<std::vector<uint8_t>> wav;
  try {
    wav = opt_.synthesize(text);
  } catch (const std::exception& e) {
    log_warn("phone", "could not make the answer audio: {}", e.what());
  }
  std::lock_guard lk(mu_);
  auto t = find_locked(id);
  if (!t) return std::nullopt;
  t->audio_tried = true;
  t->audio = wav;
  if (!wav) {
    t->v.has_audio = false;
    bump_locked(*t);
  }
  return t->audio;
}

std::optional<std::vector<uint8_t>> PhoneBridgeImpl::speak(const std::string& text) {
  if (!opt_.voice_on_phone || !opt_.synthesize) return std::nullopt;
  std::lock_guard synth(synth_mu_);
  try {
    return opt_.synthesize(text);
  } catch (const std::exception& e) {
    log_warn("phone", "could not make the short reply audio: {}", e.what());
    return std::nullopt;
  }
}

std::string PhoneBridgeImpl::transcribe(const std::vector<float>& samples16k) {
  if (!opt_.transcribe || samples16k.empty()) return {};
  try {
    return trim(opt_.transcribe(samples16k));
  } catch (const std::exception& e) {
    log_warn("phone", "speech recognition failed: {}", e.what());
    return {};
  }
}

void PhoneBridgeImpl::close() {
  std::shared_ptr<Turn> t;
  {
    std::lock_guard lk(mu_);
    closing_ = true;
    t = running_locked();
    if (t) t->cancelled = true;
    cv_.notify_all();
  }
  if (t) app_.cancel_remote_turn();
}

void PhoneBridgeImpl::gate_say(const std::string& text) {
  std::lock_guard lk(mu_);
  auto t = running_locked();
  if (!t || text.empty() || is_retry(text)) return;
  if (is_question(text)) {
    t->question = text;
    t->v.confirm_id = new_id();  // a new question: nothing the phone answered before can count for it
    t->answered = false;
    return;
  }
  clear_confirm_locked(*t);  // a refusal or "I left it": the question is over
  append_locked(*t, text);
  bump_locked(*t);
}

std::optional<std::string> PhoneBridgeImpl::gate_listen(double timeout_s) {
  std::unique_lock lk(mu_);
  auto t = running_locked();
  if (!t) return std::nullopt;
  if (t->v.confirm_id.empty()) {
    t->v.confirm_id = new_id();
    t->question = "Do you want me to go ahead? Yes or no?";
    t->answered = false;
  }
  if (t->v.state != "confirm" || t->v.confirm_question != t->question) {
    t->v.confirm_question = t->question;
    t->v.state = "confirm";
    bump_locked(*t);
  }
  if (t->timed_out_id == t->v.confirm_id) return std::nullopt;  // the gate's second attempt at a question nobody answered: it is a No now
  const double wait_s = opt_.confirm_timeout_s > 0 ? opt_.confirm_timeout_s : timeout_s;
  const auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(std::max(0.0, wait_s)));
  while (!t->answered && !t->cancelled && !closing_ && !app_.exit_requested() && Clock::now() < deadline)
    cv_.wait_until(lk, std::min(deadline, Clock::now() + std::chrono::milliseconds(200)));
  if (!t->answered) {
    if (!t->cancelled && !closing_) t->timed_out_id = t->v.confirm_id;
    return std::nullopt;
  }  // the card stays until the gate asks again, gives up, or the model goes on
  const bool yes = t->yes;
  clear_confirm_locked(*t);
  bump_locked(*t);
  return std::string(yes ? "yes" : "no");
}

}  // namespace max::app
