#include "audio/resampler.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace max::audio {

namespace {
double sinc(double x) {
  if (std::abs(x) < 1e-12) return 1.0;
  const double px = std::numbers::pi * x;
  return std::sin(px) / px;
}
double blackman(double t) {  // t in [-1, 1]
  if (t <= -1.0 || t >= 1.0) return 0.0;
  const double a = std::numbers::pi * (t + 1.0);
  return 0.42 - 0.5 * std::cos(a) + 0.08 * std::cos(2.0 * a);
}
}  // namespace

Resampler::Resampler(double in_rate, double out_rate)
    : in_rate_(in_rate), out_rate_(out_rate), ratio_(in_rate / out_rate), passthrough_(in_rate == out_rate) {
  if (passthrough_) return;
  const double fc = std::min(1.0, out_rate / in_rate);  // cut-off as a fraction of the input Nyquist
  const double support = 12.0 / fc;                      // input samples on each side of the centre
  half_ = static_cast<int>(std::ceil(support));
  taps_ = 2 * half_;
  table_.assign(static_cast<size_t>(kPhases) * static_cast<size_t>(taps_), 0.0f);
  for (int p = 0; p < kPhases; ++p) {
    const double frac = static_cast<double>(p) / kPhases;
    double sum = 0;
    std::vector<double> w(static_cast<size_t>(taps_));
    for (int j = 0; j < taps_; ++j) {
      const double d = static_cast<double>(j - (half_ - 1)) - frac;  // input index offset minus fractional position
      w[static_cast<size_t>(j)] = fc * sinc(fc * d) * blackman(d / support);
      sum += w[static_cast<size_t>(j)];
    }
    for (int j = 0; j < taps_; ++j)
      table_[static_cast<size_t>(p) * static_cast<size_t>(taps_) + static_cast<size_t>(j)] = static_cast<float>(w[static_cast<size_t>(j)] / sum);
  }
}

void Resampler::reset() {
  buf_.clear();
  base_ = 0;
  pos_ = 0;
}

void Resampler::process(const float* in, size_t n, std::vector<float>& out) {
  if (passthrough_) {
    out.insert(out.end(), in, in + n);
    return;
  }
  buf_.insert(buf_.end(), in, in + n);
  const int64_t end = base_ + static_cast<int64_t>(buf_.size());
  for (;;) {
    const int64_t i0 = static_cast<int64_t>(std::floor(pos_));
    if (i0 + half_ >= end) break;  // need samples up to i0 + half_
    const double frac = pos_ - static_cast<double>(i0);
    int phase = static_cast<int>(std::lround(frac * kPhases));
    int64_t i0u = i0;
    if (phase >= kPhases) {
      phase = 0;
      ++i0u;
      if (i0u + half_ >= end) break;
    }
    const float* w = &table_[static_cast<size_t>(phase) * static_cast<size_t>(taps_)];
    const int64_t first = i0u - (half_ - 1);
    float acc = 0;
    for (int j = 0; j < taps_; ++j) {
      const int64_t idx = first + j;
      if (idx >= base_) acc += w[j] * buf_[static_cast<size_t>(idx - base_)];
    }
    out.push_back(acc);
    pos_ += ratio_;
  }
  // Drop input that no future output can reach.
  const int64_t keep_from = static_cast<int64_t>(std::floor(pos_)) - (half_ - 1);
  if (keep_from > base_) {
    const auto drop = static_cast<size_t>(std::min<int64_t>(keep_from - base_, static_cast<int64_t>(buf_.size())));
    buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(drop));
    base_ += static_cast<int64_t>(drop);
  }
}

std::vector<float> resample(const std::vector<float>& in, double in_rate, double out_rate) {
  Resampler r(in_rate, out_rate);
  std::vector<float> out;
  out.reserve(static_cast<size_t>(static_cast<double>(in.size()) * out_rate / in_rate) + 8);
  r.process(in.data(), in.size(), out);
  return out;
}

}  // namespace max::audio
