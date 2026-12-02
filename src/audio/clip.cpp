#include "audio/clip.hpp"

#include <algorithm>
#include <cmath>

#include "audio/capture.hpp"

namespace max::audio {

ClipConfig ClipConfig::from_config(const nlohmann::json& cfg) {
  ClipConfig c;
  if (cfg.is_object() && cfg.contains("wake") && cfg["wake"].is_object()) {
    const auto& w = cfg["wake"];
    c.enabled = w.value("condition_short_clips", c.enabled);
    c.max_gain_db = w.value("condition_max_gain_db", c.max_gain_db);
    c.floor_db = w.value("condition_floor_db", c.floor_db);
    c.boost_quiet_long = w.value("condition_quiet_clips", c.boost_quiet_long);
  }
  return c;
}

WakeClip prepare_wake_clip(const std::vector<float>& utterance, size_t span_begin, size_t span_end, const ClipConfig& cfg) {
  WakeClip out;
  const size_t n = utterance.size();
  span_end = std::min(span_end, n);
  out.samples = utterance;
  if (span_begin >= span_end) return out;
  out.speech_ms = static_cast<double>(span_end - span_begin) * 1000.0 / kSampleRate;
  if (!cfg.enabled) return out;
  if (out.speech_ms > cfg.max_speech_ms) {
    if (!cfg.boost_quiet_long) return out;
    float pk = 0;
    for (float v : utterance) pk = std::max(pk, std::fabs(v));
    const double pdb = 20.0 * std::log10(static_cast<double>(pk) + 1e-9);
    if (pdb >= cfg.quiet_peak_db || pdb < cfg.floor_db) return out;
    const double gdb = std::clamp(cfg.quiet_target_peak_db - pdb, 0.0, cfg.max_gain_db);
    if (gdb > 0.1) {
      const float g = static_cast<float>(std::pow(10.0, gdb / 20.0));
      for (float& v : out.samples) v = std::clamp(v * g, -1.0f, 1.0f);
      out.gain_db = gdb;
      out.conditioned = true;
    }
    return out;
  }
  // The whole utterance is kept (its pre-roll and trailing room tone are the padding the decoder needs: cropping a lone "Max" and
  // padding it with digital silence measurably made Moonshine return nothing or hallucinate).  Only the level is lifted.
  float peak = 0;
  for (float v : utterance) peak = std::max(peak, std::fabs(v));
  const double peak_db = 20.0 * std::log10(static_cast<double>(peak) + 1e-9);
  double gain_db = 0;
  if (peak_db >= cfg.floor_db) gain_db = std::clamp(cfg.target_peak_db - peak_db, 0.0, cfg.max_gain_db);  // only ever boosts
  if (gain_db > 0.1) {
    const float g = static_cast<float>(std::pow(10.0, gain_db / 20.0));
    for (float& v : out.samples) v = std::clamp(v * g, -1.0f, 1.0f);
    out.gain_db = gain_db;
    out.conditioned = true;
  }
  return out;
}

}  // namespace max::audio
