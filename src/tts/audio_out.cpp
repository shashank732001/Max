#include "tts/audio_out.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <optional>
#include <thread>

#include "audio/resampler.hpp"
#include "core/util.hpp"

namespace max::tts {

audio::Playback& SharedPlayback::ensure_started() {
  std::lock_guard lk(mu_);
  if (started_ && !pb_.alive()) {  // the render thread ended (headset connected / removed, default output switched): open the default again
    pb_.close();
    started_ = false;
  }
  if (!started_) {
    std::string err;
    if (!pb_.start(device_, err)) throw AudioDeviceError("cannot open audio output: " + err);
    started_ = true;
  }
  return pb_;
}

namespace {

constexpr double kMaxQueuedS = 0.10;  // back-pressure: about what a blocking sound-card write would hold

class PlaybackOut final : public IAudioOut {
 public:
  PlaybackOut(std::shared_ptr<SharedPlayback> dev, int rate, bargein::EchoReference* ref)
      : dev_(std::move(dev)), rate_(rate), ref_(ref) {}

  void write(const int16_t* samples, size_t n) override {
    if (aborted_.load() || n == 0) return;
    audio::Playback& pb = dev_->ensure_started();
    if (!resampler_ || resampler_rate_ != pb.device_rate()) {  // (the device may have been opened again on another rate)
      resampler_.emplace(static_cast<double>(rate_), static_cast<double>(pb.device_rate()));
      resampler_rate_ = pb.device_rate();
    }
    const size_t step = static_cast<size_t>(std::max(1, rate_ / 20));  // 50 ms slices
    for (size_t at = 0; at < n; at += step) {
      const size_t len = std::min(step, n - at);
      const size_t max_frames = static_cast<size_t>(kMaxQueuedS * pb.device_rate());
      while (!aborted_.load() && pb.queued_frames() > max_frames) {
        if (!pb.alive()) throw AudioDeviceError("the audio output device was lost");  // nobody drains the queue: do not wait for it
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
      }
      if (aborted_.load()) return;
      if (ref_) {
        try {
          ref_->push(samples + at, len, rate_);  // the exact audio about to be played
        } catch (...) {
          // never let analysis break playback
        }
      }
      std::vector<float> f(len), conv;
      for (size_t i = 0; i < len; ++i) f[i] = static_cast<float>(samples[at + i]) / 32768.0f;
      resampler_->process(f.data(), len, conv);
      pb.play(conv, pb.device_rate());
      written_ += len;
    }
  }

  void finish() override {
    audio::Playback* pb = dev_->get();
    if (!pb || written_.load() == 0) return;
    // Everything queued plays out in order; wait for the device to run dry (bounded).
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    while (!aborted_.load() && pb->busy() && std::chrono::steady_clock::now() < limit)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    finished_ = true;
  }

  void abort() override {
    if (aborted_.exchange(true) || finished_.load()) return;
    if (audio::Playback* pb = dev_->get(); pb && written_.load() > 0) pb->stop_now();
  }

  uint64_t samples_written() const override { return written_.load(); }

 private:
  std::shared_ptr<SharedPlayback> dev_;
  int rate_;
  bargein::EchoReference* ref_;
  std::optional<audio::Resampler> resampler_;
  int resampler_rate_ = 0;
  std::atomic<bool> aborted_{false}, finished_{false};
  std::atomic<uint64_t> written_{0};
};

}  // namespace

std::unique_ptr<IAudioOut> make_playback_out(std::shared_ptr<SharedPlayback> dev, int rate, bargein::EchoReference* reference) {
  return std::make_unique<PlaybackOut>(std::move(dev), rate, reference);
}

}  // namespace max::tts
