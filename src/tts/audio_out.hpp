// maxtts: the real audio output: WASAPI playback (maxaudio) with back-pressure, a streaming resampler to the device
// rate and the echo-reference tap for barge-in (the exact PCM handed to the speakers).
#pragma once
#include <memory>
#include <mutex>
#include <string>

#include "audio/playback.hpp"
#include "bargein/bargein.hpp"
#include "tts/interfaces.hpp"

namespace max::tts {

/// One output device shared by all utterances of a Voice; opened on first use.
class SharedPlayback {
 public:
  explicit SharedPlayback(std::string device) : device_(std::move(device)) {}
  /// Throws AudioDeviceError.
  audio::Playback& ensure_started();
  audio::Playback* get() { return started_ ? &pb_ : nullptr; }

 private:
  std::string device_;
  std::mutex mu_;
  bool started_ = false;
  audio::Playback pb_;
};

/// `reference` (may be null) receives every chunk just before it is queued for the device.
std::unique_ptr<IAudioOut> make_playback_out(std::shared_ptr<SharedPlayback> dev, int rate, bargein::EchoReference* reference);

}  // namespace max::tts
