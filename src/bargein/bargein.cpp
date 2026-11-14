#include "bargein/bargein.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <numbers>

#include "core/log.hpp"
#include "core/util.hpp"

namespace max::bargein {

namespace {

constexpr double kEps = 1e-12;
constexpr size_t kEnvStep = 128;     // 8 ms envelope resolution for the delay search
constexpr size_t kMaxLagSteps = 64;  // up to 512 ms of delay
constexpr double kMaxGain = 1.0;     // a speaker is never louder at the mic than in the file
constexpr double kMaxLearnS = 8.0;   // give up looking for the echo timing after this much of Max's speech
constexpr double kOffsetsS[] = {-0.016, 0.0, 0.032, 0.064, 0.096};
constexpr int kBandEdgesHz[] = {200, 350, 500, 700, 1000, 1400, 2000, 2800, 3800};
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

struct Tables {
  std::array<size_t, kBands + 1> edges{};
  std::array<double, kFrame> window{};
  double window_power = 0;
  std::array<double, kFrame / 2> cos_t{}, sin_t{};
  std::array<uint16_t, kFrame> rev{};
  Tables() {
    const double bin_hz = static_cast<double>(kRate) / static_cast<double>(kFrame);
    for (size_t i = 0; i <= kBands; ++i) edges[i] = static_cast<size_t>(std::nearbyint(kBandEdgesHz[i] / bin_hz));
    for (size_t n = 0; n < kFrame; ++n) {  // np.hanning(512), cast to float32
      const double w = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * static_cast<double>(n) / (kFrame - 1));
      window[n] = static_cast<double>(static_cast<float>(w));
      window_power += window[n] * window[n];
    }
    for (size_t k = 0; k < kFrame / 2; ++k) {
      cos_t[k] = std::cos(2.0 * std::numbers::pi * static_cast<double>(k) / kFrame);
      sin_t[k] = -std::sin(2.0 * std::numbers::pi * static_cast<double>(k) / kFrame);
    }
    for (size_t i = 0; i < kFrame; ++i) {
      size_t r = 0;
      for (size_t b = 0; b < 9; ++b)
        if (i & (size_t{1} << b)) r |= size_t{1} << (8 - b);
      rev[i] = static_cast<uint16_t>(r);
    }
  }
};
const Tables& tables() {
  static const Tables t;
  return t;
}

double percentile(std::vector<double> v, double q) {  // np.percentile, linear interpolation
  if (v.empty()) return kNaN;
  std::sort(v.begin(), v.end());
  const double idx = (static_cast<double>(v.size()) - 1.0) * q / 100.0;
  const size_t lo = static_cast<size_t>(std::floor(idx));
  const size_t hi = std::min(lo + 1, v.size() - 1);
  const double frac = idx - static_cast<double>(lo);
  return v[lo] + (v[hi] - v[lo]) * frac;
}

double median(std::vector<double> v) { return percentile(std::move(v), 50.0); }

double getd(const Json& sec, const char* key, double dflt) {
  if (sec.is_object()) {
    auto it = sec.find(key);
    if (it != sec.end() && it->is_number()) return it->get<double>();
  }
  return dflt;
}

}  // namespace

// ---------------------------------------------------------------- band energies

Bands band_energies(const float* frame) {
  const Tables& T = tables();
  std::array<double, kFrame> re{}, im{};
  for (size_t i = 0; i < kFrame; ++i) re[T.rev[i]] = static_cast<double>(frame[i]) * T.window[i];
  for (size_t len = 2; len <= kFrame; len <<= 1) {  // iterative radix-2 FFT
    const size_t half = len / 2, step = kFrame / len;
    for (size_t i = 0; i < kFrame; i += len) {
      for (size_t k = 0; k < half; ++k) {
        const double wr = T.cos_t[k * step], wi = T.sin_t[k * step];
        const size_t a = i + k, b = i + k + half;
        const double tr = re[b] * wr - im[b] * wi, ti = re[b] * wi + im[b] * wr;
        re[b] = re[a] - tr;
        im[b] = im[a] - ti;
        re[a] += tr;
        im[a] += ti;
      }
    }
  }
  Bands out{};
  for (size_t b = 0; b < kBands; ++b) {
    double s = 0;
    for (size_t k = T.edges[b]; k < T.edges[b + 1]; ++k) s += (re[k] * re[k] + im[k] * im[k]) / T.window_power;
    out[b] = s;
  }
  return out;
}

// ---------------------------------------------------------------- resampler and reference

RefResampler::RefResampler(int src_rate) : src_rate_(src_rate) {
  if (src_rate_ == kRate) return;
  const double cutoff = std::min(0.5, 7200.0 / src_rate_);
  std::vector<double> t(49);
  double sum = 0;
  for (int i = 0; i < 49; ++i) {
    const double n = i - 24;
    const double x = 2 * cutoff * n;
    const double sinc = (x == 0.0) ? 1.0 : std::sin(std::numbers::pi * x) / (std::numbers::pi * x);
    const double hamming = 0.54 - 0.46 * std::cos(2.0 * std::numbers::pi * i / 48.0);
    t[static_cast<size_t>(i)] = 2 * cutoff * sinc * hamming;
    sum += t[static_cast<size_t>(i)];
  }
  taps_.resize(49);
  for (size_t i = 0; i < 49; ++i) taps_[i] = static_cast<float>(t[i] / sum);
}

std::vector<float> RefResampler::process(const float* x, size_t n) {
  if (taps_.empty()) return std::vector<float>(x, x + n);
  std::vector<float> buf;
  buf.reserve(tail_.size() + n);
  buf.insert(buf.end(), tail_.begin(), tail_.end());
  buf.insert(buf.end(), x, x + n);
  const double step = static_cast<double>(src_rate_) / kRate;
  const long usable = static_cast<long>(buf.size()) - 25;  // keep the filter's edge for the next chunk
  if (usable <= 0) {
    tail_ = std::move(buf);
    return {};
  }
  const long total = static_cast<long>(buf.size());
  // np.convolve(buf, taps, "same"), only where the interpolation looks.
  std::vector<double> filtered(static_cast<size_t>(usable) + 1);
  for (long i = 0; i <= usable; ++i) {
    double acc = 0;
    for (long j = 0; j < 49; ++j) {
      const long k = i + 24 - j;
      if (k >= 0 && k < total) acc += static_cast<double>(taps_[static_cast<size_t>(j)]) * buf[static_cast<size_t>(k)];
    }
    filtered[static_cast<size_t>(i)] = acc;
  }
  std::vector<float> out;
  const double span = (static_cast<double>(usable) - pos_) / step;
  const long count = span > 0 ? static_cast<long>(std::ceil(span)) : 0;
  out.reserve(static_cast<size_t>(count));
  double last = 0;
  for (long i = 0; i < count; ++i) {
    const double p = pos_ + static_cast<double>(i) * step;
    last = p;
    const long i0 = static_cast<long>(std::floor(p));
    const double f0 = filtered[static_cast<size_t>(i0)];
    const double f1 = filtered[static_cast<size_t>(std::min(i0 + 1, usable))];
    out.push_back(static_cast<float>(f0 + (p - static_cast<double>(i0)) * (f1 - f0)));
  }
  const long consumed = usable;
  pos_ = count > 0 ? last + step - static_cast<double>(consumed) : pos_ - static_cast<double>(consumed);
  tail_.assign(buf.begin() + consumed, buf.end());
  return out;
}

EchoReference::EchoReference(double keep_s, Clock clock)
    : clock_(clock ? std::move(clock) : Clock([] { return monotonic_seconds(); })),
      keep_(static_cast<size_t>(keep_s * kRate)) {}

void EchoReference::push(const int16_t* pcm, size_t n, int rate) { push(pcm, n, rate, clock_()); }

void EchoReference::push(const int16_t* pcm, size_t n, int rate, double now) {
  std::vector<float> f(n);
  for (size_t i = 0; i < n; ++i) f[i] = static_cast<float>(pcm[i]) / 32768.0f;
  push_float(f.data(), n, rate, now);
}

void EchoReference::push_float(const float* x, size_t n, int rate, double now) {
  std::lock_guard lk(mu_);
  if (!resampler_ || rate_ != rate) {
    resampler_.emplace(rate);
    rate_ = rate;
  }
  const std::vector<float> y = resampler_->process(x, n);
  if (y.empty()) return;
  if (buf_.empty() || now - end_ > 0.5) {
    buf_.clear();
    t0_ = now;
    end_ = now;
  }
  const double start = std::max(now, end_);
  const long gap = static_cast<long>(std::nearbyint((start - end_) * kRate));
  if (gap > 0) buf_.insert(buf_.end(), static_cast<size_t>(gap), 0.0f);
  buf_.insert(buf_.end(), y.begin(), y.end());
  end_ = t0_ + static_cast<double>(buf_.size()) / kRate;
  if (buf_.size() > keep_) {
    const size_t drop = buf_.size() - keep_;
    buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(drop));
    t0_ += static_cast<double>(drop) / kRate;
  }
}

void EchoReference::reset() {
  std::lock_guard lk(mu_);
  buf_.clear();
  resampler_.reset();
  t0_ = end_ = 0.0;
}

void EchoReference::window(double t_start, size_t n, float* out) const {
  std::fill(out, out + n, 0.0f);
  std::lock_guard lk(mu_);
  if (buf_.empty()) return;
  const long first = static_cast<long>(std::nearbyint((t_start - t0_) * kRate));
  const long lo = std::max(first, 0L);
  const long hi = std::min(first + static_cast<long>(n), static_cast<long>(buf_.size()));
  for (long i = lo; i < hi; ++i) out[i - first] = buf_[static_cast<size_t>(i)];
}

std::vector<float> EchoReference::window(double t_start, size_t n) const {
  std::vector<float> v(n);
  window(t_start, n, v.data());
  return v;
}

bool EchoReference::playing_between(double t_a, double t_b) const {
  std::lock_guard lk(mu_);
  return !buf_.empty() && t_b >= t0_ && t_a <= end_;
}

double EchoReference::end_time() const {
  std::lock_guard lk(mu_);
  return end_;
}

// ---------------------------------------------------------------- config

BargeInConfig BargeInConfig::from_config(const Json& cfg) {
  // Presets for [app] barge_in_sensitivity.  "normal" is the tuned default (the values the detector was verified with).
  struct Preset {
    double vad, min_speech_ms, margin_db, band_fraction, direct_margin_db;
  };
  const Json sec = section(cfg, "barge_in");
  const Json app = section(cfg, "app");
  BargeInConfig c;
  if (app.contains("barge_in") && app["barge_in"].is_boolean()) c.enabled = app["barge_in"].get<bool>();
  if (app.contains("barge_in_sensitivity") && app["barge_in_sensitivity"].is_string())
    c.sensitivity = app["barge_in_sensitivity"].get<std::string>();
  Preset p{0.6, 300.0, 3.0, 0.375, 6.0};  // normal
  if (c.sensitivity == "low") {
    p = Preset{0.7, 400.0, 6.0, 0.5, 10.0};
  } else if (c.sensitivity == "high") {
    p = Preset{0.5, 250.0, 2.0, 0.25, 4.0};
  } else if (c.sensitivity != "normal") {
    log_warn("bargein", "[app] barge_in_sensitivity is not low, normal or high; using normal");
    c.sensitivity = "normal";
  }
  BargeInConfig d;
  d.vad_threshold = p.vad;
  d.min_speech_ms = p.min_speech_ms;
  d.margin_db = p.margin_db;
  d.band_fraction = p.band_fraction;
  d.direct_margin_db = p.direct_margin_db;
  if (sec.is_object() && sec.contains("level_fallback") && sec["level_fallback"].is_boolean())
    c.level_fallback = sec["level_fallback"].get<bool>();
  c.vad_threshold = getd(sec, "vad_threshold", d.vad_threshold);
  c.min_speech_ms = getd(sec, "min_speech_ms", d.min_speech_ms);
  c.plain_min_speech_ms = std::min(getd(sec, "plain_min_speech_ms", 192.0), c.min_speech_ms);
  c.margin_db = getd(sec, "margin_db", d.margin_db);
  c.band_fraction = getd(sec, "band_fraction", d.band_fraction);
  c.direct_margin_db = getd(sec, "direct_margin_db", d.direct_margin_db);
  c.direct_warm_ms = getd(sec, "direct_warm_ms", d.direct_warm_ms);
  c.preroll_ms = getd(sec, "preroll_ms", d.preroll_ms);
  c.learn_s = getd(sec, "learn_s", d.learn_s);
  c.gain_percentile = getd(sec, "gain_percentile", d.gain_percentile);
  c.max_flag_fraction = getd(sec, "max_flag_fraction", d.max_flag_fraction);
  c.inaudible_ratio = getd(sec, "inaudible_ratio", d.inaudible_ratio);
  c.min_headroom_db = getd(sec, "min_headroom_db", d.min_headroom_db);
  c.max_empty_triggers = static_cast<int>(getd(sec, "max_empty_triggers", d.max_empty_triggers));
  return c;
}

const char* to_string(BargeState s) {
  switch (s) {
    case BargeState::Learning: return "learning";
    case BargeState::Ready: return "ready";
    case BargeState::Direct: return "direct";
    case BargeState::Clean: return "clean";
    case BargeState::Disabled: return "disabled";
  }
  return "?";
}

// ---------------------------------------------------------------- delay tracker

DelayTracker::DelayTracker(const EchoReference* reference)
    : reference_(reference), num_(kMaxLagSteps + 1, 0.0), den_r_(kMaxLagSteps + 1, 0.0) {}

void DelayTracker::update(const float* mic, size_t n_samples, double t_start) {
  const size_t n = (n_samples / kEnvStep) * kEnvStep;
  if (n < kEnvStep * 16) return;
  const size_t m = n / kEnvStep;
  std::vector<double> mic_env(m);
  for (size_t i = 0; i < m; ++i) {
    double s = 0;
    for (size_t k = 0; k < kEnvStep; ++k) {
      const double v = mic[i * kEnvStep + k];
      s += v * v;
    }
    mic_env[i] = std::sqrt(s / kEnvStep);
  }
  const size_t max_lag = kMaxLagSteps * kEnvStep;
  const std::vector<float> ref = reference_->window(t_start - static_cast<double>(max_lag) / kRate, n + max_lag);
  std::vector<double> ref_env(m + kMaxLagSteps);
  bool any = false;
  for (size_t i = 0; i < ref_env.size(); ++i) {
    double s = 0;
    for (size_t k = 0; k < kEnvStep; ++k) {
      const double v = ref[i * kEnvStep + k];
      s += v * v;
    }
    ref_env[i] = std::sqrt(s / kEnvStep);
    any = any || ref_env[i] != 0.0;
  }
  if (!any) return;
  const double cap = 3.0 * median(mic_env) + 1e-6;  // one loud noise event must not dominate
  double mean = 0;
  for (double& v : mic_env) {
    v = std::min(v, cap);
    mean += v;
  }
  mean /= static_cast<double>(m);
  std::vector<double> mic_c(m);
  double den_m = 0;
  for (size_t i = 0; i < m; ++i) {
    mic_c[i] = mic_env[i] - mean;
    den_m += mic_c[i] * mic_c[i];
  }
  for (size_t i = 0; i <= kMaxLagSteps; ++i) {
    num_[i] *= 0.85;
    den_r_[i] *= 0.85;
  }
  den_m_ = den_m_ * 0.85 + den_m;
  for (size_t lag = 0; lag <= kMaxLagSteps; ++lag) {
    const double* seg = ref_env.data() + (kMaxLagSteps - lag);
    double smean = 0;
    for (size_t i = 0; i < m; ++i) smean += seg[i];
    smean /= static_cast<double>(m);
    double dot = 0, sq = 0;
    for (size_t i = 0; i < m; ++i) {
      const double sc = seg[i] - smean;
      dot += mic_c[i] * sc;
      sq += sc * sc;
    }
    num_[lag] += dot;
    den_r_[lag] += sq;
  }
  std::vector<double> corr(kMaxLagSteps + 1);
  size_t best = 0;
  for (size_t i = 0; i <= kMaxLagSteps; ++i) {
    corr[i] = num_[i] / (std::sqrt(den_m_ * den_r_[i]) + kEps);
    if (corr[i] > corr[best]) best = i;
  }
  delay_s_ = static_cast<double>(best * kEnvStep) / kRate;
  correlation_ = corr[best];
  prominence_ = corr[best] - median(corr);
}

// ---------------------------------------------------------------- detector

BargeInDetector::BargeInDetector(BargeInConfig cfg, VadFn vad, EchoReference& reference, ResetFn reset_vad)
    : cfg_(cfg), vad_(std::move(vad)), reset_vad_(std::move(reset_vad)), reference_(&reference), delay_(&reference) {
  noise_.fill(1e-9);
  margin_ = std::pow(10.0, cfg_.margin_db / 10.0);
  direct_margin_ = std::pow(10.0, cfg_.direct_margin_db / 10.0);
  need_ = static_cast<size_t>(std::max(1.0, std::ceil(cfg_.min_speech_ms / (kFrameS * 1000.0))));
  window_max_ = need_ + std::max<size_t>(2, need_ / 3);
  hist_max_ = static_cast<size_t>(cfg_.learn_s / kFrameS) + 24;
  warm_max_ = static_cast<size_t>(std::max(3.0, std::ceil(cfg_.direct_warm_ms / (kFrameS * 1000.0))));
}

void BargeInDetector::set_min_speech_ms(double ms) {
  const size_t need = static_cast<size_t>(std::max(1.0, std::ceil(ms / (kFrameS * 1000.0))));
  if (need == need_) return;
  need_ = need;
  window_max_ = need_ + std::max<size_t>(2, need_ / 3);
  window_.clear();
}

void BargeInDetector::set_reference(EchoReference& reference) {
  reference_ = &reference;
  delay_.set_reference(&reference);
}

void BargeInDetector::set_direct(bool on) {
  direct_ = on;
  if (on && state_ == BargeState::Learning)
    enter_direct(BargeState::Direct, "Windows echo cancellation is active on the microphone; the level detector is used");
}

void BargeInDetector::begin() {
  window_.clear();
  reset_vad();
}

void BargeInDetector::fall_back(BargeState s, const std::string& why) {
  if (cfg_.level_fallback) {
    enter_direct(s, why);
  } else {
    disable(why);  // the Python version's behaviour: an echo that cannot be modelled turns barge-in off
  }
}

void BargeInDetector::enter_direct(BargeState s, const std::string& why) {
  // Seed the residual level from the playback frames already heard (Learning keeps them), then arm.
  warm_levels_.clear();
  warmed_ = false;
  baseline_ready_ = false;
  for (const auto& h : hist_) {
    if (!h.playing || warmed_) continue;
    const Bands e = band_energies(h.frame.data());
    double level = 0;
    for (double v : e) level += v;
    warm_levels_.push_back(level);
    warmed_ = warm_levels_.size() >= warm_max_;
  }
  if (warm_levels_.size() >= 3) {
    baseline_ = median(warm_levels_);
    baseline_ready_ = true;
  }
  arm(s, why);
}

void BargeInDetector::reset_vad() {
  if (reset_vad_) reset_vad_();
}

void BargeInDetector::disable(const std::string& reason) {
  if (state_ != BargeState::Disabled) {
    state_ = BargeState::Disabled;
    disabled_reason_ = reason;
    log_info("bargein", "barge-in off for this session: {}; Max stays half-duplex", reason);
  }
}

std::optional<BargeEvent> BargeInDetector::feed(const float* frame, double ts) {
  if (state_ == BargeState::Disabled) return std::nullopt;
  const double prob = static_cast<double>(vad_(frame));
  const Bands energies = band_energies(frame);
  const double t0 = ts - kFrameS;
  const bool playing = reference_->playing_between(t0 - delay_s() - 0.15, t0);
  track_noise(energies, playing, prob);
  if (state_ == BargeState::Direct || (cfg_.level_fallback && state_ == BargeState::Clean))
    return feed_level(energies, prob, playing, ts);
  if (state_ == BargeState::Learning) {
    HistItem h{ts, {}, prob, playing};
    std::copy(frame, frame + kFrame, h.frame.begin());
    hist_.push_back(h);
    if (hist_.size() > hist_max_) hist_.pop_front();
    if (playing) ++playing_frames_;
    ++since_look_;
    if (static_cast<double>(playing_frames_) * kFrameS >= cfg_.learn_s && since_look_ >= 12) {
      since_look_ = 0;
      calibrate();
    }
    // Until the echo model is ready the level detector guards the first sentence (no blind first second).  A frame that
    // calibrated the detector is not judged here: the next frame is judged by the new state.
    if (state_ == BargeState::Learning && cfg_.level_fallback) return feed_level(energies, prob, playing, ts);
    return std::nullopt;
  }
  const bool owner = is_owner(energies, prob, t0, playing);
  if (!owner && playing && state_ == BargeState::Ready) adapt(energies, t0);
  if (playing) refine_delay(frame, ts);
  window_.emplace_back(ts, owner);
  if (window_.size() > window_max_) window_.pop_front();
  return check_fire();
}

std::optional<BargeEvent> BargeInDetector::feed_level(const Bands& e, double prob, bool playing, double ts) {
  // Level detector: no echo model.  The residual level of Max's own voice is the median over the first `warm_max_`
  // playback frames (any VAD), then follows slowly on non-speech playback frames.  The owner is a frame that is clearly
  // louder than that residual AND that the VAD calls speech, sustained for `need_` frames (see check_fire).
  double level = 0;
  for (double v : e) level += v;
  if (playing) {
    if (!warmed_) {
      warm_levels_.push_back(level);
      warmed_ = warm_levels_.size() >= warm_max_;
      if (warm_levels_.size() >= 3) {
        baseline_ = median(warm_levels_);
        baseline_ready_ = true;
      }
    } else if (prob < 0.3) {
      baseline_ = 0.97 * baseline_ + 0.03 * level;
    }
  }
  const bool owner = baseline_ready_ && prob >= cfg_.vad_threshold &&
                     level > direct_margin_ * std::max(baseline_, 1e-10);
  // Sustained = at least need_ owner frames (about min_speech_ms) within the last 2 * need_ frames: the gaps between words
  // do not restart the count (the echo model's stricter 10-of-13 window would wait for a gap-free stretch).
  window_.emplace_back(ts, owner);
  while (window_.size() > 2 * need_) window_.pop_front();
  return check_fire();
}

void BargeInDetector::track_noise(const Bands& e, bool playing, double prob) {
  if (!noise_seeded_) {
    for (size_t b = 0; b < kBands; ++b) noise_[b] = e[b] + 1e-10;
    noise_seeded_ = true;
    return;
  }
  const bool quiet = !playing && prob < 0.3;
  const double rise = quiet ? 1.03 : 1.002;
  for (size_t b = 0; b < kBands; ++b) noise_[b] = std::min(noise_[b] * rise, std::max(e[b], 1e-11));
}

Bands BargeInDetector::reference_energy(double t0) const {
  Bands best{};
  std::array<float, kFrame> seg{};
  for (double offset : kOffsetsS) {
    reference_->window(t0 - delay_s() - offset, kFrame, seg.data());
    bool any = false;
    for (float v : seg)
      if (v != 0.0f) {
        any = true;
        break;
      }
    if (any) {
      const Bands e = band_energies(seg.data());
      for (size_t b = 0; b < kBands; ++b) best[b] = std::max(best[b], e[b]);
    }
  }
  return best;
}

bool BargeInDetector::is_owner(const Bands& e, double prob, double t0, bool playing) const {
  if (prob < cfg_.vad_threshold) return false;
  Bands predicted{};
  if (playing && state_ == BargeState::Ready) {
    const Bands ref = reference_energy(t0);
    for (size_t b = 0; b < kBands; ++b) predicted[b] = gain_[b] * ref[b];
  }
  int over = 0;
  for (size_t b = 0; b < kBands; ++b) over += e[b] > margin_ * predicted[b] + 4.0 * noise_[b] ? 1 : 0;
  return over >= std::max(1, static_cast<int>(std::ceil(cfg_.band_fraction * kBands)));
}

std::array<double, kBands> BargeInDetector::ratio(const Bands& energy, const Bands& ref, const Bands* noise) {
  std::array<double, kBands> r{};
  for (size_t b = 0; b < kBands; ++b) {
    const double floor = noise ? (*noise)[b] : 0.0;
    r[b] = ref[b] > 1e-8 ? std::max(energy[b] - floor, 0.0) / (ref[b] + kEps) : kNaN;
  }
  return r;
}

void BargeInDetector::adapt(const Bands& e, double t0) {
  const Bands ref = reference_energy(t0);
  const auto r = ratio(e, ref, &noise_);
  if (std::all_of(r.begin(), r.end(), [](double v) { return std::isnan(v); })) return;
  ratios_.push_back(r);
  if (ratios_.size() > 160) ratios_.pop_front();
  if (++since_refine_ >= 16) {
    since_refine_ = 0;
    refit_gain();
  }
}

void BargeInDetector::refine_delay(const float* frame, double ts) {
  std::array<float, kFrame> f{};
  std::copy(frame, frame + kFrame, f.begin());
  recent_.emplace_back(ts, f);
  if (recent_.size() > 64) recent_.pop_front();
  ++since_delay_;
  if (since_delay_ >= 48 && recent_.size() >= 48) {
    since_delay_ = 0;
    std::vector<float> all;
    all.reserve(recent_.size() * kFrame);
    for (const auto& [t, fr] : recent_) all.insert(all.end(), fr.begin(), fr.end());
    delay_.update(all.data(), all.size(), recent_.front().first - kFrameS);
  }
}

void BargeInDetector::refit_gain() {
  std::array<double, kBands> pct{};
  std::array<int, kBands> counts{};
  for (size_t b = 0; b < kBands; ++b) {
    std::vector<double> col;
    for (const auto& row : ratios_)
      if (!std::isnan(row[b])) col.push_back(row[b]);
    counts[b] = static_cast<int>(col.size());
    pct[b] = percentile(col, cfg_.gain_percentile);
  }
  std::vector<double> good;
  for (size_t b = 0; b < kBands; ++b)
    if (counts[b] >= 6) good.push_back(pct[b]);
  const double fallback = good.empty() ? 0.0 : median(good);
  for (size_t b = 0; b < kBands; ++b) gain_[b] = std::min(counts[b] >= 6 ? pct[b] : fallback, kMaxGain);
}

std::optional<BargeEvent> BargeInDetector::check_fire() {
  size_t owners = 0;
  double first = 0, last = 0;
  for (const auto& [t, flag] : window_)
    if (flag) {
      if (owners == 0) first = t;
      last = t;
      ++owners;
    }
  if (owners >= need_ && !window_.empty() && window_.back().second) {
    window_.clear();
    return BargeEvent{first - kFrameS, last};
  }
  return std::nullopt;
}

void BargeInDetector::calibrate() {
  std::vector<double> mic_db_playing;
  int playing_n = 0;
  std::vector<Bands> energies;
  energies.reserve(hist_.size());
  for (const auto& h : hist_) {
    energies.push_back(band_energies(h.frame.data()));
    if (h.playing) {
      ++playing_n;
      double s = 0;
      for (double v : energies.back()) s += v;
      mic_db_playing.push_back(10.0 * std::log10(s + kEps));
    }
  }
  if (playing_n < 8) return;
  const double ceiling_db = percentile(mic_db_playing, 95.0);
  const double typical_db = percentile(mic_db_playing, 50.0);
  double noise_sum = 0;
  for (double v : noise_) noise_sum += v;
  const double floor_db = 10.0 * std::log10(noise_sum + kEps);
  if (typical_db < floor_db + 10.0 * std::log10(cfg_.inaudible_ratio)) {
    gain_.fill(0.0);
    if (cfg_.level_fallback) {
      enter_direct(BargeState::Clean, "speakers are not audible at the microphone; the level detector is used");
    } else {
      arm(BargeState::Clean, "speakers are not audible at the microphone");
    }
    return;
  }
  if (!lock_delay()) {
    if (static_cast<double>(playing_frames_) * kFrameS > kMaxLearnS)
      fall_back(BargeState::Direct, "the echo timing could not be found; the level detector is used");
    return;
  }
  std::vector<Bands> refs;
  refs.reserve(hist_.size());
  for (const auto& h : hist_) refs.push_back(reference_energy(h.ts - kFrameS));
  std::vector<size_t> active;
  for (size_t i = 0; i < refs.size(); ++i) {
    double s = 0;
    for (double v : refs[i]) s += v;
    if (s > 1e-7) active.push_back(i);
  }
  if (active.size() < 8) return;  // not enough speech yet; keep collecting
  ratios_.clear();
  for (size_t i : active) {
    ratios_.push_back(ratio(energies[i], refs[i], &noise_));
    if (ratios_.size() > 160) ratios_.pop_front();
  }
  refit_gain();
  int flagged = 0;
  const int need = std::max(1, static_cast<int>(std::ceil(cfg_.band_fraction * kBands)));
  for (size_t i = 0; i < hist_.size(); ++i) {
    double rs = 0;
    for (double v : refs[i]) rs += v;
    if (rs > 1e-7 && hist_[i].prob >= cfg_.vad_threshold) {
      int over = 0;
      for (size_t b = 0; b < kBands; ++b) over += energies[i][b] > margin_ * (gain_[b] * refs[i][b]) + 4.0 * noise_[b] ? 1 : 0;
      flagged += over >= need ? 1 : 0;
    }
  }
  const double frac = static_cast<double>(flagged) / static_cast<double>(active.size());
  std::optional<double> headroom;
  if (owner_level_db) headroom = *owner_level_db - ceiling_db;
  if (frac > cfg_.max_flag_fraction) {
    fall_back(BargeState::Direct, std::format("the echo cannot be separated from a voice ({:.0f}% of Max's own frames "
                                              "look foreign); the level detector is used", frac * 100.0));
  } else if (headroom && *headroom < cfg_.min_headroom_db) {
    fall_back(BargeState::Direct, std::format("the speakers are nearly as loud at the microphone as you ({:.0f} dB "
                                              "headroom); the level detector is used", *headroom));
  } else {
    const std::string note = headroom ? std::format(", {:.0f} dB headroom", *headroom) : std::string();
    arm(BargeState::Ready, std::format("echo modelled (delay {:.0f} ms, correlation {:.2f}{})", delay_s() * 1000.0,
                                       correlation(), note));
  }
}

bool BargeInDetector::lock_delay() {
  const double before = delay_.delay_s();
  std::vector<float> all;
  all.reserve(hist_.size() * kFrame);
  for (const auto& h : hist_) all.insert(all.end(), h.frame.begin(), h.frame.end());
  delay_.update(all.data(), all.size(), hist_.front().ts - kFrameS);
  const bool clear = delay_.correlation() >= 0.2 && delay_.prominence() >= 0.1;
  const bool stable = std::abs(delay_.delay_s() - before) <= 0.024 && looked_once_;
  looked_once_ = true;
  return clear && stable;
}

void BargeInDetector::arm(BargeState s, const std::string& why) {
  state_ = s;
  arm_note_ = why;
  log_info("bargein", "barge-in armed ({}): {}", to_string(s), why);
  hist_.clear();
  window_.clear();
  reset_vad();
}

}  // namespace max::bargein
