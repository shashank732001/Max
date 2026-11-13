// maxbargein: parity with the Python detector on fixtures made by tools\tts_gen_fixtures.py (no speakers or mic).
#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>

#include "audio/vad.hpp"
#include "bargein/bargein.hpp"
#include "testutil.hpp"

using namespace max::bargein;
namespace fs = std::filesystem;

namespace {

fs::path fixtures() { return maxtest::source_dir() / "tests" / "bargein" / "fixtures"; }

std::vector<int16_t> read_i16(const fs::path& p) {
  const auto b = maxtest::read_file(p);
  std::vector<int16_t> v(b.size() / 2);
  std::memcpy(v.data(), b.data(), v.size() * 2);
  return v;
}

struct Outcome {
  std::vector<std::pair<size_t, BargeEvent>> events;  // frame index, event
  BargeState state;
  double delay_s, correlation;
};

/// Feed one fixture trial through the C++ detector.  `vad_for_frame(i, frame)` supplies the speech probability.
template <class MakeVad>
Outcome run_trial(const max::Json& d, const max::Json& t, const std::vector<int16_t>& mic, const std::vector<int16_t>& play,
                  MakeVad make_vad, const BargeInConfig& cfg) {
  const double t0 = d["t0"].get<double>();
  const int prate = t["push_rate"].get<int>();
  const size_t poff = t["play"]["offset"].get<size_t>(), pcount = t["play"]["count"].get<size_t>();
  const double play_start = t["play_start_s"].get<double>();
  struct Push {
    size_t a, b;
    double when;
  };
  std::vector<Push> pushes;
  for (size_t k = 0;; ++k) {
    const size_t a = static_cast<size_t>(std::nearbyint(static_cast<double>(k) * 0.05 * prate));
    if (a >= pcount) break;
    const size_t b = std::min(static_cast<size_t>(std::nearbyint(static_cast<double>(k + 1) * 0.05 * prate)), pcount);
    pushes.push_back({a, b, t0 + play_start + static_cast<double>(a) / prate});
  }
  EchoReference ref;
  auto [vad, reset] = make_vad(t);
  BargeInDetector det(cfg, vad, ref, reset);
  Outcome out;
  const size_t moff = t["mic_offset"].get<size_t>();
  const size_t frames = t["mic_frames"].get<size_t>();
  size_t pi = 0;
  std::array<float, 512> f{};
  for (size_t i = 0; i < frames; ++i) {
    const double ts = t0 + static_cast<double>((i + 1) * 512) / 16000.0;
    while (pi < pushes.size() && pushes[pi].when <= ts) {
      ref.push(play.data() + poff + pushes[pi].a, pushes[pi].b - pushes[pi].a, prate, pushes[pi].when);
      ++pi;
    }
    for (size_t k = 0; k < 512; ++k) f[k] = static_cast<float>(mic[moff + i * 512 + k]) / 32768.0f;
    if (auto ev = det.feed(f.data(), ts)) out.events.emplace_back(i, *ev);
  }
  out.state = det.state();
  out.delay_s = det.delay_s();
  out.correlation = det.correlation();
  return out;
}

BargeInConfig fixture_config(const max::Json& d) {
  BargeInConfig c;
  const auto& j = d["config"];
  c.enabled = j["enabled"];
  c.vad_threshold = j["vad_threshold"];
  c.min_speech_ms = j["min_speech_ms"];
  c.margin_db = j["margin_db"];
  c.band_fraction = j["band_fraction"];
  c.preroll_ms = j["preroll_ms"];
  c.learn_s = j["learn_s"];
  c.gain_percentile = j["gain_percentile"];
  c.max_flag_fraction = j["max_flag_fraction"];
  c.inaudible_ratio = j["inaudible_ratio"];
  c.min_headroom_db = j["min_headroom_db"];
  c.max_empty_triggers = j["max_empty_triggers"];
  c.level_fallback = false;  // the Python decisions: the echo model alone (the level detector is a C++-only addition)
  return c;
}

struct Agreement {
  int trials = 0, same_decision = 0, same_state = 0, frame_within_tol = 0, with_events = 0;
  int max_frame_diff = 0;
  double max_delay_diff = 0;
};

Agreement compare_all(bool use_real_vad, int frame_tol, bool verbose) {
  const auto d = maxtest::load_json(fixtures() / "trials.json");
  const auto mic = read_i16(fixtures() / "mic.bin");
  const auto play = read_i16(fixtures() / "play.bin");
  const BargeInConfig cfg = fixture_config(d);
  std::unique_ptr<max::audio::SileroVad> silero;
  if (use_real_vad) silero = std::make_unique<max::audio::SileroVad>(max::audio::find_silero_model(max::audio::default_models_dir(max::widen(MAX_MODELS_DIR))));
  Agreement ag;
  for (const auto& t : d["trials"]) {
    std::vector<double> probs = t["vad"].get<std::vector<double>>();
    size_t call = 0;
    auto make_vad = [&](const max::Json&) {
      if (use_real_vad) {
        silero->reset();
        return std::make_pair(BargeInDetector::VadFn([&](const float* f) { return (*silero)(f); }),
                              BargeInDetector::ResetFn([&] { silero->reset(); }));
      }
      return std::make_pair(BargeInDetector::VadFn([&](const float*) { return static_cast<float>(probs.at(call++)); }),
                            BargeInDetector::ResetFn{});
    };
    const Outcome o = run_trial(d, t, mic, play, make_vad, cfg);
    ++ag.trials;
    const auto& py_events = t["events"];
    const bool py_fired = !py_events.empty();
    const bool cpp_fired = !o.events.empty();
    ag.same_decision += py_fired == cpp_fired;
    const std::string py_state = t["state"].get<std::string>();
    ag.same_state += py_state == to_string(o.state);
    ag.max_delay_diff = std::max(ag.max_delay_diff, std::abs(o.delay_s - t["delay_s"].get<double>()));
    int diff = -1;
    if (py_fired && cpp_fired) {
      ++ag.with_events;
      diff = std::abs(static_cast<int>(o.events[0].first) - py_events[0]["frame"].get<int>());
      ag.max_frame_diff = std::max(ag.max_frame_diff, diff);
      ag.frame_within_tol += diff <= frame_tol;
    }
    if (verbose)
      std::printf("  %-26s py %-8s %2zu ev  cpp %-8s %2zu ev  first-frame diff %d  delay diff %.1f ms\n", t["name"].get<std::string>().c_str(),
                  py_state.c_str(), py_events.size(), to_string(o.state), o.events.size(), diff,
                  1000.0 * std::abs(o.delay_s - t["delay_s"].get<double>()));
  }
  return ag;
}

}  // namespace

TEST_CASE("bargein: band energies match numpy's rfft version") {
  const auto fx = maxtest::load_json(fixtures() / "bands.json");
  const auto clip = read_i16(fixtures() / "max1_5s.bin");
  for (const auto& f : fx["frames"]) {
    const size_t start = f["start"].get<size_t>();
    std::array<float, 512> frame{};
    for (size_t i = 0; i < 512; ++i) frame[i] = static_cast<float>(clip[start + i]) / 32768.0f;
    const Bands b = band_energies(frame.data());
    for (size_t k = 0; k < kBands; ++k) {
      const double want = f["bands"][k].get<double>();
      CHECK(std::abs(b[k] - want) <= 1e-4 * want + 1e-12);
    }
  }
}

TEST_CASE("bargein: the 16 kHz resampler of the echo reference matches the Python one, chunk by chunk") {
  const auto cases = maxtest::load_json(fixtures() / "resampler.json");
  const auto pcm = read_i16(fixtures() / "resampler.bin");
  for (const auto& c : cases) {
    CAPTURE(c["rate"].get<int>());
    RefResampler rs(c["rate"].get<int>());
    const size_t off = c["in_offset"].get<size_t>(), count = c["in_count"].get<size_t>();
    const auto sizes = c["sizes"].get<std::vector<size_t>>();
    std::vector<float> out;
    size_t pos = 0, i = 0;
    while (pos < count) {
      const size_t n = std::min(sizes[i++ % sizes.size()], count - pos);
      std::vector<float> x(n);
      for (size_t k = 0; k < n; ++k) x[k] = static_cast<float>(pcm[off + pos + k]) / 32768.0f;
      const auto y = rs.process(x.data(), n);
      out.insert(out.end(), y.begin(), y.end());
      pos += n;
    }
    REQUIRE(out.size() == c["out_count"].get<size_t>());
    const size_t stride = c["stride"].get<size_t>();
    double worst = 0;
    for (size_t k = 0; k * stride < out.size(); ++k) worst = std::max(worst, std::abs(static_cast<double>(out[k * stride]) - c["out"][k].get<double>()));
    CHECK(worst < 2e-5);
  }
}

TEST_CASE("bargein: echo reference timeline (gaps, restarts, zero fill, trimming)") {
  EchoReference ref(1.0, [] { return 0.0; });  // keeps one second
  std::vector<int16_t> a(1600, 16384);          // 100 ms at 16 kHz, value 0.5
  CHECK_FALSE(ref.playing_between(0, 10));
  ref.push(a.data(), a.size(), 16000, 10.0);
  CHECK(ref.playing_between(10.0, 10.05));
  CHECK_FALSE(ref.playing_between(9.0, 9.9));
  CHECK_FALSE(ref.playing_between(10.2, 11.0));
  ref.push(a.data(), a.size(), 16000, 10.1);  // continues without a gap
  auto w = ref.window(10.0, 3200);
  CHECK(w[0] == doctest::Approx(0.5f));
  CHECK(w[3199] == doctest::Approx(0.5f));
  CHECK(ref.end_time() == doctest::Approx(10.2));
  ref.push(a.data(), a.size(), 16000, 10.4);  // 200 ms of silence in between
  auto g = ref.window(10.2, 4800);
  CHECK(g[0] == 0.0f);
  CHECK(g[3199] == 0.0f);
  CHECK(g[3201] == doctest::Approx(0.5f));
  CHECK(g[4799] == doctest::Approx(0.5f));
  CHECK(ref.window(9.0, 16)[0] == 0.0f);      // before anything was played
  ref.push(a.data(), a.size(), 16000, 20.0);  // after a long pause the timeline restarts
  CHECK(ref.window(10.0, 16)[0] == 0.0f);
  CHECK(ref.window(20.0, 16)[0] == doctest::Approx(0.5f));
  for (int i = 0; i < 20; ++i) ref.push(a.data(), a.size(), 16000, 20.1 + 0.1 * i);  // 2 s: older audio is trimmed
  CHECK(ref.window(20.0, 16)[0] == 0.0f);
  ref.reset();
  CHECK_FALSE(ref.playing_between(0, 100));
}

TEST_CASE("bargein: config defaults and overrides come from [barge_in] and app.barge_in") {
  BargeInConfig d = BargeInConfig::from_config(max::config_defaults());
  CHECK(d.enabled);
  CHECK(d.vad_threshold == 0.6);
  CHECK(d.min_speech_ms == 300.0);
  CHECK(d.margin_db == 3.0);
  CHECK(d.band_fraction == 0.375);
  CHECK(d.preroll_ms == 300.0);
  CHECK(d.learn_s == 1.2);
  CHECK(d.gain_percentile == 80.0);
  CHECK(d.max_flag_fraction == 0.2);
  CHECK(d.inaudible_ratio == 4.0);
  CHECK(d.min_headroom_db == 6.0);
  CHECK(d.max_empty_triggers == 3);
  max::Json j = max::deep_merge(max::config_defaults(), max::toml_to_json("[barge_in]\nmargin_db = 5\nmin_speech_ms = 250.0\n[app]\nbarge_in = false\n"));
  BargeInConfig c = BargeInConfig::from_config(j);
  CHECK_FALSE(c.enabled);
  CHECK(c.margin_db == 5.0);
  CHECK(c.min_speech_ms == 250.0);
  CHECK(c.learn_s == 1.2);
}

TEST_CASE("bargein: disable() stops all decisions") {
  EchoReference ref;
  BargeInDetector det(BargeInConfig{}, [](const float*) { return 1.0f; }, ref);
  std::array<float, 512> f{};
  f.fill(0.1f);
  det.disable("test");
  CHECK(det.state() == BargeState::Disabled);
  for (int i = 0; i < 100; ++i) CHECK_FALSE(det.feed(f.data(), 1.0 + i * kFrameS).has_value());
  CHECK(det.disabled_reason() == "test");
}

TEST_CASE("bargein parity: Python's decisions, fed Python's recorded VAD probabilities (the DSP alone)") {
  const Agreement ag = compare_all(false, 2, true);
  std::printf("PARITY (DSP, Python VAD probabilities): %d trials; same trigger/no-trigger %d/%d; same final state %d/%d; "
              "first trigger frame within 2 frames %d/%d (max diff %d frames); max delay diff %.1f ms\n",
              ag.trials, ag.same_decision, ag.trials, ag.same_state, ag.trials, ag.frame_within_tol, ag.with_events,
              ag.max_frame_diff, ag.max_delay_diff * 1000.0);
  CHECK(ag.trials >= 20);
  CHECK(ag.same_decision == ag.trials);
  CHECK(ag.same_state == ag.trials);
  CHECK(ag.frame_within_tol == ag.with_events);
  CHECK(ag.max_delay_diff <= 0.0081);
}

TEST_CASE("bargein parity: Python's decisions with the C++ Silero VAD end to end") {
  std::filesystem::path model;
  try {
    model = max::audio::find_silero_model(max::audio::default_models_dir(max::widen(MAX_MODELS_DIR)));
  } catch (const std::exception&) {
  }
  if (model.empty() || !fs::exists(model)) {
    MESSAGE("SKIPPED: Silero model not found (run tools/fetch_models.ps1 or set MAX_MODELS_DIR)");
    return;
  }
  const Agreement ag = compare_all(true, 3, true);
  std::printf("PARITY (end to end, C++ VAD): %d trials; same trigger/no-trigger %d/%d; same final state %d/%d; "
              "first trigger frame within 3 frames %d/%d (max diff %d frames); max delay diff %.1f ms\n",
              ag.trials, ag.same_decision, ag.trials, ag.same_state, ag.trials, ag.frame_within_tol, ag.with_events,
              ag.max_frame_diff, ag.max_delay_diff * 1000.0);
  CHECK(ag.same_decision == ag.trials);
  CHECK(ag.same_state == ag.trials);
  CHECK(ag.frame_within_tol == ag.with_events);
}

// ---------------------------------------------------------------- level detector (no echo model)

namespace {
// One 512-sample frame of deterministic pseudo-noise with peak `amp`.
std::array<float, kFrame> noise_frame(float amp, unsigned& seed) {
  std::array<float, kFrame> f{};
  for (auto& v : f) {
    seed = seed * 1664525u + 1013904223u;
    v = amp * (static_cast<float>(seed >> 8) / 8388608.0f - 1.0f);
  }
  return f;
}

// Max speaks (his output reaches the reference), then the microphone hears `mic_amp` per frame.  Returns the number of
// triggers.
int play_frames(BargeInDetector& det, EchoReference& ref, double& t, unsigned& seed, int frames, float mic_amp) {
  int fired = 0;
  for (int i = 0; i < frames; ++i) {
    const auto out = noise_frame(0.05f, seed);
    ref.push_float(out.data(), kFrame, kRate, t);
    const auto mic = noise_frame(mic_amp, seed);
    t += kFrameS;
    if (det.feed(mic.data(), t)) ++fired;
  }
  return fired;
}
}  // namespace

TEST_CASE("bargein level detector: a voice over the residual of Max's own speech fires; the residual alone does not") {
  EchoReference ref;
  float prob = 0.9f;  // the residual sounds like speech to the VAD too: only the level can tell them apart
  BargeInDetector det(BargeInConfig{}, [&](const float*) { return prob; }, ref);
  det.set_direct(true);  // Windows echo cancellation on the microphone
  CHECK(det.state() == BargeState::Direct);
  unsigned seed = 7;
  double t = 100.0;
  CHECK(play_frames(det, ref, t, seed, 40, 0.05f) == 0);  // residual only (about the level of the playback)
  CHECK(det.baseline_level() > 0.0);
  CHECK(play_frames(det, ref, t, seed, 30, 0.5f) >= 1);  // the owner, about 20 dB louder
  CHECK(det.state() == BargeState::Direct);
}

TEST_CASE("bargein level detector guards the first second before the echo model is learned (no blind start)") {
  EchoReference ref;
  float prob = 0.9f;
  BargeInDetector det(BargeInConfig{}, [&](const float*) { return prob; }, ref);
  CHECK(det.state() == BargeState::Learning);
  unsigned seed = 11;
  double t = 200.0;
  // Both bursts fit inside the 1.2 s learning window (38 playing frames), so the echo model has not been decided yet.
  CHECK(play_frames(det, ref, t, seed, 15, 0.05f) == 0);
  CHECK(play_frames(det, ref, t, seed, 20, 0.5f) >= 1);
  CHECK(det.state() == BargeState::Learning);
}

TEST_CASE("bargein: barge_in_sensitivity presets; explicit [barge_in] keys override the preset") {
  CHECK(BargeInConfig::from_config(max::config_defaults()).sensitivity == "normal");
  CHECK(BargeInConfig::from_config(max::config_defaults()).min_speech_ms == 300.0);
  max::Json j = max::deep_merge(max::config_defaults(), max::toml_to_json("[app]\nbarge_in_sensitivity = \"low\"\n"
                                                                          "[barge_in]\nvad_threshold = 0.65\n"));
  const BargeInConfig low = BargeInConfig::from_config(j);
  CHECK(low.sensitivity == "low");
  CHECK(low.min_speech_ms == 400.0);
  CHECK(low.direct_margin_db == 10.0);
  CHECK(low.vad_threshold == 0.65);
  j = max::deep_merge(max::config_defaults(), max::toml_to_json("[app]\nbarge_in_sensitivity = \"high\"\n"));
  const BargeInConfig high = BargeInConfig::from_config(j);
  CHECK(high.direct_margin_db == 4.0);
  CHECK(high.vad_threshold == 0.5);
  j = max::deep_merge(max::config_defaults(), max::toml_to_json("[app]\nbarge_in_sensitivity = \"loud\"\n"));
  CHECK(BargeInConfig::from_config(j).sensitivity == "normal");
}

TEST_CASE("bargein level detector: a short 'Stop.' (about 250 ms of speech) fires with the plain-microphone window and not with the normal one") {
  const BargeInConfig cfg = BargeInConfig::from_config(max::config_defaults());
  CHECK(cfg.min_speech_ms == 300.0);
  CHECK(cfg.plain_min_speech_ms == 192.0);
  for (int plain = 0; plain < 2; ++plain) {
    EchoReference ref;
    BargeInDetector det(cfg, [&](const float*) { return 0.9f; }, ref);
    det.set_direct(true);
    det.set_min_speech_ms(plain ? cfg.plain_min_speech_ms : cfg.min_speech_ms);
    unsigned seed = 21;
    double t = 300.0;
    CHECK(play_frames(det, ref, t, seed, 40, 0.05f) == 0);
    const int fired = play_frames(det, ref, t, seed, 8, 0.5f);  // 8 frames = 256 ms of the owner
    if (plain) CHECK(fired == 1);
    else CHECK(fired == 0);
  }
}
