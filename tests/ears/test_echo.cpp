// Speaker echo: config parsing, the gate's DSP on synthetic signals (no devices), and the fallbacks when the loopback or the
// system echo cancellation is not there.
#include <doctest/doctest.h>

#include <cmath>
#include <cstdint>
#include <vector>

#include "ears/echo.hpp"
#include "core/util.hpp"
#include "ears/mic.hpp"

using namespace max;
using namespace max::ears;

namespace {

constexpr size_t kR = 16000;
constexpr size_t kF = 512;  // one microphone frame (32 ms)

/// Deterministic white noise in [-1, 1).
std::vector<float> noise(size_t n, uint32_t seed) {
  std::vector<float> out(n);
  uint32_t s = seed;
  for (size_t i = 0; i < n; ++i) {
    s = s * 1664525u + 1013904223u;
    out[i] = static_cast<float>(static_cast<double>(s >> 8) / 8388608.0 - 1.0);
  }
  return out;
}

struct Scene {
  std::vector<float> ref, mic, owner;  // 16 kHz; `mic` = echo + owner
  size_t frames() const { return mic.size() / kF; }
  double end_ts(size_t frame) const { return static_cast<double>(frame * kF + kF - 1) / kR; }
};

/// Speaker on from 1 s on (noise, amplitude 0.2).  The microphone hears the speaker 150 ms later at half the level,
/// plus, from 4 s on, an owner voice (independent noise, amplitude `owner_amp`).
Scene make_scene(double owner_amp, double seconds = 6.0) {
  Scene s;
  const size_t n = static_cast<size_t>(seconds * kR);
  s.ref.assign(n, 0.0f);
  s.owner.assign(n, 0.0f);
  s.mic.assign(n, 0.0f);
  const auto speaker = noise(n, 12345u);
  const auto voice = noise(n, 99991u);
  for (size_t i = 0; i < n; ++i) {
    const double t = static_cast<double>(i) / kR;
    if (t >= 1.0 && t < 6.0) s.ref[i] = 0.2f * speaker[i];  // the laptop keeps playing
    if (t >= 4.0 && t < 5.5) s.owner[i] = static_cast<float>(owner_amp) * voice[i];
  }
  const size_t delay = static_cast<size_t>(0.150 * kR);
  for (size_t i = 0; i < n; ++i) {
    const float echo = i >= delay ? 0.5f * s.ref[i - delay] : 0.0f;
    s.mic[i] = echo + s.owner[i];
  }
  return s;
}

/// Runs the model over the scene, frame by frame, the way the loopback thread and the mic thread would interleave.
/// Returns, per frame, whether the gate kept it.
std::vector<bool> run_gate(const Scene& sc, EchoGateModel& model) {
  std::vector<bool> kept;
  std::vector<float> frame(kF);
  for (size_t f = 0; f < sc.frames(); ++f) {
    const size_t at = f * kF;
    model.push_reference(sc.ref.data() + at, kF, sc.end_ts(f));
    std::copy(sc.mic.begin() + static_cast<std::ptrdiff_t>(at), sc.mic.begin() + static_cast<std::ptrdiff_t>(at + kF), frame.begin());
    kept.push_back(model.decide(frame.data(), kF, sc.end_ts(f)));
  }
  return kept;
}

double fraction(const std::vector<bool>& v, size_t from, size_t to, bool value) {
  size_t hit = 0;
  for (size_t i = from; i < to; ++i) hit += v[i] == value ? 1 : 0;
  return static_cast<double>(hit) / static_cast<double>(to - from);
}

size_t frame_at(double seconds) { return static_cast<size_t>(seconds * kR) / kF; }

}  // namespace

TEST_CASE("echo: modes parse case-insensitively; anything else is auto and flagged") {
  bool bad = true;
  CHECK(parse_echo_mode("auto", &bad) == EchoMode::Auto);
  CHECK_FALSE(bad);
  CHECK(parse_echo_mode("SYSTEM", &bad) == EchoMode::System);
  CHECK_FALSE(bad);
  CHECK(parse_echo_mode("Gate", &bad) == EchoMode::Gate);
  CHECK(parse_echo_mode("off", &bad) == EchoMode::Off);
  CHECK_FALSE(bad);
  CHECK(parse_echo_mode("loud", &bad) == EchoMode::Auto);
  CHECK(bad);
  CHECK(std::string(echo_mode_name(EchoMode::Gate)) == "gate");
}

TEST_CASE("echo: [audio] echo_margin_db is read, default 6 dB") {
  CHECK(EchoGateConfig::from_config(Json::object()).margin_db == doctest::Approx(6.0));
  Json cfg = {{"audio", {{"echo_margin_db", 9.0}}}};
  CHECK(EchoGateConfig::from_config(cfg).margin_db == doctest::Approx(9.0));
}

TEST_CASE("echo gate: the echo is silenced, the owner's louder voice passes, the delay and gain are found") {
  const Scene sc = make_scene(0.3);
  EchoGateModel model;
  const auto kept = run_gate(sc, model);
  // echo only (speaker on, owner silent), after the model has learned it
  CHECK(fraction(kept, frame_at(1.8), frame_at(3.8), false) >= 0.9);
  // owner over the echo, +9.5 dB above it
  CHECK(fraction(kept, frame_at(4.3), frame_at(5.4), true) >= 0.8);
  CHECK(model.learned());
  CHECK(model.delay_ms() == doctest::Approx(150.0).epsilon(0.1));
  CHECK(model.gain() == doctest::Approx(0.5).epsilon(0.2));
}

TEST_CASE("echo gate: an owner voice as loud as the echo is not enough (margin); a louder one is") {
  // owner at the echo's own level: about 0 dB above it, below the 6 dB margin
  const Scene quiet = make_scene(0.1);
  EchoGateModel m1;
  const auto k1 = run_gate(quiet, m1);
  CHECK(fraction(k1, frame_at(4.3), frame_at(5.4), true) < 0.5);
  // the same owner with the margin lowered to 0 dB passes
  EchoGateConfig loose;
  loose.margin_db = 0.0;
  EchoGateModel m2(loose);
  const auto k2 = run_gate(quiet, m2);
  CHECK(fraction(k2, frame_at(4.3), frame_at(5.4), true) >= 0.6);
}

TEST_CASE("echo gate: with the laptop silent every frame passes unchanged") {
  Scene sc = make_scene(0.3);
  std::fill(sc.ref.begin(), sc.ref.end(), 0.0f);
  std::fill(sc.mic.begin(), sc.mic.end(), 0.0f);
  for (size_t i = 0; i < sc.mic.size(); ++i) sc.mic[i] = sc.owner[i];  // owner only, no echo
  EchoGateModel model;
  const auto kept = run_gate(sc, model);
  CHECK(fraction(kept, 0, kept.size(), true) == doctest::Approx(1.0));
  CHECK_FALSE(model.learned());
}

TEST_CASE("echo gate: no reference at all (loopback unavailable) passes the microphone as it is") {
  EchoGateModel model;
  std::vector<float> frame(kF, 0.4f);
  for (int i = 0; i < 50; ++i) CHECK(model.decide(frame.data(), kF, 1.0 + i * 0.032));
  CHECK(model.muted() == 0);
}

TEST_CASE("echo gate: when the loopback is not running the gate is inert and the frame is untouched") {
  EchoGate gate;  // never started: no device, as when loopback is unavailable
  std::vector<float> frame(kF, 0.25f);
  CHECK_FALSE(gate.active());
  CHECK_FALSE(gate.apply(frame.data(), kF, 1.0));
  CHECK(frame[0] == doctest::Approx(0.25f));
  gate.feed_reference(frame.data(), kF, 1.0);  // accepted without a device
  CHECK_FALSE(gate.apply(frame.data(), kF, 1.03));
  CHECK(frame[7] == doctest::Approx(0.25f));
}

TEST_CASE("echo: with echo_cancel off the microphone has no gate; a file-fed microphone is never gated") {
  Json cfg = {{"audio", {{"echo_cancel", "gate"}}}};
  std::vector<FileSegment> segs;
  segs.push_back(FileSegment{0.0, std::vector<float>(kF, 0.3f)});
  auto mic = MicStream::from_config(cfg, std::make_unique<FileSource>(std::move(segs)));
  CHECK_FALSE(mic->echo_gate_active());
  CHECK(mic->echo_status().find("gate off") != std::string::npos);

  mic->configure_echo(EchoMode::Off);
  CHECK(mic->echo_status().find("off") != std::string::npos);
}

TEST_CASE("echo gate: media_db follows what the speakers play (loopback RMS), reads -120 when nothing plays or the packets stop") {
  EchoGate gate;
  CHECK(gate.media_db() < -100.0);  // nothing yet
  const double t0 = max::monotonic_seconds();
  std::vector<float> loud(1600), quiet(1600);  // 100 ms packets
  for (size_t i = 0; i < loud.size(); ++i) {
    loud[i] = 0.1f * static_cast<float>(std::sin(0.3 * static_cast<double>(i)));  // RMS 0.0707 = -23 dBFS
    quiet[i] = 0.0003f * static_cast<float>(std::sin(0.3 * static_cast<double>(i)));
  }
  double t = t0;
  for (int i = 0; i < 40; ++i) gate.feed_reference(loud.data(), loud.size(), t += 0.1);
  CHECK(gate.media_db() == doctest::Approx(-23.0).epsilon(0.1));
  // the music stops: the level follows it down (one second of memory; 10 s later it is far below the media threshold)
  for (int i = 0; i < 100; ++i) gate.feed_reference(quiet.data(), quiet.size(), t += 0.1);
  CHECK(gate.media_db() < -60.0);
  // no more packets at all: stale after 1.5 s
  EchoGate stale;
  stale.feed_reference(loud.data(), loud.size(), t0 - 5.0);
  CHECK(stale.media_db() < -100.0);
  // the microphone stream without a loopback reports silence
  auto mic = MicStream::from_config(Json::object(), std::make_unique<FileSource>(std::vector<FileSegment>{}));
  CHECK(mic->media_db() < -100.0);
}
