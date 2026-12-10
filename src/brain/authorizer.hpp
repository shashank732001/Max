// maxbrain: the interface the risk gate implements.  Every tool call the model makes (built-in tools and the in-process
// mcp__max__* tools) is passed to authorize() from the PreToolUse hook and from can_use_tool.
// Contract: authorize() may block for a long time (a spoken confirmation can take minutes) and is called from a worker
// thread, possibly concurrently.  Any exception, or no answer within gate_timeout_s, is a denial (fail closed).
#pragma once
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace max::brain {

// Tool inputs travel as nlohmann::ordered_json: the object keeps the key order the Claude CLI sent (the risk gate's rule
// order depends on it, and so does updatedInput).  A plain nlohmann::json would sort the keys.
struct AuthDecision {
  bool allow = false;
  std::string message;                                   // spoken-friendly reason; shown to the model on denial
  std::optional<nlohmann::ordered_json> updated_input;   // replacement tool input (optional); shell calls are home-pinned on top
};

class Authorizer {
 public:
  virtual ~Authorizer() = default;
  virtual AuthDecision authorize(const std::string& tool_name, const nlohmann::ordered_json& tool_input) = 0;
  /// Working directory the gate assumes every shell call starts in ("" = the brain's own cwd).  Used for pinning.
  virtual std::string home_dir() const { return {}; }
  /// The session stopped waiting for the authorize() calls now running (timeout, cancelled request, closing): a spoken confirmation
  /// in progress for them must end promptly, without ending a turn.  Any thread; default: nothing to cancel.
  virtual void cancel_pending() {}
};

/// The default: nothing may run.
class DenyAll final : public Authorizer {
 public:
  AuthDecision authorize(const std::string& tool_name, const nlohmann::ordered_json&) override;
};

/// TEST-ONLY stand-in until the real risk gate is ported: permits exactly the three in-process memory tools
/// (mcp__max__remember, mcp__max__forget, mcp__max__recall) and denies everything else.  The set is fixed.
class AllowList final : public Authorizer {
 public:
  AuthDecision authorize(const std::string& tool_name, const nlohmann::ordered_json& tool_input) override;
};

}  // namespace max::brain
