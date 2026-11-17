// maxgate: RiskGate -- fact gathering, the spoken confirmation dialogue, grants, taint bookkeeping and the audit record
// (riskgate.py class RiskGate).  Synchronous port: every external effect is an injected callback, so the protocol can be
// replayed against the Python traces.  Fails closed: any exception in the callbacks declines or denies exactly as Python does.
// NOT wired into anything that executes tool calls (the parity corpus must be at 100% first and a reviewer must sign off).
#pragma once
#include <deque>
#include <functional>
#include <mutex>
#include <optional>

#include "gate/assess.hpp"

namespace max::gate {

/// Thrown by the listen / say callbacks when the dialogue timed out (Python: TimeoutError).
struct DialogTimeout : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct GateCallbacks {
  std::function<void(const std::string&)> say;
  std::function<std::optional<std::string>(double)> listen;  // nullopt = nothing heard
  std::function<void(const Json&)> audit;
  std::function<void(const std::string&)> chime;               // optional
  std::function<bool(const std::string&)> console_confirm;     // optional (REPEAT only)
  std::function<double()> clock;                               // monotonic seconds
  std::function<std::optional<Fg>()> foreground;               // optional
  std::function<Json(const std::vector<std::string>&)> resolve_paths;  // {"real":{..},"exists":{..}}; may throw
  std::function<std::string()> choice;                         // secrets.choice(WORDS)
  /// C++ only (false = the exact Python behaviour, which the parity corpus pins): a plain Yes/No confirmation also accepts the
  /// ordinary ways of saying it ("yeah, go ahead Max", "yes sir", "sounds good", "not now thanks").  Never loosens a REPEAT challenge.
  bool lenient_answers = false;
};

/// Thread safety: every public member serialises on one recursive mutex, so a RiskGate may be shared by any number of worker
/// threads.  authorize() holds the mutex for the whole decision INCLUDING the spoken dialogue (say/listen can take
/// 2 x confirm_timeout_s): a second tool call from another thread waits until the first one is decided -- there is only one
/// microphone and one speaker, and grants/taint must be applied in a single order.  Callbacks run on the calling thread
/// with the mutex held (re-entrant calls from a callback on the same thread are allowed).  Never call authorize() while
/// holding a lock that a callback (say/listen/audit/clock/foreground/resolve_paths) needs on another thread.
/// assess() and the free functions of this library are pure and may be called concurrently without any lock.
class RiskGate {
 public:
  RiskGate(GateCallbacks cb, PolicyContext ctx, double confirm_timeout_s = 8.0);

  std::pair<bool, std::string> authorize(const std::string& tool, const Json& input);
  void begin_turn();
  void clear_grants();
  std::optional<int64_t> approved_hwnd(const std::string& tool, const Json& input);
  /// C++ ONLY (no Python counterpart): ask the owner one spoken yes/no question through the gate's own confirmation dialogue
  /// (same chime, "Security check. I'm about to <summary>. Yes or no?" wording, answer parsing, timeout, fail-closed
  /// behaviour, and an audit record with decision CONFIRM and rule `rule_id`).  No grant is remembered, so the same
  /// question is asked again next time.  Returns {allowed, message}; any exception is a denial.
  std::pair<bool, std::string> confirm_custom(const std::string& tool, const Json& input, const std::string& summary, const std::string& rule_id);
  RelaxState state() const { std::lock_guard<std::recursive_mutex> lk(mu_); return state_; }  // snapshot (copy)
  size_t grant_count() const { std::lock_guard<std::recursive_mutex> lk(mu_); return grants_.size(); }
  size_t approved_count() const { std::lock_guard<std::recursive_mutex> lk(mu_); return approved_.size(); }

 private:
  std::pair<bool, std::string> authorize_inner(const std::string& tool, const Json& inp, double started);
  std::pair<bool, std::string> decide(const Verdict& v, double started, const std::string& tool, const Json& inp, bool relaxed);
  std::pair<bool, std::string> ask(const Verdict& v, Json record, double started, const std::string& tool, const Json& inp, const std::string& key, bool tainted, bool grant = true, bool flagged = false);
  std::tuple<std::string, std::optional<std::string>, std::string> dialogue(bool repeat, const std::string& challenge, const std::string& prompt);
  std::pair<bool, std::string> finish(Json record, double started, const std::string& tool, const Json& inp, bool allowed, const std::string& outcome,
                                      const std::string& message, bool asked, const std::optional<std::string>& reply = std::nullopt);
  void do_chime(const std::string& kind);
  void announce_deny(const Verdict& v);
  void after_allowed(const std::string& tool, const Json& inp, const Json* facts);
  std::optional<Json> gather_facts(const std::string& tool, const Json& inp);
  std::optional<Fg> read_foreground();
  bool grant_valid(const std::string& key);
  void add_grant(const std::string& key);
  std::string pick_challenge();

  mutable std::recursive_mutex mu_;
  GateCallbacks cb_;
  PolicyContext ctx_;
  double timeout_;
  RelaxState state_;
  std::deque<std::pair<std::string, int64_t>> approved_;
  std::deque<std::pair<std::string, double>> grants_;
  int64_t seq_ = 0;
};

}  // namespace max::gate
