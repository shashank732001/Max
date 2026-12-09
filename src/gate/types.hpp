// maxgate: public data model of the risk gate (port of the public types in maxbot/riskgate.py).
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace max::gate {

/// Tool inputs / facts are JSON with the key order preserved (Python dicts iterate in insertion order and the gate's
/// rule order depends on it).
using Json = nlohmann::ordered_json;

constexpr int ALLOW = 0, CONFIRM = 1, REPEAT = 2, DENY = 3;

enum class Decision { Allow = 0, Confirm = 1, Repeat = 2, Deny = 3 };
const char* decision_name(Decision d);

struct Verdict {
  Decision decision = Decision::Deny;
  std::string reason;
  std::string spoken_summary;
  std::optional<std::string> challenge;
  std::vector<std::string> rules;
};

struct PolicyContext {
  std::string home, max_root, cwd, python_base;
  /// C++-ONLY (no Python counterpart): further program folders protected exactly like `max_root` (the running executable's
  /// folder, DLLs, models; the Python Max folder whose models are used in place).  Under one: writes DENY (P-SELF); a
  /// `data` folder directly below one is a vault folder (P-VAULT).  Empty = identical to the Python gate (parity corpus).
  std::vector<std::string> self_roots;
  std::vector<std::pair<std::string, std::string>> env;  // insertion order, like a Python dict
  std::vector<std::string> extra_confirm_tools;
  std::string profile = "strict";  // "strict" | "relaxed"
  bool allow_security_changes = false;
  /// C++-ONLY: Max's own audit.log / max.log are not readable by the tools (the Python gate allows reading them: P-AUDIT).
  /// The app sets this; false = identical to the Python gate (parity corpus).
  bool deny_audit_read = false;
  /// C++-ONLY: relaxed profile also asks before node `require('fs').rmSync(..)`, `InvokeVerb('delete')` and `wmic .. delete`
  /// (the Python gate lets them through).  The app sets this; false = identical to the Python gate (parity corpus).
  bool extra_delete_shapes = false;
  /// C++-ONLY: wildcards and recursive Grep/Glob that can reach Max's private data files (audit.log, max.log, ask.token,
  /// unlock.dpapi, unlock.fail, the vault files) are DENY like the literal path (P-VAULT).  The app sets this; false = identical
  /// to the Python gate (parity corpus).
  bool deny_data_reach = false;
  /// C++-ONLY: `[gate] block_mode = "ask"`.  A DENY verdict is turned into the strongest spoken confirmation (REPEAT: the owner
  /// repeats two random words, with a preface saying Max flagged it and may have misheard), EXCEPT Max's own secret material and
  /// credential extraction (P-VAULT, P-CRED, P-BROWSER, SH-CRED, GLOB-SECRET) and the fail-closed GATE-ERR, which stay DENY.  DESKTOP-MAX
  /// (typing into Max's own window) is a plain tool refusal telling the model to focus the target app.  The app sets this;
  /// false = identical to the Python gate (parity corpus).
  bool block_ask = false;
  /// C++-ONLY: the app's own watch_until / watch_list / watch_cancel tools (mcp__max__watch_*) only look at a window and queue the
  /// owner's follow-up; they are ALLOW with no spoken confirmation (the follow-up itself goes through the gate when it runs).  The app
  /// sets this; false = identical to the Python gate (parity corpus: every unknown mcp__max__ tool still asks, MCP-MAX).
  bool allow_watch_tools = false;
  /// C++-ONLY: the app's own screen_share tool (mcp__max__screen_share) talks to the Triton Screen Share app on this PC, which only shares to
  /// already-paired devices on the LAN, and the owner asks for it by voice; ALLOW with no spoken confirmation.  The app sets this;
  /// false = identical to the Python gate (parity corpus).
  bool allow_screen_share = false;
  /// C++-ONLY: the app's own reminder_set / reminder_list / reminder_cancel / desktop_system_status tools (mcp__max__*).  reminder_set only
  /// stores the owner's text (and optional follow-up); when it fires, the follow-up runs as a fresh, fully gated turn (same rule as
  /// watch_until).  desktop_system_status is read-only.  ALLOW with no spoken confirmation.  The app sets this; false = identical to the
  /// Python gate (parity corpus).
  bool allow_assistant_tools = false;

  /// ctx.env.get(key) (exact-case lookup)
  const std::string* env_get(const std::string& key) const;
};

struct Hit {
  int tier = 0;
  std::string rule, summary;
  int seg = -1;
  std::string cls, mode;
  std::optional<std::string> path;
  std::string tag;
  bool operator==(const Hit&) const = default;
};

struct Fg {
  int64_t hwnd = 0;
  std::string process, title, cls;
  int64_t pid = 0;
};

struct RelaxState {
  bool tainted = false;
  std::string taint_src;
  std::set<std::string> created;
  std::set<std::string> written;  // every file the model wrote or edited this session (run-what-you-wrote check)
  std::optional<std::pair<std::string, int64_t>> last_input;
  std::optional<Fg> fg;
  std::set<std::string> downloaded;
};

}  // namespace max::gate
