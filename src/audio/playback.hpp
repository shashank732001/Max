// maxaudio: WASAPI shared-mode PCM playback with immediate stop.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace max::audio {

class Playback {
 public:
  Playback() = default;
  ~Playback();
  Playback(const Playback&) = delete;
  Playback& operator=(const Playback&) = delete;

  /// Open the output device ("" = default, name fragment or index) and start the render thread.
  bool start(std::string_view device, std::string& err);
  void close();

  /// Queue mono float PCM at `sample_rate`; it is converted to the device format.  Returns at once.
  void play(const std::vector<float>& mono, int sample_rate);
  void play_s16(const int16_t* samples, size_t n, int sample_rate);
  /// Silence within one device period: drops everything queued and flushes the device buffer.
  void stop_now();
  /// True while queued or buffered audio has not finished playing.
  bool busy() const { return busy_.load(); }
  /// Frames queued but not yet handed to the device (additive: lets a streaming caller apply back-pressure).
  size_t queued_frames() const {
    std::lock_guard lk(mu_);
    return device_channels_ > 0 ? pending_.size() / static_cast<size_t>(device_channels_) : 0;
  }
  bool wait_idle(double timeout_s);
  /// False once the render thread has ended on its own (the output device was lost: headset connected or removed, default device
  /// switched, driver reset).  Nothing is played or drained after that; close() and start() again to open the default output.
  bool alive() const { return !dead_.load(); }
  int device_rate() const { return device_rate_; }

 private:
  void run();
  mutable std::mutex mu_;
  std::deque<float> pending_;  // interleaved device-format samples (float)
  std::atomic<bool> stop_{false};
  std::atomic<bool> flush_{false};
  std::atomic<bool> busy_{false};
  std::atomic<bool> dead_{false};
  std::atomic<int> start_state_{0};
  std::atomic<void*> event_{nullptr};
  std::string device_, start_error_;
  int device_rate_ = 0;
  int device_channels_ = 0;
  std::thread thread_;
};

}  // namespace max::audio
