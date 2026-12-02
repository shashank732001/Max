#include "ears/speaker_veto.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <complex>
#include <set>
#include <sstream>

#include "ears/aec.hpp"

namespace max::ears {

namespace {
constexpr size_t kWin = 512, kHop = 128, kBands = 20;
constexpr double kRate = 16000.0;

struct Env {
  size_t frames = 0;
  std::vector<float> v;  // [frame * kBands + band], log10 energy
};

const std::vector<size_t>& band_edges() {  // mel-spaced FFT bins 150 Hz .. 7 kHz
  static const std::vector<size_t> e = [] {
    auto mel = [](double f) { return 2595.0 * std::log10(1.0 + f / 700.0); };
    auto inv = [](double m) { return 700.0 * (std::pow(10.0, m / 2595.0) - 1.0); };
    std::vector<size_t> r;
    const double m0 = mel(150.0), m1 = mel(7000.0);
    for (size_t i = 0; i <= kBands; ++i) {
      size_t b = static_cast<size_t>(std::lround(inv(m0 + (m1 - m0) * static_cast<double>(i) / kBands) * kWin / kRate));
      if (!r.empty() && b <= r.back()) b = r.back() + 1;
      r.push_back(b);
    }
    return r;
  }();
  return e;
}

Env envelope(const float* x, size_t n) {
  Env env;
  if (n < kWin) return env;
  static const Fft fft(kWin);
  static const std::vector<double> hann = [] {
    std::vector<double> w(kWin);
    for (size_t i = 0; i < kWin; ++i) w[i] = 0.5 - 0.5 * std::cos(2.0 * 3.14159265358979 * static_cast<double>(i) / kWin);
    return w;
  }();
  const auto& edge = band_edges();
  env.frames = (n - kWin) / kHop + 1;
  env.v.assign(env.frames * kBands, 0.0f);
  std::vector<std::complex<double>> a(kWin);
  double peak = 1e-12;
  for (size_t f = 0; f < env.frames; ++f) {
    for (size_t i = 0; i < kWin; ++i) a[i] = x[f * kHop + i] * hann[i];
    fft.forward(a.data());
    for (size_t b = 0; b < kBands; ++b) {
      double e = 0;
      for (size_t k = edge[b]; k < edge[b + 1]; ++k) e += std::norm(a[k]);
      e /= static_cast<double>(edge[b + 1] - edge[b]);
      env.v[f * kBands + b] = static_cast<float>(e);
      peak = std::max(peak, e);
    }
  }
  const double floor = peak * 1e-6;  // 60 dB under the loudest band: silence and noise do not become structure
  for (auto& e : env.v) e = static_cast<float>(std::log10(std::max<double>(e, floor)));
  return env;
}

std::vector<std::string> words_of(const std::string& s) {
  std::string t;
  for (unsigned char c : s) t += std::isalnum(c) ? static_cast<char>(std::tolower(c)) : ' ';
  std::istringstream in(t);
  std::vector<std::string> w;
  for (std::string x; in >> x;) w.push_back(x);
  return w;
}
}  // namespace

SpeakerVetoConfig SpeakerVetoConfig::from_config(const Json& cfg) {
  SpeakerVetoConfig c;
  const Json a = section(cfg, "audio");
  c.enabled = a.value("speaker_veto", c.enabled);
  c.playing_db = a.value("speaker_veto_playing_db", c.playing_db);
  c.corr = a.value("speaker_veto_corr", c.corr);
  c.assist = a.value("speaker_veto_assist", c.assist);
  c.text = a.value("speaker_veto_text", c.text);
  return c;
}

double rms_db(const float* x, size_t n) {
  if (n == 0) return -120.0;
  double s = 0;
  for (size_t i = 0; i < n; ++i) s += static_cast<double>(x[i]) * x[i];
  return std::max(-120.0, 10.0 * std::log10(s / static_cast<double>(n) + 1e-12));
}

EnvScore envelope_correlation(const float* mic, size_t nm, const float* ref, size_t nr, size_t lead_n) {
  EnvScore best;
  const Env m = envelope(mic, nm), r = envelope(ref, nr);
  if (m.frames < 30 || r.frames < 30) return best;
  // mic frames that carry sound (within 35 dB of the loudest): the rest is room noise, uncorrelated by construction
  std::vector<double> tot(m.frames, 0.0);
  double tmax = -1e9;
  for (size_t f = 0; f < m.frames; ++f) {
    for (size_t b = 0; b < kBands; ++b) tot[f] += std::pow(10.0, m.v[f * kBands + b]);
    tot[f] = std::log10(tot[f] + 1e-30);
    tmax = std::max(tmax, tot[f]);
  }
  std::vector<size_t> use;
  for (size_t f = 0; f < m.frames; ++f)
    if (tot[f] > tmax - 3.5) use.push_back(f);
  if (use.size() < 20) return best;
  const long lead_f = static_cast<long>(lead_n / kHop);
  const long lo = lead_f - static_cast<long>(0.6 * kRate / kHop), hi = lead_f + static_cast<long>(0.1 * kRate / kHop);
  for (long s = std::max<long>(0, lo); s <= hi; ++s) {  // microphone frame f <-> loopback frame f + s
    double acc = 0;
    size_t nb = 0;
    for (size_t b = 0; b < kBands; ++b) {
      double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
      size_t c = 0;
      for (size_t f : use) {
        const long g = static_cast<long>(f) + s;
        if (g < 0 || g >= static_cast<long>(r.frames)) continue;
        const double va = m.v[f * kBands + b], vb = r.v[static_cast<size_t>(g) * kBands + b];
        sa += va;
        sb += vb;
        saa += va * va;
        sbb += vb * vb;
        sab += va * vb;
        ++c;
      }
      if (c < 20) continue;
      const double n = static_cast<double>(c), cov = sab - sa * sb / n, va = saa - sa * sa / n, vb = sbb - sb * sb / n;
      if (va < 1e-9 || vb < 1e-9) continue;
      acc += cov / std::sqrt(va * vb);
      ++nb;
    }
    if (nb < kBands / 2) continue;
    const double corr = acc / static_cast<double>(nb);
    if (corr > best.corr) {
      best.corr = corr;
      best.lag_ms = static_cast<double>(lead_f - s) * kHop * 1000.0 / kRate;
    }
  }
  return best;
}

double word_overlap(const std::string& a, const std::string& b, size_t min_words) {
  const auto wa = words_of(a);
  const auto wb = words_of(b);
  if (wa.size() < min_words || wa.empty() || wb.empty()) return 0;
  const std::set<std::string> sb(wb.begin(), wb.end());
  size_t hit = 0;
  for (const auto& w : wa) hit += sb.count(w) ? 1 : 0;
  return static_cast<double>(hit) / static_cast<double>(wa.size());
}

VetoResult speaker_veto(const SpeakerVetoConfig& cfg, const VetoQuery& q, const VetoHooks& hooks) {
  VetoResult r;
  if (!cfg.enabled || !q.mic || !q.ref || q.nm == 0) return r;
  r.ref_db = rms_db(q.ref, q.nr);
  if (r.ref_db < cfg.playing_db) return r;
  r.checked = true;
  const size_t lead_n = static_cast<size_t>(kVetoLeadS * kRate);
  const EnvScore s = envelope_correlation(q.mic, q.nm, q.ref, q.nr, lead_n);
  r.corr = s.corr;
  r.lag_ms = s.lag_ms;
  r.why = "no match";
  if (s.corr >= cfg.corr) {
    r.veto = true;
    r.why = "envelope";
    return r;
  }
  if (s.corr < cfg.assist || !hooks.transcribe || (!q.wake_point && q.mic_text.empty())) return r;
  // The loopback the microphone span heard: the lag of a weak correlation is not reliable, so decode the whole stretch that can have reached it
  // (from kLeadDecodeS before the span to its end); extra words around it only help the match.
  const size_t from = lead_n > static_cast<size_t>(0.35 * kRate) ? lead_n - static_cast<size_t>(0.35 * kRate) : 0;
  if (from >= q.nr) return r;
  const size_t len = std::min(q.nm + (lead_n - from), q.nr - from);
  r.text_tried = true;
  r.ref_text = hooks.transcribe(q.ref + from, len);
  if (q.wake_point) {
    // the loopback says the wake phrase, or says (nearly) the same words the microphone was transcribed as (a spotter-only wake has a poor transcript, but
    // a media sentence that merely contains the owner's words in some order is not 3+ words long with 60% shared)
    r.overlap = word_overlap(q.mic_text, r.ref_text, 3);
    r.text_match = (hooks.is_wake && hooks.is_wake(r.ref_text)) || r.overlap >= cfg.text;
  } else {
    r.overlap = word_overlap(q.mic_text, r.ref_text);
    r.text_match = r.overlap >= cfg.text;
  }
  if (r.text_match) {
    r.veto = true;
    r.why = "transcript";
  }
  return r;
}

LoopbackRing::LoopbackRing(double seconds) : buf_(static_cast<size_t>(seconds * kRate), 0.0f) {}

void LoopbackRing::push(const float* x, size_t n, double end_ts) {
  if (n == 0) return;
  std::lock_guard lk(mu_);
  const double dur = static_cast<double>(n) / kRate, start = end_ts - dur;
  const size_t cap = buf_.size();
  auto put = [&](const float* p, size_t k) {  // p == nullptr: zeros
    for (size_t i = 0; i < k; ++i) buf_[static_cast<size_t>((w_ + static_cast<int64_t>(i)) % static_cast<int64_t>(cap))] = p ? p[i] : 0.0f;
    w_ += static_cast<int64_t>(k);
  };
  if (!have_) {
    have_ = true;
    wt_ = start;
  }
  const double gap = start - wt_;
  if (gap > 0.15) {  // nothing was rendered for a while: that stretch is silence
    put(nullptr, std::min(cap, static_cast<size_t>(gap * kRate)));
    wt_ = start;
  } else if (gap < -0.2) {
    wt_ = start;  // the clock jumped back: trust the new stamp
  }
  put(x, n);
  wt_ += dur;
}

bool LoopbackRing::copy(double t0, size_t n, std::vector<float>& out) const {
  std::lock_guard lk(mu_);
  out.assign(n, 0.0f);
  if (!have_) return false;
  const int64_t cap = static_cast<int64_t>(buf_.size());
  const int64_t i0 = w_ - static_cast<int64_t>(std::llround((wt_ - t0) * kRate));
  for (size_t i = 0; i < n; ++i) {
    const int64_t k = i0 + static_cast<int64_t>(i);
    if (k >= 0 && k < w_ && k >= w_ - cap) out[i] = buf_[static_cast<size_t>(k % cap)];
  }
  return true;
}

}  // namespace max::ears
