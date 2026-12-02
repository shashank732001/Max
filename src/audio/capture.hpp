// maxaudio: WASAPI shared-mode microphone capture, converted to 16 kHz mono float and pushed into a lock-free ring.
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "audio/ringbuffer.hpp"

namespace max::audio {

inline constexpr int kSampleRate = 16000;
inline constexpr size_t kFrameSamples = 512;  // 32 ms: the frame Silero VAD expects

/// How the capture stream is opened (set before start()).
struct CaptureOptions {
  /// Open in the communications category so Windows' echo cancellation and noise suppression can apply.
  bool communications = false;
  /// Windows 11: give the system echo canceller the default render endpoint as its reference.
  bool system_echo_reference = false;
  /// With `communications`: when Windows cannot bind the render endpoint as the echo canceller's reference (no
  /// IAcousticEchoCancellationControl, or the call is refused), reopen the stream plain (default category).  Without a
  /// reference the communications processing removed no echo on the development laptop but still applies noise
  /// suppression and AGC to the owner's voice.  "auto" sets this; an explicit `echo_cancel = system` does not.
  bool require_reference = false;
  /// Open with AUDCLNT_STREAMOPTIONS_RAW (IAudioClient2): no vendor effects (NS, AGC, beamforming), so the path is linear and an adaptive
  /// canceller can work.  Falls back to the plain stream (note in aec_note()) when the device does not support raw processing.
  bool raw = false;
};

/// Whether a stream asked for in the communications category should stay there, given whether Windows accepted the render
/// reference.  false = reopen it plain.
inline bool keep_communications_stream(const CaptureOptions& o, bool reference_bound) {
  return o.communications && (!o.require_reference || reference_bound);
}

class CaptureStream {
 public:
  /// `ring_seconds` of 16 kHz audio can be buffered before samples are dropped.
  explicit CaptureStream(double ring_seconds = 12.8);
  ~CaptureStream();
  CaptureStream(const CaptureStream&) = delete;
  CaptureStream& operator=(const CaptureStream&) = delete;

  /// Open the device ("" = default, name fragment, or index) and start the capture thread.
  bool start(std::string_view device, std::string& err);
  void stop();
  bool running() const { return running_.load(); }

  /// Non-blocking: copy up to n samples out of the ring.
  size_t read(float* out, size_t n) { return ring_.pop(out, n); }
  size_t available() const { return ring_.size(); }
  uint64_t dropped_samples() const { return dropped_.load(); }
  uint64_t captured_samples() const { return captured_.load(); }
  /// How many times the device was lost and opened again (headphones plugged in, default device changed, driver reset).
  uint64_t restarts() const { return restarts_.load(); }
  /// Any thread: close the open device and open it again (the microphone stalled, the PC woke from sleep).  Takes effect within ~100 ms.
  void request_restart(const std::string& why) {
    {
      std::lock_guard lk(restart_mu_);
      restart_why_ = why;
    }
    restart_ = true;
  }
  /// Device description after start() ("name, 48000 Hz, 2 ch, float").
  std::string description() const { return description_; }
  void set_options(const CaptureOptions& o) { options_ = o; }
  /// True when Windows reports the acoustic echo cancellation effect active on this stream (after start()).
  bool system_aec_active() const { return aec_active_.load(); }
  /// One line on what the system echo cancellation did ("active", or why it is not); empty when not requested.
  std::string aec_note() const { return aec_note_; }
  /// True when the stream was opened with AUDCLNT_STREAMOPTIONS_RAW and Windows accepted it (after start()).
  bool raw_active() const { return raw_active_.load(); }

 private:
  void run();
  /// One open device from start to the end of its stream.  `opened`: it got as far as capturing; `lost`: why it ended (empty on stop()).
  void session(bool first, std::string& lost, bool& opened);
  SpscRing<float> ring_;
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_{false};
  std::atomic<uint64_t> dropped_{0};
  std::atomic<uint64_t> captured_{0};
  std::atomic<uint64_t> restarts_{0};
  std::string device_;
  std::string description_;
  std::string start_error_;
  CaptureOptions options_;
  std::atomic<bool> aec_active_{false};
  std::atomic<bool> raw_active_{false};
  std::string aec_note_;
  bool ref_logged_ = false;  // the reference-binding outcome is logged once per run (session thread only)
  std::atomic<int> start_state_{0};  // 0 starting, 1 ok, 2 failed
  std::atomic<bool> restart_{false};
  std::mutex restart_mu_;
  std::string restart_why_;
  std::thread thread_;
};

}  // namespace max::audio
