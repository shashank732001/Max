#include "app/app.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>

#include "app/commands.hpp"
#include "brain/speech.hpp"
#include "core/log.hpp"
#include "core/scrub.hpp"
#include "core/util.hpp"
#include "ears/fragments.hpp"
#include "tts/voice.hpp"

namespace max::app {

using Clock = std::chrono::steady_clock;

const char* state_text(State s) {
  switch (s) {
    case State::Idle: return "idle";
    case State::Listening: return "listening";
    case State::Thinking: return "thinking";
    case State::Speaking: return "speaking";
    case State::Followup: return "follow-up";
  }
  return "idle";
}

namespace {
const char* public_state(State s) {
  switch (s) {
    case State::Idle: return "idle";
    case State::Listening: return "listening";
    case State::Thinking: return "thinking";
    case State::Speaking: return "speaking";
    case State::Followup: return "listening";
  }
  return "idle";
}

std::vector<std::string> phrase_list(const Json& acfg, const char* key, const std::vector<std::string>& fallback) {
  std::vector<std::string> out;
  if (acfg.contains(key) && acfg[key].is_array())
    for (const auto& v : acfg[key])
      if (v.is_string()) out.push_back(v.get<std::string>());
  return out.empty() ? fallback : out;
}

std::string strip(const std::string& s) {
  const auto b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return {};
  return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}
}  // namespace

MaxApp::MaxApp(Json cfg, std::shared_ptr<IEars> ears, std::shared_ptr<IVoice> voice, std::shared_ptr<IBrain> brain,
               std::shared_ptr<IMemory> memory, AppOptions options)
    : cfg_(std::move(cfg)),
      acfg_(section(cfg_, "app")),
      ears_(std::move(ears)),
      voice_(std::move(voice)),
      brain_(std::move(brain)),
      memory_(std::move(memory)),
      opt_(std::move(options)),
      timer_(std::make_shared<TurnTimer>()),
      text_mode_(opt_.text_mode) {
  if (!opt_.status) opt_.status = [](const std::string& m) { std::cout << m << std::endl; };
  if (!opt_.notify) opt_.notify = [](const std::string& m) { std::cout << m << std::endl; };
  if (!opt_.today_ymd) opt_.today_ymd = [] { return local_now().ymd(); };
  if (opt_.dialog_lock) dialog_ = opt_.dialog_lock;
  last_ymd_ = opt_.today_ymd();
  followup_s_ = text_mode_ ? 0.0 : acfg_.value("followup_window_s", 20.0);
  barge_in_ = acfg_.value("barge_in", true) && !text_mode_;
  // Beeps are off by default: Max answers to his name with a spoken word.  The gate's "confirm" chime does not depend on it.
  chimes_ = acfg_.value("chimes", false);
  progress_after_s_ = text_mode_ ? 0.0 : acfg_.value("progress_after_s", 4.0);
  ack_active_ = !text_mode_ && chimes_ && acfg_.value("ack_chime", true);
  if (ack_active_) ears_->set_on_capture([this] { on_capture(); });
  voice_->set_on_first_audio([this] { timer()->mark("audio_first"); });
}

MaxApp::~MaxApp() {
  voice_->set_on_first_audio({});
  if (ack_thread_.joinable()) ack_thread_.join();
}

// ------------------------------------------------------------------------------------------ primitives

void MaxApp::emit(const std::string& state, const std::string& detail) {
  if (!opt_.on_state) return;
  try {
    opt_.on_state(state, detail);
  } catch (const std::exception& e) {
    log_debug("app", "on_state failed: {}", e.what());
  }
}

State MaxApp::state() const {
  std::lock_guard lk(state_mu_);
  return state_;
}

void MaxApp::set_state(State s, bool announce) {
  {
    std::lock_guard lk(state_mu_);
    if (s == state_) return;
    state_ = s;
  }
  opt_.status(std::string("[") + state_text(s) + "]");
  if (announce) emit(public_state(s));
}

std::shared_ptr<TurnTimer> MaxApp::timer() const {
  std::lock_guard lk(timer_mu_);
  return timer_;
}
std::shared_ptr<TurnTimer> MaxApp::last_timer() const { return timer(); }

void MaxApp::begin_turn_timer() {
  auto t = std::make_shared<TurnTimer>();
  try {
    t->update(ears_->pop_timing());
  } catch (const std::exception& e) {
    log_debug("app", "timing unavailable: {}", e.what());
  }
  std::lock_guard lk(timer_mu_);
  timer_ = std::move(t);
}

bool MaxApp::dialog_locked() {
  if (dialog_->try_lock()) {
    dialog_->unlock();
    return false;
  }
  return true;
}

void MaxApp::on_capture() {
  // An utterance just closed: the short "I heard you" tick (never during a gate dialogue).
  if (dialog_locked()) return;
  std::lock_guard lk(ack_mu_);
  if (ack_thread_.joinable()) ack_thread_.join();
  ack_thread_ = std::thread([this] {
    try {
      voice_->chime("ack");
    } catch (const std::exception& e) {
      log_debug("app", "ack chime failed: {}", e.what());
    }
  });
}

void MaxApp::say(const std::string& text_in, bool gate) {
  const std::string text = strip(text_in);
  if (text.empty()) return;
  std::lock_guard io(io_mu_);
  const State previous = state();
  ears_->pause();
  set_state(State::Speaking, !gate);
  emit(gate ? "confirming" : "speaking", text);
  struct Restore {
    MaxApp& a;
    State prev;
    bool gate;
    ~Restore() { a.set_state(prev != State::Speaking ? prev : State::Thinking, !gate); }
  } restore{*this, previous, gate};
  voice_->say(text);
}

std::optional<std::string> MaxApp::listen(double timeout_s, bool gate) {
  std::string heard;
  {
    std::lock_guard io(io_mu_);
    const State previous = state();
    set_state(State::Listening, !gate);
    if (gate) emit("confirming", "Listening for your answer");
    ears_->resume();
    struct Restore {
      MaxApp& a;
      State prev;
      bool gate;
      ~Restore() {
        try {
          a.ears_->pause();
        } catch (const std::exception&) {
        }
        a.set_state(prev != State::Listening ? prev : State::Thinking, !gate);
      }
    } restore{*this, previous, gate};
    auto r = ears_->listen(timeout_s);
    heard = r ? strip(*r) : std::string();
  }
  log_debug("app", "heard {} characters", heard.size());
  if (!heard.empty() && !gate) emit("listening", heard);
  if (heard.empty()) return std::nullopt;
  return heard;
}

void MaxApp::play_chime(const std::string& kind) {
  std::lock_guard io(io_mu_);
  ears_->pause();
  voice_->chime(kind);
}

void MaxApp::chime_if_enabled(const std::string& kind) {
  if (!chimes_) return;
  try {
    voice_->chime(kind);
  } catch (const std::exception& e) {
    log_debug("app", "chime failed: {}", e.what());
  }
}

std::string MaxApp::ack() {
  last_ack_ = pick_varied(phrase_list(acfg_, "ack_phrases", tts::ack_phrases()), last_ack_);
  return last_ack_;
}

std::string MaxApp::progress_line() {
  last_progress_ = pick_varied(phrase_list(acfg_, "progress_phrases", tts::progress_phrases()), last_progress_);
  return last_progress_;
}

Prepared MaxApp::prepare(const std::string& sentence) {
  try {
    return voice_->prepare(sentence);
  } catch (const std::exception& e) {
    log_debug("app", "prepare failed: {}", e.what());
    return nullptr;
  }
}

// ------------------------------------------------------------------------------------------ loop

int MaxApp::run() {
  struct Finally {
    MaxApp& a;
    ~Finally() { a.shutdown(); }
  } finally{*this};
  try {
    startup();
    while (!exit_requested_.load()) {
      maybe_rollover(false);
      cycle();
    }
  } catch (const std::exception& e) {
    if (!stop_.load()) log_error("app", "the main loop stopped: {}", e.what());
  }
  return 0;
}

void MaxApp::request_stop() {
  stop_ = true;
  exit_requested_ = true;
  try {
    voice_->stop();
  } catch (const std::exception&) {
  }
  try {
    ears_->close();
  } catch (const std::exception&) {
  }
  try {
    brain_->interrupt();
  } catch (const std::exception&) {
  }
  { std::lock_guard lk(turn_mu_); }
  turn_cv_.notify_all();
}

void MaxApp::startup() {
  try {
    brain_->start();
  } catch (const std::exception& e) {  // the brain reconnects lazily on the first request
    log_warn("app", "brain did not start: {}", e.what());
    opt_.notify("(Claude is not reachable yet; I'll retry when you speak.)");
  }
  maybe_rollover(true);
  opt_.status(std::string("[") + state_text(state()) + "]");
  emit("idle");
  try {
    voice_->warm_up();
  } catch (const std::exception& e) {
    log_debug("app", "voice warm-up failed: {}", e.what());
  }
}

void MaxApp::cycle() {
  set_state(State::Idle);
  std::string first;
  try {
    ears_->resume();
    first = ears_->wait_for_wake();
  } catch (const ears::InputClosed&) {
    exit_requested_ = true;
    return;
  } catch (const std::exception& e) {
    if (exit_requested_.load()) return;
    log_error("app", "wake listener failed: {}", e.what());
    for (int i = 0; i < 10 && !exit_requested_.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    return;
  }
  try {
    converse(first);
  } catch (const ears::InputClosed&) {
    exit_requested_ = true;
    return;
  } catch (const std::exception& e) {
    if (exit_requested_.load()) return;
    log_error("app", "conversation failed: {}", e.what());
  }
  set_state(State::Idle);
}

void MaxApp::converse(const std::string& first_text) {
  ears_->pause();
  std::optional<std::string> text;
  if (!strip(first_text).empty()) text = strip(first_text);
  if (!text || (chimes_ && !ack_active_)) chime_if_enabled("wake");
  if (!text) {
    text = answer_to_name();
  } else {
    emit("listening", *text);
  }
  std::string note;
  while (text && !text->empty() && !exit_requested_.load()) {
    const std::string action = local_command(*text);
    if (!action.empty()) {
      local(action);
      return;
    }
    std::optional<Interruption> outcome = turn(*text, note);
    note.clear();
    if (exit_requested_.load()) return;
    if (outcome && outcome->text && !ears::is_stop_word(*outcome->text)) {
      emit("listening", *outcome->text);
      text = *outcome->text;
      note = interrupt_note(outcome->spoken);
      continue;
    }
    if (followup_s_ <= 0) return;  // text mode, or the reply was cut short by "stop": back to the wake word
    set_state(State::Followup);
    text = listen_followup();
  }
}

std::optional<std::string> MaxApp::answer_to_name() {
  // Called by name alone: a short "yeah?" (the owner may talk over it), then listen for the request.
  auto interruption = say_model(ack(), nullptr);
  if (interruption && interruption->text && !ears::is_stop_word(*interruption->text)) {
    emit("listening", *interruption->text);
    return interruption->text;
  }
  return listen(acfg_.value("listen_timeout_s", 8.0));
}

std::optional<std::string> MaxApp::listen_followup() {
  const auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(followup_s_));
  double window = followup_s_;
  for (;;) {
    auto heard = listen(window);
    if (!heard || !ears::is_side_talk(*heard)) return heard;
    log_info("app", "ignored speech that was not meant for Max");
    window = std::chrono::duration<double>(deadline - Clock::now()).count();
    if (window < 0.5) return std::nullopt;
    set_state(State::Followup);
  }
}

void MaxApp::local(const std::string& action) {
  voice_->stop();
  if (action == "exit") {
    say(tts::kShutdownLine);
    exit_requested_ = true;
  } else if (action == "sleep") {
    say(tts::kSleepLine);
  } else if (action == "done") {
    say(pick_varied(tts::closing_phrases(), last_ack_));
  } else {
    say(tts::kOkay);
  }
}

// ------------------------------------------------------------------------------------------ a model turn

namespace {
struct Item {
  std::string sentence;
  Prepared prepared;
  bool filler = false;
};
}  // namespace

std::optional<Interruption> MaxApp::turn(const std::string& text, const std::string& note) {
  set_state(State::Thinking);
  begin_turn_timer();
  // One call per owner utterance (the acknowledgement, the progress line and the gate's own prompts never come through
  // here).  It clears the gate's taint flag.
  if (opt_.gate_begin_turn) {
    try {
      opt_.gate_begin_turn();
    } catch (const std::exception& e) {
      log_warn("app", "gate begin_turn failed: {}", e.what());
    }
  }
  auto tm = timer();
  std::vector<std::string> spoken;
  bool failed = false;
  std::optional<Interruption> interruption;
  std::deque<Item> queue;
  bool producer_done = false, model_spoke = false, thrown = false, result_failed = false;

  std::thread producer([&] {
    try {
      brain::TurnResult r = brain_->ask(note + text, [&](const std::string& sentence) {
        if (brain::is_gate_imitation(sentence)) {
          log_warn("app", "dropped spoofed prompt");  // model speech must never pass for a gate prompt
          return;
        }
        tm->mark("model_first");
        Prepared p = prepare(sentence);
        {
          std::lock_guard lk(turn_mu_);
          model_spoke = true;
          queue.push_back(Item{sentence, std::move(p), false});
        }
        turn_cv_.notify_all();
      });
      std::lock_guard lk(turn_mu_);
      result_failed = r.failed;
    } catch (const std::exception& e) {
      log_error("app", "turn failed: {}", e.what());
      std::lock_guard lk(turn_mu_);
      thrown = true;
    }
    {
      std::lock_guard lk(turn_mu_);
      producer_done = true;
    }
    turn_cv_.notify_all();
  });
  struct Join {
    MaxApp& a;
    std::thread& t;
    bool interrupt = false;
    ~Join() {
      if (!t.joinable()) return;
      if (interrupt || a.stop_.load()) {
        try {
          a.brain_->interrupt();
        } catch (const std::exception&) {
        }
      }
      t.join();
    }
  } join{*this, producer};

  const auto progress_deadline =
      Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(std::max(0.0, progress_after_s_)));
  bool progress_pending = progress_after_s_ > 0;
  for (;;) {
    std::optional<Item> item;
    bool quit = false, fire_progress = false;
    {
      std::unique_lock lk(turn_mu_);
      auto ready = [&] { return !queue.empty() || producer_done || stop_.load(); };
      if (progress_pending && !model_spoke) {
        if (!turn_cv_.wait_until(lk, progress_deadline, ready)) fire_progress = true;
      } else {
        turn_cv_.wait(lk, ready);
      }
      if (!fire_progress) {
        if (stop_.load()) {
          quit = true;
        } else if (!queue.empty()) {
          item = std::move(queue.front());
          queue.pop_front();
        } else {
          quit = true;  // the producer finished and everything it produced was spoken
        }
      }
    }
    if (quit) break;
    if (fire_progress) {
      progress_pending = false;
      {
        std::lock_guard lk(turn_mu_);
        if (model_spoke || producer_done) continue;  // the model's own sentence came first
      }
      if (dialog_locked()) continue;  // a gate prompt is already talking to the owner
      std::string line = progress_line();
      item = Item{line, prepare(line), true};
    }
    if (!item->filler) spoken.push_back(item->sentence);
    interruption = say_model(item->sentence, item->prepared);
    if (interruption) break;
  }
  if (interruption || stop_.load()) join.interrupt = true;
  join.interrupt = join.interrupt || interruption.has_value();
  if (!interruption && !stop_.load()) {
    if (producer.joinable()) producer.join();
    bool t;
    {
      std::lock_guard lk(turn_mu_);
      t = thrown;
      failed = result_failed;
    }
    if (t) {
      failed = true;
      chime_if_enabled("error");
      say_model("Sorry, something went wrong on my end.", nullptr);
    } else if (failed) {
      chime_if_enabled("error");
    }
  } else {
    try {
      brain_->interrupt();
    } catch (const std::exception& e) {
      log_debug("app", "interrupt failed: {}", e.what());
    }
    if (producer.joinable()) producer.join();
  }
  tm->mark("done");
  {
    const std::string s = tm->summary();
    if (!s.empty()) log_info("app", "turn timing ms: {}", s);
  }
  log_turn(text, spoken, failed);
  if (interruption) interruption->spoken = spoken;
  return interruption;
}

std::optional<Interruption> MaxApp::say_model(const std::string& sentence, const Prepared& prepared) {
  // Speak one sentence that did not come from the gate: never while a gate prompt awaits its answer.  The gate holds
  // dialog_lock for its chime, prompt and dialogue; its own say/listen do not take it.  Barge-in exists only inside this
  // lock, so it can never be armed while the gate is asking something.
  std::lock_guard dialog(*dialog_);
  return speak_reply(sentence, prepared);
}

bool MaxApp::arm_barge_in() {
  if (!barge_in_) return false;
  bargein::EchoReference* ref = voice_->reference();
  if (ref == nullptr) return false;
  return ears_->arm_barge_in(ref, [this] { voice_->stop(); });
}

std::optional<Interruption> MaxApp::speak_reply(const std::string& sentence, const Prepared& prepared) {
  std::lock_guard io(io_mu_);
  const State previous = state();
  const bool armed = arm_barge_in();
  if (!armed) ears_->pause();
  set_state(State::Speaking);
  emit("speaking", sentence);
  bool fired = false;
  try {
    voice_->say(sentence, prepared);
  } catch (const std::exception& e) {
    log_warn("app", "speaking failed: {}", e.what());
  }
  if (armed) fired = ears_->disarm_barge_in();
  set_state(previous != State::Speaking ? previous : State::Thinking);
  if (!fired) return std::nullopt;
  voice_->stop();
  set_state(State::Listening);
  std::optional<std::string> heard = ears_->listen_interrupt();
  ears_->pause();
  set_state(State::Thinking);
  log_info("app", "interrupted by the owner ({})", heard ? "speech" : "nothing intelligible");
  Interruption out;
  if (heard) {
    const std::string h = strip(*heard);
    if (!h.empty()) out.text = h;
  }
  return out;
}

void MaxApp::log_turn(const std::string& request, const std::vector<std::string>& spoken, bool failed) {
  const size_t limit = static_cast<size_t>(acfg_.value("log_turn_chars", 120));
  const std::string outcome = failed ? "error" : (spoken.empty() ? "no reply" : spoken.front());
  std::string line = scrub("asked: " + strip(request) + " | max: " + outcome);
  // truncate to `limit` code points: line[:limit-1].rstrip() + "..."
  size_t cps = 0;
  for (unsigned char c : line) cps += (c & 0xC0) != 0x80;
  if (cps > limit && limit > 0) {
    size_t i = 0, n = 0;
    while (i < line.size() && n < limit - 1) {
      unsigned char c = static_cast<unsigned char>(line[i]);
      i += c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
      ++n;
    }
    line = line.substr(0, i);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
    line += "\xE2\x80\xA6";
  }
  try {
    memory_->log(line);
  } catch (const std::exception& e) {
    log_warn("app", "memory.log failed: {}", e.what());
  }
}

// ------------------------------------------------------------------------------------------ rollover and shutdown

void MaxApp::maybe_rollover(bool force) {
  const int today = opt_.today_ymd();
  if (!force && today == last_ymd_) return;
  last_ymd_ = today;
  try {
    memory_->rollover();
  } catch (const std::exception& e) {
    log_warn("app", "memory rollover failed: {}", e.what());
  }
}

void MaxApp::shutdown() {
  if (shutdown_done_.exchange(true)) return;
  exit_requested_ = true;
  try {
    voice_->stop();
  } catch (const std::exception& e) {
    log_debug("app", "voice.stop failed: {}", e.what());
  }
  try {
    ears_->close();
  } catch (const std::exception& e) {
    log_debug("app", "ears.close failed: {}", e.what());
  }
  try {
    brain_->close();
  } catch (const std::exception& e) {
    log_debug("app", "brain.close failed: {}", e.what());
  }
  if (opt_.gate_clear_grants) {
    try {
      opt_.gate_clear_grants();
    } catch (const std::exception& e) {
      log_debug("app", "gate.clear_grants failed: {}", e.what());
    }
  }
  try {
    memory_->lock();
  } catch (const std::exception& e) {
    log_debug("app", "memory.lock failed: {}", e.what());
  }
  opt_.status("[stopped]");
  emit("stopped");
}

}  // namespace max::app
