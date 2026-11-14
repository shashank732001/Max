#include "ears/near_end.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace max::ears {

using bargein::Bands;
using bargein::kBands;

namespace {
constexpr double kFloorBand = 1.5e-7;  // mean-square per band that is never speech (about -68 dBFS in total)

double percentile(const std::deque<double>& d, double q) {
  std::vector<double> v(d.begin(), d.end());
  const size_t k = std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())));
  std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
  return v[k];
}
}  // namespace

NearEndConfig NearEndConfig::from_config(const Json& cfg) {
  NearEndConfig c;
  const Json app = section(cfg, "app");
  const Json sec = section(cfg, "barge_in");
  const std::string sens = app.contains("barge_in_sensitivity") && app["barge_in_sensitivity"].is_string()
                               ? app["barge_in_sensitivity"].get<std::string>()
                               : std::string("normal");
  double min_ms = 192.0;
  if (sens == "low") {
    c.margin_db = 6.0;
    min_ms = 256.0;
  } else if (sens == "high") {
    c.margin_db = 2.5;
    min_ms = 160.0;
  }
  c.margin_db = sec.value("aec_margin_db", c.margin_db);
  min_ms = sec.value("aec_min_ms", min_ms);
  c.need = std::clamp<size_t>(static_cast<size_t>(std::ceil(min_ms / (1000.0 * bargein::kFrameS))), 4, 20);
  return c;
}

NearEndDetector::NearEndDetector(NearEndConfig cfg, VadFn vad, ResetFn reset)
    : cfg_(cfg), vad_(std::move(vad)), reset_(std::move(reset)) {}

void NearEndDetector::begin() {
  flags_.clear();
  if (reset_) reset_();
}

std::optional<bargein::BargeEvent> NearEndDetector::feed(const Input& in) {
  const float* residual = in.residual;
  const float* ref = in.ref;
  const double ref_ms = in.ref_ms;
  const uint32_t epoch = in.epoch;
  const double ts = in.ts;
  if (!epoch_init_ || epoch != epoch_) {
    for (auto& w : win_) w.clear();
    for (auto& w : win_abs_) w.clear();
    flags_.clear();
    epoch_ = epoch;
    epoch_init_ = true;
  }
  const Bands e_res = bargein::band_energies(residual);
  const Bands e_ref = bargein::band_energies(ref);
  const double prob = vad_ ? static_cast<double>(vad_(residual)) : 1.0;
  const bool ref_on = in.delay_known && ref_ms > cfg_.ref_active_ms;
  // Max is (or just was) playing but the echo cannot be told from the owner yet (no delay found), or his echo is still
  // dying away: only the learned echo thresholds could judge, and there are none, so nothing is counted.
  const bool settling = !ref_on && in.ref_recent_ms > cfg_.ref_active_ms && !in.delay_known;
  const bool tail = !ref_on && in.delay_known && in.ref_tail_ms > cfg_.ref_active_ms;
  last_ref_on_ = ref_on;

  Bands floor_b{};
  for (size_t b = 0; b < kBands; ++b) floor_b[b] = std::max(kFloorBand, ambient_init_ ? 6.0 * ambient_[b] : 0.0);

  const double margin = std::pow(10.0, cfg_.margin_db / 10.0);
  size_t over = 0;
  double best_excess = -100.0;
  const bool learned = win_[0].size() >= cfg_.min_learn;
  std::array<double, kBands> ratio{};
  std::array<bool, kBands> valid{};
  for (size_t b = 0; b < kBands; ++b) {
    bool o = false;
    if (ref_on && e_ref[b] > 1e-8) {
      valid[b] = true;
      ratio[b] = e_res[b] / e_ref[b];
      if (learned && !win_[b].empty()) {
        const double thr = percentile(win_[b], cfg_.quantile) * margin * e_ref[b];
        o = e_res[b] > thr && e_res[b] > floor_b[b];
        best_excess = std::max(best_excess, 10.0 * std::log10((e_res[b] + 1e-12) / (thr + 1e-12)));
      }
    } else if (ref_on) {
      o = e_res[b] > floor_b[b] * 4.0;  // the reference has nothing in this band: any energy here is not the echo
    } else if (tail && !win_abs_[b].empty()) {
      // The speakers just went quiet but their echo is still arriving: no louder than it was while he spoke, plus the margin.
      const double thr = std::max(floor_b[b], percentile(win_abs_[b], cfg_.quantile) * margin);
      o = e_res[b] > thr;
      best_excess = std::max(best_excess, 10.0 * std::log10((e_res[b] + 1e-12) / (thr + 1e-12)));
    } else {
      o = e_res[b] > floor_b[b];
      best_excess = std::max(best_excess, 10.0 * std::log10((e_res[b] + 1e-12) / floor_b[b]));
    }
    over += o ? 1 : 0;
  }
  last_excess_db_ = best_excess;
  const bool mismatched = (ref_on || tail) && in.echo_corr > 0.6;  // what is left is the echo's own shape: not the owner
  const bool counted = !settling && !mismatched && over >= cfg_.min_bands && prob >= (ref_on ? cfg_.vad_threshold : cfg_.gap_vad) && (ref_on ? learned : true);
  diag_ = Diag{over, prob, ref_on, learned, counted, settling};

  if (ref_on && !counted) {
    for (size_t b = 0; b < kBands; ++b) {
      if (!valid[b]) continue;
      win_[b].push_back(ratio[b]);
      while (win_[b].size() > cfg_.window) win_[b].pop_front();
    }
    for (size_t b = 0; b < kBands; ++b) {
      win_abs_[b].push_back(e_res[b]);
      while (win_abs_[b].size() > cfg_.window) win_abs_[b].pop_front();
    }
  }
  if (!ref_on && !counted && !settling && !tail) {  // the room's own level, from frames with neither the speakers nor the owner
    for (size_t b = 0; b < kBands; ++b) {
      ambient_[b] = ambient_init_ ? ambient_[b] + 0.05 * (e_res[b] - ambient_[b]) : e_res[b];
    }
    ambient_init_ = true;
  }

  flags_.emplace_back(ts, counted);
  while (flags_.size() > 24) flags_.pop_front();
  // Speech is not continuous (word gaps, stops): `need` - 2 counted frames among the last `need` + 2 (4 of 8 = 128 ms of
  // evidence at least, usually 6 frames = 192 ms), the current one included.
  const size_t n = (ref_on ? cfg_.need : cfg_.gap_need) + 2;
  const size_t want = (ref_on ? cfg_.need : cfg_.gap_need) - 2;
  if (flags_.size() < n) return std::nullopt;
  size_t hits = 0;
  double onset = ts;
  bool onset_set = false;
  for (size_t i = flags_.size() - n; i < flags_.size(); ++i) {
    if (flags_[i].second) {
      ++hits;
      if (!onset_set) {
        onset = flags_[i].first;
        onset_set = true;
      }
    }
  }
  if (hits < want || !counted) return std::nullopt;
  flags_.clear();
  return bargein::BargeEvent{onset, ts};
}

}  // namespace max::ears
