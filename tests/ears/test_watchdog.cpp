// maxears: the idle watchdog (decisions on a fake clock, the microphone's silent-failure checks on a fake source, the periodic refresh
// of the voice detector and the keyword spotter inside Ears) and the wake log (rolling file, privacy of what is written).
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

#include "core/wake_log.hpp"
#include "ears/ears.hpp"
#include "ears/idle_watchdog.hpp"
#include "ears/mic.hpp"
#include "testutil.hpp"

using namespace max;
using namespace max::ears;
namespace fs = std::filesystem;

namespace {
using Act = IdleWatchdog::Action;

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

template <class F>
bool wait_until(F&& pred, double timeout_s = 5.0) {
  const double end = monotonic_seconds() + timeout_s;
  while (monotonic_seconds() < end) {
    if (pred()) return true;
    sleep_ms(2);
  }
  return pred();
}

IdleWatchdog::Tick tick_at(double now, bool speaking = false, bool paused = false, size_t quiet = 0, bool boundary = false) {
  IdleWatchdog::Tick t;
  t.now = now;
  t.speaking = speaking;
  t.paused = paused;
  t.quiet_frames = quiet;
  t.boundary = boundary;
  return t;
}

struct FakeSource final : IFrameSource {
  std::atomic<int> reopened{0};
  std::string last_why;
  bool start(std::string&) override { return true; }
  void stop() override {}
  size_t read(float*, size_t) override { return 0; }
  bool reopen(const std::string& why) override {
    last_why = why;
    ++reopened;
    return true;
  }
};

struct ScriptedStt final : ITranscriber {
  std::mutex mu;
  std::deque<std::string> texts;
  std::string transcribe(const float*, size_t) override {
    std::lock_guard lk(mu);
    if (texts.empty()) return {};
    std::string t = std::move(texts.front());
    texts.pop_front();
    return t;
  }
};

struct CountingKws final : wake::IKeywordSpotter {
  std::atomic<int> resets{0};
  int64_t fed = 0;
  void feed(const float*, size_t n) override { fed += static_cast<int64_t>(n); }
  void sync(double) override {}
  std::vector<wake::KwsHit> take_hits(int64_t) override { return {}; }
  int64_t fed_samples() const override { return fed; }
  void reset() override {
    fed = 0;
    ++resets;
  }
};

std::string slurp(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}
}  // namespace

// ------------------------------------------------------------------------------------------ the decisions

TEST_CASE("watchdog: an utterance open for longer than the cap is ended once") {
  IdleWatchdog w;
  CHECK(w.tick(tick_at(0, true)) == Act::None);
  CHECK(w.tick(tick_at(24, true)) == Act::None);
  CHECK(w.tick(tick_at(26, true)) == Act::EndSpeech);
  CHECK(w.tick(tick_at(27, true)) == Act::None);  // counted again from the next tick
  // an utterance that closes in time never trips it
  IdleWatchdog w2;
  CHECK(w2.tick(tick_at(0, true)) == Act::None);
  CHECK(w2.tick(tick_at(10, false)) == Act::None);
  CHECK(w2.tick(tick_at(30, true)) == Act::None);
}

TEST_CASE("watchdog: a microphone paused for too long while waiting for the wake word is resumed") {
  IdleWatchdog w;
  CHECK(w.tick(tick_at(0, false, true)) == Act::None);
  CHECK(w.tick(tick_at(89, false, true)) == Act::None);
  CHECK(w.tick(tick_at(91, false, true)) == Act::ResumeMic);
  IdleWatchdog w2;  // paused, resumed, paused again: the clock starts over
  CHECK(w2.tick(tick_at(0, false, true)) == Act::None);
  CHECK(w2.tick(tick_at(80, false, false)) == Act::None);
  CHECK(w2.tick(tick_at(100, false, true)) == Act::None);
  CHECK(w2.tick(tick_at(150, false, true)) == Act::None);
}

TEST_CASE("watchdog: sound on the microphone but no voice detection for the whole window is a full reset, at most once per gap") {
  IdleWatchdog w;
  CHECK(w.tick(tick_at(0)) == Act::None);
  for (int i = 0; i < 150; ++i) w.on_frame(10.0 + i * 0.032, -30.0, false);  // loud, and the detector sees nothing
  CHECK(w.tick(tick_at(599)) == Act::None);
  CHECK(w.tick(tick_at(601)) == Act::FullReset);
  for (int i = 0; i < 150; ++i) w.on_frame(602.0 + i * 0.032, -30.0, false);
  CHECK(w.tick(tick_at(1250)) == Act::None);  // inside the 15 minute gap
  CHECK(w.tick(tick_at(1502)) == Act::FullReset);
}

TEST_CASE("watchdog: a quiet room, or a detector that does see voice, is never reset by the dead-window rule") {
  IdleWatchdog w;
  CHECK(w.tick(tick_at(0)) == Act::None);
  for (int i = 0; i < 5000; ++i) w.on_frame(i * 0.032, -62.0, false);  // room noise: not sound
  CHECK(w.tick(tick_at(700)) == Act::None);
  IdleWatchdog v;
  CHECK(v.tick(tick_at(0)) == Act::None);
  for (int i = 0; i < 150; ++i) v.on_frame(i * 0.032, -30.0, false);
  v.on_activity(500.0);  // the detector saw something
  CHECK(v.tick(tick_at(700)) == Act::None);
}

TEST_CASE("watchdog: the voice detector and keyword spotter are refreshed in a quiet stretch, and at a boundary when the audio never goes quiet") {
  IdleWatchdog w;
  CHECK(w.tick(tick_at(0)) == Act::None);
  CHECK(w.tick(tick_at(20, false, false, 100)) == Act::None);   // quiet, but too early
  CHECK(w.tick(tick_at(31, false, false, 5)) == Act::None);     // old enough, but not quiet for a second yet
  CHECK(w.tick(tick_at(31, true, false, 100)) == Act::None);    // never while an utterance is open
  CHECK(w.tick(tick_at(31, false, false, 100)) == Act::RefreshStreams);
  w.streams_reset(31);
  CHECK(w.tick(tick_at(40, false, false, 100)) == Act::None);
  // loud media: never quiet, an utterance is always open; the refresh waits for a boundary after 120 s
  CHECK(w.tick(tick_at(100, true, false, 0, true)) == Act::None);
  w.on_utterance(140);  // every chunk of media is an utterance: the open-too-long clock restarts
  CHECK(w.tick(tick_at(145, true, false, 0, false)) == Act::None);
  CHECK(w.tick(tick_at(152, true, false, 0, false)) == Act::None);
  CHECK(w.tick(tick_at(152, false, false, 0, true)) == Act::RefreshStreams);
}

TEST_CASE("watchdog: disabled means no action at all") {
  IdleWatchdogConfig c;
  c.enabled = false;
  IdleWatchdog w(c);
  CHECK(w.tick(tick_at(0, true, true)) == Act::None);
  CHECK(w.tick(tick_at(1000, true, true, 100, true)) == Act::None);
}

// ------------------------------------------------------------------------------------------ the microphone

TEST_CASE("mic watchdog: no samples from the device for 2 s reopens it, backs off, and starts over when data flows") {
  double now = 100.0;
  auto src = std::make_unique<FakeSource>();
  FakeSource* fake = src.get();
  MicStream mic(std::move(src), 400, 0.0, [&] { return now; });
  mic.begin_watch();
  now = 101.5;
  mic.watchdog_tick();
  CHECK(fake->reopened == 0);
  now = 102.5;
  mic.watchdog_tick();
  CHECK(fake->reopened == 1);
  now = 103.0;  // inside the back-off: not again
  mic.watchdog_tick();
  CHECK(fake->reopened == 1);
  now = 104.6;
  mic.watchdog_tick();
  CHECK(fake->reopened == 2);
  mic.note_source_data();  // the device is back
  now = 105.0;
  mic.watchdog_tick();
  now = 107.5;  // silent again: the first stall of a new episode reopens at once, no old back-off
  mic.watchdog_tick();
  CHECK(fake->reopened == 3);
  CHECK(mic.reopens() == 3);
}

TEST_CASE("mic watchdog: ten seconds of exact zeros reopen the device, a real sample ends the run") {
  double now = 100.0;
  auto src = std::make_unique<FakeSource>();
  FakeSource* fake = src.get();
  MicStream mic(std::move(src), 400, 0.0, [&] { return now; });
  mic.begin_watch();
  std::vector<float> zeros(kFrame, 0.0f), tone(kFrame, 0.2f);
  auto run = [&](const std::vector<float>& f, double seconds) {
    const double end = now + seconds;
    while (now < end) {
      now += 0.032;
      mic.note_source_data();  // the packets keep coming: it is not a stall
      mic.feed(f.data(), now);
      mic.watchdog_tick();
    }
  };
  run(zeros, 9.0);
  CHECK(fake->reopened == 0);
  run(tone, 1.0);  // some sound: the run starts over
  run(zeros, 9.0);
  CHECK(fake->reopened == 0);
  run(zeros, 2.0);
  CHECK(fake->reopened == 1);
  CHECK(fake->last_why.find("silence") != std::string::npos);
  run(zeros, 20.0);  // a muted device is not reopened every 10 s: it backs off
  CHECK(fake->reopened == 1);
}

TEST_CASE("mic watchdog: a mute window can never be longer than a few seconds") {
  double now = 100.0;
  MicStream mic(nullptr, 400, 0.0, [&] { return now; });
  std::vector<float> f(kFrame, 0.1f);
  mic.mute_for(3600.0);  // a bad caller
  now = 100.2;
  mic.feed(f.data(), now);
  CHECK_FALSE(mic.read(0.0).has_value());  // still muted
  now = 105.5;
  mic.feed(f.data(), now);
  CHECK(mic.read(0.0).has_value());  // released: the cap was 5 s
  CHECK(mic.state_text() == "live");
  mic.pause();
  CHECK(mic.state_text() == "paused");
}

// ------------------------------------------------------------------------------------------ Ears

namespace {
struct IdleHarness {
  Json cfg = config_defaults();
  std::shared_ptr<MicStream> mic;
  std::shared_ptr<ScriptedStt> stt = std::make_shared<ScriptedStt>();
  std::shared_ptr<CountingKws> kws = std::make_shared<CountingKws>();
  std::unique_ptr<Ears> ears;
  std::atomic<int> vad_resets{0};
  double ts = 0;

  explicit IdleHarness(double refresh_s) {
    cfg["wake"]["stream_refresh_s"] = refresh_s;
    cfg["wake"]["stream_refresh_max_s"] = refresh_s * 2;
    cfg["app"]["barge_in"] = false;
    mic = std::make_shared<MicStream>(nullptr, 2000, 0.0);
    EarsDeps d;
    d.mic = mic;
    d.vad = [](const float* f) { return std::fabs(f[0]) > 0.1f ? 1.0f : 0.0f; };
    d.vad_reset = [this] { ++vad_resets; };
    d.wake_stt = stt;
    d.command_stt = stt;
    d.kws = kws;
    ears = std::make_unique<Ears>(cfg, std::move(d));
  }
  void frames(float level, int n) {
    for (int i = 0; i < n; ++i) {
      Frame f;
      f.samples.assign(kFrame, level);
      ts += static_cast<double>(kFrame) / kRate;
      f.ts = ts;
      mic->push(std::move(f));
    }
  }
};
}  // namespace

TEST_CASE("ears: while waiting for the wake word the voice detector and the keyword spotter are reset in a quiet stretch, with no speech lost") {
  IdleHarness h(0.15);
  std::thread t([&] {
    try {
      (void)h.ears->wait_for_wake();
    } catch (const EarsClosed&) {
    }
  });
  h.frames(0.0f, 40);  // a second of quiet
  const int base_vad = h.vad_resets.load();
  const int base_kws = h.kws->resets.load();
  sleep_ms(250);       // older than the refresh time
  h.frames(0.0f, 40);  // another quiet second: the watchdog looks again
  CHECK(wait_until([&] { return h.vad_resets.load() > base_vad && h.kws->resets.load() > base_kws; }));
  h.ears->close();
  t.join();
}

TEST_CASE("ears: an utterance that ends without the name resets the keyword spotter before the next one") {
  IdleHarness h(1000.0);  // no periodic refresh: only the boundary reset can do it
  h.stt->texts = {"so anyway the weather"};
  std::thread t([&] {
    try {
      (void)h.ears->wait_for_wake();
    } catch (const EarsClosed&) {
    }
  });
  h.frames(0.5f, 20);
  h.frames(0.0f, 40);  // the utterance closes and is decoded: no wake
  CHECK(wait_until([&] {
    std::lock_guard lk(h.stt->mu);
    return h.stt->texts.empty();
  }));
  h.frames(0.0f, 10);
  CHECK(wait_until([&] { return h.kws->resets.load() >= 1; }));
  h.ears->close();
  t.join();
}

// ------------------------------------------------------------------------------------------ the wake log

TEST_CASE("wake log: one readable line per event with a timestamp, rolling at the cap and keeping one old file") {
  maxtest::TempDir dir;
  WakeLogOptions o;
  o.file = dir.path / L"wake.log";
  wake_log_close();  // drop lines other tests left waiting for a first open
  o.max_bytes = 3000;
  wake_log_open(o);
  CHECK(wake_log_on());
  CHECK(wake_log_path() == o.file);
  wake_log("mic", "microphone opened ({})", "48000 Hz");
  const std::string first = slurp(o.file);
  REQUIRE_FALSE(first.empty());
  CHECK(first.find("mic") != std::string::npos);
  CHECK(first.find("microphone opened (48000 Hz)") != std::string::npos);
  CHECK(first.size() > 24);
  CHECK(first[4] == '-');  // 2026-11-25 23:10:44.096
  CHECK(first[10] == ' ');
  CHECK(first[13] == ':');
  CHECK(first.back() == '\n');
  for (int i = 0; i < 200; ++i) wake_log("idle", "5 s: avg -61.2 dBFS, peak -43.0 dBFS, voice detector on 0% of 156 frames, line {}", i);
  std::error_code ec;
  CHECK(fs::exists(dir.path / L"wake.log.1", ec));
  CHECK_FALSE(fs::exists(dir.path / L"wake.log.2", ec));
  CHECK(fs::file_size(o.file, ec) <= 3000);
  CHECK(fs::file_size(dir.path / L"wake.log.1", ec) <= 3000);
  wake_log_close();
  wake_log("mic", "after close");  // dropped
  CHECK(slurp(o.file).find("after close") == std::string::npos);
}

TEST_CASE("wake log: off writes nothing, and the default is on") {
  maxtest::TempDir dir;
  CHECK(wake_log_enabled_in(Json::object()));
  CHECK(wake_log_enabled_in(Json{{"wake", Json::object()}}));
  CHECK_FALSE(wake_log_enabled_in(Json{{"wake", Json{{"log", false}}}}));
  WakeLogOptions o;
  o.file = dir.path / L"wake.log";
  wake_log_close();  // drop lines other tests left waiting for a first open
  o.enabled = false;
  wake_log_open(o);
  wake_log("mic", "should not be written");
  std::error_code ec;
  CHECK_FALSE(fs::exists(o.file, ec));
  wake_log_close();
}

TEST_CASE("wake log: what Ears writes about a wake never contains the command, only that one was captured") {
  maxtest::TempDir dir;
  WakeLogOptions o;
  o.file = dir.path / L"wake.log";
  wake_log_close();  // drop lines other tests left waiting for a first open
  wake_log_open(o);
  {
    IdleHarness h(1000.0);
    h.stt->texts = {"Hey Max, wire the secretword money now"};
    std::string result;
    std::thread t([&] { result = h.ears->wait_for_wake(); });
    h.frames(0.5f, 40);
    h.frames(0.0f, 40);
    t.join();
    CHECK(result.find("secretword") != std::string::npos);  // the caller gets it ...
    h.ears->close();
  }
  const std::string log = slurp(o.file);
  wake_log_close();
  CHECK(log.find("secretword") == std::string::npos);  // ... the wake log never does
  CHECK(log.find("WOKE") != std::string::npos);
  CHECK(log.find("command captured") != std::string::npos);
  CHECK(log.find("waiting for the wake word") != std::string::npos);
}

TEST_CASE("wake log: an utterance without the name says why it was ignored") {
  maxtest::TempDir dir;
  WakeLogOptions o;
  o.file = dir.path / L"wake.log";
  wake_log_close();  // drop lines other tests left waiting for a first open
  wake_log_open(o);
  {
    IdleHarness h(1000.0);
    h.stt->texts = {"nice weather"};
    std::thread t([&] {
      try {
        (void)h.ears->wait_for_wake();
      } catch (const EarsClosed&) {
      }
    });
    h.frames(0.5f, 20);
    h.frames(0.0f, 40);
    CHECK(wait_until([&] { return slurp(o.file).find("ignored") != std::string::npos; }));
    h.ears->close();
    t.join();
  }
  const std::string log = slurp(o.file);
  wake_log_close();
  CHECK(log.find("utterance") != std::string::npos);
  CHECK(log.find("peak") != std::string::npos);
  CHECK(log.find("keyword spotter") != std::string::npos);
  CHECK(log.find("ignored: no wake name") != std::string::npos);
}
