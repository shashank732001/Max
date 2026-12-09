// maxapp: GateAuthorizer, the adapter that makes the C++ RiskGate (maxgate) a max::brain::Authorizer, and the build switch
// that decides whether it may be used for real tools at all.
//
// SAFETY SWITCH: kGateApprovedForTools (build_flags.hpp) is false until the lead architect flips it after the gate review.
// While false the shipped executable never constructs a GateAuthorizer for the brain: it uses the memory-tools-only
// AllowList and passes NO built-in tools to the CLI, whatever the config or the command line says.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "brain/authorizer.hpp"
#include "core/config.hpp"
#include "gate/gate.hpp"

namespace max::app {

/// What the UI-Automation pre-check found out about one acting desktop_ui_* call (see GateDeps::ui_check).
struct UiCheckResult {
  enum class Kind { Normal, Send, Delete, Unresolved };
  Kind kind = Kind::Normal;
  std::string element;  // spoken name of the control ("" = unnamed)
  std::string window;   // spoken name of its window
};

/// The callbacks the gate speaks and listens through (from the app) plus the audit writer.
struct GateDeps {
  std::function<void(const std::string&)> say;                    // spoken prompt (must NOT take dialog_lock)
  std::function<std::optional<std::string>(double)> listen;       // one utterance (must NOT take dialog_lock)
  std::function<void(const std::string&)> chime;                  // optional; may throw (the gate then falls back)
  std::function<bool(const std::string&)> console_confirm;        // optional (REPEAT tier, require_console_for_repeat)
  std::function<void(const gate::Json&)> audit;                   // the single audit writer
  std::function<std::optional<gate::Fg>()> foreground;            // foreground-window provider (desktop tools); may be empty
  /// UI-Automation pre-check for the acting tools desktop_ui_click / _set_text / _select (null = none).  Resolves the control the
  /// call would act on WITHOUT acting, and classifies it.  May throw (the call is then denied).  It can only add strictness:
  /// Unresolved denies; Send / Delete need a spoken yes after the gate itself has allowed the call.  C++ only (no Python gate).
  std::function<UiCheckResult(const std::string& tool, const nlohmann::json& input)> ui_check;
  std::mutex* dialog_lock = nullptr;                              // the app's dialog lock: model speech vs gate dialogue
  std::function<double()> clock;                                  // default: monotonic seconds
  std::function<std::string()> choice;                            // default: a random challenge word
  /// Longest a whole spoken confirmation may take from its first word (seconds; 0 = no cap).  When it runs out, no further question is
  /// listened for: the call is not carried out, Max says kUnansweredLine and the turn ends (see `unanswered`).
  double dialog_budget_s = 40.0;
  /// Called after Max said kUnansweredLine, on the thread that asked (may be empty): the app ends the turn so that Max goes back to
  /// listening instead of waiting for the model to talk about an action that was not done.
  std::function<void()> unanswered;
};

/// What Max says when a confirmation got no usable answer in time.
inline constexpr const char* kUnansweredLine = "I didn't catch that, so I left it.";

/// Policy context from the config (profile, allow_security_changes, extra_confirm_tools; env keys as in make_context()).
/// `self_roots` (C++ only, see gate::PolicyContext::self_roots): further program folders protected like `max_root`.
gate::PolicyContext make_policy_context(const Json& cfg, const std::string& max_root, const std::string& cwd,
                                        std::vector<std::string> self_roots = {});

/// The folders the gate protects as Max's own in the C++ app, besides the config root (<root> = the folder of config.toml,
/// with its data\ vault folder, models\ and config.toml): the folder holding the running executable (max.exe / MaxApp.exe with
/// its DLLs, models, claude\ and config.toml) and the config root itself.
/// A folder that is a drive root, the home folder or one of its parents is NOT returned (protecting it would lock the whole
/// working area); the app logs that case.
std::vector<std::string> protected_program_roots(const std::filesystem::path& exe_dir, const std::filesystem::path& config_root,
                                                 const std::string& home);

/// "press Send in Mail" style summary for the UI prompt: verb by tool, names cleaned and shortened for the ear.
std::string ui_prompt_summary(const std::string& tool, const UiCheckResult& r);

class GateAuthorizer : public brain::Authorizer {
 public:
  GateAuthorizer(gate::PolicyContext ctx, GateDeps deps, double confirm_timeout_s = 8.0);
  ~GateAuthorizer() override = default;

  /// Allow or deny one tool call.  Blocks for a spoken confirmation when the policy asks for one; takes the dialog lock for
  /// the whole prompt/dialogue so model speech can never interleave with it.  Any exception is a denial.
  /// The input reaches the gate with the key order the CLI sent (ordered_json is gate::Json; no re-sorting anywhere).
  brain::AuthDecision authorize(const std::string& tool_name, const nlohmann::ordered_json& tool_input) override;
  /// The working folder shell commands are pinned to.
  std::string home_dir() const override { return ctx_.cwd; }

  /// Call once per owner utterance, before the model runs: clears the taint flag.  NEVER blocks behind a confirmation: a dialogue still
  /// running for an earlier turn is cancelled (it ends at its next say / listen and is denied, without ending any turn) and the
  /// clearing is applied as soon as the gate is free (at the latest by the next authorize()).
  void begin_turn();
  /// Forget every narrow grant (shutdown); same rules as begin_turn().
  void clear_grants();
  /// Cancel the confirmation in progress (if any) without starting a turn.  Any thread; never blocks.
  void cancel_pending() override;
  /// The window the owner approved for this exact desktop call (consumed once); for the desktop tools.
  std::optional<int64_t> approved_hwnd(const std::string& tool, const nlohmann::ordered_json& tool_input);

  const gate::PolicyContext& context() const { return ctx_; }

 protected:
  /// The decision engine; a test double may throw (the adapter then denies).
  virtual std::pair<bool, std::string> run_gate(const std::string& tool, const gate::Json& input);

 private:
  void ensure_dialog();
  void release_dialog();
  void say_unanswered();
  bool dialog_cancelled() const { return turn_gen_.load() != dialog_gen_; }  // the authorize() thread only (dialog_gen_)
  void apply_pending_locked();                                                // mu_ held
  static bool is_unanswered(const std::string& message);  // the gate's "no confirmation was received" text

  gate::PolicyContext ctx_;
  GateDeps deps_;
  std::mutex mu_;  // one authorization at a time; every access to gate_ is under it.  Held for a whole dialogue: only authorize() waits on it
  std::atomic<uint64_t> turn_gen_{0};  // bumped by begin_turn / clear_grants / cancel_pending: an authorization of an older value is stale
  std::atomic<bool> pending_begin_{false}, pending_clear_{false};  // begin_turn / clear_grants that found the gate busy
  uint64_t dialog_gen_ = 0;  // turn_gen_ as it was when the running authorize() was asked (read only by that thread, under mu_)
  std::unique_ptr<gate::RiskGate> gate_;
  bool dialog_held_ = false;  // only touched under mu_, by the thread running authorize()
  double dialog_start_ = 0;   // monotonic seconds of the first word of this confirmation (0 = none yet); same thread rule
  bool repeat_question_ = false;  // the question being asked is a REPEAT challenge: its words stay out of the log
};

}  // namespace max::app
