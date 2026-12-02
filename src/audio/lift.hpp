// maxaudio: a slow automatic gain for a QUIET microphone signal.  A far, quiet owner or a laptop whose microphone path attenuates everything
// (the wake log shows speech at -60 dBFS RMS with an empty transcript) leaves both the keyword spotter and Moonshine with nothing to read.
// This lifts such a signal toward a normal level; a normal or loud signal is never touched (gain 1), and noise-level sound is left alone.
//
//  * the signal's recent peak (fast attack, decay_s release) decides: peak below floor_db = noise, no gain; peak above engage_db = loud
//    enough, no gain; in between the gain is target_db - peak, at most max_gain_db;
//  * the gain falls fast (a louder sound arrives) and rises slowly (about 10 s), so a pause does not pump the noise floor up.
//
// Measured on the echo bench (tools\echo_bench.ps1, microphone made 24-36 dB quieter): wake hits at 0 dB SNR 15% -> 56%.  Header only.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>

#include <nlohmann/json.hpp>

namespace max::audio {

struct LiftConfig {
  bool enabled = true;         // [audio] mic_lift
  double target_db = -20.0;    // peak level a lifted signal is brought to
  double max_gain_db = 24.0;   // [audio] mic_lift_max_db
  double floor_db = -58.0;     // a peak below this is noise: never lifted ([audio] mic_lift_floor_db; was -50: quiet-room hits at a -54 dBFS peak 0 -> 22 %)
  double engage_db = -32.0;    // a peak above this is loud enough: never lifted
  double decay_s = 8.0;        // release of the peak tracker

  static LiftConfig from_config(const nlohmann::json& cfg) {
    LiftConfig c;
    if (cfg.is_object() && cfg.contains("audio") && cfg["audio"].is_object()) {
      const auto& a = cfg["audio"];
      c.enabled = a.value("mic_lift", c.enabled);
      c.max_gain_db = a.value("mic_lift_max_db", c.max_gain_db);
      c.floor_db = a.value("mic_lift_floor_db", c.floor_db);
      c.engage_db = a.value("mic_lift_engage_db", c.engage_db);
    }
    return c;
  }
};

class QuietLift {
 public:
  explicit QuietLift(LiftConfig c = {}) : cfg_(c), decay_(std::exp(-0.032 / std::max(0.1, c.decay_s))) {}

  /// One frame (any length; the tracker assumes 32 ms), in place.
  void process(float* x, size_t n) {
    if (!cfg_.enabled || n == 0) return;
    float pk = 0;
    for (size_t i = 0; i < n; ++i) pk = std::max(pk, std::fabs(x[i]));
    env_ = pk > env_ ? 0.5 * env_ + 0.5 * static_cast<double>(pk) : env_ * decay_;
    const double floor = db(cfg_.floor_db), engage = db(cfg_.engage_db);
    const double want = env_ > floor && env_ < engage ? std::clamp(db(cfg_.target_db) / env_, 1.0, db(cfg_.max_gain_db)) : 1.0;
    gain_ += (want < gain_ ? 0.3 : 0.003) * (want - gain_);
    if (gain_ <= 1.001) return;
    const float g = static_cast<float>(gain_);
    for (size_t i = 0; i < n; ++i) x[i] = std::clamp(x[i] * g, -1.0f, 1.0f);
  }
  double gain_db() const { return 20.0 * std::log10(gain_); }
  void reset() { env_ = 0, gain_ = 1.0; }

 private:
  static double db(double d) { return std::pow(10.0, d / 20.0); }
  LiftConfig cfg_;
  double decay_;
  double env_ = 0, gain_ = 1.0;
};

}  // namespace max::audio
