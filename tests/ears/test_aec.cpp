// The adaptive echo canceller and the near-end detector on synthetic scenes (no devices): a speech-like "Max" through a
// reverberant, slightly non-linear speaker-to-microphone path, with and without an owner talking over it.
#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <random>
#include <vector>

#include "ears/aec.hpp"
#include "ears/near_end.hpp"

using namespace max;
using namespace max::ears;

namespace {

constexpr size_t kR = 16000;
constexpr size_t kF = 512;

/// A deterministic speech-like signal: a voiced source (f0 with vibrato, 30 harmonics) shaped by three formants and chopped into
/// "syllables" of 150-300 ms with short gaps.  `level_rms` is the RMS over the talking parts.
std::vector<float> speechlike(size_t n, uint32_t seed, double f0, double level_rms, double talk_from_s = 0.0, double talk_to_s = 1e9,
                              bool sentences = true) {
  std::mt19937 rng(seed);
  std::uniform_real_distribution<double> u(0.0, 1.0);
  std::vector<float> x(n, 0.0f);
  const double formants[3][2] = {{600.0 + 200.0 * u(rng), 120.0}, {1400.0 + 400.0 * u(rng), 150.0}, {2500.0 + 300.0 * u(rng), 200.0}};
  double phase = 0.0;
  size_t i = 0;
  double energy = 0.0;
  size_t counted = 0;
  while (i < n) {
    const size_t syl = static_cast<size_t>((0.15 + 0.15 * u(rng)) * kR);
    const bool gap_after = sentences && u(rng) < 0.25;
    const size_t gap = gap_after ? static_cast<size_t>((0.15 + 0.3 * u(rng)) * kR) : static_cast<size_t>(0.02 * kR);
    const double fs = f0 * (0.85 + 0.3 * u(rng));
    for (size_t k = 0; k < syl && i + k < n; ++k) {
      const double t = static_cast<double>(i + k) / kR;
      if (t < talk_from_s || t >= talk_to_s) continue;
      const double env = std::sin(3.14159265 * static_cast<double>(k) / static_cast<double>(syl));
      const double f = fs * (1.0 + 0.02 * std::sin(2.0 * 3.14159265 * 5.0 * t));
      phase += 2.0 * 3.14159265 * f / kR;
      double v = 0.0;
      for (int h = 1; h <= 30; ++h) {
        const double fh = f * h;
        if (fh > 4500) break;
        double g = 0.0;
        for (const auto& fm : formants) g += std::exp(-0.5 * std::pow((fh - fm[0]) / fm[1], 2.0));
        v += g / h * std::sin(phase * h);
      }
      x[i + k] = static_cast<float>(env * v);
      energy += static_cast<double>(x[i + k]) * x[i + k];
      ++counted;
    }
    i += syl + gap;
  }
  const double rms = counted ? std::sqrt(energy / static_cast<double>(counted)) : 1.0;
  const double g = rms > 0 ? level_rms / rms : 0.0;
  for (auto& v : x) v = static_cast<float>(v * g);
  return x;
}

double rms_db(const float* x, size_t n) {
  double e = 0;
  for (size_t i = 0; i < n; ++i) e += static_cast<double>(x[i]) * x[i];
  return 10.0 * std::log10(e / static_cast<double>(std::max<size_t>(1, n)) + 1e-14);
}

struct Scene {
  std::vector<float> ref, echo, owner, mic;
  size_t frames() const { return mic.size() / kF; }
};

/// The speaker-to-microphone path: 100 ms bulk delay, early reflections, a mild saturation; plus microphone noise.
Scene make_scene(double seconds, double owner_rel_db, double owner_from_s, double ref_from_s = 0.5, double ref_to_s = 1e9, uint32_t seed = 7) {
  Scene s;
  const size_t n = static_cast<size_t>(seconds * kR);
  s.ref = speechlike(n, seed, 125.0, 0.08, ref_from_s, ref_to_s);
  s.echo.assign(n, 0.0f);
  s.owner.assign(n, 0.0f);
  s.mic.assign(n, 0.0f);
  const struct {
    double ms, g;
  } taps[] = {{100, 0.5}, {112, 0.25}, {131, -0.18}, {160, 0.12}, {203, 0.07}};
  for (size_t i = 0; i < n; ++i) {
    double e = 0.0;
    for (const auto& t : taps) {
      const size_t d = static_cast<size_t>(t.ms * kR / 1000.0);
      if (i >= d) e += t.g * s.ref[i - d];
    }
    s.echo[i] = static_cast<float>(std::tanh(3.0 * e) / 3.0);  // loudspeaker saturation
  }
  const double echo_db = rms_db(s.echo.data() + static_cast<size_t>(ref_from_s * kR) + kR, static_cast<size_t>(kR));
  const double owner_db = echo_db + owner_rel_db;
  const auto voice = speechlike(n, seed + 100, 190.0, std::pow(10.0, owner_db / 20.0), owner_from_s, owner_from_s + 3.0, false);
  std::mt19937 rng(99);
  std::normal_distribution<float> noise(0.0f, 0.0006f);
  for (size_t i = 0; i < n; ++i) {
    s.owner[i] = voice[i];
    s.mic[i] = s.echo[i] + voice[i] + noise(rng);
  }
  return s;
}

struct Run {
  std::vector<double> fire_times;  // frame end of each event
  double erle_db = 0, delay_ms = 0;
  std::vector<float> residual;
};

/// Feeds the scene frame by frame; the loopback arrives in 10 ms chunks stamped with a little jitter.
Run run_scene(const Scene& s, EchoCanceller& aec, NearEndDetector& det, double t0 = 100.0) {
  Run r;
  std::mt19937 rng(5);
  std::uniform_real_distribution<double> jitter(-0.004, 0.004);
  size_t rp = 0;
  const size_t chunk = 160;
  for (size_t k = 0; k < s.frames(); ++k) {
    const double ts = t0 + static_cast<double>((k + 1) * kF) / kR;
    while (rp + chunk <= s.ref.size() && t0 + static_cast<double>(rp + chunk) / kR <= ts) {
      aec.push_reference(s.ref.data() + rp, chunk, t0 + static_cast<double>(rp + chunk) / kR + jitter(rng));
      rp += chunk;
    }
    auto out = std::make_unique<EchoCanceller::Out>();
    aec.process(s.mic.data() + k * kF, ts, *out);
    r.residual.insert(r.residual.end(), out->residual, out->residual + kF);
    NearEndDetector::Input in;
    in.residual = out->residual;
    in.ref = out->ref;
    in.ref_ms = out->ref_ms;
    in.ref_recent_ms = out->ref_recent_ms;
    in.ref_tail_ms = out->ref_tail_ms;
    in.echo_corr = out->echo_corr;
    in.delay_known = out->delay_known;
    in.epoch = out->epoch;
    in.ts = ts;
    const auto ev = det.feed(in);
    if (ev) r.fire_times.push_back(ts - t0);
  }
  r.erle_db = aec.erle_db();
  r.delay_ms = aec.delay_ms();
  return r;
}

NearEndDetector make_detector() {
  NearEndConfig cfg;
  return NearEndDetector(cfg, [](const float* f) { return rms_db(f, kF) > -58.0 ? 0.9f : 0.05f; });
}

}  // namespace

TEST_CASE("aec: the FFT inverts itself") {
  Fft f(512);
  std::vector<std::complex<double>> a(512);
  for (size_t i = 0; i < 512; ++i) a[i] = {std::sin(0.1 * static_cast<double>(i)), 0.0};
  auto b = a;
  f.forward(b.data());
  f.inverse(b.data());
  for (size_t i = 0; i < 512; ++i) CHECK(std::abs(a[i] - b[i]) < 1e-9);
}

TEST_CASE("aec: the delay is found and the echo of a speech-like voice is cancelled") {
  const Scene s = make_scene(9.0, -100.0, 100.0);  // no owner
  EchoCanceller aec;
  auto det = make_detector();
  const Run r = run_scene(s, aec, det);
  std::printf("  [aec] delay %.1f ms, ERLE %.1f dB\n", r.delay_ms, r.erle_db);
  CHECK(std::abs(r.delay_ms - 100.0) < 8.0);
  CHECK(r.erle_db > 12.0);
  // The residual of the last 3 s against the microphone there.
  const size_t a = 6 * kR, b = 9 * kR;
  const double mic_db = rms_db(s.mic.data() + a, b - a), res_db = rms_db(r.residual.data() + a, b - a);
  std::printf("  [aec] mic %.1f dB -> residual %.1f dB (%.1f dB)\n", mic_db, res_db, mic_db - res_db);
  CHECK(mic_db - res_db > 12.0);
  for (double t : r.fire_times) std::printf("    false stop at %.2f s\n", t);
  CHECK(r.fire_times.empty());
}

TEST_CASE("aec: Max's own voice never stops him, over many sentences and a changed volume") {
  // 40 s of Max talking in sentences; the echo gets louder by 6 dB half way (the owner turned the volume up).
  Scene s = make_scene(40.0, -100.0, 100.0, 0.5, 1e9, 21);
  for (size_t i = 20 * kR; i < s.mic.size(); ++i) s.mic[i] += s.echo[i];
  EchoCanceller aec;
  auto det = make_detector();
  const Run r = run_scene(s, aec, det);
  std::printf("  [aec] 40 s of echo only: %zu false stops, ERLE %.1f dB\n", r.fire_times.size(), r.erle_db);
  for (double t : r.fire_times) std::printf("    false stop at %.2f s\n", t);
  CHECK(r.fire_times.empty());
}

TEST_CASE("aec: the owner talking over Max is heard at 0, -6 and -12 dB relative to the echo") {
  struct Case {
    double rel_db;
    bool must;
    double max_latency_s;
  };
  for (const Case c : {Case{0.0, true, 0.6}, Case{-6.0, true, 0.6}, Case{-12.0, true, 1.5}}) {
    int heard = 0, runs = 0;
    double worst = 0, sum = 0;
    for (uint32_t seed : {7u, 8u, 9u, 10u}) {
      const double onset = 6.0 + 0.37 * seed;
      const Scene s = make_scene(onset + 3.5, c.rel_db, onset, 0.5, 1e9, seed);
      EchoCanceller aec;
      auto det = make_detector();
      const Run r = run_scene(s, aec, det);
      ++runs;
      bool before = false;
      for (double t : r.fire_times) before = before || t < onset - 0.05;
      REQUIRE_FALSE(before);  // no false stop before the owner starts
      for (double t : r.fire_times)
        if (t >= onset) {
          ++heard;
          const double lat = t - onset;
          worst = std::max(worst, lat);
          sum += lat;
          break;
        }
    }
    std::printf("  [aec] owner %+.0f dB vs echo: heard %d/%d, mean latency %.0f ms, worst %.0f ms\n", c.rel_db, heard, runs,
                heard ? 1000.0 * sum / heard : 0.0, 1000.0 * worst);
    if (c.must) {
      CHECK(heard == runs);
      CHECK(worst <= c.max_latency_s);
    }
  }
}

TEST_CASE("aec: the owner talking while Max is between two sentences is heard") {
  // Max speaks 0.5-6 s, is silent after; the owner starts at 7.5 s.
  const Scene s = make_scene(11.0, -3.0, 7.5, 0.5, 6.0, 31);
  EchoCanceller aec;
  auto det = make_detector();
  const Run r = run_scene(s, aec, det);
  bool before = false, after = false;
  for (double t : r.fire_times) {
    before = before || t < 7.45;
    after = after || (t >= 7.5 && t < 8.3);
  }
  CHECK_FALSE(before);
  CHECK(after);
}

TEST_CASE("aec: sound the VAD does not call speech never stops Max") {
  Scene s = make_scene(14.0, -3.0, 10.0, 0.5, 1e9, 41);
  std::mt19937 rng(3);
  std::normal_distribution<float> n(0.0f, 0.05f);
  for (size_t i = 5 * kR; i < 6 * kR; ++i) s.mic[i] += n(rng);
  EchoCanceller aec;
  NearEndConfig cfg;
  NearEndDetector det(cfg, [](const float*) { return 0.0f; });  // a VAD that never hears speech
  CHECK(run_scene(s, aec, det).fire_times.empty());
}
