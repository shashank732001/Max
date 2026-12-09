#include "app/app.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <chrono>
#include <exception>
#include <iostream>
#include <string_view>

#include "app/commands.hpp"
#include "ask/phone_upload.hpp"
#include "brain/speech.hpp"
#include "core/log.hpp"
#include "core/scrub.hpp"
#include "core/util.hpp"
#include "ears/ears.hpp"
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

/// Other programs' audio is ducked for as long as this lives (a null ducker = nothing).  Never throws.
struct DuckScope {
  audio::IDucker* d;
  explicit DuckScope(audio::IDucker* ducker) : d(ducker) {
    if (d) d->duck();
  }
  ~DuckScope() {
    if (d) d->restore();
  }
};

std::string strip(const std::string& s) {
  const auto b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return {};
  return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

/// What the owner said, reduced for comparison: lower case letters and digits, single spaces.
std::string normalise_key(std::string_view s) {
  std::string out;
  bool gap = false;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c >= 0x80) {
      if (gap && !out.empty()) out.push_back(' ');
      gap = false;
      out.push_back(static_cast<char>(c < 0x80 ? std::tolower(c) : c));
    } else {
      gap = true;
    }
  }
  return out;
}

constexpr const char* kSupersededNote =
    "[Earlier fragments of this request were cut off and are superseded: ignore them and act only on the complete request below.]\n";

struct Item {
  std::string sentence;
  Prepared prepared;
  bool filler = false;
};
}  // namespace

/// One model turn in flight: the producer thread running brain.ask and the sentences it has queued (guarded by turn_mu_).
struct MaxApp::Run {
  std::string key;  // normalised owner text this run was started for
  std::deque<Item> queue;
  bool producer_done = false, model_spoke = false, thrown = false, result_failed = false;
  std::atomic<bool> confirmed{false};  // false while speculative: nothing is prepared, spoken or run
  std::atomic<double> first_at{-1};    // monotonic time of the first sentence
  double started_at = -1;              // monotonic time the request was handed to the brain (timing only; guarded by turn_mu_)
  double confirmed_at = -1;            // monotonic time the utterance was confirmed final (timing only)
  brain::TurnTiming timing;            // the brain's own marks, set when ask returns (guarded by turn_mu_)
  std::vector<std::pair<std::string, Prepared>> prefetch;  // audio fetched ahead for sentences not yet confirmed as final (turn_mu_)
  std::thread producer;
  ~Run() {
    if (producer.joinable()) producer.join();
  }
};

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
  names_ = phrase_list(section(cfg_, "wake"), "names", {"max", "maxx", "maks"});
  // Beeps are off by default: Max answers to his name with a spoken word.  The gate's "confirm" chime does not depend on it.
  chimes_ = acfg_.value("chimes", false);
  watchdog_s_ = acfg_.value("turn_watchdog_s", 360.0);
  kill_grace_s_ = acfg_.value("turn_kill_grace_s", 5.0);
  progress_after_s_ = text_mode_ ? 0.0 : acfg_.value("progress_after_s", 4.0);
  {
    const double early = acfg_.contains("early_think_ms") && acfg_["early_think_ms"].is_number() ? acfg_["early_think_ms"].get<double>()
                                                                                                  : ears::kEarlyThinkMs;
    speculative_ = !text_mode_ && early > 0;
  }
  {
    const double grace = acfg_.contains("continue_grace_ms") && acfg_["continue_grace_ms"].is_number() ? acfg_["continue_grace_ms"].get<double>() : 600.0;
    continue_grace_s_ = text_mode_ ? 0.0 : std::max(0.0, grace) / 1000.0;
  }
  local_intents_ = acfg_.value("local_intents", true);
  // Requests that act at once (local actions, answers, "stop", "shut down") never get the shortened end-of-utterance silence:
  // "open YouTube" + a pause + "and play lo-fi music" must not run the first half.
  if (speculative_)
    ears_->set_early_veto([this](const std::string& t) {
      return !local_command(t).empty() || ears::is_stop_word(t) || (local_intents_ && (static_cast<bool>(match_local_intent(t)) || !match_local_compound(t).empty()));
    });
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
  {
    std::lock_guard lk(state_mu_);
    last_emitted_ = state;
  }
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
  if (opt_.duck) opt_.duck->extend();  // the turn is alive: the media-ducking safety cap counts from now
  if (announce) emit(public_state(s));
}

void MaxApp::settle_idle() {
  try {
    cancel_spec();
  } catch (const std::exception& e) {
    log_debug("app", "dropping the speculative turn failed: {}", e.what());
  }
  set_state(State::Idle);
  bool stale;
  {
    std::lock_guard lk(state_mu_);
    stale = last_emitted_ != "idle";
  }
  if (stale) emit("idle");  // a silent phone turn emits "thinking" without a state change: the window must not keep showing it
}

std::shared_ptr<TurnTimer> MaxApp::timer() const {
  std::lock_guard lk(timer_mu_);
  return timer_;
}
std::shared_ptr<TurnTimer> MaxApp::last_timer() const { return timer(); }

void MaxApp::begin_turn_timer() {
  auto t = std::make_shared<TurnTimer>();
  try {
    const auto stale = ears_->pop_timing();
    if (!remote_) t->update(stale);  // a phone turn has no utterance of its own: the last mic one would show as a 5-60 s closed->wake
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

void MaxApp::abandon_turn() {
  log_info("app", "the turn is ended: a confirmation got no answer");
  try {
    brain_->interrupt();
  } catch (const std::exception& e) {
    log_debug("app", "interrupt failed: {}", e.what());
  }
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
      bool pause = true;
      ~Restore() {
        if (pause) {
          try {
            a.ears_->pause();
          } catch (const std::exception&) {
          }
        }
        a.set_state(prev != State::Listening ? prev : State::Thinking, !gate);
      }
    } restore{*this, previous, gate};
    auto r = gate ? ears_->listen_reply(timeout_s) : ears_->listen(timeout_s);
    heard = r ? strip(*r) : std::string();
    // A request was heard: the microphone stays open so that the rest of a sentence, after a long pause, is not lost (turn()).
    if (!gate && !heard.empty() && continue_grace_s_ > 0) restore.pause = false;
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
  if (silent_turn_.load()) return nullptr;  // a remote turn that is not spoken here: no audio is fetched
  try {
    return voice_->prepare(sentence);
  } catch (const std::exception& e) {
    log_debug("app", "prepare failed: {}", e.what());
    return nullptr;
  }
}

void MaxApp::discard_prefetch(Run& run) {
  std::vector<std::pair<std::string, Prepared>> drop;
  {
    std::lock_guard lk(turn_mu_);
    drop.swap(run.prefetch);
  }
  for (auto& d : drop) {
    try {
      voice_->discard(d.second);
    } catch (const std::exception& e) {
      log_debug("app", "discard failed: {}", e.what());
    }
  }
}

Prepared MaxApp::take_prefetch(Run& run, const std::string& sentence) {
  std::lock_guard lk(turn_mu_);
  for (auto it = run.prefetch.begin(); it != run.prefetch.end(); ++it) {
    if (it->first != sentence) continue;
    Prepared p = std::move(it->second);
    run.prefetch.erase(it);
    return p;
  }
  return nullptr;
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

void MaxApp::request_listen() {
  try {
    ears_->request_listen();
  } catch (const std::exception&) {
  }
}

void MaxApp::post_announcement(const std::string& line, const std::string& then) {
  {
    std::lock_guard lk(ann_mu_);
    announcements_.push_back({line, then});
  }
  if (waiting_for_wake_.load()) request_listen();  // mid-conversation the next cycle sees it pending; a queued wake would be an extra mic wake
}

bool MaxApp::post_remote_turn(RemoteTurn t, std::string& why) {
  {
    std::lock_guard lk(remote_mu_);
    if (stop_.load() || exit_requested_.load()) {
      why = "Max is shutting down.";
      return false;
    }
    if (remote_busy_) {
      why = "A phone request is already running.";
      return false;
    }
    remote_busy_ = true;
    remote_queued_ = std::move(t);
  }
  if (waiting_for_wake_.load()) request_listen();  // mid-conversation cycle() sees it pending; a queued wake would count as a hotkey press (ducks media)
  return true;
}

std::optional<RemoteTurn> MaxApp::take_remote() {
  std::lock_guard lk(remote_mu_);
  std::optional<RemoteTurn> t = std::move(remote_queued_);
  remote_queued_.reset();
  return t;
}

bool MaxApp::remote_pending() {
  std::lock_guard lk(remote_mu_);
  return remote_queued_.has_value();
}

void MaxApp::cancel_remote_turn() {
  std::optional<RemoteTurn> dropped;
  {
    std::lock_guard lk(remote_mu_);
    if (remote_queued_) {
      dropped = std::move(remote_queued_);
      remote_queued_.reset();
      remote_busy_ = false;
    }
  }
  if (dropped) {
    if (dropped->on_done) dropped->on_done(false);
    return;
  }
  if (!remote_running_.load()) return;
  remote_cancel_ = true;
  try {
    voice_->stop();
  } catch (const std::exception&) {
  }
  try {
    brain_->interrupt();
  } catch (const std::exception&) {
  }
  { std::lock_guard lk(turn_mu_); }
  turn_cv_.notify_all();
}

bool MaxApp::drop_queued_remote() {
  std::optional<RemoteTurn> dropped;
  {
    std::lock_guard lk(remote_mu_);
    if (!remote_queued_) return false;
    dropped = std::move(remote_queued_);
    remote_queued_.reset();
    remote_busy_ = false;
  }
  if (dropped->on_done) {
    try {
      dropped->on_done(false);
    } catch (const std::exception& e) {
      log_warn("app", "remote turn callback failed: {}", e.what());
    }
  }
  return true;
}

// A phone request, run like a conversation of one turn: the same local commands, local intents and model turn, no follow-up window.
void MaxApp::run_remote_turn(RemoteTurn t) {
  remote_ = &t;
  remote_cancel_ = false;
  last_turn_failed_ = false;
  silent_turn_ = !t.speak;
  remote_running_ = true;
  struct End {
    MaxApp& a;
    RemoteTurn& t;
    int exceptions = std::uncaught_exceptions();
    ~End() {
      const bool failed = a.last_turn_failed_ || std::uncaught_exceptions() > exceptions;  // a throw is a failed turn, not an empty answer
      a.remote_ = nullptr;
      a.silent_turn_ = false;
      a.remote_running_ = false;
      a.remote_cancel_ = false;
      {
        std::lock_guard lk(a.remote_mu_);
        a.remote_busy_ = false;
      }
      try {
        if (t.on_done) t.on_done(failed);
      } catch (const std::exception& e) {
        log_warn("app", "remote turn callback failed: {}", e.what());
      }
    }
  } end{*this, t};
  const std::string text = strip(t.text);
  ears_->pause();
  log_info("app", "a request from the phone ({} characters)", text.size());
  emit("listening", "From your phone: " + text);
  if (t.on_start) t.on_start();
  const std::string action = local_command(text);
  if (!action.empty()) {
    if (t.speak) voice_->stop();
    say_out(local_reply(action), nullptr);
    return;
  }
  std::optional<Interruption> outcome;
  if (!local_intent_turn(text, outcome)) turn_once(text, {}, nullptr);
}

std::optional<MaxApp::Announcement> MaxApp::take_announcement() {
  std::lock_guard lk(ann_mu_);
  if (announcements_.empty()) return std::nullopt;
  Announcement a = std::move(announcements_.front());
  announcements_.pop_front();
  return a;
}

bool MaxApp::announcement_pending() {
  std::lock_guard lk(ann_mu_);
  return !announcements_.empty();
}

// A watch ended: Max says so, then (if the owner left a follow-up) the stored follow-up goes through a normal model turn, so the risk gate
// and its confirmations apply exactly as if the owner had asked just now.  The text of the watched window never gets here.
void MaxApp::run_announcement(const Announcement& a) {
  ears_->pause();
  chime_if_enabled("wake");
  say_model(a.line, nullptr);
  if (a.then.empty() || exit_requested_.load()) return;
  std::string prompt = "[A watch or reminder the owner set up earlier has just come due and was announced aloud. They asked, in their own words, for this to be done now: \"";
  for (char c : a.then) prompt += (c == '"' || c == '\n' || c == '\r') ? ' ' : c;
  prompt += "\". Do exactly that, as a normal request. Reply with one short confirmation only.]";
  converse(prompt, true);
}

void MaxApp::reopen_microphone(const std::string& why) {
  try {
    ears_->reopen_capture(why);
  } catch (const std::exception&) {
  }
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
    waiting_for_wake_ = true;  // before the pending check: a post lands either in the check or sees the flag
    if (announcement_pending() || remote_pending()) request_listen();  // one that arrived during the last conversation: wake the wait at once
    first = wait_for_wake_early();
    waiting_for_wake_ = false;
  } catch (const ears::InputClosed&) {
    waiting_for_wake_ = false;
    exit_requested_ = true;
    return;
  } catch (const std::exception& e) {
    waiting_for_wake_ = false;
    if (exit_requested_.load()) return;
    log_error("app", "wake listener failed: {}", e.what());
    for (int i = 0; i < 10 && !exit_requested_.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    return;
  }
  // Called by name (or the hotkey): other programs' audio goes down now, before any acknowledgement, and stays down through the
  // listening, the model's turn, confirmations and the follow-up window; it comes back when the conversation ends (or at the safety cap).
  std::optional<Announcement> ann;
  std::optional<RemoteTurn> remote;
  if (strip(first).empty()) {  // the wake-up came from post_announcement / post_remote_turn
    ann = take_announcement();
    if (!ann) remote = take_remote();
  }
  DuckScope duck_scope(remote ? nullptr : opt_.duck.get());  // a phone/Siri turn never touches the owner's media; only the microphone does
  // However the conversation ends (return, throw, cancel, watchdog) the state goes back to Idle and the window is told.
  struct IdleGuard {
    MaxApp& a;
    ~IdleGuard() { a.settle_idle(); }
  } idle_guard{*this};
  try {
    if (ann) run_announcement(*ann);
    else if (remote) run_remote_turn(std::move(*remote));
    else converse(first);
  } catch (const ears::InputClosed&) {
    exit_requested_ = true;
    return;
  } catch (const std::exception& e) {
    if (exit_requested_.load()) return;
    log_error("app", "conversation failed: {}", e.what());
  }
}

void MaxApp::converse(const std::string& first_text, bool synthetic) {
  std::optional<std::string> text;
  if (!strip(first_text).empty()) text = strip(first_text);
  if (!(text && continue_grace_s_ > 0)) ears_->pause();  // with a request in hand the mic stays open for a continuation (turn())
  if (!text || (chimes_ && !ack_active_)) chime_if_enabled("wake");
  if (!text) {
    text = answer_to_name();
  } else {
    emit("listening", *text);
  }
  std::string note;
  bool from_watch = synthetic;  // only the first request of this conversation is the stored follow-up
  bool followup = false;        // the text came from the follow-up window (no wake word)
  while (text && !text->empty() && !exit_requested_.load()) {
    const std::string action = from_watch ? std::string() : local_command(*text);
    if (!action.empty()) {
      cancel_spec();
      local(action);
      return;
    }
    const bool closing = ears::is_closing(*text);  // thanks / that's all: reply, then back to the wake word (no follow-up window)
    std::optional<Interruption> outcome;
    followup_turn_ = followup;
    if (from_watch || !local_intent_turn(*text, outcome)) outcome = turn(*text, note);
    followup_turn_ = false;
    followup = false;
    from_watch = false;
    note.clear();
    if (exit_requested_.load()) return;
    if (outcome && outcome->text && !ears::is_stop_word(*outcome->text)) {
      emit("listening", *outcome->text);
      text = *outcome->text;
      note = interrupt_note(outcome->spoken);
      continue;
    }
    if (closing) return;
    if (followup_s_ <= 0) return;  // text mode, or the reply was cut short by "stop": back to the wake word
    set_state(State::Followup);
    text = listen_followup();
    followup = text.has_value();
    if (text && ears::is_bare_name(*text, names_)) {
      text = after_bare_name();
      followup = false;
    }
  }
}

std::optional<std::string> MaxApp::after_bare_name() {
  // "Max." alone, said without the wake word, in the follow-up window.  Sending it to the model would get a chatty "I'm here.
  // What do you need?" and then the request as a second turn; instead hold the name for a moment: if the request follows (the
  // comma in "Max, tell me a joke" can be a pause long enough to close the utterance) it is the request, otherwise answer the name.
  if (continue_grace_s_ > 0) {
    bool watching = false;
    try {
      watching = ears_->watch_continuation([] {});
    } catch (const std::exception&) {
    }
    if (watching) {
      const auto until = Clock::now() + std::chrono::milliseconds(800);
      while (Clock::now() < until && !exit_requested_.load() && !ears_->continuation_speaking())
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      std::optional<std::string> more;
      if (ears_->continuation_speaking()) more = ears_->take_continuation(25.0);
      ears_->end_continuation();
      if (more && !ears::is_filler_only(*more)) {
        emit("listening", *more);
        return more;
      }
    }
  }
  return answer_to_name();
}

std::optional<std::string> MaxApp::answer_to_name() {
  // Called by name alone: a short "yeah?" (the owner may talk over it), then listen for the request.
  auto interruption = say_model(ack(), nullptr);
  if (interruption && interruption->text && !ears::is_stop_word(*interruption->text)) {
    emit("listening", *interruption->text);
    return interruption->text;
  }
  return listen_early(acfg_.value("listen_timeout_s", 8.0));
}

std::optional<std::string> MaxApp::listen_followup() {
  const auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(followup_s_));
  double window = followup_s_;
  for (;;) {
    auto heard = listen_early(window);
    if (!heard || !ears::is_side_talk(*heard)) return heard;
    cancel_spec();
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
  } else {
    say(local_reply(action));
  }
}

std::string MaxApp::local_reply(const std::string& action) {
  if (action == "exit") {
    exit_requested_ = true;
    return tts::kShutdownLine;
  }
  if (action == "sleep") return tts::kSleepLine;
  if (action == "done") return pick_varied(tts::closing_phrases(), last_ack_);
  return tts::kOkay;
}

std::optional<Interruption> MaxApp::say_out(const std::string& sentence, const Prepared& prepared, bool filler) {
  if (!remote_) return say_model(sentence, prepared);
  if (!filler && remote_->on_reply) {
    try {
      remote_->on_reply(sentence);
    } catch (const std::exception& e) {
      log_warn("app", "remote reply callback failed: {}", e.what());
    }
  }
  if (!remote_->speak) {
    if (!filler) {  // shown in the window like any exchange; nothing is spoken here
      emit("speaking", sentence);
      emit("thinking");
    }
    return std::nullopt;
  }
  return say_model(sentence, prepared);
}

// A request that needs no model.  Actions go through the same authorizer (the risk gate, with its audit entry) and the same tool
// registry as a model tool call; the owner hears a fixed short confirmation (a cached stock phrase).  The exchange is logged like any
// other and told to the model on its next turn, so a follow-up ("and close it") makes sense.
bool MaxApp::local_intent_turn(const std::string& text, std::optional<Interruption>& outcome) {
  if (!local_intents_) return false;
  const LocalIntent in = match_local_intent(text);
  std::vector<LocalIntent> parts;  // "open chrome and then open youtube": each part runs like a single action, in order
  if (!in) parts = match_local_compound(text);
  const bool compound = !parts.empty();
  if (!in && !compound) return false;
  if ((compound || in.is_action()) && !opt_.local_tool) return false;  // no computer control in this build: the model handles it
  cancel_spec();
  set_state(State::Thinking);
  begin_turn_timer();
  auto tm = timer();
  std::string reply, did;
  if (compound || in.is_action()) {
    if (opt_.gate_begin_turn) {
      try {
        opt_.gate_begin_turn();
      } catch (const std::exception& e) {
        log_warn("app", "gate begin_turn failed: {}", e.what());
      }
    }
    if (!in.ack.empty() && (!remote_ || remote_->speak)) say(in.ack);
    LocalToolResult r;
    r.allowed = true;
    // nullopt: the uploads folder is not available
    auto run_one = [&](const LocalIntent& p) -> std::optional<LocalToolResult> {
      if (p.volume_step != 0) {
        // Read the volume, then set it a step higher or lower: two tool calls, each through the gate.
        LocalToolResult v = opt_.local_tool(p.tool, nlohmann::ordered_json::object());
        const size_t at = v.text.find("Volume is ");
        if (v.allowed && v.ok && at != std::string::npos) {
          const int now = std::atoi(v.text.c_str() + at + 10);
          v = opt_.local_tool(p.tool, nlohmann::ordered_json{{"level", std::clamp(now + p.volume_step, 0, 100)}});
        } else if (v.allowed) {
          v.ok = false;  // could not read the volume: the model deals with it
        }
        return v;
      }
      nlohmann::ordered_json input(p.input);
      if (p.kind == IntentKind::OpenUploads) {
        const std::filesystem::path dir = opt_.uploads_dir ? opt_.uploads_dir() : ask::default_uploads_dir();
        std::error_code ec;
        if (!dir.empty()) std::filesystem::create_directories(dir, ec);
        if (dir.empty() || ec) {
          log_warn("app", "the uploads folder is not available; the model takes the request");
          return std::nullopt;
        }
        const auto u8 = dir.u8string();
        input["target"] = std::string(u8.begin(), u8.end());
      }
      return opt_.local_tool(p.tool, input);
    };
    try {
      if (compound) {
        for (const auto& p : parts) {
          r = run_one(p).value();
          if (!r.allowed || !r.ok) break;  // stop at the first part that fails
        }
      } else {
        const auto x = run_one(in);
        if (!x) return false;
        r = *x;
      }
    } catch (const std::exception& e) {
      log_warn("app", "local action failed: {}", e.what());
      r.ok = false;
    }
    if (compound && r.allowed && !r.ok) {
      reply = "I couldn't finish that, so I stopped.";  // earlier parts may have run: never handed to the model (it would redo them)
      did = "tried a two-part request but it failed partway";
    } else if (compound && r.allowed) {
      reply = compound_spoken(parts);
      did = parts[0].summary;
      for (size_t k = 1; k < parts.size(); ++k) did += " and " + parts[k].summary;
    } else
    if (!r.allowed) {
      reply = strip(r.text).empty() ? std::string("That was blocked.") : strip(r.text);
      did = "tried it but the safety system blocked it";
    } else if (!r.ok) {
      if (!in.speak_failure || strip(r.text).empty()) {
        log_info("app", "a local action did not work; the model takes the request");
        return false;
      }
      reply = strip(r.text);  // a failed share is told here and never handed to the model (it would retry and drift to clicking)
      did = "tried it: " + reply;
    } else {
      reply = in.speak_tool_text && !strip(r.text).empty() ? strip(r.text) : in.spoken;
      did = in.summary;
    }
  } else {
    reply = local_answer(in.kind, opt_.local_clock ? opt_.local_clock() : local_clock_now());
    did = "answered from the clock";
  }
  log_info("app", "request handled locally, no model call");
  tm->mark("model_first");
  tm->note("say_start");
  std::optional<Interruption> interruption = say_out(reply, nullptr);
  if (interruption && (!interruption->text || (ears::is_side_talk(*interruption->text) && !ears::is_stop_word(*interruption->text)))) {
    log_info("app", "ignored a noise that interrupted a local reply");
    interruption.reset();
  }
  tm->mark("done");
  {
    const std::string s = tm->summary();
    if (!s.empty()) log_info("app", "turn timing ms: {}", s);
    const std::string o = tm->offsets();
    if (!o.empty()) log_debug("app", "turn marks ms from speech end: {}", o);
  }
  log_turn(text, {reply}, false);
  {
    std::string said = strip(text);
    for (char& c : said)
      if (c == ']' || c == '\n' || c == '\r') c = ' ';
    local_context_ += "[Handled on the device without you: the owner said \"" + said + "\"; Max " + did + " and said \"" + reply + "\".]\n";
    // the last four lines only
    while (std::count(local_context_.begin(), local_context_.end(), '\n') > 4) local_context_.erase(0, local_context_.find('\n') + 1);
  }
  if (interruption) interruption->spoken = {reply};
  outcome = std::move(interruption);
  return true;
}

// ------------------------------------------------------------------------------------------ speculative turns

// The owner paused briefly but the utterance is not closed yet (the ears call this on the listening thread with the
// transcript so far).  Start the model on it now, so that if nothing more is said its head start is saved.  Until the
// utterance is confirmed final: no tool runs (the brain holds every tool request before the risk gate), nothing is
// prepared or spoken, no chime plays, no state change is announced and nothing is written to memory.
void MaxApp::on_early(const std::string& raw) {
  const std::string text = strip(raw);
  if (text.empty() || exit_requested_.load() || stop_.load()) return;
  if (!local_command(text).empty() || ears::is_stop_word(text)) return;
  if (ears::is_bare_name(text, names_)) return;  // just the name: not a request, nothing to think about yet
  if (local_intents_ && (match_local_intent(text) || !match_local_compound(text).empty())) return;  // answered or done locally: no model call
  const std::string key = normalise_key(text);
  if (spec_ && spec_->key == key) return;
  cancel_spec();
  log_debug("app", "speculative turn started ({} characters)", text.size());
  brain_->hold_tools();
  try {
    spec_ = start_run(take_superseded() + local_context_ + text, key, false);
  } catch (const std::exception& e) {
    brain_->release_tools();
    log_warn("app", "speculative turn did not start: {}", e.what());
  }
}

// Throw a speculative turn away: held tool requests are answered "denied", the model is interrupted through the same route
// as barge-in, and the next prompt tells the model the earlier fragment is superseded.  Nothing it produced is used.
void MaxApp::cancel_spec() {
  if (!spec_) return;
  std::unique_ptr<Run> run = std::move(spec_);
  log_debug("app", "speculative turn dropped");
  cancel_run(*run);
  run.reset();
}

void MaxApp::stop_producer(Run& run, double kill_after_s) {
  const auto kill_at = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(std::max(0.0, kill_after_s)));
  bool killed = false;
  for (;;) {
    try {
      brain_->interrupt();
    } catch (const std::exception&) {
    }
    if (!killed && Clock::now() >= kill_at) {
      // The model ignores the interrupt (a CLI that hangs, a request waiting behind another): end the process, ask() then returns.
      killed = true;
      log_warn("app", "the model did not stop when interrupted; ending its session");
      try {
        brain_->kill();
      } catch (const std::exception& e) {
        log_debug("app", "brain.kill failed: {}", e.what());
      }
    }
    std::unique_lock lk(turn_mu_);
    if (turn_cv_.wait_for(lk, std::chrono::milliseconds(150), [&] { return run.producer_done; })) break;
  }
}

void MaxApp::cancel_run(Run& run) {
  brain_->deny_held_tools();
  stop_producer(run, kill_grace_s_);
  if (run.producer.joinable()) run.producer.join();
  discard_prefetch(run);
  brain_->release_tools();
  superseded_ = true;
}

std::string MaxApp::take_superseded() {
  if (!superseded_) return {};
  superseded_ = false;
  return kSupersededNote;
}

void MaxApp::set_early(bool on) {
  if (!speculative_) return;
  try {
    if (on) ears_->set_on_early([this](const std::string& t) { on_early(t); });
    else ears_->set_on_early({});
  } catch (const std::exception&) {
  }
}

std::string MaxApp::wait_for_wake_early() {
  set_early(true);
  struct Off {
    MaxApp& a;
    ~Off() { a.set_early(false); }
  } off{*this};
  return ears_->wait_for_wake();
}

std::optional<std::string> MaxApp::listen_early(double timeout_s) {
  set_early(true);
  struct Off {
    MaxApp& a;
    ~Off() { a.set_early(false); }
  } off{*this};
  return listen(timeout_s);
}

std::unique_ptr<MaxApp::Run> MaxApp::start_run(const std::string& prompt, const std::string& key, bool confirmed) {
  auto run = std::make_unique<Run>();
  Run* r = run.get();
  r->key = key;
  r->confirmed = confirmed;
  r->producer = std::thread([this, r, prompt] {
    try {
      {
        std::lock_guard lk(turn_mu_);
        r->started_at = monotonic_seconds();
      }
      // Speculative synthesis: the first sentences of a message are fetched as soon as they are complete, before it is known that
      // no tool call follows in the same message (then they are never spoken).  Playing still waits for the brain's release.
      brain_->set_provisional(
          [this, r](const std::string& sentence) {
            if (!r->confirmed.load()) return;
            Prepared p = prepare(sentence);
            if (!p) return;
            std::lock_guard lk(turn_mu_);
            r->prefetch.emplace_back(sentence, std::move(p));
          },
          [this, r] { discard_prefetch(*r); });
      struct ClearProvisional {
        IBrain& b;
        ~ClearProvisional() { b.set_provisional({}, {}); }
      } clear_provisional{*brain_};
      brain::TurnResult res = brain_->ask(prompt, [this, r](const std::string& sentence) {
        if (brain::is_gate_imitation(sentence)) {
          log_warn("app", "dropped spoofed prompt");  // model speech must never pass for a gate prompt
          return;
        }
        if (r->first_at.load() < 0) r->first_at = monotonic_seconds();
        Prepared p;
        if (r->confirmed.load()) {  // a speculative run prepares nothing until confirmed
          p = take_prefetch(*r, sentence);  // fetched ahead while its message was still being written
          if (!p) p = prepare(sentence);
        }
        {
          std::lock_guard lk(turn_mu_);
          r->model_spoke = true;
          r->queue.push_back(Item{sentence, std::move(p), false});
        }
        turn_cv_.notify_all();
      });
      std::lock_guard lk(turn_mu_);
      r->result_failed = res.failed;
      r->timing = res.timing;
    } catch (const std::exception& e) {
      log_error("app", "turn failed: {}", e.what());
      std::lock_guard lk(turn_mu_);
      r->thrown = true;
    }
    {
      std::lock_guard lk(turn_mu_);
      r->producer_done = true;
    }
    turn_cv_.notify_all();
  });
  return run;
}

// ------------------------------------------------------------------------------------------ a model turn

std::optional<Interruption> MaxApp::turn(const std::string& text, const std::string& note) {
  std::string current = text;
  for (int attempt = 0;; ++attempt) {
    std::string more;
    auto outcome = turn_once(current, note, attempt < 3 ? &more : nullptr);
    if (more.empty()) return outcome;
    // The owner went on after a pause: the first part and the rest are one request.
    const std::string head = strip(current);
    const bool open = !head.empty() && (head.back() == '.' || head.back() == ',');
    current = (open ? head.substr(0, head.size() - 1) : head) + " " + more;
    log_info("app", "the owner went on talking: the request is now one sentence ({} characters)", current.size());
    emit("listening", current);
  }
}

std::optional<Interruption> MaxApp::turn_once(const std::string& text, const std::string& note, std::string* continuation) {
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
  struct BargeScope {
    MaxApp& a;
    explicit BargeScope(MaxApp& app) : a(app) {
      a.in_turn_ = true;
      a.barge_flag_ = false;
    }
    ~BargeScope() {
      a.in_turn_ = false;
      a.stop_barge_watch();
    }
  } barge_scope{*this};

  // The utterance is final.  A speculative turn started on exactly this text becomes the real one (its head start is the
  // saving); anything else is thrown away and the turn starts fresh on the complete text.
  std::unique_ptr<Run> run_owner;
  const std::string key = normalise_key(text);
  if (spec_ && note.empty() && spec_->key == key) {
    run_owner = std::move(spec_);
    log_debug("app", "speculative turn confirmed");
    run_owner->confirmed = true;
    run_owner->confirmed_at = monotonic_seconds();
    // Audio is prepared once the continuation window closes (it would be wasted if the owner goes on).
  } else {
    cancel_spec();
    if (continue_grace_s_ > 0 && continuation) brain_->hold_tools();
    run_owner = start_run(take_superseded() + local_context_ + note + text, key, true);
    run_owner->confirmed_at = monotonic_seconds();
  }
  Run& R = *run_owner;
  // Continuation window: from now until Max starts to speak (or the first tool goes through) the microphone stays open.  If the
  // owner starts talking again the turn is cancelled like a speculative one (tools still held, nothing spoken, nothing
  // remembered) and turn() starts a new one on the whole sentence.  Tool requests wait `continue_grace_s_` for that.
  bool watching = false, tools_gated = false;
  const int tool_base = brain_->tool_requests();
  const auto grace_deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(continue_grace_s_));
  cont_flag_ = false;
  if (continue_grace_s_ > 0 && continuation) {
    try {
      watching = ears_->watch_continuation([this] {
        cont_flag_ = true;
        { std::lock_guard lk(turn_mu_); }
        turn_cv_.notify_all();
      });
    } catch (const std::exception& e) {
      log_debug("app", "continuation watch failed: {}", e.what());
    }
  }
  tools_gated = watching;
  if (!watching) brain_->release_tools();  // nothing to wait for: held tool requests now go on, through the normal risk gate
  struct Join {
    MaxApp& a;
    std::thread& t;
    Run& run;
    int exceptions = std::uncaught_exceptions();
    bool interrupt = false;
    ~Join() {
      if (!t.joinable()) return;
      if (std::uncaught_exceptions() > exceptions) {  // the turn is unwinding: do not wait out the model's whole answer, with the state stuck on Thinking
        try {
          a.stop_producer(run, a.kill_grace_s_);
        } catch (...) {
        }
      } else if (interrupt || a.stopping()) {
        try {
          a.brain_->interrupt();
        } catch (const std::exception&) {
        }
      }
      t.join();
    }
  } join{*this, R.producer, R};
  // Declared after `join`, so it runs first: nothing may stay held or watched when the turn ends, however it ends.
  struct WindowGuard {
    MaxApp& a;
    bool& watching;
    bool& gated;
    ~WindowGuard() {
      if (watching) {
        try {
          a.ears_->end_continuation();
        } catch (const std::exception&) {
        }
      }
      if (gated) a.brain_->release_tools();
    }
  } window_guard{*this, watching, tools_gated};
  // The window closes: Max starts to speak, or an action is about to run.
  auto close_window = [&] {
    if (watching) {
      try {
        ears_->end_continuation();
      } catch (const std::exception&) {
      }
      watching = false;
    }
    if (tools_gated) {
      brain_->release_tools();
      tools_gated = false;
    }
    std::lock_guard lk(turn_mu_);
    for (auto& it : R.queue)
      if (!it.prepared && !it.filler) it.prepared = prepare(it.sentence);
  };
  if (!watching) {
    std::lock_guard lk(turn_mu_);
    for (auto& it : R.queue)
      if (!it.prepared) it.prepared = prepare(it.sentence);
  }

  auto progress_deadline =
      Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(std::max(0.0, progress_after_s_)));
  // At most one progress line per turn, never repeated; none for a short "yes" to Max's own offer (the owner knows he is doing it).
  bool progress_pending = progress_after_s_ > 0 && !(followup_turn_ && ears::is_short_affirmative(text)) && !(remote_ && !remote_->speak);
  bool progress_fired = false;
  // The watchdog: the model's own timeout (brain turn_timeout_s) ends a turn that hangs inside it; this ends one that hangs around it (a CLI
  // that never answers the interrupt, a request stuck behind another, a reconnect that never returns).  It counts the time spent waiting
  // for the next sentence, so a long answer being spoken never trips it.
  const auto watchdog_for = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(watchdog_s_));
  auto watchdog_deadline = Clock::now() + watchdog_for;
  bool hung = false;
  for (;;) {
    std::optional<Item> item;
    bool quit = false, fire_progress = false, barge = false, cont = false, tick = false, dog = false;
    {
      std::unique_lock lk(turn_mu_);
      auto ready = [&] { return !R.queue.empty() || R.producer_done || stopping() || barge_flag_.load() || (watching && cont_flag_.load()); };
      std::optional<Clock::time_point> until;
      auto sooner = [&](Clock::time_point t) { until = until ? std::min(*until, t) : t; };
      if (progress_pending && !R.model_spoke) sooner(progress_deadline);
      if (tools_gated) sooner(grace_deadline);
      if (watching) sooner(Clock::now() + std::chrono::milliseconds(100));
      if (watchdog_s_ > 0) sooner(watchdog_deadline);
      bool timed_out = false;
      if (until) timed_out = !turn_cv_.wait_until(lk, *until, ready);
      else turn_cv_.wait(lk, ready);
      if (barge_flag_.load()) {
        barge = true;
      } else if (timed_out) {
        if (watchdog_s_ > 0 && Clock::now() >= watchdog_deadline && !stopping()) dog = true;
        else if (progress_pending && !R.model_spoke && Clock::now() >= progress_deadline) fire_progress = true;
        else tick = true;
      } else if (watching && cont_flag_.load()) {
        cont = true;
      } else if (stopping()) {
        quit = true;
      } else if (!R.queue.empty()) {
        item = std::move(R.queue.front());
        R.queue.pop_front();
      } else {
        quit = true;  // the producer finished and everything it produced was spoken
      }
    }
    if (dog) {
      if (dialog_locked()) {  // the owner is being asked something (a gate prompt): the wait is theirs, not the model's
        watchdog_deadline = Clock::now() + std::chrono::seconds(5);
        continue;
      }
      log_error("app", "the model gave no sign of life for {:.0f} s: the turn is cancelled", watchdog_s_);
      hung = true;
      break;
    }
    if (tick) {
      if (tools_gated && Clock::now() >= grace_deadline && !ears_->continuation_speaking()) {
        brain_->release_tools();  // the grace period is over: held tool requests go on, through the normal risk gate
        tools_gated = false;
      }
      if (watching && !tools_gated && brain_->tool_requests() > tool_base) {  // an action went through: too late to take back
        try {
          ears_->end_continuation();
        } catch (const std::exception&) {
        }
        watching = false;
      }
      continue;
    }
    if (watching && quit && !stop_.load() && ears_->continuation_speaking()) {
      cont_flag_ = true;  // the reply ended while the owner is still talking: that is a continuation too
      continue;
    }
    if (cont || (watching && (item || fire_progress) && ears_->continuation_speaking())) {
      if (item) {
        std::lock_guard lk(turn_mu_);
        R.queue.push_front(std::move(*item));
        item.reset();
      }
      cont_flag_ = false;
      const std::optional<std::string> more = ears_->take_continuation(25.0);
      if (more && !ears::is_filler_only(*more)) {
        log_info("app", "the owner resumed talking before the answer started ({} characters): the turn is cancelled", more->size());
        cancel_run(R);
        if (ears::is_stop_word(*more)) {
          Interruption stop_now;
          stop_now.text = *more;
          return stop_now;
        }
        if (continuation) *continuation = *more;
        return std::nullopt;
      }
      continue;  // a noise or an empty transcript: carry on
    }
    if (item || fire_progress) close_window();
    if (barge) {
      // The owner started talking while no sentence was playing (the model is still working on the next one).
      interruption = barge_in_gap();
      if (!interruption) {
        arm_barge_in();  // a gate prompt or a false alarm: keep watching
        continue;
      }
      if (!interruption->text || (ears::is_side_talk(*interruption->text) && !ears::is_stop_word(*interruption->text))) {  // a cough or one stray word: carry on
        log_info("app", "ignored a noise that interrupted the pause");
        interruption.reset();
        arm_barge_in();
        continue;
      }
      break;
    }
    if (quit) break;
    if (fire_progress) {
      {
        std::lock_guard lk(turn_mu_);
        if (R.model_spoke || R.producer_done) {  // the model's own sentence came first / nothing left to wait for
          progress_pending = false;
          continue;
        }
      }
      if (dialog_locked()) {
        // A gate prompt is talking to the owner.  The line is NOT given up: it comes right after the dialogue.  (It used to be dropped
        // here, so after "yes" a slow action ran for minutes without a word and the turn looked stuck.)
        progress_deadline = Clock::now() + std::chrono::milliseconds(500);
        continue;
      }
      progress_fired = true;
      progress_pending = false;
      std::string line = progress_line();
      item = Item{line, prepare(line), true};
    }
    if (!item->filler) spoken.push_back(item->sentence);
    if (R.first_at.load() >= 0) tm->mark("model_first", R.first_at.load());
    tm->note("say_start");
    interruption = say_out(item->sentence, item->prepared, item->filler);
    watchdog_deadline = Clock::now() + watchdog_for;  // a sentence arrived and was handled: the model is alive
    if (interruption && (!interruption->text || (ears::is_side_talk(*interruption->text) && !ears::is_stop_word(*interruption->text)))) {
      // A cough, a stray word: not a request.  The cut sentence is dropped and Max goes on with the next one.
      log_info("app", "ignored a noise that interrupted a sentence");
      interruption.reset();
      continue;
    }
    if (interruption) break;
  }
  if (hung) {
    // Interrupt, give the model a moment, then kill the CLI: the producer is certain to end, so the join below cannot wait for ever.
    stop_producer(R, kill_grace_s_);
    brain_->release_tools();
  }
  if (interruption || stopping()) join.interrupt = true;
  join.interrupt = join.interrupt || interruption.has_value();
  if (!interruption && !stopping()) {
    if (R.producer.joinable()) R.producer.join();
    bool t;
    {
      std::lock_guard lk(turn_mu_);
      t = R.thrown;
      failed = R.result_failed;
    }
    if (t) {
      failed = true;
      chime_if_enabled("error");
      say_out("Sorry, something went wrong on my end.", nullptr);
    } else if (hung) {
      failed = true;
      chime_if_enabled("error");
      say_out("Sorry, that took too long, so I stopped. Please try again.", nullptr);
    } else if (failed) {
      chime_if_enabled("error");
    }
  } else {
    try {
      brain_->interrupt();
    } catch (const std::exception& e) {
      log_debug("app", "interrupt failed: {}", e.what());
    }
    if (R.producer.joinable()) R.producer.join();
  }
  tm->mark("done");
  local_context_.clear();  // the model has been told what the local intents did (a turn cancelled for a continuation keeps it)
  discard_prefetch(R);
  {
    const std::string s = tm->summary();
    if (!s.empty()) log_info("app", "turn timing ms: {}", s);
    {
      std::lock_guard lk(turn_mu_);
      const auto& bt = R.timing;
      if (R.started_at >= 0) tm->note("ask_called", R.started_at);
      if (R.confirmed_at >= 0) tm->note("confirmed", R.confirmed_at);
      if (bt.started_at >= 0) {
        tm->note("sent", bt.started_at + std::max(0.0, bt.query_sent) / 1000.0);
        if (bt.first_event >= 0) tm->note("cli_first_event", bt.started_at + bt.first_event / 1000.0);
        if (bt.first_text >= 0) tm->note("first_text", bt.started_at + bt.first_text / 1000.0);
        if (bt.first_raw >= 0) tm->note("sentence_raw", bt.started_at + bt.first_raw / 1000.0);
        if (bt.msg_stop >= 0) tm->note("msg_stop", bt.started_at + bt.msg_stop / 1000.0);
        if (bt.done >= 0) tm->note("brain_done", bt.started_at + bt.done / 1000.0);
      }
    }
    const std::string o = tm->offsets();
    const auto dl = tm->deltas_ms();
    if (!o.empty() && !dl.empty() && dl.back().second > 15000.0) log_info("app", "slow turn, step timings ms from speech end: {}", o);  // where the time went
    else if (!o.empty()) log_debug("app", "turn marks ms from speech end: {}", o);
  }
  {
    size_t chars = 0;
    for (const auto& s : spoken) chars += s.size();
    log_info("app", "spoke {} sentence(s), {} characters", spoken.size(), chars);
  }
  last_turn_failed_ = failed;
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
  const bool ok = ears_->arm_barge_in(ref, [this] {
    // Monitor thread: stop the voice at once, then wake the turn (it may be waiting for the model's next sentence).
    voice_->stop();
    log_debug("app", "barge-in: the voice was stopped");
    barge_flag_ = true;
    { std::lock_guard lk(turn_mu_); }
    turn_cv_.notify_all();
  });
  barge_armed_ = ok || barge_armed_;
  return ok;
}

void MaxApp::stop_barge_watch() {
  if (!barge_armed_) return;
  barge_armed_ = false;
  try {
    ears_->disarm_barge_in();  // the mic goes back to half-duplex
  } catch (const std::exception& e) {
    log_debug("app", "disarm failed: {}", e.what());
  }
}

std::optional<Interruption> MaxApp::take_interruption() {
  barge_flag_ = false;
  barge_armed_ = false;
  voice_->stop();  // idempotent: the monitor already did it; also drops anything still queued in the output
  set_state(State::Listening);
  std::optional<std::string> heard = ears_->listen_interrupt();
  ears_->pause();
  set_state(State::Thinking);
  Interruption out;
  if (heard) {
    const std::string h = strip(*heard);
    if (!h.empty()) out.text = h;
  }
  log_info("app", "interrupted by the owner ({})", out.text ? "speech" : "nothing intelligible");
  return out;
}

std::optional<Interruption> MaxApp::barge_in_gap() {
  std::unique_lock dialog(*dialog_, std::try_to_lock);
  if (!dialog.owns_lock()) {  // a gate prompt is on: it pauses the ears itself and its answer is never a barge-in
    barge_flag_ = false;
    return std::nullopt;
  }
  std::lock_guard io(io_mu_);
  if (!ears_->barge_in_pending()) {
    barge_flag_ = false;
    return std::nullopt;
  }
  ears_->disarm_barge_in();
  return take_interruption();
}

std::optional<Interruption> MaxApp::speak_reply(const std::string& sentence, const Prepared& prepared) {
  std::lock_guard io(io_mu_);
  // The owner started talking while this sentence was being fetched or rendered: do not start it (Voice::say would clear the
  // stop the monitor just issued and play it to the end).  Take what they are saying instead.
  if (in_turn_ && barge_armed_ && ears_->barge_in_pending()) {
    ears_->disarm_barge_in();
    barge_armed_ = false;
    log_debug("app", "barge-in: the owner spoke before this sentence started; not speaking it");
    return take_interruption();
  }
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
  // The monitor stays armed through the pauses between the sentences of a turn (turn() stops it); outside a turn (the
  // acknowledgement to the name) it is stopped here.
  if (armed && ears_->barge_in_pending()) log_debug("app", "barge-in: the sentence returned from the voice");
  if (armed) {
    fired = ears_->barge_in_pending();
    if (fired || !in_turn_) {
      const bool was = ears_->disarm_barge_in();
      barge_armed_ = false;
      fired = fired || was;
    }
  }
  set_state(previous != State::Speaking ? previous : State::Thinking);
  if (!fired) return std::nullopt;
  return take_interruption();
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
    memory_->learn(request);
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
  if (auto dropped = take_remote()) {  // queued but never started
    {
      std::lock_guard lk(remote_mu_);
      remote_busy_ = false;
    }
    if (dropped->on_done) dropped->on_done(false);
  }
  if (opt_.duck) opt_.duck->restore_now();  // whatever happens next, the owner's media is back at its own volume
  try {
    cancel_spec();
  } catch (const std::exception&) {
  }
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
