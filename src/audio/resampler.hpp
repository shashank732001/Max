// maxaudio: streaming windowed-sinc resampler (any rate to any rate, mono float).
#pragma once
#include <cstdint>
#include <vector>

namespace max::audio {

class Resampler {
 public:
  Resampler(double in_rate, double out_rate);
  /// Append `n` input samples; the produced output samples are appended to `out`.
  void process(const float* in, size_t n, std::vector<float>& out);
  void reset();
  double in_rate() const { return in_rate_; }
  double out_rate() const { return out_rate_; }

 private:
  double in_rate_, out_rate_, ratio_;
  bool passthrough_;
  int taps_ = 0;  // even
  int half_ = 0;  // taps_/2
  static constexpr int kPhases = 512;
  std::vector<float> table_;  // kPhases * taps_
  std::vector<float> buf_;
  int64_t base_ = 0;  // absolute input index of buf_[0]
  double pos_ = 0;    // absolute input position of the next output sample
};

/// One-shot convenience (whole buffer; the tail beyond the last full output sample is dropped).
std::vector<float> resample(const std::vector<float>& in, double in_rate, double out_rate);

}  // namespace max::audio
