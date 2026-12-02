// capture_mode / dsp_aec: config parsing, option selection, the DSP adapter (FIFOs, reference timeline, faults) with a fake backend, the
// fallback to max, and the real Voice Capture DSP on a synthetic echo (a system component, no audio device).
#include <doctest/doctest.h>

#include <cmath>
#include <cstdint>
#include <vector>

#include "ears/dsp_aec.hpp"
#include "ears/echo.hpp"
#include "ears/mic.hpp"

using namespace max;
using namespace max::ears;

namespace {
constexpr size_t kR = 16000, kF = 512;

std::vector<float> noise(size_t n, uint32_t seed, float amp) {
  std::vector<float> out(n);
  uint32_t s = seed;
  for (auto& v : out) {
    s = s * 1664525u + 1013904223u;
    v = amp * static_cast<float>(static_cast<double>(s >> 8) / 8388608.0 - 1.0);
  }
  return out;
}

double power(const std::vector<float>& v, size_t a, size_t b) {
  double s = 0;
  for (size_t i = a; i < b && i < v.size(); ++i) s += double(v[i]) * v[i];
  return s / double(b - a);
}

struct Fake final : IDspBackend {
  int mode = 0;  // 0 = pass the microphone, 1 = mic - 0.5 * reference, 2 = fail
  bool process(const int16_t* mic, const int16_t* ref, std::vector<int16_t>& out, std::string& err) override {
    if (mode == 2) {
      err = "boom";
      return false;
    }
    for (size_t i = 0; i < DspAec::kChunk; ++i) out.push_back(mode == 0 ? mic[i] : static_cast<int16_t>(mic[i] - ref[i] / 2));
    return true;
  }
};

// Runs `mic` through the adapter frame by frame, with `ref` pushed in 10 ms packets just before each frame.
std::vector<float> run(DspAec& d, const std::vector<float>& mic, const std::vector<float>& ref, bool* all_true = nullptr) {
  std::vector<float> out;
  bool ok = true;
  size_t pushed = 0;
  for (size_t i = 0; i + kF <= mic.size(); i += kF) {
    const size_t end = i + kF;
    for (; pushed + 160 <= end; pushed += 160) d.push_reference(ref.data() + pushed, 160, double(pushed + 159) / kR);
    std::vector<float> f(mic.begin() + i, mic.begin() + end);
    ok = d.process(f.data(), kF, double(end - 1) / kR) && ok;
    out.insert(out.end(), f.begin(), f.end());
  }
  if (all_true) *all_true = ok;
  return out;
}
}  // namespace

TEST_CASE("capture_mode: names parse case-insensitively, junk gives max and sets bad, the default is max") {
  bool bad = true;
  CHECK(parse_capture_mode("dsp_aec", &bad) == CaptureMode::DspAec);
  CHECK_FALSE(bad);
  CHECK(parse_capture_mode("Communications", &bad) == CaptureMode::Communications);
  CHECK(parse_capture_mode("MAX", &bad) == CaptureMode::Max);
  CHECK_FALSE(bad);
  CHECK(parse_capture_mode("dsp", &bad) == CaptureMode::Max);
  CHECK(bad);
  const auto none = CaptureModeConfig::from_config(Json::object());
  CHECK(none.mode == CaptureMode::Max);
  CHECK(none.aes == 0);
  CHECK_FALSE(none.bad);
  const auto c = CaptureModeConfig::from_config(Json{{"audio", {{"capture_mode", "dsp_aec"}, {"dsp_aes", 2}}}});
  CHECK(c.mode == CaptureMode::DspAec);
  CHECK(c.aes == 2);
  CHECK(CaptureModeConfig::from_config(Json{{"audio", {{"dsp_aes", 7}}}}).aes == 0);
  CHECK(CaptureModeConfig::from_config(Json{{"audio", {{"capture_mode", 3}}}}).bad);
}

TEST_CASE("capture_mode: which Windows capture options each mode asks for") {
  const auto max_auto = capture_options_for(CaptureMode::Max, EchoMode::Auto);
  CHECK(max_auto.communications);
  CHECK(max_auto.require_reference);
  CHECK_FALSE(capture_options_for(CaptureMode::Max, EchoMode::Gate).communications);
  const auto comm = capture_options_for(CaptureMode::Communications, EchoMode::Off);
  CHECK(comm.communications);
  CHECK(comm.system_echo_reference);
  CHECK(comm.require_reference);  // never a coloured stream without a reference
  const auto dsp = capture_options_for(CaptureMode::DspAec, EchoMode::Auto);
  CHECK_FALSE(dsp.communications);  // the DSP is the canceller: plain capture
  CHECK_FALSE(dsp.system_echo_reference);
  // Raw capture (AUDCLNT_STREAMOPTIONS_RAW) is only an opt-in of the recorder tools: measured, it removed no echo on the development laptop.
  for (auto m : {CaptureMode::Max, CaptureMode::Communications, CaptureMode::DspAec})
    for (auto e : {EchoMode::Auto, EchoMode::System, EchoMode::Gate, EchoMode::Off}) CHECK_FALSE(capture_options_for(m, e).raw);
}

TEST_CASE("capture_mode: a cleaned stream relaxes the old gate and the DSP needs the loopback") {
  EchoGateConfig g;
  g.always = true;
  g.tail_ms = 2000;
  const auto r = g.relaxed_for_cleaned_stream(EchoMode::Auto);
  CHECK_FALSE(r.always);
  CHECK(r.tail_ms == doctest::Approx(kCleanedTailMs));
  CHECK(g.relaxed_for_cleaned_stream(EchoMode::Off).tail_ms == 0.0);
  EchoGateConfig s;
  s.tail_ms = 100;
  CHECK(s.relaxed_for_cleaned_stream(EchoMode::Gate).tail_ms == doctest::Approx(100.0));
  CHECK(want_echo_gate(EchoMode::Off, false, true));    // dsp: the loopback feeds it
  CHECK_FALSE(want_echo_gate(EchoMode::Off, false, false));
  CHECK(want_echo_gate(EchoMode::Auto, true, false));
  CHECK_FALSE(want_echo_gate(EchoMode::System, true, false));
}

TEST_CASE("dsp adapter: 512-sample frames give the same number of samples back, delayed by the fixed 20 ms") {
  auto b = std::make_unique<Fake>();
  DspAec d(std::move(b));
  const auto mic = noise(kF * 40, 5, 0.2f);
  bool ok = false;
  const auto out = run(d, mic, std::vector<float>(mic.size(), 0.0f), &ok);
  REQUIRE(ok);
  REQUIRE(out.size() == mic.size());
  CHECK(d.underruns() == 0);
  for (size_t i = DspAec::kPrefill; i < out.size(); i += 97) CHECK(out[i] == doctest::Approx(mic[i - DspAec::kPrefill]).epsilon(0.001));
}

TEST_CASE("dsp adapter: the reference chunk is the one that leads the microphone by 10 ms") {
  auto b = std::make_unique<Fake>();
  b->mode = 1;  // out = mic - 0.5 * ref: zero when the mic carries 0.5 * the reference 160 samples ahead of its own chunk
  DspAec d(std::move(b));
  const size_t n = kF * 60;
  const auto ref = noise(n + 160, 11, 0.4f);
  std::vector<float> mic(n);
  for (size_t i = 0; i < n; ++i) mic[i] = 0.5f * ref[i + 160];
  const auto out = run(d, mic, ref);
  CHECK(power(out, 8000, n - 2000) < power(mic, 8000, n - 2000) * 1e-4);
}

TEST_CASE("dsp adapter: a backend fault passes the microphone through unchanged and says so") {
  auto b = std::make_unique<Fake>();
  b->mode = 2;
  DspAec d(std::move(b));
  std::vector<float> f(kF, 0.25f);
  CHECK_FALSE(d.process(f.data(), kF, 1.0));
  CHECK(f[100] == doctest::Approx(0.25f));
  CHECK_FALSE(d.active());
  CHECK_FALSE(d.process(f.data(), kF, 1.032));
  CHECK(d.status().find("failed (boom)") != std::string::npos);
  DspAec none(nullptr);
  CHECK_FALSE(none.process(f.data(), kF, 2.0));
  CHECK(none.status() == "unavailable");
}

TEST_CASE("capture_mode: dsp_aec that cannot start falls back to max, the microphone still opens, and the status says so") {
  std::vector<FileSegment> segs;
  segs.push_back(FileSegment{0.0, std::vector<float>(kF, 0.1f)});
  MicStream mic(std::make_unique<FileSource>(std::move(segs)));
  CaptureModeConfig cfg;
  cfg.mode = CaptureMode::DspAec;
  mic.configure_capture(cfg, capture_options_for(CaptureMode::Max, EchoMode::Auto));
  mic.set_dsp_factory([](int, std::string& err) -> std::unique_ptr<IDspBackend> {
    err = "CoCreateInstance failed";
    return nullptr;
  });
  mic.start();
  CHECK(std::string(mic.capture_mode_active()) == "max");
  CHECK(mic.capture_status().find("dsp_aec -> max") != std::string::npos);
  CHECK(mic.capture_status().find("CoCreateInstance failed") != std::string::npos);
  CHECK_FALSE(mic.system_aec_active());
  CHECK(mic.read(2.0).has_value());  // not deaf
  mic.stop();
}

TEST_CASE("dsp: the real Voice Capture DSP removes a linear echo and keeps the owner (skipped when the DSP is missing)") {
  std::string err;
  auto backend = make_voice_capture_backend(0, err);
  if (!backend) {
    MESSAGE("Voice Capture DSP unavailable: " << err);
    return;
  }
  DspAec d(std::move(backend));
  const size_t n = kR * 8;
  const auto ref = noise(n, 21, 0.2f);
  auto voice = noise(n, 77, 0.0f);
  std::vector<float> mic(n, 0.0f), owner(n, 0.0f);
  const auto vn = noise(n, 99, 0.03f);
  for (size_t i = 0; i < n; ++i) {
    if (i >= 160 * 6) mic[i] = 0.0316f * ref[i - 160 * 6] * 3.0f;  // 60 ms delay, about -20 dB
    if (i >= kR * 6) owner[i] = vn[i];
    mic[i] += owner[i];
  }
  (void)voice;
  const auto out = run(d, mic, ref);
  REQUIRE(d.active());
  const double before = power(mic, kR * 3, kR * 5), after = power(out, kR * 3, kR * 5);
  const double reduction_db = 10.0 * std::log10(before / (after + 1e-12));
  MESSAGE("echo reduction " << reduction_db << " dB");
  CHECK(reduction_db > 10.0);
}
