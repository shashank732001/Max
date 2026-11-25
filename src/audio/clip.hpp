// maxaudio: conditioning of a short idle utterance before the wake transcription.  A quiet lone "Max" is peak-normalised with a
// bounded gain (never amplifying noise-level audio).
#pragma once
#include <vector>

#include <nlohmann/json.hpp>

namespace max::audio {

struct ClipConfig {
  bool enabled = true;         // [wake] condition_short_clips
  double max_speech_ms = 1000.0;  // only clips whose speech is at most this long are touched
  double max_gain_db = 20.0;   // [wake] condition_max_gain_db: the most a quiet clip is boosted
  double floor_db = -50.0;     // a clip whose peak is below this is noise: never amplified
  double target_peak_db = -3.0;
  // A quiet clip of ANY length (a far, quiet owner or a video playing at the microphone's noise level) is lifted too: Moonshine returns nothing
  // for speech at -60 dBFS RMS.  Only clips whose peak is under quiet_peak_db and above floor_db are touched.
  bool boost_quiet_long = true;  // [wake] condition_quiet_clips
  double quiet_peak_db = -26.0;
  double quiet_target_peak_db = -9.0;

  static ClipConfig from_config(const nlohmann::json& cfg);
};

struct WakeClip {
  std::vector<float> samples;  // what to transcribe (the whole utterance, boosted when it was quiet)
  double speech_ms = 0;        // length of the speech span (0 = unknown: the VAD span was empty)
  bool conditioned = false;    // the level was raised
  double gain_db = 0;
};

/// `utterance` is what the segmenter returned (or a snapshot); [span_begin, span_end) the samples of its speech frames
/// (Segmenter::last_stats).  Without a span (0, 0) or with long speech the audio is returned as it is.  Pre-roll and trailing room
/// tone stay: padding a cropped clip with digital silence was measured to make the decoder worse (see docs).
WakeClip prepare_wake_clip(const std::vector<float>& utterance, size_t span_begin, size_t span_end, const ClipConfig& cfg);

}  // namespace max::audio
