// maxbargein: hear the owner start talking while Max is still speaking.  Port of maxbot/bargein.py with the same
// parameters, defaults and decision logic.
//
// * EchoReference keeps the exact PCM sent to the speakers on a 16 kHz timeline (monotonic seconds).
// * Two detectors share one decision (a VAD probability threshold plus a sustained run of frames):
//   - Level detector (Direct, Clean, and Learning until the echo model is ready): the owner is a frame whose energy is
//     `direct_margin_db` above the residual level of Max's own voice, measured over the first playback frames.  It needs
//     no echo model, so it works from the first frame of speech; with Windows' echo cancellation on the microphone it is
//     the only detector used.
//   - Echo-model detector (Ready): BargeInDetector learns per band how loud the speakers are at the microphone (echo gain)
//     and how late (delay) from Max's own speech, then flags a frame as "the owner" only when the microphone has clearly
//     more energy than the echo model predicts in several bands and a strict VAD agrees.
//   An echo model that cannot be learned falls back to the level detector; barge-in is only switched off for the session
//   after repeated empty triggers (see Ears).
// No frame ever leaves this module and nothing is logged except counts and decisions.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "core/config.hpp"

namespace max::bargein {

inline constexpr int kRate = 16000;
inline constexpr size_t kFrame = 512;
inline constexpr double kFrameS = static_cast<double>(kFrame) / kRate;
inline constexpr size_t kBands = 8;
using Bands = std::array<double, kBands>;

/// Mean-square energy of a 512-sample frame in each of the 8 speech bands (200 Hz .. 3.8 kHz).
Bands band_energies(const float* frame512);

/// Streaming resampler to 16 kHz (FIR low-pass, then linear interpolation): the one in bargein.py, kept as is so
/// the analysis matches the Python version (adequate for energy analysis; not for listening).
class RefResampler {
 public:
  explicit RefResampler(int src_rate);
  std::vector<float> process(const float* x, size_t n);
  int src_rate() const { return src_rate_; }

 private:
  int src_rate_;
  std::vector<float> taps_;  // empty = passthrough (source is already 16 kHz)
  std::vector<float> tail_;
  double pos_ = 0.0;
};

/// The audio sent to the speakers, laid out on a 16 kHz timeline in monotonic seconds.  `push` is called from the
/// playback path with each chunk just before it is queued for the output device (any thread).
class EchoReference {
 public:
  using Clock = std::function<double()>;
  explicit EchoReference(double keep_s = 8.0, Clock clock = {});
  EchoReference(const EchoReference&) = delete;
  EchoReference& operator=(const EchoReference&) = delete;

  /// int16 mono PCM at `rate` Hz; `now` = monotonic time the chunk was queued (default: the clock).
  void push(const int16_t* pcm, size_t n, int rate);
  void push(const int16_t* pcm, size_t n, int rate, double now);
  void push_float(const float* x, size_t n, int rate, double now);
  void reset();
  /// `n` samples starting at `t_start` into `out`; zeros where nothing was played.
  void window(double t_start, size_t n, float* out) const;
  std::vector<float> window(double t_start, size_t n) const;
  /// True if audio was queued anywhere in [t_a, t_b].
  bool playing_between(double t_a, double t_b) const;
  double end_time() const;

 private:
  Clock clock_;
  size_t keep_;
  mutable std::mutex mu_;
  std::vector<float> buf_;
  double t0_ = 0.0, end_ = 0.0;
  std::optional<RefResampler> resampler_;
  int rate_ = 0;
};

/// `[barge_in]` section of config.toml (`app.barge_in` switches the feature).
/// `[app] barge_in_sensitivity = "low" | "normal" | "high"` sets the defaults of the decision thresholds below; any key
/// given explicitly in `[barge_in]` overrides its preset.  "normal" is the tuned default.
struct BargeInConfig {
  bool enabled = true;
  std::string sensitivity = "normal";
  /// true (default): the level detector guards Learning, Clean, and any echo model that cannot be learned.  false: the
  /// echo model alone, with the Python version's decisions (used by the parity tests; [barge_in] level_fallback).
  bool level_fallback = true;
  double vad_threshold = 0.6;
  double min_speech_ms = 300.0;
  /// The sustained-speech time of the level detector on a plain microphone (no echo canceller in front of it): there is no echo to
  /// be fooled by, and a one-word "Stop." is only about 300 ms long.  Never longer than min_speech_ms.
  double plain_min_speech_ms = 192.0;
  double margin_db = 3.0;        // echo-model detector: owner energy above the predicted echo
  double band_fraction = 0.375;  // echo-model detector: share of the 8 bands that must be over
  double direct_margin_db = 6.0;  // level detector: owner energy above the residual level of Max's own voice
  double direct_warm_ms = 300.0;  // level detector: the residual is measured over the first this much of playback
  double preroll_ms = 300.0;
  double learn_s = 1.2;
  double gain_percentile = 80.0;
  double max_flag_fraction = 0.2;
  double inaudible_ratio = 4.0;
  double min_headroom_db = 6.0;
  int max_empty_triggers = 3;

  static BargeInConfig from_config(const Json& cfg);
};

struct BargeEvent {
  double onset_ts;  // mic time of the first frame of the sustained run
  double ts;        // mic time of the frame that completed it
};

enum class BargeState {
  Learning,  // echo model not learned yet: the level detector runs meanwhile, so barge-in is armed from the first frame
  Ready,     // echo modelled; the echo-model guard is active
  Direct,    // level detector: Windows' echo cancellation is active, or the echo could not be modelled
  Clean,     // speakers are inaudible at the mic (headphones): the level detector runs with the room's level as baseline
  Disabled,  // barge-in is off for the session (only after repeated empty triggers)
};
const char* to_string(BargeState s);

/// Speaker-to-mic delay from the cross-correlation of 8 ms energy envelopes, accumulated over the session.
class DelayTracker {
 public:
  explicit DelayTracker(const EchoReference* reference);
  void set_reference(const EchoReference* r) { reference_ = r; }
  void update(const float* mic, size_t n_samples, double t_start);
  double delay_s() const { return delay_s_; }
  double correlation() const { return correlation_; }
  double prominence() const { return prominence_; }

 private:
  const EchoReference* reference_;
  std::vector<double> num_, den_r_;
  double den_m_ = 0.0;
  double delay_s_ = 0.1, correlation_ = 0.0, prominence_ = 0.0;
};

class BargeInDetector {
 public:
  using VadFn = std::function<float(const float*)>;  // speech probability of one 512-sample frame
  using ResetFn = std::function<void()>;             // reset the VAD's streaming state (optional)

  BargeInDetector(BargeInConfig cfg, VadFn vad, EchoReference& reference, ResetFn reset_vad = {});

  /// Process one mic frame (512 samples @ 16 kHz) captured at `ts` (monotonic seconds, END of the frame).
  std::optional<BargeEvent> feed(const float* frame512, double ts);
  /// A new stretch of playback is about to start: clear transient state, keep what was learned.
  void begin();
  void set_reference(EchoReference& reference);
  void disable(const std::string& reason);
  /// Windows' echo cancellation is active on the microphone: Max's voice is already largely removed, so the level
  /// detector runs from the first frame of playback and the echo model is never learned.  Set once per session.
  void set_direct(bool on);
  bool direct() const { return direct_; }
  /// How much sustained speech (ms) the level detector wants before it fires; the monitor sets the plain-microphone value
  /// while the frames come without the echo canceller and the normal one otherwise.
  void set_min_speech_ms(double ms);
  /// Level detector: the residual level of Max's own playback (sum of band energies); 0 until measured.
  double baseline_level() const { return baseline_ready_ ? baseline_ : 0.0; }

  BargeState state() const { return state_; }
  double delay_s() const { return delay_.delay_s(); }
  double correlation() const { return delay_.correlation(); }
  const std::string& disabled_reason() const { return disabled_reason_; }
  const Bands& gain() const { return gain_; }
  const std::string& last_arm_note() const { return arm_note_; }
  /// The owner's usual speech level at the mic in dBFS (set by whoever hears the owner); nullopt = unknown.
  std::optional<double> owner_level_db;

 private:
  struct HistItem {
    double ts;
    std::array<float, kFrame> frame;
    double prob;
    bool playing;
  };
  void track_noise(const Bands& e, bool playing, double prob);
  std::optional<BargeEvent> feed_level(const Bands& e, double prob, bool playing, double ts);
  void enter_direct(BargeState s, const std::string& why);
  void fall_back(BargeState s, const std::string& why);
  Bands reference_energy(double t0) const;
  bool is_owner(const Bands& e, double prob, double t0, bool playing) const;
  void adapt(const Bands& e, double t0);
  void refine_delay(const float* frame, double ts);
  void refit_gain();
  std::optional<BargeEvent> check_fire();
  void calibrate();
  bool lock_delay();
  static std::array<double, kBands> ratio(const Bands& energy, const Bands& ref, const Bands* noise);
  void arm(BargeState s, const std::string& why);
  void reset_vad();

  BargeInConfig cfg_;
  VadFn vad_;
  ResetFn reset_vad_;
  const EchoReference* reference_;
  BargeState state_ = BargeState::Learning;
  DelayTracker delay_;
  Bands gain_{};
  Bands noise_{};
  double margin_;
  double direct_margin_;  // linear power ratio of direct_margin_db
  size_t need_;
  size_t window_max_, hist_max_, warm_max_;
  bool direct_ = false;
  bool warmed_ = false, baseline_ready_ = false;
  std::vector<double> warm_levels_;  // level detector: residual level of playback (sum of band energies)
  double baseline_ = 0.0;
  std::deque<std::pair<double, bool>> window_;
  std::deque<HistItem> hist_;
  std::deque<std::array<double, kBands>> ratios_;  // NaN where the reference was silent
  std::deque<std::pair<double, std::array<float, kFrame>>> recent_;
  int since_delay_ = 0, since_look_ = 0, playing_frames_ = 0, since_refine_ = 0;
  bool looked_once_ = false, noise_seeded_ = false;
  std::string disabled_reason_, arm_note_;
};

}  // namespace max::bargein
