// maxears: the idle watchdog.  While Max waits for his name, a few streaming parts keep state that only a restart used to clear
// (the owner's "Max sleeps and does not wake until I Stop and Start listening"): the voice detector's recurrent state, the keyword
// spotter's decoder, a mute / pause that nobody released, an open utterance that never ends.  This class holds only the decisions (pure
// logic on times the caller passes in, so tests can drive it with a fake clock); Ears applies them and writes each one to the log.
//
//   * RefreshStreams: the voice detector and keyword spotter are reset, after refresh_quiet_s of quiet audio (nothing lost: no speech is
//     open), or at the next utterance boundary after refresh_max_s even when the audio never goes quiet (media playing);
//   * EndSpeech: an utterance has been "open" for longer than speaking_cap_s of wall time (the segmenter's own cap counts frames, so a
//     stalled or throttled microphone could keep it open): force it closed;
//   * ResumeMic: the microphone has been paused for paused_max_s while Max waits for his name (a pause nobody resumed);
//   * FullReset: last resort, the same as Stop / Start listening: for dead_window_s the microphone heard sound (sound_frames frames above
//     sound_db) but the voice detector never saw anything at all, so it is presumed blind.  At most once per full_reset_gap_s.
#pragma once
#include <algorithm>
#include <cstddef>

namespace max::ears {

struct IdleWatchdogConfig {
  bool enabled = true;
  double refresh_quiet_s = 30.0;   // [wake] stream_refresh_s
  double refresh_max_s = 120.0;    // [wake] stream_refresh_max_s
  double speaking_cap_s = 25.0;    // longer than the segmenter's max_utterance_s (20 s) by a margin
  double paused_max_s = 90.0;
  double dead_window_s = 600.0;    // [wake] watchdog_dead_s
  size_t sound_frames = 100;       // frames (32 ms) of sound that make "the microphone hears something"
  double sound_db = -45.0;         // frame peak that counts as sound
  double full_reset_gap_s = 900.0;
  size_t quiet_frames_needed = 31;  // about 1 s of frames with no voice before a quiet refresh
};

class IdleWatchdog {
 public:
  enum class Action { None, RefreshStreams, EndSpeech, ResumeMic, FullReset };

  explicit IdleWatchdog(IdleWatchdogConfig c = {}) : cfg_(c) {}

  struct Tick {
    double now = 0;
    bool speaking = false;       // the segmenter has an open utterance
    bool paused = false;         // the microphone is paused
    size_t quiet_frames = 0;     // frames in a row with no voice and no open utterance
    bool boundary = false;       // an utterance just ended (a good moment to refresh even in loud media)
  };

  /// One microphone frame while waiting for the wake word.  `voice`: the voice detector gave it 0.2 or more.
  void on_frame(double now, double peak_db, bool voice) {
    start(now);
    if (peak_db > cfg_.sound_db) ++sound_frames_;
    if (voice) {
      last_activity_ = now;
      sound_frames_ = 0;
    }
  }

  Action tick(const Tick& t) {
    if (!cfg_.enabled) return Action::None;
    start(t.now);
    // 1. an utterance open for ever
    if (t.speaking) {
      if (speaking_since_ < 0) speaking_since_ = t.now;
      if (t.now - speaking_since_ > cfg_.speaking_cap_s) {
        speaking_since_ = -1;
        return Action::EndSpeech;
      }
    } else {
      speaking_since_ = -1;
    }
    // 2. a pause nobody released
    if (t.paused) {
      if (paused_since_ < 0) paused_since_ = t.now;
      if (t.now - paused_since_ > cfg_.paused_max_s) {
        paused_since_ = -1;
        return Action::ResumeMic;
      }
    } else {
      paused_since_ = -1;
    }
    // 3. the detector sees nothing although the microphone hears sound for a long time
    if (!t.paused && t.now - last_activity_ >= cfg_.dead_window_s && sound_frames_ >= cfg_.sound_frames && t.now - last_full_ >= cfg_.full_reset_gap_s) {
      last_full_ = t.now;
      last_activity_ = t.now;
      sound_frames_ = 0;
      streams_at_ = t.now;
      return Action::FullReset;
    }
    // 4. periodic refresh of the streaming state
    const double age = t.now - streams_at_;
    if (!t.speaking && t.quiet_frames >= cfg_.quiet_frames_needed && age >= cfg_.refresh_quiet_s) return Action::RefreshStreams;
    if (t.boundary && age >= cfg_.refresh_max_s) return Action::RefreshStreams;
    return Action::None;
  }

  /// The caller reset the streams (any reason).
  void streams_reset(double now) { streams_at_ = now; }
  /// An utterance was cut or closed (also every chunk of loud media, whose carry keeps the segmenter "speaking"): the open-too-long clock starts over.
  void on_utterance(double now) {
    speaking_since_ = -1;
    on_activity(now);
  }
  /// Anything the wake path did (an utterance, a hit): the dead-window starts over.
  void on_activity(double now) {
    last_activity_ = now;
    sound_frames_ = 0;
  }
  size_t sound_frames() const { return sound_frames_; }
  const IdleWatchdogConfig& config() const { return cfg_; }

 private:
  void start(double now) {
    if (started_) return;
    started_ = true;
    streams_at_ = last_activity_ = now;
    last_full_ = now - cfg_.full_reset_gap_s;  // the first one is not held back
  }
  IdleWatchdogConfig cfg_;
  bool started_ = false;
  double streams_at_ = 0, last_activity_ = 0, last_full_ = 0;
  double speaking_since_ = -1, paused_since_ = -1;
  size_t sound_frames_ = 0;
};

}  // namespace max::ears
