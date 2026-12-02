// maxaudio: utterance segmentation, a port of wake.py Segmenter / SegmenterConfig (same state machine and defaults).
#pragma once
#include <deque>
#include <functional>
#include <optional>
#include <vector>

#include <nlohmann/json.hpp>

#include "audio/capture.hpp"

namespace max::audio {

struct SegmenterConfig {
  double threshold = 0.5;          // probability to count a frame as speech
  double neg_threshold = 0.35;     // probability below which a frame counts as silence
  int start_frames = 3;            // consecutive speech frames needed to open an utterance
  double silence_ms = 500.0;       // trailing silence that closes an utterance
  double short_silence_ms = 900.0; // utterance with little speech (just "Hey Max") waits this long (only while hold_short)
  double short_utterance_ms = 1000.0;
  double preroll_ms = 300.0;
  double max_utterance_s = 20.0;
  double min_speech_ms = 250.0;    // shorter bursts (clicks, coughs) are discarded
  // Idle profile: used only while waiting for the wake word (hold_short).  A lone, normally spoken "Max" is only 250-400 ms of
  // voiced sound and often peaks under the command threshold; the wake check can afford more bursts (a decode is ~0.2 s).
  double idle_threshold = 0.38;
  double idle_neg_threshold = 0.0; // 0 = idle_threshold - 0.15
  int idle_start_frames = 2;
  double idle_min_speech_ms = 96.0;
  // Idle in a quiet room (no speakers playing, see Segmenter::set_media): a gentler pair still.  0 = same as the idle pair; the neg default is quiet - 0.12.
  // Lowering the idle pair for everything cost wake hits while a film plays (more bursts of the film's voice), so only the quiet room gets it.
  double idle_quiet_threshold = 0.30;
  double idle_quiet_neg_threshold = 0.0;
  bool idle_count_neg = true;      // idle: every frame at or above idle_neg_threshold counts toward idle_min_speech_ms (a quiet "Max" peaks 0.29-0.37 and is a few frames long)

  /// The old behaviour (idle profile = command profile), for before/after measurements.
  void idle_like_command() {
    idle_threshold = threshold;
    idle_neg_threshold = neg_threshold;
    idle_start_frames = start_frames;
    idle_min_speech_ms = min_speech_ms;
    idle_count_neg = false;
    idle_quiet_threshold = idle_quiet_neg_threshold = 0;
  }

  /// From the config's [wake] section (vad_threshold, vad_neg_threshold, start_frames, silence_ms, ...).
  static SegmenterConfig from_config(const nlohmann::json& cfg);
};

/// What the segmenter saw of the utterance most recently returned or discarded (or snapshotted).
struct UtteranceStats {
  double duration_ms = 0;
  double speech_ms = 0;   // frames at or above the speech threshold
  double peak_db = -120;  // dBFS
  double rms_db = -120;
  float max_prob = 0;
  bool kept = false;
  size_t span_begin = 0, span_end = 0;  // samples: first frame .. end of the last frame at or above the speech threshold (0,0 = none)
};

/// Sound that never opened an utterance (VAD probability 0.2 or more, but no run long enough), since the last take.
struct UnopenedStats {
  size_t frames = 0;
  float max_prob = 0;
  double peak_db = -120;
};

class Segmenter {
 public:
  using VadFn = std::function<float(const float*)>;
  using ResetFn = std::function<void()>;
  Segmenter(VadFn vad, SegmenterConfig cfg = {}, ResetFn reset_vad = {});

  /// Feed one 512-sample frame.  Returns the utterance (pre-roll + speech + trailing silence) when one ends.
  std::optional<std::vector<float>> feed(const float* frame);
  void reset();
  bool speaking() const { return speaking_; }
  /// Speakers are playing (loud media): the idle profile uses idle_threshold instead of the gentler idle_quiet_threshold.
  void set_media(bool on) { media_ = on; }

  /// Early point (speculative thinking): `ms` of silence after speech, shorter than the closing silence; 0 = off.
  void set_early_ms(double ms);
  /// True once per pause: the open utterance has been silent for the early time but is not closed yet (and had real speech).
  /// Re-armed when speech resumes.  Call after feed() returned nothing.
  bool early_due();
  /// The audio of the open utterance so far (pre-roll + speech + the silence so far).  Also marks the point where the speech ended.
  std::vector<float> snapshot();
  /// Adaptive end of utterance: close the OPEN utterance after `ms` of trailing silence instead of the configured one (also while
  /// hold_short).  0 = back to the configured time.  Cleared when the utterance ends or the segmenter is reset.
  void set_close_ms(double ms);
  /// Chunked mode (loud media keeps the voice detector open for ever): an open utterance is cut after `max_s` seconds, and its last
  /// `carry_ms` open the next one, so a word on the cut is whole in one of the two.  max_s <= 0 = off (the configured maximum applies).
  void set_chunking(double max_s, double carry_ms);
  /// True if the utterance just returned had no speech after the last snapshot() (only silence since): a transcript of that
  /// snapshot is still the transcript of the whole utterance.  False when no snapshot was taken.
  bool last_unchanged_since_snapshot = false;

  bool hold_short = false;   // waiting for the wake phrase: short utterances wait longer before closing, and the idle VAD profile applies
  double last_silence_s = 0; // trailing silence of the utterance most recently returned (or discarded)
  std::optional<double> last_speech_db;  // level of the loudest half of its frames
  UtteranceStats last_stats;             // set by finish() and snapshot()
  uint64_t discarded() const { return discarded_; }  // bursts that opened an utterance but had too little speech
  /// The voice detector's probability for the last frame fed, and how many frames in a row (while no utterance is open) were below 0.2: the
  /// watchdog reads both (a long quiet stretch is when the detector and the keyword spotter can be refreshed without losing a word).
  float last_prob() const { return last_prob_; }
  size_t quiet_frames() const { return quiet_run_; }
  UnopenedStats take_unopened();

 private:
  double thr() const { return hold_short ? (media_ ? cfg_.idle_threshold : idle_quiet_thr_) : cfg_.threshold; }
  double neg() const { return hold_short ? (media_ ? idle_neg_ : idle_quiet_neg_) : cfg_.neg_threshold; }
  size_t start_n() const { return hold_short ? idle_start_frames_ : start_frames_; }
  size_t min_speech_n() const { return hold_short ? idle_min_speech_frames_ : min_speech_frames_; }
  size_t speech_count() const { return hold_short && cfg_.idle_count_neg ? counted_ : speech_frames_; }
  UtteranceStats stats_now(bool kept) const;

  std::optional<std::vector<float>> finish(bool carry = false);
  size_t frames_to_close() const;
  void reset_state();

  VadFn vad_;
  ResetFn reset_vad_;
  SegmenterConfig cfg_;
  size_t start_frames_, preroll_max_, silence_frames_, short_silence_frames_, short_speech_frames_, max_frames_,
      min_speech_frames_, idle_start_frames_ = 2, idle_min_speech_frames_ = 4;
  double idle_neg_ = 0.23, idle_quiet_thr_ = 0.38, idle_quiet_neg_ = 0.23;
  bool media_ = false;
  size_t chunk_frames_ = 0, carry_frames_ = 0;  // chunked mode; 0 = off
  std::vector<float> probs_;  // VAD probability of the frames of preroll_ / buffer_ (parallel to them)
  float run_max_prob_ = 0;    // highest probability of the candidate run / open utterance
  uint64_t discarded_ = 0;
  float last_prob_ = 0;
  size_t quiet_run_ = 0;
  UnopenedStats unopened_;
  std::deque<std::vector<float>> preroll_;
  std::vector<std::vector<float>> buffer_;
  bool speaking_ = false;
  size_t candidate_run_ = 0, silence_run_ = 0, speech_frames_ = 0, counted_ = 0;  // counted_: frames at or above neg() since the utterance opened
  size_t early_frames_ = 0;  // 0 = off
  size_t close_override_ = 0;  // frames; 0 = none
  size_t snap_speech_end_ = 0; // frames of buffer_ up to the last speech frame at snapshot(); 0 = no snapshot
  bool early_fired_ = false;
};

}  // namespace max::audio
