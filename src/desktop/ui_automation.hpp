// UI Automation control tools: desktop_ui_tree / _find / _click / _set_text / _read / _select.  The model sees and operates
// the controls of a window directly (Windows UI Automation COM API, Windows SDK only) instead of guessing coordinates
// from a screenshot.  The screenshot tool stays as the fallback.
//
//  * Pure logic (outline, filters, reference table, pattern fallback order, classifier) is behind the UiBackend interface
//    so it is tested with a fake backend (tests/desktop/test_ui.cpp).  ui_win32.cpp is the native implementation.
//  * Safety: every acting call re-resolves the element at call time and refuses when the window is not the one the
//    reference was issued for, when the window is Max's own, when the element is a password field, or when its name /
//    control type / automation id no longer match what the model was shown.  Element text and typed text are never logged.
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "desktop/desktop.hpp"

namespace max::desktop {

/// Pattern availability bits (UiRaw::patterns).
enum UiPattern : uint32_t {
  kPatInvoke = 1u,
  kPatToggle = 2u,
  kPatSelect = 4u,
  kPatExpand = 8u,
  kPatValue = 16u,
  kPatLegacy = 32u,
};

struct UiRect {
  int left = 0, top = 0, right = 0, bottom = 0;
  bool empty() const { return right <= left || bottom <= top; }
};

/// One element as the backend read it (before any limit, filter or skip).
struct UiRaw {
  int parent = -1;          // index of the parent in UiSnapshot::nodes; -1 for the window root
  int depth = 0;            // 0 = the window root
  std::string runtime_id;   // identity inside the window, e.g. "42.7.1"
  std::string name, automation_id, control_type, class_name;
  bool enabled = true, offscreen = false, password = false, focused = false;
  uint32_t patterns = 0;    // UiPattern bits
  UiRect bounds;
  bool has_value = false;   // Value pattern text was read (never for password fields)
  std::string value;
  std::string toggle_state;  // "On" | "Off" | "Indeterminate" | ""
};

struct UiSnapshot {
  std::vector<UiRaw> nodes;        // depth first, a parent always before its children
  bool backend_truncated = false;  // the backend stopped at its own depth / node / time cap
};

/// What the model was shown for an element; the backend checks these again in the same session before acting.
struct UiTarget {
  int64_t hwnd = 0;  // top-level window the element belongs to
  std::string runtime_id, name, control_type, automation_id;
};

enum class UiOp { Invoke, Toggle, Select, Expand, LegacyDefault, SetValue, ReadValue, Focus, ClickCenter };
enum class UiOpStatus { NotSupported, Done, Failed };
struct UiOpResult {
  UiOpStatus status = UiOpStatus::NotSupported;
  std::string detail;  // error text for Failed (never element text)
  std::string value;   // ReadValue result
};

struct UiFocus {
  int64_t hwnd = 0;
  std::string runtime_id;
};

class UiBackend {
 public:
  virtual ~UiBackend() = default;
  /// Reads the control view of a top-level window, depth first, stopping at max_depth / max_nodes / timeout_ms.
  /// Throws OsError when the window exposes no accessibility tree.
  virtual UiSnapshot snapshot(int64_t hwnd, int max_depth, int max_nodes, int timeout_ms) = 0;
  /// Performs one operation on the element.  Re-finds it by runtime id and checks name, control type and automation id.
  virtual UiOpResult act(const UiTarget& target, UiOp op, const std::string& text) = 0;
  virtual std::optional<UiFocus> focused() = 0;
  /// True for Max's own top-level windows and for its console window.
  virtual bool is_own_window(int64_t hwnd) = 0;
  /// The text of the window's terminal / document control (UIA Text pattern: a console or Windows Terminal screen), "" when it has
  /// none.  Read-only; used by the watch tools, which look at a window every couple of seconds.
  virtual std::string text_of(int64_t hwnd) {
    (void)hwnd;
    return {};
  }
};

std::shared_ptr<UiBackend> make_win32_ui_backend();

/// Element facts the gate and the app layer need (see resolve_ui_target / classify_ui_action).
struct UiElementInfo {
  int64_t hwnd = 0;
  std::string process;      // lower-cased exe name of the window's process
  std::string window_title;
  std::string ref;          // reference id the model used ("" when resolved by name)
  std::string name, automation_id, control_type;
  bool is_password = false;
};

/// One reference id issued by desktop_ui_tree / desktop_ui_find.  Valid until the next desktop_ui_tree call for its window.
struct UiRefEntry {
  UiTarget target;
  UiElementInfo info;
  uint32_t patterns = 0;
  bool enabled = true;
  bool offscreen = false;
  UiRect bounds;
};

class UiRefTable {
 public:
  /// Adds an entry and returns its reference id ("e<number>", unique for the process).
  std::string add(const UiRefEntry& entry);
  std::optional<UiRefEntry> get(const std::string& ref) const;
  /// Forgets every reference issued for the window (called when desktop_ui_tree reads that window again).
  void clear_window(int64_t hwnd);
  void clear();

 private:
  static constexpr size_t kMaxEntries = 2000;
  mutable std::mutex mu_;
  std::map<uint64_t, std::pair<std::string, UiRefEntry>> entries_;  // number -> (ref text, entry)
  uint64_t next_ = 1;
};

/// Everything a UI tool call needs.  `approved` is the window the gate saw when it approved this call (nullopt = none).
struct UiEnv {
  Backend* be = nullptr;
  UiBackend* ui = nullptr;
  UiRefTable* refs = nullptr;
  std::optional<int64_t> approved;
};

/// Tool entry points.  Never throw; errors are reported in the Outcome.
Outcome do_ui_tree(UiEnv& env, const nlohmann::json& args);
Outcome do_ui_find(UiEnv& env, const nlohmann::json& args);
Outcome do_ui_click(UiEnv& env, const nlohmann::json& args);
Outcome do_ui_set_text(UiEnv& env, const nlohmann::json& args);
Outcome do_ui_read(UiEnv& env, const nlohmann::json& args);
Outcome do_ui_select(UiEnv& env, const nlohmann::json& args);

/// The runtime the gate-facing functions below use.  register_desktop_tools() installs it.
void set_ui_runtime(std::shared_ptr<Backend> be, std::shared_ptr<UiBackend> ui);
UiRefTable& ui_refs();

enum class UiActionRisk { Normal, Send, Delete };

/// Resolves the element an acting UI tool would use, WITHOUT acting on it (read-only).  `tool_name` is the tool's name
/// ("desktop_ui_click" or "mcp__max__desktop_ui_click"); `input` is the tool's input.  nullopt when the element cannot be
/// resolved or the call would be refused (stale reference, own window, password field, ambiguous name, ...).
std::optional<UiElementInfo> resolve_ui_target(const std::string& tool_name, const nlohmann::json& input);

/// Classifies an action on a resolved element.  Send when the element's name or automation id (whole words, case-insensitive)
/// says it sends or commits something to other people or services; Delete when it says removal; Normal otherwise.
/// `window` is the window the element is in; it is used only for unnamed click / select targets (its title is checked).
UiActionRisk classify_ui_action(const std::string& tool_name, const UiElementInfo& element, const Foreground& window);

/// Test seam: the classifier's word lists are fixed; these expose the tokenizer for tests.
std::vector<std::string> ui_tokens(const std::string& text);

}  // namespace max::desktop
