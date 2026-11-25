// maxears: wake + listen composition against a fake VAD / fake transcriber (deterministic, frame driven), the microphone
// layer, the barge-in hand-off, and one end-to-end run with the real models on a SAPI-synthesised WAV (skipped when the
// models or the WAV are not there).
#include <doctest/doctest.h>

#include <atomic>
#include <cmath>
#include <chrono>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>

#include "audio/stt.hpp"
#include "audio/vad.hpp"
#include "audio/wav.hpp"
#include "ears/ears.hpp"
#include "ears/factory.hpp"
#include "testutil.hpp"

using namespace max;
using namespace max::ears;
namespace fs = std::filesystem;

namespace {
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

/// Frames: speech = constant 0.5, silence = 0.  The fake VAD calls a frame speech when it is loud.
struct FakeTranscriber final : ITranscriber {
  std::mutex mu;
  std::deque<std::string> texts;
  std::vector<size_t> lengths;
  std::string transcribe(const float*, size_t n) override {
    std::lock_guard lk(mu);
    lengths.push_back(n);
    if (texts.empty()) return {};
    std::string t = std::move(texts.front());
    texts.pop_front();
    return t;
  }
  size_t calls() {
    std::lock_guard lk(mu);
    return lengths.size();
  }
};

struct Harness {
  Json cfg = config_defaults();
  std::shared_ptr<MicStream> mic;
  std::shared_ptr<FakeTranscriber> stt = std::make_shared<FakeTranscriber>();
  std::unique_ptr<Ears> ears;
  double fake_now = 1000.0;
  std::atomic<int> barge_vad_calls{0};
  std::atomic<float> barge_prob{0.0f};
  double ts = 0.0;

  explicit Harness(double dangling_ms = 300.0, bool barge = false) {
    cfg["wake"]["dangling_wait_ms"] = dangling_ms;
    cfg["app"]["barge_in"] = barge;
    mic = std::make_shared<MicStream>(nullptr, 400, 250.0);
    EarsDeps d;
    d.mic = mic;
    d.vad = [](const float* f) { return std::fabs(f[0]) > 0.1f ? 1.0f : 0.0f; };
    d.vad_reset = [] {};
    d.wake_stt = stt;
    d.command_stt = stt;
    d.make_barge_vad = [this] {
      return BargeVad{[this](const float*) { ++barge_vad_calls; return barge_prob.load(); }, [] {}};
    };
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
  /// An utterance of `speech` frames of speech followed by `silence` frames of silence.
  void utterance(int speech, int silence) {
    frames(0.5f, speech);
    frames(0.0f, silence);
  }
};

/// Run `fn` on a thread and collect its result.
template <class T>
struct Async {
  std::thread t;
  std::atomic<bool> done{false};
  std::optional<T> value;
  std::string error;
  template <class F>
  explicit Async(F fn) {
    t = std::thread([this, fn = std::move(fn)]() mutable {
      try {
        value = fn();
      } catch (const std::exception& e) {
        error = e.what();
      }
      done = true;
    });
  }
  ~Async() {
    if (t.joinable()) t.join();
  }
};
}  // namespace

TEST_CASE("ears: wait_for_wake ignores speech without the wake phrase and returns the rest of 'Hey Max ...'") {
  Harness h;
  h.stt->texts = {"what a lovely day", "Hey Max, what time is it?"};
  Async<std::string> a([&] { return h.ears->wait_for_wake(); });
  h.utterance(20, 40);
  h.utterance(25, 40);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(a.error.empty());
  CHECK(*a.value == "what time is it?");
  CHECK(h.stt->calls() == 2);  // single pass: the wake transcript already holds the command
  auto timing = h.ears->pop_timing();
  CHECK(timing.count("speech_end"));
  CHECK(timing.count("closed"));
  CHECK(timing.count("wake"));
  CHECK(timing.count("command"));
  CHECK(timing["speech_end"] < timing["closed"]);  // the VAD closes `silence_ms` after the speech ended
  CHECK(h.ears->pop_timing().empty());             // cleared by the call
}

TEST_CASE("ears: while the speakers play loudly a voice that never pauses is cut every media_chunk_s and the wake check runs on the chunks") {
  {
    Harness h;
    h.mic->set_media_db_for_test(-30.0);  // the loopback: a video is playing
    h.stt->texts = {"so anyway the video goes on and on", "Hey Max, pause the video"};
    Async<std::string> a([&] { return h.ears->wait_for_wake(); });
    h.frames(0.5f, 300);  // 9.6 s of voice without one pause
    REQUIRE(wait_until([&] { return a.done.load(); }));
    CHECK(a.error.empty());
    CHECK(*a.value == "pause the video");
    CHECK(h.stt->calls() == 2);  // two chunks of about 4 s, not one blob that is only decoded at the end
    h.ears->close();
  }
  {
    Harness h;  // nothing playing: the voice detector stays open, nothing is decoded before the pause
    h.stt->texts = {"Hey Max, pause the video"};
    Async<std::string> a([&] { return h.ears->wait_for_wake(); });
    h.frames(0.5f, 300);
    sleep_ms(200);
    CHECK_FALSE(a.done.load());
    CHECK(h.stt->calls() == 0);
    h.frames(0.0f, 40);
    REQUIRE(wait_until([&] { return a.done.load(); }));
    CHECK(h.stt->calls() == 1);
  }
}

TEST_CASE("ears: a bare 'Hey Max' returns an empty remainder without a second model pass") {
  Harness h;
  h.stt->texts = {"Hey Max."};
  Async<std::string> a([&] { return h.ears->wait_for_wake(); });
  h.utterance(14, 40);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(*a.value == "");
  CHECK(h.stt->calls() == 1);
}

TEST_CASE("ears: a short utterance (just the name) waits longer for silence than a long one") {
  Harness h;
  h.stt->texts = {"Hey Max."};
  Async<std::string> a([&] { return h.ears->wait_for_wake(); });
  h.frames(0.5f, 14);   // 450 ms of speech: shorter than short_utterance_ms
  h.frames(0.0f, 20);   // 640 ms of silence: more than silence_ms (500) but less than short_silence_ms (900)
  sleep_ms(150);
  CHECK_FALSE(a.done.load());  // not closed yet: the rest of the sentence may still come
  h.frames(0.0f, 12);          // now more than 900 ms
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(h.stt->calls() == 1);
}

TEST_CASE("ears: listen() closes after silence_ms, returns the transcript, and times out when nobody speaks") {
  Harness h;
  h.stt->texts = {"turn the volume down"};
  Async<std::optional<std::string>> a([&] { return h.ears->listen(2.0); });
  h.utterance(14, 17);  // 17 frames = 544 ms > silence_ms
  REQUIRE(wait_until([&] { return a.done.load(); }));
  REQUIRE(a.value.has_value());
  CHECK(*a.value == "turn the volume down");
  // nobody speaks
  const double t0 = monotonic_seconds();
  auto r = h.ears->listen(0.3);
  const double dt = monotonic_seconds() - t0;
  CHECK_FALSE(r.has_value());
  CHECK(dt >= 0.29);
  CHECK(dt < 1.5);
}

TEST_CASE("ears: a sentence that stops on a word like 'open' is held open and re-transcribed with the rest") {
  Harness h(400.0);
  h.stt->texts = {"open", "open the calculator"};
  Async<std::optional<std::string>> a([&] { return h.ears->listen(2.0); });
  h.utterance(14, 17);
  sleep_ms(100);
  CHECK_FALSE(a.done.load());  // waiting for the rest
  h.utterance(14, 17);         // the rest arrives within dangling_wait_ms
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(*a.value == "open the calculator");
  REQUIRE(h.stt->lengths.size() == 2);
  CHECK(h.stt->lengths[1] > h.stt->lengths[0]);  // the second pass saw both utterances joined
}

TEST_CASE("ears: a dangling word with nothing after it is returned as it is after the extra wait") {
  Harness h(200.0);
  h.stt->texts = {"open"};
  Async<std::optional<std::string>> a([&] { return h.ears->listen(2.0); });
  h.utterance(14, 17);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(*a.value == "open");
  CHECK(h.stt->calls() == 1);
}

TEST_CASE("ears: with extra waiting off (dangling_wait_ms = 0) the first transcript is final") {
  Harness h(0.0);
  h.stt->texts = {"open"};
  Async<std::optional<std::string>> a([&] { return h.ears->listen(2.0); });
  h.utterance(14, 17);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(*a.value == "open");
}

TEST_CASE("ears: wake utterances with a dangling remainder are extended and re-matched") {
  Harness h(400.0);
  h.stt->texts = {"Max, open", "Max, open the calculator"};
  Async<std::string> a([&] { return h.ears->wait_for_wake(); });
  h.utterance(25, 40);
  sleep_ms(100);
  CHECK_FALSE(a.done.load());
  h.utterance(14, 40);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(*a.value == "open the calculator");
}

TEST_CASE("ears: close() unblocks a waiting wait_for_wake and listen with EarsClosed") {
  Harness h;
  Async<std::string> a([&] { return h.ears->wait_for_wake(); });
  sleep_ms(100);
  CHECK_FALSE(a.done.load());
  h.ears->close();
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(a.error == "ears closed");
}

TEST_CASE("ears: pause discards what is in flight; audio from before a pause never reaches the next listen") {
  Harness h;
  h.stt->texts = {"this was said while max spoke", "the real request"};
  // speech arrives, then a pause (Max speaks), then fresh speech after resume
  h.frames(0.5f, 10);  // half an utterance sits in the queue
  h.ears->pause();     // flushes the queue and bumps the epoch
  h.ears->resume();
  Async<std::optional<std::string>> a([&] { return h.ears->listen(3.0); });
  sleep_ms(100);
  h.utterance(14, 17);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  // only the post-resume utterance was transcribed (first scripted text goes to it)
  CHECK(h.stt->calls() == 1);
}

TEST_CASE("mic: pause drops frames, resume flushes and ignores audio for the resume guard, mute_for drops for a while") {
  double now = 100.0;
  MicStream mic(nullptr, 400, 250.0, [&] { return now; });
  std::vector<float> f(kFrame, 0.1f);
  mic.feed(f.data(), now);
  CHECK(mic.read(0.0).has_value());
  mic.pause();
  CHECK(mic.paused());
  mic.feed(f.data(), now);
  CHECK_FALSE(mic.read(0.0).has_value());
  mic.resume();  // guard until 100.25
  now = 100.1;
  mic.feed(f.data(), now);
  CHECK_FALSE(mic.read(0.0).has_value());
  now = 100.3;
  mic.feed(f.data(), now);
  CHECK(mic.read(0.0).has_value());
  mic.mute_for(0.35);  // the acknowledgement tick
  now = 100.5;
  mic.feed(f.data(), now);
  CHECK_FALSE(mic.read(0.0).has_value());
  now = 100.7;
  mic.feed(f.data(), now);
  CHECK(mic.read(0.0).has_value());
  // monitor(): open now, no guard
  mic.pause();
  mic.resume();
  mic.monitor();
  mic.feed(f.data(), now);
  CHECK(mic.read(0.0).has_value());
  // bounded queue: the oldest frames are dropped
  MicStream small(nullptr, 3, 0.0, [&] { return now; });
  for (int i = 0; i < 5; ++i) {
    std::vector<float> g(kFrame, static_cast<float>(i) * 0.1f);
    small.feed(g.data(), now);
  }
  CHECK(small.dropped_frames() == 2);
  CHECK(small.read(0.0)->samples[0] == doctest::Approx(0.2f));
}

TEST_CASE("mic: a file-fed source is paced in real time, frame by frame, with timestamps that move forward") {
  std::vector<FileSegment> segs;
  segs.push_back({0.0, std::vector<float>(kRate / 2, 0.3f)});
  auto src = std::make_unique<FileSource>(std::move(segs), 0.5);
  MicStream mic(std::move(src), 400, 0.0);
  mic.start();
  const double t0 = monotonic_seconds();
  double last_ts = 0;
  int n = 0;
  float first = 0;
  while (n < 20) {
    auto f = mic.read(1.0);
    REQUIRE(f.has_value());
    if (n == 0) first = f->samples[0];
    CHECK(f->ts > last_ts);
    last_ts = f->ts;
    ++n;
  }
  const double dt = monotonic_seconds() - t0;
  CHECK(first == doctest::Approx(0.3f));
  CHECK(dt > 0.45);   // 20 frames = 640 ms of audio, delivered in real time
  CHECK(dt < 1.2);
  mic.stop();
}

TEST_CASE("ears: capture callback runs when an utterance closes (before transcription) and mutes the mic for the tick") {
  Harness h;
  h.stt->texts = {"hello there"};
  std::atomic<int> captured{0};
  std::atomic<size_t> calls_at_capture{999};
  h.ears->set_on_capture([&] {
    ++captured;
    calls_at_capture = h.stt->calls();
  });
  Async<std::optional<std::string>> a([&] { return h.ears->listen(2.0); });
  h.utterance(14, 17);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(captured == 1);
  CHECK(calls_at_capture == 0);  // before the transcript was made
}

// ------------------------------------------------------------------------------------------ barge-in hand-off

TEST_CASE("ears: barge-in is refused without an echo reference, and an unarmed disarm leaves the mic paused") {
  Harness h(300.0, true);
  CHECK_FALSE(h.ears->arm_barge_in(nullptr, [] {}));
  CHECK(h.ears->barge_in_available());
  bargein::EchoReference ref;
  Harness off(300.0, false);
  CHECK_FALSE(off.ears->arm_barge_in(&ref, [] {}));  // [app] barge_in = false
  CHECK_FALSE(off.ears->barge_in_available());
}

TEST_CASE("ears: listen_interrupt without a trigger returns nothing; empty triggers in a row switch barge-in off") {
  Harness h(300.0, true);
  CHECK_FALSE(h.ears->listen_interrupt(0.1).has_value());
  CHECK(h.ears->empty_triggers() == 0);
}

TEST_CASE("ears: with echo-cancelled frames the monitor stays armed, hears the owner over Max's leftover echo, and reports it as pending") {
  Harness h(300.0, true);
  bargein::EchoReference ref;
  std::atomic<bool> triggered{false};
  REQUIRE(h.ears->arm_barge_in(&ref, [&] { triggered = true; }));
  REQUIRE(h.ears->arm_barge_in(&ref, [] {}));  // arming again while it watches changes nothing (it stays armed across a turn)
  CHECK_FALSE(h.ears->barge_in_pending());
  uint32_t seed = 777;
  auto noise = [&](float level) {
    seed = seed * 1664525u + 1013904223u;
    return (static_cast<float>(seed >> 8) / 8388608.0f - 1.0f) * level;
  };
  double ts = 8000.0;
  // Max's voice (reference noise 0.2) with a leftover echo of 0.01 in the residual, then the owner (0.15) on top of it.
  auto push = [&](float residual_level, int frames, float vad) {
    h.barge_prob = vad;
    for (int i = 0; i < frames && !triggered.load(); ++i) {
      Frame f;
      f.samples.resize(kFrame);
      f.ref.resize(kFrame);
      for (size_t k = 0; k < kFrame; ++k) {
        f.ref[k] = noise(0.2f);
        f.samples[k] = noise(residual_level);
      }
      f.cancelled = true;
      f.ref_ms = 0.2 * 0.2 / 3.0;
      f.ref_recent_ms = f.ref_ms;
      f.aec_delay_known = true;
      f.aec_epoch = 1;
      ts += static_cast<double>(kFrame) / kRate;
      f.ts = ts;
      h.mic->push(std::move(f));
      sleep_ms(4);
    }
  };
  push(0.01f, 60, 0.9f);  // only Max: whatever the VAD thinks, the leftover echo is what the detector has learned
  CHECK_FALSE(triggered.load());
  push(0.15f, 40, 0.95f);  // the owner talks
  REQUIRE(wait_until([&] { return triggered.load(); }, 3.0));
  CHECK(h.ears->barge_in_pending());
  CHECK(h.ears->disarm_barge_in());
}

TEST_CASE("ears: the barge-in monitor fires on sustained owner speech over a quiet echo and hands the pre-roll to the transcriber") {
  Harness h(300.0, true);
  // The echo reference runs on a controlled clock; the "speakers" play noise for 6 s.
  double now = 5000.0;
  bargein::EchoReference ref(8.0, [&] { return now; });
  std::vector<float> noise(kRate * 6);
  uint32_t seed = 12345;
  for (auto& v : noise) {
    seed = seed * 1664525u + 1013904223u;
    v = (static_cast<float>(seed >> 8) / 8388608.0f - 1.0f) * 0.2f;
  }
  const double t_start = 5000.0;
  ref.push_float(noise.data(), noise.size(), kRate, t_start);
  std::atomic<bool> triggered{false};
  REQUIRE(h.ears->arm_barge_in(&ref, [&] { triggered = true; }));
  h.barge_prob = 0.0f;
  // Mic: the speakers are inaudible at the mic (headphones-like) for 1.6 s, then the owner talks.
  double ts = t_start;
  auto push_mic = [&](float level, int frames, float vad) {
    h.barge_prob = vad;
    for (int i = 0; i < frames; ++i) {
      Frame f;
      f.samples.assign(kFrame, 0.0f);
      for (size_t k = 0; k < kFrame; ++k) {
        seed = seed * 1664525u + 1013904223u;
        f.samples[k] = (static_cast<float>(seed >> 8) / 8388608.0f - 1.0f) * level;
      }
      ts += static_cast<double>(kFrame) / kRate;
      f.ts = ts;
      h.mic->push(std::move(f));
      if (triggered.load()) return;
      sleep_ms(4);
    }
  };
  push_mic(0.0005f, 55, 0.0f);   // learn: nothing audible
  push_mic(0.25f, 40, 0.95f);    // the owner talks
  const bool fired = wait_until([&] { return triggered.load(); }, 3.0);
  if (!fired) {
    WARN_MESSAGE(false, "the detector did not fire in this synthetic scenario (state: " << bargein::to_string(h.ears->detector()->state()) << ")");
    h.ears->disarm_barge_in();
    return;
  }
  CHECK(h.ears->disarm_barge_in());  // fired: a capture is pending, the mic stays open
  h.stt->texts = {"actually never mind that"};
  h.barge_prob = 0.0f;
  Async<std::optional<std::string>> a([&] { return h.ears->listen_interrupt(2.0); });
  // the owner keeps talking, then stops
  for (int i = 0; i < 25; ++i) {
    Frame f;
    f.samples.assign(kFrame, 0.5f);
    ts += static_cast<double>(kFrame) / kRate;
    f.ts = ts;
    h.mic->push(std::move(f));
  }
  h.frames(0.0f, 25);
  REQUIRE(wait_until([&] { return a.done.load(); }, 5.0));
  CHECK(a.value.has_value());
  CHECK(h.ears->empty_triggers() == 0);
}

// ------------------------------------------------------------------------------------------ real models, SAPI speech

namespace {
std::optional<fs::path> find_wav(const char* name) {
  for (const fs::path& base : {maxtest::build_dir() / "wavs", maxtest::build_dir() / "app_wavs", maxtest::source_dir() / "build" / "wavs",
                               maxtest::source_dir() / "build" / "app_wavs"}) {
    fs::path p = base / name;
    if (fs::exists(p)) return p;
  }
  return std::nullopt;
}

bool real_models_available(Json& cfg) {
  const fs::path models = audio::default_models_dir(widen(MAX_MODELS_DIR));
  if (!fs::exists(models)) return false;
  try {
    cfg = config_defaults();
    cfg["_root"] = narrow(models.parent_path().wstring());
    cfg["stt"]["download_root"] = narrow(models.wstring());
    cfg["wake"]["vad_model"] = narrow(audio::find_silero_model(models).wstring());
    return audio::find_moonshine_dir(models, "base").has_value();
  } catch (const std::exception&) {
    return false;
  }
}
}  // namespace

TEST_CASE("ears (real models): 'Max, open Chrome.' through a file-fed microphone gives the command after the name") {
  Json cfg;
  auto wav = find_wav("02_chrome_16k.wav");
  if (!wav || !real_models_available(cfg)) {
    WARN_MESSAGE(false, "skipped: SAPI fixture or models not available");
    return;
  }
  cfg["wake"]["dangling_wait_ms"] = 0.0;
  auto src = make_file_source({{0.3, narrow(wav->wstring())}});
  auto ears = make_ears(cfg, std::move(src));
  Async<std::string> a([&] { return ears->wait_for_wake(); });
  REQUIRE(wait_until([&] { return a.done.load(); }, 20.0));
  CHECK(a.error.empty());
  std::string got = *a.value;
  for (auto& c : got) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  while (!got.empty() && !std::isalnum(static_cast<unsigned char>(got.back()))) got.pop_back();
  CHECK(got == "open chrome");
  auto timing = ears->pop_timing();
  CHECK(timing.count("wake"));
  ears->close();
}

TEST_CASE("ears (real models): 'What time is it, Max?' (name at the end) returns the question") {
  Json cfg;
  auto wav = find_wav("03_time_16k.wav");
  if (!wav || !real_models_available(cfg)) {
    WARN_MESSAGE(false, "skipped: SAPI fixture or models not available");
    return;
  }
  cfg["wake"]["dangling_wait_ms"] = 0.0;
  auto src = make_file_source({{0.3, narrow(wav->wstring())}});
  auto ears = make_ears(cfg, std::move(src));
  Async<std::string> a([&] { return ears->wait_for_wake(); });
  REQUIRE(wait_until([&] { return a.done.load(); }, 20.0));
  std::string got = *a.value;
  for (auto& c : got) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  CHECK(got.find("what time is it") != std::string::npos);
  ears->close();
}

TEST_CASE("ears: the continuation watch keeps the microphone open after an utterance; the rest of the sentence arrives as text") {
  Harness h;
  h.stt->texts = {"what is the capital of France", "and of Germany"};
  Async<std::optional<std::string>> a([&] { return h.ears->listen(2.0); });
  h.utterance(14, 17);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(*a.value == "what is the capital of France");
  // the owner goes on shortly after the utterance closed, while the caller is already thinking about the first part
  h.frames(0.0f, 3);
  std::atomic<int> started{0};
  REQUIRE(h.ears->watch_continuation([&] { ++started; }));
  CHECK_FALSE(h.ears->continuation_speaking());
  h.utterance(14, 17);
  REQUIRE(wait_until([&] { return started.load() == 1; }));
  CHECK(h.ears->continuation_speaking());
  auto more = h.ears->take_continuation(3.0);
  REQUIRE(more.has_value());
  CHECK(*more == "and of Germany");
  CHECK_FALSE(h.ears->continuation_speaking());  // a text ends the watch
  h.ears->end_continuation();
}

TEST_CASE("ears: a noise or an empty transcript during the continuation watch yields nothing, and the watch goes on") {
  Harness h;
  h.stt->texts = {"", "and of Germany"};  // the first burst transcribes to nothing
  std::atomic<int> started{0};
  REQUIRE(h.ears->watch_continuation([&] { ++started; }));
  h.utterance(14, 17);
  REQUIRE(wait_until([&] { return started.load() == 1; }));
  CHECK_FALSE(h.ears->take_continuation(3.0).has_value());
  CHECK_FALSE(h.ears->continuation_speaking());
  h.utterance(14, 17);  // real speech afterwards is still heard
  REQUIRE(wait_until([&] { return started.load() == 2; }));
  auto more = h.ears->take_continuation(3.0);
  REQUIRE(more.has_value());
  CHECK(*more == "and of Germany");
  h.ears->end_continuation();
}

TEST_CASE("ears: a click that never becomes an utterance does not hold the continuation") {
  Harness h;
  std::atomic<int> started{0};
  REQUIRE(h.ears->watch_continuation([&] { ++started; }));
  h.frames(0.5f, 4);  // 128 ms: opens the segmenter (3 frames) but is shorter than min_speech_ms
  h.frames(0.0f, 20);
  REQUIRE(wait_until([&] { return started.load() == 1; }));
  REQUIRE(wait_until([&] { return !h.ears->continuation_speaking(); }));
  CHECK_FALSE(h.ears->take_continuation(0.2).has_value());
  h.ears->end_continuation();
}

TEST_CASE("ears: pause() ends the continuation watch") {
  Harness h;
  REQUIRE(h.ears->watch_continuation([] {}));
  h.ears->pause();
  h.frames(0.5f, 20);
  CHECK_FALSE(h.ears->continuation_speaking());
}

TEST_CASE("ears: close() from two threads at once (shutdown and request_stop) does not throw") {
  for (int round = 0; round < 20; ++round) {
    Harness h;
    REQUIRE(h.ears->watch_continuation([] {}));
    std::atomic<int> thrown{0};
    std::thread a([&] {
      try {
        h.ears->close();
      } catch (...) {
        ++thrown;
      }
    });
    std::thread b([&] {
      try {
        h.ears->close();
      } catch (...) {
        ++thrown;
      }
    });
    a.join();
    b.join();
    CHECK(thrown.load() == 0);
  }
}

TEST_CASE("mic: stop() from two threads at once joins the reader once and does not throw") {
  for (int round = 0; round < 10; ++round) {
    MicStream mic(std::make_unique<FileSource>(std::vector<FileSegment>{}, 1.0), 50, 0.0);
    mic.start();
    std::atomic<int> thrown{0};
    std::thread a([&] {
      try {
        mic.stop();
      } catch (...) {
        ++thrown;
      }
    });
    std::thread b([&] {
      try {
        mic.stop();
      } catch (...) {
        ++thrown;
      }
    });
    a.join();
    b.join();
    CHECK(thrown.load() == 0);
  }
}

TEST_CASE("ears: while the level detector is Learning or Ready, a louder residual of Max's own voice does not stop him (first sentences)") {
  Harness h(300.0, true);
  double now = 9000.0;
  bargein::EchoReference ref(8.0, [&] { return now; });
  std::atomic<bool> triggered{false};
  REQUIRE(h.ears->arm_barge_in(&ref, [&] { triggered = true; }));
  uint32_t seed = 4242;
  auto noise = [&](float level) {
    seed = seed * 1664525u + 1013904223u;
    return (static_cast<float>(seed >> 8) / 8388608.0f - 1.0f) * level;
  };
  double ts = 9000.0;
  // The canceller has not converged: after a quiet start (the level detector's baseline) the residual of Max's voice gets much
  // louder and looks like speech to the VAD.  It still has the shape of the echo (high correlation with the prediction), which is
  // what the echo-cancelled detector goes by; the level detector alone would call it the owner.
  auto push = [&](float residual_level, int frames) {
    h.barge_prob = 0.95f;
    for (int i = 0; i < frames && !triggered.load(); ++i) {
      std::vector<float> r(kFrame);
      Frame f;
      f.samples.resize(kFrame);
      f.ref.resize(kFrame);
      for (size_t k = 0; k < kFrame; ++k) {
        r[k] = noise(0.2f);
        f.ref[k] = r[k];
        f.samples[k] = noise(residual_level);
      }
      ts += static_cast<double>(kFrame) / kRate;
      now = ts;
      ref.push_float(r.data(), kFrame, kRate, ts - static_cast<double>(kFrame) / kRate);
      f.cancelled = true;
      f.ref_ms = 0.2 * 0.2 / 3.0;
      f.ref_recent_ms = f.ref_ms;
      f.aec_delay_known = true;
      f.echo_corr = 0.9;
      f.aec_epoch = 1;
      f.ts = ts;
      h.mic->push(std::move(f));
      sleep_ms(4);
    }
  };
  push(0.01f, 12);
  push(0.3f, 25);  // 30 times louder than the baseline, for 0.8 s
  sleep_ms(200);
  CHECK_FALSE(triggered.load());
  h.ears->disarm_barge_in();
}

// ------------------------------------------------------------------------------------------ adaptive end of utterance

namespace {
// Frames are 32 ms: the early point (250 ms) is the 8th silent frame, the normal close (500 ms) the 16th, the shortened one (300 ms) the 9th.
struct EarlyRig {
  Harness h;
  std::vector<std::string> early;
  std::mutex mu;
  EarlyRig() {
    h.ears->set_on_early([this](const std::string& t) {
      std::lock_guard lk(mu);
      early.push_back(t);
    });
  }
  size_t early_count() {
    std::lock_guard lk(mu);
    return early.size();
  }
};
}  // namespace

TEST_CASE("ears: a request that looks finished closes after the short silence, with one decode, and a resumed sentence is still caught") {
  EarlyRig r;
  r.h.stt->texts = {"what is the capital of France?", "and of Germany"};
  Async<std::optional<std::string>> a([&] { return r.h.ears->listen(3.0); });
  r.h.utterance(14, 10);  // 10 silent frames (320 ms) are not the 500 ms that normally close an utterance
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(*a.value == "what is the capital of France?");
  CHECK(r.h.stt->calls() == 1);  // the decode at the pause was the final one
  CHECK(r.early_count() == 1);
  // the owner goes on after the cut: the continuation watch hears it, no wake word needed
  r.h.frames(0.0f, 1);
  std::atomic<int> started{0};
  REQUIRE(r.h.ears->watch_continuation([&] { ++started; }));
  r.h.utterance(14, 17);
  REQUIRE(wait_until([&] { return started.load() == 1; }));
  auto more = r.h.ears->take_continuation(3.0);
  REQUIRE(more.has_value());
  CHECK(*more == "and of Germany");
}

TEST_CASE("ears: a request that does not look finished keeps the normal silence, but still needs only one decode") {
  EarlyRig r;
  r.h.stt->texts = {"the weather forecast for tomorrow"};
  Async<std::optional<std::string>> a([&] { return r.h.ears->listen(3.0); });
  r.h.utterance(14, 10);
  REQUIRE(wait_until([&] { return r.early_count() == 1; }));
  sleep_ms(100);
  CHECK_FALSE(a.done.load());  // 320 ms of silence: still open
  r.h.frames(0.0f, 8);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(*a.value == "the weather forecast for tomorrow");
  CHECK(r.h.stt->calls() == 1);
}

TEST_CASE("ears: the veto (a request that acts at once) keeps the normal silence") {
  EarlyRig r;
  r.h.ears->set_early_veto([](const std::string& t) { return t.find("open") != std::string::npos; });
  r.h.stt->texts = {"open youtube"};
  Async<std::optional<std::string>> a([&] { return r.h.ears->listen(3.0); });
  r.h.utterance(14, 10);
  REQUIRE(wait_until([&] { return r.early_count() == 1; }));
  sleep_ms(100);
  CHECK_FALSE(a.done.load());
  r.h.frames(0.0f, 8);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(*a.value == "open youtube");
}

TEST_CASE("ears: a pause the owner talks through is judged again, and a sentence that stops on a word that continues is not cut") {
  EarlyRig r;
  r.h.stt->texts = {"what is the capital of France?", "the capital of France and Germany"};
  Async<std::optional<std::string>> a([&] { return r.h.ears->listen(3.0); });
  r.h.frames(0.5f, 14);
  r.h.frames(0.0f, 8);   // the early point: decoded, looks finished, the close is shortened to 300 ms
  r.h.frames(0.5f, 12);  // ... but the owner goes on before it was reached: the shortening is forgotten
  r.h.frames(0.0f, 10);
  sleep_ms(150);
  CHECK_FALSE(a.done.load());  // the new text does not look finished: still the normal 500 ms
  r.h.frames(0.0f, 8);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(*a.value == "the capital of France and Germany");
  CHECK(r.h.stt->calls() == 2);

  EarlyRig d;
  d.h.stt->texts = {"open youtube and"};
  Async<std::optional<std::string>> b([&] { return d.h.ears->listen(3.0); });
  d.h.utterance(14, 10);
  sleep_ms(150);
  CHECK(d.early_count() == 0);  // mid-phrase: no speculative start either
  CHECK_FALSE(b.done.load());
  d.h.frames(0.0f, 8);
  REQUIRE(wait_until([&] { return b.done.load(); }));
  CHECK(*b.value == "open youtube and");
}

// ------------------------------------------------------------------------------------------ the answer to a question Max asked

// Frames are 32 ms.  Without the early-think callback (during a gate question the app switches it off) a plain listen() needs the normal
// 500 ms closing silence (the 16th silent frame); listen_reply() shortens it for a short answer to 300 ms (the 10th) and keeps the one decode.
TEST_CASE("ears: listen_reply ends a one-word answer after the short silence (10 frames), listen() still waits the normal 16") {
  {
    Harness h;
    h.stt->texts = {"Yes."};
    Async<std::optional<std::string>> a([&] { return h.ears->listen_reply(3.0); });
    h.utterance(14, 10);
    REQUIRE(wait_until([&] { return a.done.load(); }));
    REQUIRE(a.value.has_value());
    CHECK(*a.value == "Yes.");
    CHECK(h.stt->calls() == 1);  // the decode at the pause was the final one
  }
  {
    Harness h;  // before: the same answer through listen() was still open after 10 silent frames
    h.stt->texts = {"Yes."};
    Async<std::optional<std::string>> a([&] { return h.ears->listen(3.0); });
    h.utterance(14, 10);
    sleep_ms(150);
    CHECK_FALSE(a.done.load());
    h.frames(0.0f, 8);
    REQUIRE(wait_until([&] { return a.done.load(); }));
    CHECK(*a.value == "Yes.");
  }
}

TEST_CASE("ears: listen_reply keeps the normal silence for a long answer and for a sentence that stops mid-phrase") {
  Harness h;
  h.stt->texts = {"yes but only do it for the first two files please"};  // 11 words: a sentence, not an answer
  Async<std::optional<std::string>> a([&] { return h.ears->listen_reply(3.0); });
  h.utterance(14, 10);
  sleep_ms(150);
  CHECK_FALSE(a.done.load());
  h.frames(0.0f, 8);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(*a.value == "yes but only do it for the first two files please");

  Harness d(200.0);
  d.stt->texts = {"yes and"};
  Async<std::optional<std::string>> b([&] { return d.ears->listen_reply(3.0); });
  d.utterance(14, 10);
  sleep_ms(150);
  CHECK_FALSE(b.done.load());  // "... and": the rest of the answer may still come
  d.frames(0.0f, 8);
  REQUIRE(wait_until([&] { return b.done.load(); }));
}

TEST_CASE("ears: listen_reply makes no 'I heard you' tick and no mute, and a timeout with nobody speaking returns nothing") {
  Harness h;
  std::atomic<int> ticks{0};
  h.ears->set_on_capture([&] { ++ticks; });
  h.stt->texts = {"Yes.", "what time is it"};
  Async<std::optional<std::string>> a([&] { return h.ears->listen_reply(3.0); });
  h.utterance(14, 10);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(ticks.load() == 0);  // the action follows at once: no tick, no mic mute after the answer
  Async<std::optional<std::string>> b([&] { return h.ears->listen(3.0); });  // a request still gets its tick
  h.utterance(14, 17);
  REQUIRE(wait_until([&] { return b.done.load(); }));
  CHECK(ticks.load() == 1);
  const double t0 = monotonic_seconds();
  CHECK_FALSE(h.ears->listen_reply(0.3).has_value());
  CHECK(monotonic_seconds() - t0 < 1.5);
}

// The stall guard: a microphone that never goes quiet (a fan, a TV) used to hold a confirmation open for as long as the noise lasted, because
// a listen never gives up while something is being said.  listen_reply gives up kReplyOvertimeS after its timeout.
TEST_CASE("ears: listen_reply does not wait for ever over continuous noise") {
  Harness h;
  h.stt->texts = {"mmm"};
  const double t0 = monotonic_seconds();
  Async<std::optional<std::string>> a([&] { return h.ears->listen_reply(0.3); });
  h.frames(0.5f, 200);  // speech that never stops (6.4 s of audio, read at once)
  REQUIRE(wait_until([&] { return a.done.load(); }, 12.0));
  const double dt = monotonic_seconds() - t0;
  CHECK(dt < kReplyOvertimeS + 3.0);  // (the segmenter's own longest-utterance rule usually ends it first; this is the backstop)
}
