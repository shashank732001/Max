// Test doubles for the app's seams: ears, voice, brain, memory.  No audio, no models, no network, no Claude.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#include "app/app.hpp"
#include "brain/tool_hold.hpp"
#include "core/util.hpp"

namespace maxtest {

using namespace max;
using namespace max::app;
using namespace std::chrono_literals;

inline void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

template <class F>
bool wait_until(F&& pred, double timeout_s = 5.0) {
  const double end = monotonic_seconds() + timeout_s;
  while (monotonic_seconds() < end) {
    if (pred()) return true;
    sleep_ms(5);
  }
  return pred();
}

struct FakeEars;

struct FakeVoice final : IVoice {
  struct Said {
    std::string text;
    double start = 0, end = 0;
  };
  std::mutex mu;
  std::vector<Said> said;
  std::vector<std::string> chimes;
  std::atomic<int> active{0};
  std::atomic<bool> overlap{false};
  std::atomic<int> stop_epoch{0};
  std::atomic<int> stop_calls{0};
  int speak_ms = 30;
  std::function<void(const std::string&)> on_say_start;  // runs on the speaking thread, before the audio "plays"
  std::function<void(const std::string&)> on_say_start_hook_barge;
  max::bargein::EchoReference ref;
  FakeEars* ears = nullptr;
  std::atomic<bool> mic_open_while_speaking{false};
  std::atomic<bool> warmed{false};
  std::function<void()> first_audio;
  // fetch-ahead (speculative synthesis): prepare() hands out a token naming its text, only when `fetch_ahead` is on
  bool fetch_ahead = false;
  std::vector<std::string> prepared_texts, discarded_texts, played_prepared;  // guarded by mu; played_prepared = say() got audio fetched ahead

  Prepared prepare(const std::string& t) override {
    if (!fetch_ahead) return nullptr;
    std::lock_guard lk(mu);
    prepared_texts.push_back(t);
    return std::make_shared<std::string>(t);
  }
  void discard(const Prepared& p) override {
    if (!p) return;
    std::lock_guard lk(mu);
    discarded_texts.push_back(*std::static_pointer_cast<std::string>(p));
  }
  void say(const std::string& text, Prepared prepared) override;
  void stop() override {
    ++stop_epoch;
    ++stop_calls;
  }
  void chime(const std::string& kind) override {
    std::lock_guard lk(mu);
    chimes.push_back(kind);
  }
  max::bargein::EchoReference* reference() override { return &ref; }
  void set_on_first_audio(std::function<void()> fn) override { first_audio = std::move(fn); }
  void warm_up() override { warmed = true; }
  std::vector<std::string> texts() {
    std::lock_guard lk(mu);
    std::vector<std::string> v;
    for (const auto& s : said) v.push_back(s.text);
    return v;
  }
};

struct FakeEars final : IEars {
  std::mutex mu;
  std::condition_variable cv;
  std::deque<std::string> wakes;
  std::deque<std::optional<std::string>> listens;
  std::atomic<bool> closed{false};
  std::atomic<bool> mic_open{false};
  std::atomic<bool> armed{false};
  std::atomic<bool> fired{false};
  std::atomic<int> arm_calls{0};
  bool barge_enabled = false;
  std::optional<std::string> interrupt_text;
  std::function<void()> trigger;
  std::vector<double> listen_timeouts;
  std::vector<std::string> events;
  std::mutex reopen_mu;
  std::vector<std::string> reopen_calls;  // reopen_capture(): the window asked for the microphone to be opened again
  void reopen_capture(const std::string& why) override {
    std::lock_guard lk(reopen_mu);
    reopen_calls.push_back(why);
  }
  std::map<std::string, double> timing;
  std::function<void()> on_capture;
  // speculative thinking: pauses that happen inside the next wait_for_wake / listen, before it returns its final text
  std::function<void(const std::string&)> on_early;
  std::mutex early_mu;
  std::vector<std::string> early_scripts;  // consumed by the next wait_for_wake / listen
  int early_gap_ms = 60;                    // time the owner "keeps listening" after each early pause
  void set_on_early(std::function<void(const std::string&)> fn) override {
    std::lock_guard lk(early_mu);
    on_early = std::move(fn);
  }
  void run_early_scripts() {
    std::vector<std::string> scripts;
    std::function<void(const std::string&)> cb;
    {
      std::lock_guard lk(early_mu);
      scripts.swap(early_scripts);
      cb = on_early;
    }
    for (const auto& t : scripts) {
      if (cb) cb(t);
      sleep_ms(early_gap_ms);
    }
  }

  void log(const std::string& e) {
    std::lock_guard lk(mu);
    events.push_back(e);
  }
  void request_listen() override {  // like the hotkey: the wake wait returns ""
    {
      std::lock_guard lk(mu);
      wakes.push_back("");
    }
    cv.notify_all();
  }
  std::string wait_for_wake() override {
    std::unique_lock lk(mu);
    cv.wait(lk, [&] { return !wakes.empty() || closed.load(); });
    if (closed.load()) throw ears::EarsClosed("closed");
    std::string t = std::move(wakes.front());
    wakes.pop_front();
    lk.unlock();
    run_early_scripts();
    return t;
  }
  std::optional<std::string> listen(double timeout_s) override {
    std::optional<std::string> r;
    bool scripted = false;
    {
      std::lock_guard lk(mu);
      listen_timeouts.push_back(timeout_s);
      events.push_back("listen");
      if (!listens.empty()) {
        r = std::move(listens.front());
        listens.pop_front();
        scripted = true;
      }
    }
    if (scripted) {
      if (r) run_early_scripts();
      return r;
    }
    // nothing scripted: "wait" briefly, then nothing heard
    for (int i = 0; i < 20 && !closed.load(); ++i) sleep_ms(5);
    if (closed.load()) throw ears::EarsClosed("closed");
    return std::nullopt;
  }
  std::map<std::string, double> pop_timing() override {
    std::lock_guard lk(mu);
    auto t = std::move(timing);
    timing.clear();
    return t;
  }
  void pause() override {
    end_continuation();
    mic_open = false;
    armed = false;
    log("pause");
  }
  void resume() override {
    end_continuation();
    mic_open = true;
    log("resume");
  }
  // ---- continuation watch (the owner resumes after the utterance closed)
  std::mutex cmu;
  std::condition_variable ccv;
  int cstate = 0;  // 0 nothing, 1 the owner is talking, 2 transcript ready
  std::string ctext;
  std::function<void()> ccb;
  std::atomic<bool> watching{false};
  std::atomic<int> watch_calls{0};
  std::atomic<int> missed{0};  // scripted continuations that found no watch running
  std::vector<std::thread> helpers;
  bool watch_supported = true;
  std::function<void()> on_watch;  // runs on the app thread right after a watch started
  bool watch_continuation(std::function<void()> cb) override {
    ++watch_calls;
    if (!watch_supported) return false;
    {
      std::lock_guard lk(cmu);
      ccb = std::move(cb);
      cstate = 0;
      ctext.clear();
    }
    mic_open = true;
    watching = true;
    log("watch");
    if (on_watch) on_watch();
    return true;
  }
  bool continuation_speaking() override {
    std::lock_guard lk(cmu);
    return cstate != 0;
  }
  std::optional<std::string> take_continuation(double timeout_s) override {
    std::unique_lock lk(cmu);
    ccv.wait_for(lk, std::chrono::duration<double>(timeout_s), [&] { return cstate != 1; });
    if (cstate == 2) {
      cstate = 0;
      return std::move(ctext);
    }
    return std::nullopt;
  }
  void end_continuation() override {
    if (watching.exchange(false)) log("unwatch");
    std::lock_guard lk(cmu);
    cstate = 0;
  }
  /// The owner starts talking again `delay_ms` from now, talks for `speech_ms`; `text` is what the transcript says ("" = noise).
  void owner_resumes_after(int delay_ms, std::string text, int speech_ms = 100) {
    helpers.emplace_back([this, delay_ms, text = std::move(text), speech_ms] {
      sleep_ms(delay_ms);
      std::function<void()> cb;
      {
        std::lock_guard lk(cmu);
        if (!watching.load()) {
          ++missed;
          return;
        }
        cstate = 1;
        cb = ccb;
      }
      if (cb) cb();
      sleep_ms(speech_ms);
      {
        std::lock_guard lk(cmu);
        if (!watching.load()) return;
        if (text.empty()) {
          cstate = 0;
        } else {
          cstate = 2;
          ctext = text;
        }
      }
      ccv.notify_all();
    });
  }
  ~FakeEars() override {
    for (auto& t : helpers)
      if (t.joinable()) t.join();
  }
  void close() override {
    closed = true;
    cv.notify_all();
  }
  void set_on_capture(std::function<void()> fn) override { on_capture = std::move(fn); }
  bool arm_barge_in(max::bargein::EchoReference*, std::function<void()> cb) override {
    ++arm_calls;
    end_continuation();
    if (!barge_enabled) return false;
    trigger = std::move(cb);
    mic_open = true;
    armed = true;
    fired = false;
    log("arm");
    return true;
  }
  bool disarm_barge_in() override {
    armed = false;
    log("disarm");
    if (fired.load()) return true;
    mic_open = false;
    return false;
  }
  bool barge_in_pending() override { return armed.load() && fired.load(); }
  std::optional<std::string> listen_interrupt(double) override {
    log("listen_interrupt");
    fired = false;
    return interrupt_text;
  }
  /// What the barge-in monitor thread does when it hears the owner: run the app's trigger (voice.stop()).
  void fire() {
    fired = true;
    if (trigger) trigger();
  }
};

inline void FakeVoice::say(const std::string& text, Prepared prepared) {
  if (prepared) {
    std::lock_guard lk(mu);
    played_prepared.push_back(*std::static_pointer_cast<std::string>(prepared));
  }
  if (active.fetch_add(1) > 0) overlap = true;
  if (ears && ears->mic_open.load() && !ears->armed.load()) mic_open_while_speaking = true;
  Said s;
  s.text = text;
  s.start = monotonic_seconds();
  if (first_audio) first_audio();
  if (on_say_start) on_say_start(text);
  const int epoch = stop_epoch.load();
  for (int waited = 0; waited < speak_ms && stop_epoch.load() == epoch; waited += 5) sleep_ms(5);
  s.end = monotonic_seconds();
  {
    std::lock_guard lk(mu);
    said.push_back(std::move(s));
  }
  active.fetch_sub(1);
}

struct FakeBrain final : IBrain {
  std::mutex mu;
  std::vector<std::string> asked;
  std::function<std::vector<std::string>(const std::string&)> reply = [](const std::string&) { return std::vector<std::string>{"Okay then."}; };
  std::function<void(const std::function<void(const std::string&)>&)> during;  // runs inside ask() on the producer thread
  int first_delay_ms = 0, gap_ms = 10;
  std::atomic<bool> interrupted{false};
  std::atomic<int> interrupt_calls{0};
  std::atomic<bool> started{false}, closed{false};
  bool throw_in_ask = false;
  // a model that stops answering: ask() blocks until interrupted (or, with hang_ignores_interrupt, until kill() ends its session)
  std::atomic<bool> hang{false}, killed{false};
  bool hang_ignores_interrupt = false;
  std::atomic<int> kill_calls{0};
  bool start_fails = false;
  // provisional sentences (speculative synthesis): offered before they are delivered; `dropped` are offered and then cancelled
  // (narration before a tool call: never delivered)
  bool offer_provisional = false;
  std::vector<std::string> dropped;
  std::function<void(const std::string&)> prov;
  std::function<void()> prov_cancel;
  void set_provisional(std::function<void(const std::string&)> s, std::function<void()> c) override {
    std::lock_guard lk(mu);
    prov = std::move(s);
    prov_cancel = std::move(c);
  }
  // speculative turns: the same hold the real brain uses; a "tool" is requested with try_tool()
  max::brain::ToolHold hold;
  std::atomic<int> tools_run{0}, tools_denied{0};
  void hold_tools() override { hold.hold(); }
  void release_tools() override { hold.release(); }
  void deny_held_tools() override { hold.deny(); }
  int tool_requests() override { return hold.passed(); }
  /// What a tool request from the model does: waits while held; runs only once released.  False = denied.
  bool try_tool() {
    static const std::atomic<bool> never{false};
    if (hold.wait_allowed(never)) {
      ++tools_run;
      return true;
    }
    ++tools_denied;
    return false;
  }

  void start() override {
    if (start_fails) throw std::runtime_error("not reachable");
    started = true;
  }
  brain::TurnResult ask(const std::string& text, const brain::SentenceCallback& cb) override {
    {
      std::lock_guard lk(mu);
      asked.push_back(text);
    }
    interrupted = false;
    killed = false;
    if (throw_in_ask) throw std::runtime_error("boom");
    if (hang.load()) {
      while (!killed.load() && (hang_ignores_interrupt || !interrupted.load())) sleep_ms(5);
      brain::TurnResult hung;
      hung.interrupted = interrupted.load() && !killed.load();
      hung.failed = killed.load();
      return hung;
    }
    const auto sentences = reply(text);
    for (int waited = 0; waited < first_delay_ms && !interrupted.load(); waited += 5) sleep_ms(5);
    brain::TurnResult r;
    std::function<void(const std::string&)> p;
    std::function<void()> pc;
    {
      std::lock_guard lk(mu);
      p = prov;
      pc = prov_cancel;
    }
    if (p && !dropped.empty()) {
      for (const auto& d : dropped) p(d);
      if (pc) pc();
    }
    for (size_t i = 0; i < sentences.size(); ++i) {
      if (interrupted.load()) {
        r.interrupted = true;
        break;
      }
      if (i > 0) sleep_ms(gap_ms);
      if (p && offer_provisional) p(sentences[i]);
      cb(sentences[i]);
      ++r.sentences;
      if (i == 0 && during) during(cb);
    }
    return r;
  }
  void interrupt() override {
    interrupted = true;
    ++interrupt_calls;
  }
  void close() override { closed = true; }
  void kill() override {
    ++kill_calls;
    killed = true;
  }
  std::vector<std::string> asked_copy() {
    std::lock_guard lk(mu);
    return asked;
  }
};

struct FakeMemory final : IMemory {
  std::mutex mu;
  std::vector<std::string> lines;
  std::atomic<int> rollovers{0};
  std::atomic<bool> locked{false};
  void log(const std::string& l) override {
    std::lock_guard lk(mu);
    lines.push_back(l);
  }
  void rollover() override { ++rollovers; }
  void lock() override { locked = true; }
  std::vector<std::string> lines_copy() {
    std::lock_guard lk(mu);
    return lines;
  }
};

struct JoiningThread {
  std::thread t;
  ~JoiningThread() {
    if (t.joinable()) t.join();
  }
};

/// All the fakes wired into a MaxApp that runs on its own thread.
struct Rig {
  std::shared_ptr<FakeEars> ears = std::make_shared<FakeEars>();
  std::shared_ptr<FakeVoice> voice = std::make_shared<FakeVoice>();
  std::shared_ptr<FakeBrain> brain = std::make_shared<FakeBrain>();
  std::shared_ptr<FakeMemory> memory = std::make_shared<FakeMemory>();
  Json cfg = config_defaults();
  AppOptions opt;
  std::unique_ptr<MaxApp> app;
  std::thread thread;
  std::mutex mu;
  std::vector<std::pair<std::string, std::string>> states;
  std::atomic<int> grants_cleared{0}, begin_turns{0};
  std::atomic<int> exit_code{-1};

  Rig() {
    voice->ears = ears.get();
    cfg["app"]["followup_window_s"] = 0.5;
    cfg["app"]["listen_timeout_s"] = 0.5;
    cfg["app"]["progress_after_s"] = 0.0;  // off unless a test turns it on
    cfg["app"]["barge_in"] = false;
    cfg["app"]["local_intents"] = false;  // off unless a test turns it on (tests/app/test_local_intents.cpp)
    cfg["app"]["continue_grace_ms"] = 0;  // off unless a test turns it on (tests/app/test_continuation.cpp)
    opt.status = [](const std::string&) {};
    opt.notify = [](const std::string&) {};
    opt.on_state = [this](const std::string& s, const std::string& d) {
      std::lock_guard lk(mu);
      states.emplace_back(s, d);
    };
    opt.gate_begin_turn = [this] { ++begin_turns; };
    opt.gate_clear_grants = [this] { ++grants_cleared; };
  }
  void start() {
    app = std::make_unique<MaxApp>(cfg, ears, voice, brain, memory, opt);
    thread = std::thread([this] { exit_code = app->run(); });
  }
  void stop() {
    if (app) app->request_stop();
    if (thread.joinable()) thread.join();
  }
  ~Rig() { stop(); }
  std::vector<std::string> state_names() {
    std::lock_guard lk(mu);
    std::vector<std::string> v;
    for (const auto& s : states) v.push_back(s.first);
    return v;
  }
  bool saw_state_after(const std::string& what, size_t from_index) {
    std::lock_guard lk(mu);
    for (size_t i = from_index; i < states.size(); ++i)
      if (states[i].first == what) return true;
    return false;
  }
};

/// True if `needle` appears in `hay` in order (not necessarily adjacent).
inline bool is_subsequence(const std::vector<std::string>& hay, const std::vector<std::string>& needle) {
  size_t j = 0;
  for (size_t i = 0; i < hay.size() && j < needle.size(); ++i)
    if (hay[i] == needle[j]) ++j;
  return j == needle.size();
}

}  // namespace maxtest
