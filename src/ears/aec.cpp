#include "ears/aec.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace max::ears {

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr size_t kBig = 32768;        // delay-search FFT
constexpr size_t kWin = 20480;        // microphone window of the delay search (1.28 s)
constexpr int kLead = 512;            // see AecConfig::lead_ms (default)
}  // namespace

// ------------------------------------------------------------------------------------------ FFT

Fft::Fft(size_t n) : n_(n), rev_(n), tw_(n / 2) {
  size_t bits = 0;
  while ((size_t{1} << bits) < n) ++bits;
  for (size_t i = 0; i < n; ++i) {
    size_t r = 0;
    for (size_t b = 0; b < bits; ++b)
      if (i & (size_t{1} << b)) r |= size_t{1} << (bits - 1 - b);
    rev_[i] = r;
  }
  for (size_t i = 0; i < n / 2; ++i) tw_[i] = std::polar(1.0, -2.0 * kPi * static_cast<double>(i) / static_cast<double>(n));
}

void Fft::run(std::complex<double>* a, bool inv) const {
  for (size_t i = 0; i < n_; ++i)
    if (rev_[i] > i) std::swap(a[i], a[rev_[i]]);
  for (size_t len = 2; len <= n_; len <<= 1) {
    const size_t half = len / 2, step = n_ / len;
    for (size_t i = 0; i < n_; i += len) {
      for (size_t j = 0; j < half; ++j) {
        std::complex<double> w = tw_[j * step];
        if (inv) w = std::conj(w);
        const std::complex<double> u = a[i + j], v = a[i + j + half] * w;
        a[i + j] = u + v;
        a[i + j + half] = u - v;
      }
    }
  }
  if (inv) {
    const double s = 1.0 / static_cast<double>(n_);
    for (size_t i = 0; i < n_; ++i) a[i] *= s;
  }
}

// ------------------------------------------------------------------------------------------ EchoCanceller

EchoCanceller::EchoCanceller(AecConfig cfg)
    : cfg_(cfg),
      P_(std::clamp<size_t>(cfg.partitions, 2, 64)),
      N_(2 * kBlock),
      fft_(2 * kBlock),
      big_(kBig),
      ref_ring_(kRing, 0.0f),
      mic_ring_(kRing, 0.0f),
      W_(P_, std::vector<Cx>(2 * kBlock)),
      X_(P_, std::vector<Cx>(2 * kBlock)),
      x_prev_(kBlock, 0.0f),
      px_(2 * kBlock, 0.0) {
  ta_.resize(kBig);
  tb_.resize(kBig);
}

void EchoCanceller::reset_filter() {
  for (auto& w : W_) std::fill(w.begin(), w.end(), Cx{});
  for (auto& x : X_) std::fill(x.begin(), x.end(), Cx{});
  std::fill(x_prev_.begin(), x_prev_.end(), 0.0f);
  std::fill(px_.begin(), px_.end(), 0.0);
  rho_init_ = false;
  hang_ = diverge_ = blocks_ = 0;
  rho_warm_ = dt_run_ = 0;
  rho_max_ = 0;
  corr_s_ = 0;
  erle_db_ = 0;
  ed_s_ = ex_s_ = ee_s_ = 0;
  ++epoch_;
}

void EchoCanceller::push_reference(const float* x, size_t n, double end_ts) {
  if (n == 0) return;
  std::lock_guard lk(ref_mu_);
  if (dump_on_) dump_.push_back(DumpRec{true, end_ts, std::vector<float>(x, x + n)});
  // The loopback delivers a continuous stream, but the time each packet is read is late by a varying amount (and two packets
  // can be read at the same instant).  So the stream is laid out back to back, and the timestamps only place the start of a
  // run and its overall offset (the smallest, i.e. least late, one seen): a gap of a quarter of a second or more means the
  // device sent nothing (silence) and starts a new run.
  const double off = end_ts - static_cast<double>(run_n_ + n) / kRate;  // time of the start of the run, as this packet implies
  auto new_run = [&] {
    const int64_t start = std::llround(off * kRate);
    if (ref_have_ && start > ref_w_) {
      const int64_t from = std::max<int64_t>(ref_w_, start - static_cast<int64_t>(kRing));
      for (int64_t i = from; i < start; ++i) ref_ring_[static_cast<size_t>(i) & (kRing - 1)] = 0.0f;
    }
    ref_w_ = start;
    run_n_ = 0;
    run_base_ = off;
    ref_have_ = true;
    ++ref_runs_;
  };
  if (!ref_have_ || off - run_base_ > 0.25) {
    new_run();
  } else {
    run_base_ = std::min(run_base_, off);
    const int64_t expected = std::llround(run_base_ * kRate) + static_cast<int64_t>(run_n_);
    if (std::llabs(ref_w_ - expected) > 640) ref_w_ = expected;  // drifted by more than 40 ms: re-anchor
  }
  for (size_t i = 0; i < n; ++i) ref_ring_[static_cast<size_t>(ref_w_ + static_cast<int64_t>(i)) & (kRing - 1)] = x[i];
  ref_w_ += static_cast<int64_t>(n);
  run_n_ += n;
}

void EchoCanceller::copy_ref(int64_t start, size_t n, float* out) const {
  std::lock_guard lk(ref_mu_);
  for (size_t i = 0; i < n; ++i) {
    const int64_t p = start + static_cast<int64_t>(i);
    out[i] = (!ref_have_ || p >= ref_w_ || p < ref_w_ - static_cast<int64_t>(kRing) + 1) ? 0.0f
                                                                                         : ref_ring_[static_cast<size_t>(p) & (kRing - 1)];
  }
}

void EchoCanceller::process(const float* mic, double ts, Out& out) {
  ++frames_;
  const int64_t start = std::llround((ts - static_cast<double>(kFrame) / kRate) * kRate);
  if (!mic_have_ || std::llabs(start - mic_pos_) > 480) {
    // The microphone was not listening for a while (paused between sentences): that time is silence in the history, so the
    // delay search can span the gap.
    if (mic_have_ && start > mic_pos_) {
      const int64_t from = std::max<int64_t>(mic_pos_, start - static_cast<int64_t>(kRing));
      for (int64_t i = from; i < start; ++i) mic_ring_[static_cast<size_t>(i) & (kRing - 1)] = 0.0f;
    }
    ++mic_resyncs_;
    mic_pos_ = start;
    mic_valid_from_ = start - static_cast<int64_t>(kRing) + static_cast<int64_t>(kBig);
    mic_have_ = true;
    for (auto& x : X_) std::fill(x.begin(), x.end(), Cx{});
    std::fill(x_prev_.begin(), x_prev_.end(), 0.0f);
  }
  const int64_t m_frame = mic_pos_;
  if (dump_on_) {
    std::lock_guard lk(ref_mu_);
    dump_.push_back(DumpRec{false, ts, std::vector<float>(mic, mic + kFrame)});
  }
  acc_ey_ = acc_ee_ = acc_yy_ = 0;
  for (size_t b = 0; b < kFrame / kBlock; ++b) {
    const int64_t m0 = mic_pos_ + static_cast<int64_t>(b * kBlock);
    for (size_t i = 0; i < kBlock; ++i) mic_ring_[static_cast<size_t>(m0 + static_cast<int64_t>(i)) & (kRing - 1)] = mic[b * kBlock + i];
    if (delay_ >= 0) {
      this->block(mic + b * kBlock, m0, out.residual + b * kBlock);
    } else {
      std::memcpy(out.residual + b * kBlock, mic + b * kBlock, kBlock * sizeof(float));
    }
  }
  mic_pos_ += static_cast<int64_t>(kFrame);
  if (++since_est_ >= 24) {  // every ~0.4 s
    since_est_ = 0;
    estimate_delay(mic_pos_);
  }
  out.delay_known = delay_ >= 0;
  out.epoch = epoch_;
  out.echo_corr = (acc_ee_ > 0 && acc_yy_ > 0) ? std::fabs(acc_ey_) / std::sqrt(acc_ee_ * acc_yy_) : 0.0;
  {
    constexpr size_t kSeg = 11264;  // 0.7 s
    std::vector<float> seg(kSeg);
    copy_ref(mic_pos_ - static_cast<int64_t>(kSeg), kSeg, seg.data());
    double best = 0;
    for (size_t a = 0; a + kBlock <= kSeg; a += kBlock) {
      double e = 0;
      for (size_t i = 0; i < kBlock; ++i) e += static_cast<double>(seg[a + i]) * seg[a + i];
      best = std::max(best, e / kBlock);
    }
    out.ref_recent_ms = best;
  }
  if (delay_ >= 0) {
    copy_ref(m_frame - delay_, kFrame, out.ref);
    double e = 0;
    for (size_t i = 0; i < kFrame; ++i) e += static_cast<double>(out.ref[i]) * out.ref[i];
    out.ref_ms = e / kFrame;
    constexpr size_t kTail = 4096;  // 256 ms
    std::vector<float> tail(kTail);
    copy_ref(m_frame - delay_ - static_cast<int64_t>(kTail), kTail, tail.data());
    double best = 0;
    for (size_t a = 0; a + kBlock <= kTail; a += kBlock) {
      double te = 0;
      for (size_t i = 0; i < kBlock; ++i) te += static_cast<double>(tail[a + i]) * tail[a + i];
      best = std::max(best, te / kBlock);
    }
    out.ref_tail_ms = best;
  } else {
    std::fill(out.ref, out.ref + kFrame, 0.0f);
    out.ref_ms = 0;
    out.ref_tail_ms = 0;
  }
}

void EchoCanceller::block(const float* d, int64_t m0, float* e_out) {
  const size_t B = kBlock;
  // reference block for lag 0 of the filter
  std::vector<float> rb(B);
  copy_ref(m0 - lag0_, B, rb.data());
  std::vector<Cx>& x0 = tb_;  // reuse scratch (size >= N_)
  for (size_t i = 0; i < B; ++i) {
    x0[i] = Cx(x_prev_[i], 0.0);
    x0[B + i] = Cx(rb[i], 0.0);
  }
  std::memcpy(x_prev_.data(), rb.data(), B * sizeof(float));
  fft_.forward(x0.data());
  x_head_ = (x_head_ + 1) % P_;
  std::copy(x0.begin(), x0.begin() + static_cast<std::ptrdiff_t>(N_), X_[x_head_].begin());

  // prediction
  std::vector<Cx> Y(N_, Cx{});
  std::fill(px_.begin(), px_.end(), 0.0);
  for (size_t k = 0; k < P_; ++k) {
    const auto& Xk = X_[(x_head_ + P_ - k) % P_];
    const auto& Wk = W_[k];
    for (size_t f = 0; f < N_; ++f) {
      Y[f] += Wk[f] * Xk[f];
      px_[f] += std::norm(Xk[f]);
    }
  }
  fft_.inverse(Y.data());
  double ed = 0, ex = 0, ee = 0;
  std::vector<float> e(B);
  double sey = 0, syy = 0;
  for (size_t i = 0; i < B; ++i) {
    const double y = Y[B + i].real();
    e[i] = static_cast<float>(static_cast<double>(d[i]) - y);
    sey += static_cast<double>(e[i]) * y;
    syy += y * y;
    ed += static_cast<double>(d[i]) * d[i];
    ex += static_cast<double>(rb[i]) * rb[i];
    ee += static_cast<double>(e[i]) * e[i];
  }
  ed /= B;
  ex /= B;
  ee /= B;
  acc_ey_ += sey;
  acc_yy_ += syy;
  acc_ee_ += ee * static_cast<double>(B);
  if (ee > 0 && syy > 0) corr_s_ += 0.3 * (std::fabs(sey) / std::sqrt(ee * static_cast<double>(B) * syy) - corr_s_);
  std::memcpy(e_out, e.data(), B * sizeof(float));

  // adaptation control
  ed_s_ += 0.2 * (ed - ed_s_);
  ex_s_ += 0.2 * (ex - ex_s_);
  ee_s_ += 0.2 * (ee - ee_s_);
  ++blocks_;
  // Adapt only while the reference is well above the microphone noise: within 17 dB of its recent peak, and above a floor.  At
  // the tail of a word the error is mostly noise, and the normalised step would pour that noise into the filter.
  ex_peak_ = std::max(ex_s_, ex_peak_ * 0.995);
  const bool x_active = ex_s_ > std::pow(10.0, cfg_.adapt_db / 10.0) && ex_s_ > 0.02 * ex_peak_;
  bool adapt = x_active;
  if (x_active) {
    const double ratio = ed_s_ / (ex_s_ + 1e-12);
    if (!rho_init_) {  // warm-up: adapt freely for 20 blocks and take the largest ratio seen as the echo's normal level
      rho_max_ = std::max(rho_max_, ratio);
      if (++rho_warm_ >= 20) {
        rho_ = rho_max_;
        rho_init_ = true;
      }
    }
    // A residual that correlates with the predicted echo is the echo path having changed (volume, a moved laptop), not the
    // owner: the filter must follow it, not freeze.
    const bool mismatch = corr_s_ > 0.5;
    const bool dt_ratio = rho_init_ && ratio > 4.0 * rho_ && !mismatch;
    const bool dt_filter = converged() && ee_s_ > 0.4 * ed_s_ && !mismatch;
    dt_run_ = dt_ratio ? dt_run_ + 1 : 0;
    if (dt_run_ > 80) {  // "double talk" for 1.3 s on end is far more likely a changed echo path than a monologue
      rho_ = ratio;
      dt_run_ = 0;
    } else if (dt_ratio || dt_filter) {
      hang_ = 6;
    }
    if (hang_ > 0) {
      adapt = false;
      --hang_;
    }
    if (adapt && rho_init_) rho_ += 0.05 * (std::min(ratio, 3.0 * rho_) - rho_);
    if (adapt) erle_db_ += 0.05 * (10.0 * std::log10((ed_s_ + 1e-12) / (ee_s_ + 1e-12)) - erle_db_);
    diverge_ = ee_s_ > 2.0 * ed_s_ ? diverge_ + 1 : 0;
    if (diverge_ > 30) {
      reset_filter();
      return;
    }
  }
  if (x_active) {
    ++active_blocks_;
    if (!adapt) ++frozen_blocks_;
  }
  if (!adapt) return;
  // gradient: conj(X_k) * E / power, constrained to the first B samples of each partition
  std::vector<Cx> E(N_, Cx{});
  for (size_t i = 0; i < B; ++i) E[B + i] = Cx(e[i], 0.0);
  fft_.forward(E.data());
  double mean_px = 0;
  for (double p : px_) mean_px += p;
  mean_px /= static_cast<double>(N_);
  const double delta = 0.01 * mean_px + 1e-9;
  std::vector<Cx> G(N_);
  for (size_t k = 0; k < P_; ++k) {
    const auto& Xk = X_[(x_head_ + P_ - k) % P_];
    for (size_t f = 0; f < N_; ++f) G[f] = std::conj(Xk[f]) * E[f] / (px_[f] + delta);
    fft_.inverse(G.data());
    for (size_t i = B; i < N_; ++i) G[i] = Cx{};
    fft_.forward(G.data());
    auto& Wk = W_[k];
    for (size_t f = 0; f < N_; ++f) Wk[f] += cfg_.mu * G[f];
  }
}

void EchoCanceller::estimate_delay(int64_t m_end) {
  const int64_t Lmax = static_cast<int64_t>(cfg_.max_delay_ms * kRate / 1000.0);
  const int64_t L = static_cast<int64_t>(kWin);
  if (m_end - L < mic_valid_from_ || L + Lmax > static_cast<int64_t>(kBig)) return;
  std::vector<float> seg(static_cast<size_t>(L + Lmax));
  copy_ref(m_end - L - Lmax, seg.size(), seg.data());
  double e_ref = 0;
  for (int64_t i = Lmax; i < L + Lmax; ++i) e_ref += static_cast<double>(seg[static_cast<size_t>(i)]) * seg[static_cast<size_t>(i)];
  if (e_ref / static_cast<double>(L) < std::pow(10.0, (cfg_.active_db + 10.0) / 10.0)) return;  // not enough playing in the window
  std::fill(ta_.begin(), ta_.end(), Cx{});
  std::fill(tb_.begin(), tb_.end(), Cx{});
  for (int64_t i = 0; i < L; ++i) ta_[static_cast<size_t>(i)] = Cx(mic_ring_[static_cast<size_t>(m_end - L + i) & (kRing - 1)], 0.0);
  for (size_t i = 0; i < seg.size(); ++i) tb_[i] = Cx(seg[i], 0.0);
  big_.forward(ta_.data());
  big_.forward(tb_.data());
  // PHAT-weighted cross spectrum, speech band only
  const size_t lo = static_cast<size_t>(200.0 / kRate * kBig), hi = static_cast<size_t>(4000.0 / kRate * kBig);
  double mean_mag = 0;
  for (size_t f = lo; f < hi; ++f) mean_mag += std::abs(ta_[f] * std::conj(tb_[f]));
  mean_mag /= static_cast<double>(hi - lo);
  const double eps = 1e-3 * mean_mag + 1e-20;
  for (size_t f = 0; f < kBig; ++f) {
    const size_t g = f <= kBig / 2 ? f : kBig - f;
    if (g < lo || g >= hi) {
      ta_[f] = Cx{};
      continue;
    }
    const Cx s = std::conj(ta_[f]) * tb_[f];
    ta_[f] = s / (std::abs(s) + eps);
  }
  big_.inverse(ta_.data());
  // Only delays a loudspeaker can really have (20-400 ms) are candidates.
  const int64_t s_lo = Lmax - std::min<int64_t>(Lmax, 6400), s_hi = Lmax - 320;
  double peak = -1e300, sum = 0;
  int64_t best_s = s_lo;
  for (int64_t s = s_lo; s <= s_hi; ++s) {
    const double v = ta_[static_cast<size_t>(s)].real();
    sum += std::abs(v);
    if (v > peak) {
      peak = v;
      best_s = s;
    }
  }
  const double mean = sum / static_cast<double>(s_hi - s_lo + 1);
  if (mean <= 0) return;
  const double prominence = peak / mean;
  const int64_t tau = Lmax - best_s;
  last_prominence_ = prominence;
  if (delay_ < 0) {
    ++attempts_;
    // A clean peak is 7 times the average; after six tries (2.4 s of playing) a weaker one will do (a reverberant room).
    if (prominence < (attempts_ > 6 ? 4.5 : 7.0)) return;
  } else {
    if (std::llabs(tau - delay_) <= 24) {
      cand_ = -1;
      return;  // the same path
    }
    // A different delay must be found twice in a row (within 1 ms) before the filter is thrown away for it.
    if (prominence < 8.0) return;
    if (cand_ >= 0 && std::llabs(tau - cand_) <= 16) {
      ++cand_hits_;
    } else {
      cand_ = tau;
      cand_hits_ = 1;
    }
    if (cand_hits_ < 2) return;
    cand_ = -1;
  }
  delay_ = tau;
  ++delay_changes_;
  lag0_ = std::max<int64_t>(0, tau - kLead);
  reset_filter();
}

void EchoCanceller::set_dump(bool on) {
  std::lock_guard lk(ref_mu_);
  dump_on_ = on;
  if (!on) dump_.clear();
}

bool EchoCanceller::save_dump(const std::string& path) const {
  std::lock_guard lk(ref_mu_);
  FILE* f = nullptr;
  if (fopen_s(&f, path.c_str(), "wb") != 0 || !f) return false;
  for (const auto& r : dump_) {
    const uint8_t type = r.ref ? 1 : 2;
    const uint32_t n = static_cast<uint32_t>(r.x.size());
    std::fwrite(&type, 1, 1, f);
    std::fwrite(&r.ts, sizeof r.ts, 1, f);
    std::fwrite(&n, sizeof n, 1, f);
    std::fwrite(r.x.data(), sizeof(float), n, f);
  }
  std::fclose(f);
  return true;
}

}  // namespace max::ears
