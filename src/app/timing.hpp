// maxapp: per-turn latency marks (port of timing.py).  Monotonic timestamps only: no transcript text goes through here.
#pragma once
#include <algorithm>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "core/util.hpp"

namespace max::app {

/// Stages in the order a normal turn passes them.
inline const std::vector<std::string> kStages = {"speech_end", "closed", "wake", "command", "model_first", "audio_first", "done"};

class TurnTimer {
 public:
  /// Record `stage` (first call wins); `at` < 0 = now.  Unknown stages are ignored.
  void mark(const std::string& stage, double at = -1.0) {
    bool known = false;
    for (const auto& s : kStages) known = known || s == stage;
    if (!known) return;
    std::lock_guard lk(mu_);
    marks_.emplace(stage, at < 0 ? monotonic_seconds() : at);
  }
  void update(const std::map<std::string, double>& marks) {
    for (const auto& [k, v] : marks) mark(k, v);
  }
  bool has(const std::string& stage) const {
    std::lock_guard lk(mu_);
    return marks_.count(stage) > 0;
  }
  /// (label, ms) between consecutive recorded stages, then the total.
  std::vector<std::pair<std::string, double>> deltas_ms() const {
    std::map<std::string, double> m;
    {
      std::lock_guard lk(mu_);
      m = marks_;
    }
    std::vector<std::pair<std::string, double>> known, out;
    for (const auto& s : kStages)
      if (auto it = m.find(s); it != m.end()) known.emplace_back(s, it->second);
    for (size_t i = 1; i < known.size(); ++i)
      out.emplace_back(known[i - 1].first + "->" + known[i].first, (known[i].second - known[i - 1].second) * 1000.0);
    if (known.size() >= 2) out.emplace_back("total", (known.back().second - known.front().second) * 1000.0);
    return out;
  }
  /// An extra, unordered mark (first call wins), for the offsets() line only; `at` < 0 = now.
  void note(const std::string& name, double at = -1.0) {
    std::lock_guard lk(mu_);
    extras_.emplace(name, at < 0 ? monotonic_seconds() : at);
  }
  /// Every mark (the stages and the notes) in time order, as "name=+ms" from speech_end (or the earliest mark).
  std::string offsets() const {
    std::vector<std::pair<double, std::string>> all;
    double base_for_offsets_ = 0;
    {
      std::lock_guard lk(mu_);
      for (const auto& [k, v] : marks_) all.emplace_back(v, k);
      for (const auto& [k, v] : extras_) all.emplace_back(v, k);
      if (all.empty()) return {};
      std::sort(all.begin(), all.end());
      if (auto it = marks_.find("speech_end"); it != marks_.end()) base_for_offsets_ = it->second;
      else base_for_offsets_ = all.front().first;
    }
    std::string s;
    for (const auto& [t, k] : all) {
      if (!s.empty()) s += ' ';
      s += k + "=" + std::to_string(static_cast<long long>((t - base_for_offsets_) * 1000.0 + ((t - base_for_offsets_) < 0 ? -0.5 : 0.5)));
    }
    return s;
  }
  std::string summary() const {
    std::string s;
    for (const auto& [label, ms] : deltas_ms()) {
      if (!s.empty()) s += ' ';
      s += label + "=" + std::to_string(static_cast<long long>(ms + (ms < 0 ? -0.5 : 0.5)));
    }
    return s;
  }

 private:
  mutable std::mutex mu_;
  std::map<std::string, double> marks_, extras_;
};

}  // namespace max::app
