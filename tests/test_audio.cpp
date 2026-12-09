#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <numbers>
#include <thread>

#include "audio/capture.hpp"
#include "audio/clip.hpp"
#include "audio/lift.hpp"
#include "audio/playback.hpp"
#include "audio/resampler.hpp"
#include "audio/ringbuffer.hpp"
#include "audio/segmenter.hpp"
#include "audio/stt.hpp"
#include "audio/vad.hpp"
#include "audio/wav.hpp"
#include <algorithm>

#include "core/config.hpp"
#include "core/text.hpp"
#include "core/util.hpp"
#include "testutil.hpp"
#include "wake/wake.hpp"

using namespace max;
using namespace max::audio;
namespace fs = std::filesystem;

namespace {

std::vector<float> sine(double hz, double seconds, double rate, double level = 0.5) {
  std::vector<float> v(static_cast<size_t>(seconds * rate));
  for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<float>(level * std::sin(2 * std::numbers::pi * hz * static_cast<double>(i) / rate));
  return v;
}

double rms(const std::vector<float>& v, size_t from = 0, size_t to = SIZE_MAX) {
  to = std::min(to, v.size());
  double s = 0;
  for (size_t i = from; i < to; ++i) s += static_cast<double>(v[i]) * v[i];
  return to > from ? std::sqrt(s / static_cast<double>(to - from)) : 0.0;
}

// Same fake VAD the Python tests use: loud frame = speech.
float energy_vad(const float* f) {
  double s = 0;
  for (size_t i = 0; i < kFrameSamples; ++i) s += static_cast<double>(f[i]) * f[i];
  return std::sqrt(s / kFrameSamples) > 0.05 ? 0.95f : 0.02f;
}

std::vector<std::vector<float>> frames_of(double level, double seconds) {
  size_t n = static_cast<size_t>(seconds * kSampleRate / kFrameSamples);
  std::vector<std::vector<float>> out;
  for (size_t i = 0; i < n; ++i) {
    std::vector<float> f(kFrameSamples, 0.0f);
    if (level != 0)
      for (size_t k = 0; k < kFrameSamples; ++k)
        f[k] = static_cast<float>(level * std::sin(2 * std::numbers::pi * 200 * static_cast<double>(k + i * kFrameSamples) / kSampleRate));
    out.push_back(std::move(f));
  }
  return out;
}

using Frames = std::vector<std::vector<float>>;
Frames cat(std::initializer_list<Frames> parts) {
  Frames out;
  for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
  return out;
}

std::vector<std::vector<float>> run(Segmenter& seg, const Frames& frames) {
  std::vector<std::vector<float>> out;
  for (const auto& f : frames)
    if (auto u = seg.feed(f.data())) out.push_back(*u);
  return out;
}

fs::path wav_dir() { return maxtest::build_dir() / "wavs"; }

}  // namespace

// ------------------------------------------------------------------------------------------ ring buffer

TEST_CASE("ring buffer: order, wrap-around, overflow, clear") {
  SpscRing<float> r(8);
  CHECK(r.capacity() == 8);
  float in[6] = {1, 2, 3, 4, 5, 6}, out[8] = {};
  CHECK(r.push(in, 6) == 6);
  CHECK(r.pop(out, 4) == 4);
  CHECK(out[0] == 1);
  CHECK(out[3] == 4);
  CHECK(r.push(in, 6) == 6);  // wraps
  CHECK(r.push(in, 6) == 0);  // full (8 stored)
  CHECK(r.size() == 8);
  float all[8];
  CHECK(r.pop(all, 8) == 8);
  CHECK(all[0] == 5);
  CHECK(all[1] == 6);
  CHECK(all[2] == 1);
  CHECK(all[7] == 6);
  r.push(in, 3);
  r.clear();
  CHECK(r.size() == 0);
}

TEST_CASE("ring buffer: a producer thread and a consumer thread lose and reorder nothing") {
  SpscRing<float> r(1024);
  constexpr size_t kTotal = 2'000'000;
  std::thread producer([&] {
    float v = 0;
    size_t sent = 0;
    while (sent < kTotal) {
      float chunk[100];
      size_t n = std::min<size_t>(100, kTotal - sent);
      for (size_t i = 0; i < n; ++i) chunk[i] = v + static_cast<float>(i);
      size_t w = r.push(chunk, n);
      v += static_cast<float>(w);
      sent += w;
      if (w == 0) std::this_thread::yield();  // ring full: the next loop rebuilds the chunk from the new `v`
    }
  });
  float expect = 0;
  size_t got = 0;
  bool ok = true;
  float buf[256];
  while (got < kTotal) {
    size_t n = r.pop(buf, 256);
    for (size_t i = 0; i < n; ++i) {
      if (buf[i] != expect) ok = false;
      expect += 1;
    }
    got += n;
    if (n == 0) std::this_thread::yield();
  }
  producer.join();
  CHECK(ok);
}

// ------------------------------------------------------------------------------------------ resampler / wav

TEST_CASE("resampler: 48 kHz to 16 kHz keeps in-band tones, kills out-of-band tones, right length") {
  auto in = sine(1000, 1.0, 48000);
  auto out = resample(in, 48000, 16000);
  CHECK(out.size() == doctest::Approx(16000).epsilon(0.01));
  CHECK(rms(out, 800, 15000) == doctest::Approx(0.5 / std::sqrt(2.0)).epsilon(0.02));
  // a 12 kHz tone is above the 8 kHz Nyquist of the output: it must be removed, not folded back
  auto hf = resample(sine(12000, 1.0, 48000), 48000, 16000);
  CHECK(rms(hf, 800, 15000) < 0.01);
  // upsampling 22.05 kHz to 16 kHz is a downsample by a non-integer ratio
  auto o2 = resample(sine(440, 1.0, 22050), 22050, 16000);
  CHECK(o2.size() == doctest::Approx(16000).epsilon(0.01));
  CHECK(rms(o2, 800, 15000) == doctest::Approx(0.5 / std::sqrt(2.0)).epsilon(0.02));
  auto up = resample(sine(440, 1.0, 8000), 8000, 16000);
  CHECK(up.size() == doctest::Approx(16000).epsilon(0.01));
}

TEST_CASE("resampler: streaming in odd-sized chunks equals one-shot") {
  auto in = sine(700, 0.8, 44100);
  auto whole = resample(in, 44100, 16000);
  Resampler rs(44100, 16000);
  std::vector<float> chunked;
  size_t pos = 0, sizes[] = {1, 17, 441, 1000, 3};
  for (size_t k = 0; pos < in.size(); ++k) {
    size_t n = std::min(sizes[k % 5], in.size() - pos);
    rs.process(in.data() + pos, n, chunked);
    pos += n;
  }
  REQUIRE(chunked.size() == whole.size());
  for (size_t i = 0; i < whole.size(); ++i) REQUIRE(chunked[i] == doctest::Approx(whole[i]).epsilon(1e-5).scale(1.0));
  // pass-through
  CHECK(resample(in, 16000, 16000) == in);
}

TEST_CASE("wav: 16-bit round trip and rejection of non-WAV data") {
  maxtest::TempDir td;
  auto s = sine(300, 0.25, 16000, 0.4);
  write_wav16(td.path / "a.wav", s, 16000);
  auto w = read_wav(td.path / "a.wav");
  CHECK(w.sample_rate == 16000);
  REQUIRE(w.mono.size() == s.size());
  for (size_t i = 0; i < s.size(); i += 97) CHECK(w.mono[i] == doctest::Approx(s[i]).epsilon(1e-3).scale(1.0));
  maxtest::write_file(td.path / "b.wav", Bytes{'n', 'o', 'p', 'e'});
  CHECK_THROWS_AS(read_wav(td.path / "b.wav"), WavError);
  CHECK_THROWS_AS(read_wav(td.path / "missing.wav"), WavError);
}

// ------------------------------------------------------------------------------------------ segmenter

TEST_CASE("segmenter: silence yields nothing") {
  Segmenter seg(energy_vad);
  CHECK(run(seg, frames_of(0, 5)).empty());
  CHECK_FALSE(seg.speaking());
}

TEST_CASE("segmenter: speech then silence yields one utterance with pre-roll and trailing silence") {
  Segmenter seg(energy_vad);
  auto out = run(seg, cat({frames_of(0, 1), frames_of(0.3, 1.0), frames_of(0, 2)}));
  REQUIRE(out.size() == 1);
  double seconds = static_cast<double>(out[0].size()) / kSampleRate;
  CHECK(seconds > 1.6);
  CHECK(seconds < 2.0);
  CHECK(seg.last_silence_s == doctest::Approx(0.512).epsilon(0.05));
  CHECK(seg.last_speech_db.has_value());
  CHECK_FALSE(seg.speaking());
}

TEST_CASE("segmenter: a short click is discarded; a brief pause does not split; max length forces an emit; reset drops state") {
  {
    Segmenter seg(energy_vad);
    CHECK(run(seg, cat({frames_of(0, 1), frames_of(0.3, 0.12), frames_of(0, 2)})).empty());
  }
  {
    Segmenter seg(energy_vad);
    CHECK(run(seg, cat({frames_of(0.3, 0.6), frames_of(0, 0.3), frames_of(0.3, 0.6), frames_of(0, 1.5)})).size() == 1);
  }
  {
    SegmenterConfig c;
    c.max_utterance_s = 2.0;
    Segmenter seg(energy_vad, c);
    auto out = run(seg, frames_of(0.3, 5.0));
    CHECK(out.size() >= 2);
    for (const auto& u : out) CHECK(static_cast<double>(u.size()) / kSampleRate <= 2.05);
  }
  {
    Segmenter seg(energy_vad);
    run(seg, frames_of(0.3, 0.5));
    CHECK(seg.speaking());
    seg.reset();
    CHECK_FALSE(seg.speaking());
    CHECK(run(seg, frames_of(0, 2)).empty());
  }
}

TEST_CASE("segmenter: hold_short keeps a bare wake phrase open longer; config reads the [wake] section") {
  SegmenterConfig c;
  Segmenter seg(energy_vad, c);
  seg.hold_short = true;
  // 0.4 s of speech, then 0.7 s of silence, then 0.4 s of speech: one utterance because short utterances wait 0.9 s
  auto out = run(seg, cat({frames_of(0.3, 0.4), frames_of(0, 0.7), frames_of(0.3, 0.4), frames_of(0, 1.5)}));
  CHECK(out.size() == 1);
  Segmenter plain(energy_vad, c);
  CHECK(run(plain, cat({frames_of(0.3, 0.4), frames_of(0, 0.7), frames_of(0.3, 0.4), frames_of(0, 1.5)})).size() == 2);

  auto cfg = nlohmann::json{{"wake", {{"silence_ms", 400}, {"max_utterance_s", 5}, {"vad_threshold", 0.6}}}};
  auto sc = SegmenterConfig::from_config(cfg);
  CHECK(sc.silence_ms == 400);
  CHECK(sc.max_utterance_s == 5);
  CHECK(sc.neg_threshold == doctest::Approx(0.45));
  CHECK(SegmenterConfig::from_config(nlohmann::json::object()).silence_ms == 500.0);
}

TEST_CASE("segmenter: the early point fires once per pause, before the utterance closes, and re-arms when speech resumes") {
  SegmenterConfig c;  // silence_ms 500
  Segmenter off(energy_vad, c);
  int fired_off = 0;
  for (const auto& f : cat({frames_of(0.3, 0.8), frames_of(0, 0.45)})) {
    off.feed(f.data());
    if (off.early_due()) ++fired_off;
  }
  CHECK(fired_off == 0);  // off by default

  Segmenter seg(energy_vad, c);
  seg.set_early_ms(300);
  int fired = 0, closed = 0;
  size_t snap = 0;
  // speech, a 0.4 s pause (early point passes, utterance stays open), speech again, then a long silence
  for (const auto& f : cat({frames_of(0.3, 0.8), frames_of(0, 0.4), frames_of(0.3, 0.5), frames_of(0, 1.0)})) {
    if (seg.feed(f.data())) {
      ++closed;
      continue;
    }
    if (seg.early_due()) {
      ++fired;
      snap = seg.snapshot().size();
      CHECK(seg.speaking());
    }
  }
  CHECK(fired == 2);  // once in the short pause, once more in the final silence (before it closes the utterance)
  CHECK(closed == 1);
  CHECK(snap > 0);

  Segmenter late(energy_vad, c);
  late.set_early_ms(600);  // not shorter than the closing silence: never fires
  int fired_late = 0;
  for (const auto& f : cat({frames_of(0.3, 0.8), frames_of(0, 1.0)})) {
    late.feed(f.data());
    if (late.early_due()) ++fired_late;
  }
  CHECK(fired_late == 0);
}

TEST_CASE("segmenter: set_close_ms shortens the closing silence of the open utterance, until speech resumes or the utterance ends") {
  SegmenterConfig c;  // silence_ms 500
  c.min_speech_ms = 250;
  {
    Segmenter seg(energy_vad, c);
    run(seg, frames_of(0.3, 0.8));
    run(seg, frames_of(0, 0.2));
    seg.set_close_ms(300);
    auto out = run(seg, frames_of(0, 0.2));  // 0.4 s of silence in all: closed already (it would need 0.5 s)
    REQUIRE(out.size() == 1);
    CHECK(seg.last_silence_s < 0.45);
    // the next utterance is back to the configured time
    CHECK(run(seg, cat({frames_of(0.3, 0.8), frames_of(0, 0.4)})).empty());
  }
  {
    Segmenter seg(energy_vad, c);
    run(seg, frames_of(0.3, 0.8));
    seg.set_close_ms(300);
    CHECK(run(seg, cat({frames_of(0.3, 0.3), frames_of(0, 0.4)})).empty());  // speech resumed: 0.4 s no longer closes it
    CHECK(run(seg, frames_of(0, 0.2)).size() == 1);
  }
}

TEST_CASE("segmenter: last_unchanged_since_snapshot says whether only silence followed the last snapshot") {
  SegmenterConfig c;
  {
    Segmenter seg(energy_vad, c);
    run(seg, cat({frames_of(0.3, 0.8), frames_of(0, 0.3)}));
    CHECK_FALSE(seg.snapshot().empty());
    CHECK(run(seg, frames_of(0, 0.5)).size() == 1);
    CHECK(seg.last_unchanged_since_snapshot);
  }
  {
    Segmenter seg(energy_vad, c);
    run(seg, cat({frames_of(0.3, 0.8), frames_of(0, 0.3)}));
    seg.snapshot();
    CHECK(run(seg, cat({frames_of(0.3, 0.4), frames_of(0, 0.6)})).size() == 1);  // the owner went on
    CHECK_FALSE(seg.last_unchanged_since_snapshot);
  }
  {
    Segmenter seg(energy_vad, c);  // no snapshot at all
    CHECK(run(seg, cat({frames_of(0.3, 0.8), frames_of(0, 0.6)})).size() == 1);
    CHECK_FALSE(seg.last_unchanged_since_snapshot);
  }
}

TEST_CASE("stt: fix_known_mishearings repairs GitHub and Spotify and nothing else") {
  CHECK(fix_known_mishearings("Max, go to getthub.com") == "Max, go to GitHub.com");
  CHECK(fix_known_mishearings("play some jazz on spatifi") == "play some jazz on Spotify");
  CHECK(fix_known_mishearings("Opens patifi.") == "Opens Spotify.");
  CHECK(fix_known_mishearings("go to getup.com") == "go to github.com");
  CHECK(fix_known_mishearings("go to getthup.com") == "go to GitHub.com");
  CHECK(fix_known_mishearings("get up at seven") == "get up at seven");
  CHECK(fix_known_mishearings("open Spotify and getting patient") == "open Spotify and getting patient");
  CHECK(fix_known_mishearings("") == "");
}

// ------------------------------------------------------------------------------------------ Silero + Moonshine

namespace {
fs::path models_dir() { return default_models_dir(widen(MAX_MODELS_DIR)); }
bool models_present() {
  std::error_code ec;
  return fs::exists(models_dir() / L"silero_vad_v6.onnx", ec) && find_moonshine_dir(models_dir(), "base").has_value();
}
}  // namespace

TEST_CASE("silero vad: silence and noise are not speech") {
  if (!models_present()) {
    MESSAGE("SKIPPED: speech models not found in " << models_dir().string() << " (run tools/fetch_models.ps1 or set MAX_MODELS_DIR)");
    return;
  }
  SileroVad vad(find_silero_model(models_dir()));
  float maxp = 0;
  std::vector<float> zeros(kFrameSamples, 0.0f);
  for (int i = 0; i < 60; ++i) maxp = std::max(maxp, vad(zeros.data()));
  CHECK(maxp < 0.2f);
  vad.reset();
  uint32_t state = 12345;
  maxp = 0;
  for (int i = 0; i < 90; ++i) {
    std::vector<float> noise(kFrameSamples);
    for (auto& x : noise) {
      state = state * 1664525u + 1013904223u;
      x = (static_cast<float>(state >> 8) / 16777216.0f - 0.5f) * 0.1f;
    }
    maxp = std::max(maxp, vad(noise.data()));
  }
  CHECK(maxp < 0.5f);
}

TEST_CASE("silero + segmenter + moonshine: synthesised speech is segmented and transcribed") {
  if (!models_present()) {
    MESSAGE("SKIPPED: speech models not found in " << models_dir().string() << " (run tools/fetch_models.ps1 or set MAX_MODELS_DIR)");
    return;
  }
  struct Item {
    const char* file;
    std::vector<const char*> words;
  };
  const Item items[] = {
      {"01_weather_16k.wav", {"max", "weather", "today"}},
      {"02_chrome_16k.wav", {"chrome"}},
      {"03_time_16k.wav", {"time"}},
      {"04_timer_16k.wav", {"timer", "minutes"}},
      {"06_reminder_16k.wav", {"dentist", "tomorrow"}},
      {"06_reminder_22k.wav", {"dentist", "tomorrow"}},  // exercises resampling 22.05 kHz -> 16 kHz
  };
  SileroVad vad(find_silero_model(models_dir()));
  MoonshineTranscriber stt(models_dir(), "base", 4);
  Segmenter seg([&](const float* f) { return vad(f); }, SegmenterConfig{}, [&] { vad.reset(); });
  for (const auto& it : items) {
    fs::path p = wav_dir() / it.file;
    REQUIRE_MESSAGE(fs::exists(p), "missing " << p.string() << " (run tools/make_test_wavs.ps1)");
    WavData w = read_wav(p);
    auto pcm = resample(w.mono, w.sample_rate, kSampleRate);
    std::vector<float> padded(kSampleRate, 0.0f);
    padded.insert(padded.end(), pcm.begin(), pcm.end());
    padded.insert(padded.end(), static_cast<size_t>(kSampleRate * 1.5), 0.0f);
    seg.reset();
    std::string all;
    int utterances = 0;
    for (size_t i = 0; i + kFrameSamples <= padded.size(); i += kFrameSamples) {
      if (auto u = seg.feed(padded.data() + i)) {
        ++utterances;
        all += " " + stt.transcribe(u->data(), u->size());
      }
    }
    std::string low = narrow(max::text::lower(widen(all)));
    CAPTURE(it.file);
    CAPTURE(all);
    CHECK(utterances >= 1);
    for (const char* word : it.words) CHECK(low.find(word) != std::string::npos);
  }
}

TEST_CASE("moonshine text cleaning drops tags and repetition loops like stt.py") {
  CHECK(clean_moonshine_text("[BLANK_AUDIO]") == "");
  CHECK(clean_moonshine_text("hello (music) world") == "hello world");
  CHECK(clean_moonshine_text("*sigh* ok") == "ok");
  CHECK(clean_moonshine_text("the the the the the") == "");
  CHECK(clean_moonshine_text("  open   chrome ") == "open chrome");
  if (models_present()) {  // folder lookup is only meaningful with the models installed
    CHECK(find_moonshine_dir(models_dir(), "base").has_value());
    CHECK(find_moonshine_dir(models_dir(), "tiny").has_value());
  }
  CHECK_FALSE(find_moonshine_dir(models_dir(), "huge").has_value());
}

// ------------------------------------------------------------------------------------------ devices

TEST_CASE("wasapi playback: opens the default output, plays 200 ms of silence, stops at once (skipped without a device)") {
  Playback pb;
  std::string err;
  if (!pb.start("", err)) {
    MESSAGE("no usable output device here: " << err);
    return;
  }
  CHECK(pb.device_rate() > 0);
  CHECK(pb.alive());
  pb.play(std::vector<float>(3200, 0.0f), 16000);  // inaudible
  CHECK(pb.wait_idle(3.0));
  pb.play(std::vector<float>(160000, 0.0f), 16000);  // 10 s of silence...
  auto t0 = std::chrono::steady_clock::now();
  pb.stop_now();  // ...stopped immediately
  CHECK(pb.wait_idle(1.0));
  CHECK(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 1.0);
  pb.close();
  CHECK(pb.alive());  // a deliberate close is not a lost device
}

TEST_CASE("wasapi capture: default microphone delivers 16 kHz samples (RMS only; skipped without a device)") {
  CaptureStream cs;
  std::string err;
  if (!cs.start("", err)) {
    MESSAGE("no usable microphone here: " << err);
    return;
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  std::vector<float> buf(cs.available());
  size_t n = cs.read(buf.data(), buf.size());
  cs.stop();
  MESSAGE("mic: " << cs.description() << ", " << n << " samples in 1.2 s, rms " << rms(buf));
  CHECK(n > 12000);
  CHECK(n < 24000);
}

TEST_CASE("capture: the communications stream is kept only when auto's render reference was accepted") {
  max::audio::CaptureOptions plain;
  CHECK_FALSE(max::audio::keep_communications_stream(plain, true));  // not asked for: never
  max::audio::CaptureOptions sys;  // echo_cancel = system: communications whatever Windows says
  sys.communications = sys.system_echo_reference = true;
  CHECK(max::audio::keep_communications_stream(sys, false));
  CHECK(max::audio::keep_communications_stream(sys, true));
  max::audio::CaptureOptions autom = sys;  // echo_cancel = auto: only with a reference, else the plain microphone + gate
  autom.require_reference = true;
  CHECK(max::audio::keep_communications_stream(autom, true));
  CHECK_FALSE(max::audio::keep_communications_stream(autom, false));
}

namespace {
// A voice detector that finds quiet speech only weakly: loud = 0.95, quiet (rms 0.01 .. 0.05) = 0.42, else 0.02.
float weak_vad(const float* f) {
  double s = 0;
  for (size_t i = 0; i < kFrameSamples; ++i) s += static_cast<double>(f[i]) * f[i];
  const double rms = std::sqrt(s / kFrameSamples);
  return rms > 0.05 ? 0.95f : rms > 0.01 ? 0.42f : 0.02f;
}
}  // namespace

TEST_CASE("segmenter: the idle profile (waiting for the wake word) opens on a quiet short word the command profile misses") {
  const auto word = cat({frames_of(0, 1), frames_of(0.04, 0.2), frames_of(0, 2)});  // 0.2 s, VAD probability 0.42
  {
    Segmenter seg(weak_vad);  // command profile: threshold 0.5
    CHECK(run(seg, word).empty());
  }
  {
    Segmenter seg(weak_vad);
    seg.hold_short = true;
    auto out = run(seg, word);
    REQUIRE(out.size() == 1);
    const auto& st = seg.last_stats;
    CHECK(st.kept);
    CHECK(st.max_prob == doctest::Approx(0.42f));
    CHECK(st.speech_ms >= 128);
    CHECK(st.span_end > st.span_begin);
    CHECK(st.peak_db < -20.0);
    CHECK(st.peak_db > -40.0);
  }
  {
    SegmenterConfig c;
    c.idle_like_command();  // the old behaviour
    Segmenter seg(weak_vad, c);
    seg.hold_short = true;
    CHECK(run(seg, word).empty());
  }
  {
    // a 2-frame blip opens the idle profile (2 frames) but has too little speech (needs 3 frames = 96 ms): dropped, and counted
    Segmenter seg(weak_vad);
    seg.hold_short = true;
    CHECK(run(seg, cat({frames_of(0, 1), frames_of(0.04, 0.064), frames_of(0, 2)})).empty());
    CHECK(seg.discarded() == 1);
    CHECK_FALSE(seg.last_stats.kept);
  }
  {
    // sound that never opens anything is reported once
    Segmenter seg(weak_vad);
    seg.hold_short = true;
    run(seg, cat({frames_of(0, 0.5), frames_of(0.04, 0.032), frames_of(0, 0.5)}));
    CHECK(seg.take_unopened().frames == 1);
    CHECK(seg.take_unopened().frames == 0);
  }
  auto cfg = nlohmann::json{{"wake", {{"idle_vad_threshold", 0.3}, {"idle_start_frames", 1}, {"idle_min_speech_ms", 64}}}};
  const auto sc = SegmenterConfig::from_config(cfg);
  CHECK(sc.idle_threshold == doctest::Approx(0.3));
  CHECK(sc.idle_neg_threshold == doctest::Approx(0.15));
  CHECK(sc.idle_start_frames == 1);
  CHECK(sc.threshold == doctest::Approx(0.5));  // the command profile is untouched
  CHECK(sc.min_speech_ms == doctest::Approx(250.0));
}

namespace {
// A quiet call: two frames at 0.42 (opens the idle profile), then a tail at 0.26 (between the quiet idle neg 0.18 and threshold 0.30).
float tail_vad(const float* f) {
  double s = 0;
  for (size_t i = 0; i < kFrameSamples; ++i) s += static_cast<double>(f[i]) * f[i];
  const double rms = std::sqrt(s / kFrameSamples);
  return rms > 0.03 ? 0.42f : rms > 0.01 ? 0.26f : 0.02f;
}
}  // namespace

TEST_CASE("segmenter: idle frames at or above the negative threshold count toward the minimum speech (quiet calls peak 0.29-0.37)") {
  const auto call = cat({frames_of(0, 1), frames_of(0.05, 0.064), frames_of(0.03, 0.1), frames_of(0, 2)});
  {
    Segmenter seg(tail_vad);
    seg.hold_short = true;
    CHECK(run(seg, call).size() == 1);  // 2 frames at 0.42 + 3 at 0.26 >= 3 frames
  }
  {
    SegmenterConfig c;
    c.idle_count_neg = false;  // the old counting: only frames at or above the opening threshold
    Segmenter seg(tail_vad, c);
    seg.hold_short = true;
    CHECK(run(seg, call).empty());
    CHECK(seg.discarded() == 1);
  }
  {
    Segmenter seg(tail_vad);  // the command profile is untouched
    CHECK(run(seg, call).empty());
  }
  {
    // a call that peaks at 0.34: the quiet-room idle threshold (0.30) opens on it, the media one (0.38) does not
    auto vad34 = [](const float* f) {
      double s = 0;
      for (size_t i = 0; i < kFrameSamples; ++i) s += static_cast<double>(f[i]) * f[i];
      return std::sqrt(s / kFrameSamples) > 0.01 ? 0.34f : 0.02f;
    };
    const auto call34 = cat({frames_of(0, 1), frames_of(0.04, 0.2), frames_of(0, 2)});
    Segmenter quiet(vad34);
    quiet.hold_short = true;
    CHECK(run(quiet, call34).size() == 1);
    Segmenter media(vad34);
    media.hold_short = true;
    media.set_media(true);
    CHECK(run(media, call34).empty());
    CHECK(SegmenterConfig::from_config(nlohmann::json::object()).idle_quiet_threshold == doctest::Approx(0.30));
    CHECK(SegmenterConfig::from_config(nlohmann::json{{"wake", {{"idle_vad_threshold_quiet", 0.26}}}}).idle_quiet_threshold == doctest::Approx(0.26));
  }
  CHECK(SegmenterConfig::from_config(nlohmann::json{{"wake", {{"idle_count_neg", false}}}}).idle_count_neg == false);
  CHECK(SegmenterConfig::from_config(nlohmann::json::object()).idle_count_neg);
}

TEST_CASE("clip: a quiet short wake clip is lifted by a bounded gain; noise, loud and long clips are left alone") {
  using max::audio::ClipConfig;
  using max::audio::prepare_wake_clip;
  auto clip_at = [](double peak, double seconds) {
    std::vector<float> v(static_cast<size_t>(seconds * kSampleRate), 0.0f);
    for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<float>(peak * std::sin(2 * std::numbers::pi * 200 * static_cast<double>(i) / kSampleRate));
    return v;
  };
  auto peak_of = [](const std::vector<float>& v) {
    float p = 0;
    for (float x : v) p = std::max(p, std::fabs(x));
    return p;
  };
  const ClipConfig c;
  {
    const auto a = clip_at(0.01, 1.5);  // -40 dBFS, 0.3 s of it speech
    auto w = prepare_wake_clip(a, 4800, 9600, c);
    CHECK(w.conditioned);
    CHECK(w.gain_db == doctest::Approx(20.0));  // bounded: -40 -> -20, not -3
    CHECK(peak_of(w.samples) == doctest::Approx(0.1f).epsilon(0.02));
    CHECK(w.samples.size() == a.size());  // nothing cropped, nothing padded
    CHECK(w.speech_ms == doctest::Approx(300.0));
  }
  {
    const auto a = clip_at(0.1, 1.5);  // -20 dBFS: lifted to -3 dBFS
    auto w = prepare_wake_clip(a, 4800, 9600, c);
    CHECK(w.gain_db == doctest::Approx(17.0).epsilon(0.02));
  }
  {
    const auto a = clip_at(0.001, 1.5);  // -60 dBFS: room noise, never amplified
    auto w = prepare_wake_clip(a, 4800, 9600, c);
    CHECK_FALSE(w.conditioned);
    CHECK(peak_of(w.samples) == doctest::Approx(0.001f));
  }
  {
    CHECK_FALSE(prepare_wake_clip(clip_at(0.7, 1.5), 4800, 9600, c).conditioned);   // already loud
    ClipConfig no_long;
    no_long.boost_quiet_long = false;
    CHECK_FALSE(prepare_wake_clip(clip_at(0.01, 4.0), 4800, 48000, no_long).conditioned);  // 2.7 s of speech: a sentence, not a name
    CHECK_FALSE(prepare_wake_clip(clip_at(0.01, 1.5), 0, 0, c).conditioned);         // no speech span known
    ClipConfig off;
    off.enabled = false;
    CHECK_FALSE(prepare_wake_clip(clip_at(0.01, 1.5), 4800, 9600, off).conditioned);
  }
}

TEST_CASE("clip: a QUIET long clip is lifted too (speech at -60 dBFS RMS gave an empty transcript); loud, noise-level and disabled clips are not") {
  using max::audio::ClipConfig;
  using max::audio::prepare_wake_clip;
  auto clip_at = [](double peak, double seconds) {
    std::vector<float> v(static_cast<size_t>(seconds * kSampleRate), 0.0f);
    for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<float>(peak * std::sin(2 * std::numbers::pi * 200 * static_cast<double>(i) / kSampleRate));
    return v;
  };
  const ClipConfig c;
  const auto quiet = clip_at(0.01, 6.0);  // -40 dBFS peak, 5 s of speech
  const auto w = prepare_wake_clip(quiet, 4800, 85000, c);
  CHECK(w.conditioned);
  CHECK(w.gain_db == doctest::Approx(20.0));  // bounded by condition_max_gain_db: -40 -> -20 (target -9 would need 31 dB)
  CHECK(w.samples.size() == quiet.size());
  CHECK_FALSE(prepare_wake_clip(clip_at(0.1, 6.0), 4800, 85000, c).conditioned);    // -20 dBFS: normal level, left alone
  CHECK_FALSE(prepare_wake_clip(clip_at(0.001, 6.0), 4800, 85000, c).conditioned);  // -60 dBFS: noise
  ClipConfig off;
  off.boost_quiet_long = false;
  CHECK_FALSE(prepare_wake_clip(quiet, 4800, 85000, off).conditioned);
  const auto cfg = ClipConfig::from_config(nlohmann::json{{"wake", {{"condition_quiet_clips", false}}}});
  CHECK_FALSE(cfg.boost_quiet_long);
  CHECK(ClipConfig::from_config(nlohmann::json::object()).boost_quiet_long);
}

TEST_CASE("segmenter: chunked mode cuts a never-ending voice every max_s with an overlap; off by default and when set to 0") {
  SegmenterConfig c;
  {
    Segmenter seg(energy_vad, c);
    auto out = run(seg, frames_of(0.3, 12.0));  // 12 s of voice without a pause: one blob (the 20 s maximum is not reached)
    CHECK(out.empty());
  }
  {
    Segmenter seg(energy_vad, c);
    seg.set_chunking(4.0, 1000.0);
    auto out = run(seg, frames_of(0.3, 12.0));
    REQUIRE(out.size() >= 3);
    for (const auto& u : out) CHECK(static_cast<double>(u.size()) / kSampleRate <= 4.05);
    CHECK(static_cast<double>(out[0].size()) / kSampleRate > 3.9);
    // the second chunk starts with the last second of the first (the overlap): 4 s chunks advance by 3 s, so 12 s give 3 chunks
    CHECK(out.size() <= 4);
  }
  {
    Segmenter seg(energy_vad, c);
    seg.set_chunking(4.0, 1000.0);
    seg.set_chunking(0.0, 0.0);
    CHECK(run(seg, frames_of(0.3, 12.0)).empty());
  }
  {
    // a pause still closes an utterance in chunked mode, and the next one starts clean
    Segmenter seg(energy_vad, c);
    seg.set_chunking(4.0, 1000.0);
    auto out = run(seg, cat({frames_of(0.3, 1.0), frames_of(0, 1.0), frames_of(0.3, 1.0), frames_of(0, 1.0)}));
    CHECK(out.size() == 2);
  }
}

TEST_CASE("lift: a quiet signal is lifted slowly to a normal level; loud and noise-level signals keep gain 1; disabled does nothing") {
  using max::audio::LiftConfig;
  using max::audio::QuietLift;
  auto run_lift = [](QuietLift& l, double peak, int frames) {
    std::vector<float> f(512);
    for (int k = 0; k < frames; ++k) {
      for (size_t i = 0; i < f.size(); ++i) f[i] = static_cast<float>(peak * std::sin(2 * std::numbers::pi * 300 * static_cast<double>(i + static_cast<size_t>(k) * 512) / kSampleRate));
      l.process(f.data(), f.size());
    }
    float p = 0;
    for (float v : f) p = std::max(p, std::fabs(v));
    return p;
  };
  {
    QuietLift l;
    const float after = run_lift(l, 0.01, 1500);  // -40 dBFS peak for 48 s
    CHECK(l.gain_db() == doctest::Approx(20.0).epsilon(0.1));  // -40 -> -20 dBFS
    CHECK(after == doctest::Approx(0.1f).epsilon(0.15));
  }
  {
    QuietLift l;
    CHECK(run_lift(l, 0.001, 600) == doctest::Approx(0.001f).epsilon(0.02));  // -60 dBFS: noise floor, untouched
    CHECK(l.gain_db() < 0.01);
    QuietLift loud;
    CHECK(run_lift(loud, 0.3, 600) == doctest::Approx(0.3f).epsilon(0.02));  // -10 dBFS: normal
    CHECK(loud.gain_db() < 0.01);
  }
  {
    QuietLift l;
    run_lift(l, 0.01, 1500);
    run_lift(l, 0.3, 20);  // a loud sound arrives: the gain falls within a fifth of a second
    CHECK(l.gain_db() < 2.0);
  }
  {
    LiftConfig off;
    off.enabled = false;
    QuietLift l(off);
    CHECK(run_lift(l, 0.01, 600) == doctest::Approx(0.01f).epsilon(0.02));
    CHECK_FALSE(LiftConfig::from_config(nlohmann::json{{"audio", {{"mic_lift", false}}}}).enabled);
    CHECK(LiftConfig::from_config(nlohmann::json{{"audio", {{"mic_lift_max_db", 12}}}}).max_gain_db == doctest::Approx(12.0));
    CHECK(LiftConfig::from_config(nlohmann::json::object()).enabled);
  }
  {
    // a quiet call at -54 dBFS (a far, soft voice) is lifted since the floor went from -50 to -58; the old floor leaves it alone
    QuietLift l;
    run_lift(l, 0.002, 1500);  // -54 dBFS peak for 48 s
    CHECK(l.gain_db() > 15.0);
    LiftConfig old;
    old.floor_db = -50.0;
    QuietLift o(old);
    run_lift(o, 0.002, 1500);
    CHECK(o.gain_db() < 0.01);
    const auto c = LiftConfig::from_config(nlohmann::json{{"audio", {{"mic_lift_floor_db", -62}, {"mic_lift_engage_db", -36}}}});
    CHECK(c.floor_db == doctest::Approx(-62.0));
    CHECK(c.engage_db == doctest::Approx(-36.0));
    CHECK(LiftConfig().floor_db == doctest::Approx(-58.0));
  }
}
