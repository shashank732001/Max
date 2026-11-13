// maxgate: Python `re` semantics on top of PCRE2 (8-bit library, UTF + Unicode properties).
// Patterns are written exactly as in riskgate.py (raw Python syntax); the few places where PCRE2 differs from
// Python (\s also matches \x1c-\x1f; \Z; (?P<name>)) are translated in one spot (translate()).
#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "gate/pylib.hpp"

namespace max::gate::py {

enum ReFlags : uint32_t { RE_I = 1, RE_S = 2, RE_M = 4 };

struct ReMatch {
  size_t start = 0, end = 0;                       // byte offsets into the subject
  std::vector<std::pair<long, long>> groups;       // group 0 = whole match; (-1,-1) = did not participate
  std::string_view subject;
  std::string_view group(size_t i) const {
    if (i >= groups.size() || groups[i].first < 0) return {};
    return subject.substr(static_cast<size_t>(groups[i].first), static_cast<size_t>(groups[i].second - groups[i].first));
  }
  bool matched(size_t i) const { return i < groups.size() && groups[i].first >= 0; }
  std::string str(size_t i = 0) const { return std::string(group(i)); }
};

class Regex {
 public:
  explicit Regex(std::string_view pattern, uint32_t flags = 0);
  ~Regex();
  Regex(const Regex&) = delete;
  Regex& operator=(const Regex&) = delete;

  /// Compiled-once cache for patterns built at run time (keyed by pattern text + flags).
  static const Regex& get(std::string_view pattern, uint32_t flags = 0);

  std::optional<ReMatch> search(std::string_view s, size_t pos = 0) const;   // re.search
  std::optional<ReMatch> match(std::string_view s, size_t pos = 0) const;    // re.match
  std::optional<ReMatch> fullmatch(std::string_view s) const;                // re.fullmatch
  std::vector<ReMatch> finditer(std::string_view s) const;                   // re.finditer
  bool found(std::string_view s) const { return search(s).has_value(); }
  /// re.sub with a callback producing the replacement for each match.
  std::string sub(std::string_view s, const std::function<std::string(const ReMatch&)>& fn) const;
  std::string sub(std::string_view s, std::string_view literal) const;
  /// re.split (capture groups are included in the result, like Python).
  std::vector<std::string> split(std::string_view s) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::optional<ReMatch> run(std::string_view s, size_t pos, uint32_t options, bool notempty_atstart) const;
};

// Resource bounds for native code (Python has none): see pyre.cpp.  set_match_limit(0) restores the default (3,000,000 steps per
// pcre2_match call, also settable once through the MAX_GATE_MATCH_LIMIT environment variable); set_time_budget_ms(0) disables the
// per-assess wall-clock deadline (default 4000 ms).  A ScopedBudget on the stack arms the deadline for the current thread.
void set_match_limit(uint32_t limit);
void set_time_budget_ms(uint32_t ms);
class ScopedBudget {
 public:
  ScopedBudget();
  ~ScopedBudget();
  ScopedBudget(const ScopedBudget&) = delete;
  ScopedBudget& operator=(const ScopedBudget&) = delete;

 private:
  bool prev_set_ = false, owns_ = false;
  std::chrono::steady_clock::time_point prev_{};
};
bool budget_expired();

std::string re_escape(std::string_view s);  // re.escape (3.7+ rules)

}  // namespace max::gate::py
