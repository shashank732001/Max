// maxears: "is the owner talking?" on the echo canceller's residual.  The residual is the microphone minus the predicted echo
// of the speakers; what stays loud in it is the room's own sound, which for this purpose is the owner.
//
// Per 32 ms frame, in 8 speech bands: the residual energy is compared with what Max's own voice left in that band in the
// recent past (the 90th percentile of residual / reference energy over the last ~2 s of frames not judged to be the owner),
// plus a margin.  A frame counts when enough bands exceed that and the VAD hears speech in the residual; the owner is heard
// when 5 of the last 6 frames count (192 ms).  While the speakers are silent (Max is thinking between two sentences) the
// echo does not matter: a frame counts when its bands are above the room's ambient level and the VAD agrees, over a longer
// run.  Nothing is switched off for the session: the thresholds simply follow how well the echo is cancelled.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>

#include "bargein/bargein.hpp"
#include "core/config.hpp"

namespace max::ears {

struct NearEndConfig {
  double vad_threshold = 0.5;   // speech probability of the residual (speaker playing)
  double gap_vad = 0.6;         // ... while the speakers are silent
  double margin_db = 4.0;       // above the echo's recent level (see quantile)
  size_t min_bands = 3;         // of 8
  size_t need = 6;              // evidence frames (need - 2 of the last need + 2) while Max speaks
  size_t gap_need = 8;          // ... while he does not
  size_t window = 64;           // echo-only frames remembered per band (2 s)
  double quantile = 0.9;       // of their residual / reference ratio taken as the echo's normal level
  size_t min_learn = 16;        // frames before the echo thresholds are trusted
  double ref_active_ms = 3e-7;  // reference mean-square that counts as playing
  /// [app] barge_in_sensitivity presets; [barge_in] aec_margin_db and aec_min_ms (192 = 6 frames) override them.
  static NearEndConfig from_config(const Json& cfg);
};

class NearEndDetector {
 public:
  using VadFn = std::function<float(const float*)>;
  using ResetFn = std::function<void()>;
  NearEndDetector(NearEndConfig cfg, VadFn vad, ResetFn reset = {});

  struct Input {
    const float* residual = nullptr;  // 512 samples: the microphone minus the predicted echo
    const float* ref = nullptr;       // 512 samples: the reference as it should be heard now
    double ref_ms = 0;                // its mean-square
    double ref_recent_ms = 0;         // loudest reference mean-square over the last 0.7 s
    double ref_tail_ms = 0;           // loudest over the 256 ms before `ref` (its echo is still arriving)
    double echo_corr = 0;             // |correlation| of the residual with the predicted echo
    bool delay_known = true;          // the canceller has found the speaker-to-microphone delay
    uint32_t epoch = 0;               // a change drops what was learned about the echo
    double ts = 0;                    // END of the frame
  };
  std::optional<bargein::BargeEvent> feed(const Input& in);
  /// A new stretch of monitoring: forget the current run, keep what was learned about the echo.
  void begin();
  size_t learned_frames() const { return win_[0].size(); }
  /// Last frame: dB by which the strongest band was above its threshold (diagnostics).
  double last_excess_db() const { return last_excess_db_; }
  bool last_ref_on() const { return last_ref_on_; }
  struct Diag {
    size_t over = 0;
    double prob = 0;
    bool ref_on = false, learned = false, counted = false, settling = false;
  };
  const Diag& diag() const { return diag_; }

 private:
  NearEndConfig cfg_;
  VadFn vad_;
  ResetFn reset_;
  std::array<std::deque<double>, bargein::kBands> win_;      // residual / reference energy, echo-only frames
  std::array<std::deque<double>, bargein::kBands> win_abs_;  // residual energy, echo-only frames (for the echo's tail)
  bargein::Bands ambient_{};
  bool ambient_init_ = false;
  uint32_t epoch_ = 0;
  bool epoch_init_ = false;
  std::deque<std::pair<double, bool>> flags_;  // (frame ts, counted)
  double last_excess_db_ = 0;
  bool last_ref_on_ = false;
  Diag diag_;
};

}  // namespace max::ears
