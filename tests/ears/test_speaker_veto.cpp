// The speaker-voice veto on synthetic signals: loopback speech heard in the microphone through a delayed, filtered, clipped path is vetoed; an
// independent voice over loopback media is not; a quiet loopback never vetoes.
#include <doctest/doctest.h>

#include <cmath>
#include <vector>

#include "ears/speaker_veto.hpp"

using namespace max::ears;

namespace {
constexpr size_t kR = 16000;

struct Rng {
  uint32_t s;
  double next() {  // [-1, 1)
    s = s * 1664525u + 1013904223u;
    return static_cast<double>(s >> 8) / 8388608.0 - 1.0;
  }
};

/// Speech-like: six formant-ish carriers whose amplitudes move at a syllable rate and drop to nothing between "words".
std::vector<float> voice(size_t n, uint32_t seed, double amp) {
  Rng r{seed};
  const double f[6] = {300, 700, 1200, 2000, 3100, 4500};
  std::vector<float> x(n, 0.0f);
  for (int b = 0; b < 6; ++b) {
    double env = 0, target = 0;
    for (size_t i = 0; i < n; ++i) {
      if (i % 1600 == 0) target = r.next() > -0.2 ? 0.2 + 0.8 * std::fabs(r.next()) : 0.0;
      env += 0.002 * (target - env);
      x[i] += static_cast<float>(amp * env * (std::sin(2 * 3.14159265358979 * f[b] * static_cast<double>(i) / kR) + 0.3 * r.next()) / 3.0);
    }
  }
  return x;
}

/// What the microphone hears of the speakers: delayed, high-passed, soft-clipped, then scaled.
std::vector<float> through_room(const std::vector<float>& ref, size_t delay, double gain) {
  std::vector<float> m(ref.size(), 0.0f);
  for (size_t i = delay + 1; i < ref.size(); ++i) {
    const double hp = ref[i - delay] - 0.9 * ref[i - delay - 1];
    m[i] = static_cast<float>(gain * std::tanh(4.0 * hp));
  }
  return m;
}

struct Case {
  std::vector<float> mic, ref;
};
/// 3 s of mic; the loopback window starts kVetoLeadS before it.  `owner` is mixed into the microphone only.
Case make(const std::vector<float>& media, const std::vector<float>& owner) {
  const size_t lead = static_cast<size_t>(kVetoLeadS * kR), nm = 3 * kR, tail = static_cast<size_t>(kVetoTailS * kR);
  Case c;
  c.ref.assign(media.begin(), media.begin() + static_cast<long>(lead + nm + tail));
  const auto heard = through_room(c.ref, 3000, 0.4);  // 187 ms
  c.mic.assign(heard.begin() + static_cast<long>(lead), heard.begin() + static_cast<long>(lead + nm));
  for (size_t i = 0; i < c.mic.size() && i < owner.size(); ++i) c.mic[i] += owner[i];
  return c;
}
VetoQuery query(const Case& c) {
  VetoQuery q;
  q.mic = c.mic.data();
  q.nm = c.mic.size();
  q.ref = c.ref.data();
  q.nr = c.ref.size();
  return q;
}
}  // namespace

TEST_CASE("speaker veto: loopback speech through a delayed, clipped path is vetoed by the envelope alone") {
  const auto c = make(voice(5 * kR, 11, 0.3), {});
  const VetoResult r = speaker_veto({}, query(c), {});
  CHECK(r.checked);
  CHECK(r.corr > 0.8);
  CHECK(r.lag_ms > 150.0);
  CHECK(r.lag_ms < 230.0);
  CHECK(r.veto);
  CHECK(std::string(r.why) == "envelope");
}

TEST_CASE("speaker veto: an independent owner voice over loopback media is not vetoed") {
  const auto media = voice(5 * kR, 11, 0.3);
  for (double owner_amp : {1.0, 0.5}) {  // 6 and 0 dB or more above the echo (under the echo the media dominates the microphone, nothing to separate)
    const auto c = make(media, voice(3 * kR, 99, owner_amp));
    const VetoResult r = speaker_veto({}, query(c), {});
    INFO("owner amp " << owner_amp << " corr " << r.corr);
    CHECK(r.checked);
    CHECK_FALSE(r.veto);
  }
}

TEST_CASE("speaker veto: a quiet loopback never vetoes and costs nothing") {
  std::vector<float> quiet = voice(5 * kR, 11, 1e-5);
  const auto c = make(quiet, voice(3 * kR, 99, 0.3));
  bool decoded = false;
  VetoHooks h;
  h.transcribe = [&](const float*, size_t) {
    decoded = true;
    return std::string("max");
  };
  const VetoResult r = speaker_veto({}, query(c), h);
  CHECK_FALSE(r.checked);
  CHECK_FALSE(r.veto);
  CHECK_FALSE(decoded);
}

TEST_CASE("speaker veto: disabled means never") {
  const auto c = make(voice(5 * kR, 11, 0.3), {});
  SpeakerVetoConfig cfg;
  cfg.enabled = false;
  CHECK_FALSE(speaker_veto(cfg, query(c), {}).veto);
}

TEST_CASE("speaker veto: the transcript decides when the envelope is only a partial match") {
  const auto media = voice(5 * kR, 11, 0.3);
  const auto c = make(media, voice(3 * kR, 99, 0.2));
  SpeakerVetoConfig cfg;
  cfg.corr = 0.999;  // the envelope alone never vetoes here
  cfg.assist = 0.05;
  VetoQuery q = query(c);
  VetoHooks h;
  h.transcribe = [](const float*, size_t) { return std::string("hey max open chrome"); };
  h.is_wake = [](const std::string& t) { return t.find("max") != std::string::npos; };
  q.wake_point = true;
  VetoResult r = speaker_veto(cfg, q, h);
  CHECK(r.text_tried);
  CHECK(r.veto);
  CHECK(std::string(r.why) == "transcript");
  h.is_wake = [](const std::string&) { return false; };
  CHECK_FALSE(speaker_veto(cfg, q, h).veto);
  q.wake_point = false;
  q.mic_text = "open chrome";
  CHECK(speaker_veto(cfg, q, h).veto);  // point B: the words of the microphone are in the loopback text
  q.mic_text = "what is the weather";
  CHECK_FALSE(speaker_veto(cfg, q, h).veto);
}

TEST_CASE("word_overlap and the loopback ring") {
  CHECK(word_overlap("Open Chrome, please", "he said open chrome please now") == doctest::Approx(1.0));
  CHECK(word_overlap("open chrome", "play some music") == doctest::Approx(0.0));
  CHECK(word_overlap("", "x") == 0.0);
  LoopbackRing ring(2.0);
  std::vector<float> out;
  CHECK_FALSE(ring.copy(0.0, 10, out));
  std::vector<float> ones(1600, 1.0f);
  ring.push(ones.data(), ones.size(), 10.1);  // 10.0 .. 10.1
  ring.push(ones.data(), ones.size(), 10.6);  // a gap 10.1 .. 10.5 of silence, then 10.5 .. 10.6
  REQUIRE(ring.copy(10.0, 1600, out));
  CHECK(out[10] == 1.0f);
  CHECK(out[1590] == 1.0f);
  REQUIRE(ring.copy(10.2, 800, out));
  CHECK(out[100] == 0.0f);
  REQUIRE(ring.copy(10.58, 800, out));
  CHECK(out[100] == 1.0f);
  CHECK(out[700] == 0.0f);  // past the last sample
}
