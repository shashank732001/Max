// UI Automation tools, tested against a fake UiBackend and a fake window Backend (no Windows UI is touched here).
#include <doctest/doctest.h>

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "desktop/ui_automation.hpp"

using nlohmann::json;
using namespace max::desktop;

namespace {

constexpr int64_t kWin = 1000;    // the window under test (the one in front)
constexpr int64_t kOther = 2000;  // another window
constexpr int64_t kOwn = 3000;    // Max's own window

struct FakeWin final : Backend {
  std::vector<Win> wins;
  std::optional<Foreground> fg;
  std::vector<std::vector<KeyEvent>> sent;
  int64_t clock = 0;
  std::vector<Win> windows() override {
    std::vector<Win> out = wins;
    for (auto& w : out) w.foreground = fg && fg->hwnd == w.hwnd;
    return out;
  }
  std::optional<Foreground> foreground() override { return fg; }
  void restore(int64_t) override {}
  void raise_window(int64_t h) override {
    for (const auto& w : wins)
      if (w.hwnd == h) fg = Foreground{h, w.process, w.title, "", w.pid};
  }
  void send(const std::vector<KeyEvent>& e) override { sent.push_back(e); }
  void close(int64_t) override {}
  void show(int64_t, int) override {}
  int64_t now_ms() override { return clock; }
  void sleep_ms(int ms) override { clock += ms; }
};

const char* op_name(UiOp op) {
  switch (op) {
    case UiOp::Invoke: return "Invoke";
    case UiOp::Toggle: return "Toggle";
    case UiOp::Select: return "Select";
    case UiOp::Expand: return "Expand";
    case UiOp::LegacyDefault: return "LegacyDefault";
    case UiOp::SetValue: return "SetValue";
    case UiOp::ReadValue: return "ReadValue";
    case UiOp::Focus: return "Focus";
    case UiOp::ClickCenter: return "ClickCenter";
  }
  return "?";
}

struct FakeUi final : UiBackend {
  std::map<int64_t, UiSnapshot> trees;
  std::set<int64_t> own;
  std::optional<UiFocus> focus;
  std::set<std::string> accept;               // operations that succeed
  std::map<std::string, std::string> failing;  // operation -> failure detail
  std::vector<std::string> calls;             // "Op:runtime_id", in call order (never text)
  std::vector<size_t> text_lengths;           // SetValue text lengths only
  std::string value_text = "fake value";
  std::function<void(const UiTarget&, UiOp)> on_act;

  UiSnapshot snapshot(int64_t hwnd, int max_depth, int max_nodes, int) override {
    auto it = trees.find(hwnd);
    if (it == trees.end()) throw OsError("no accessibility tree");
    const UiSnapshot& src = it->second;
    UiSnapshot s;
    std::vector<int> remap(src.nodes.size(), -1);
    for (size_t i = 0; i < src.nodes.size(); ++i) {
      const UiRaw& r = src.nodes[i];
      if (r.depth > max_depth) {
        s.backend_truncated = true;
        continue;
      }
      if (static_cast<int>(s.nodes.size()) >= max_nodes) {
        s.backend_truncated = true;
        break;
      }
      if (r.parent >= 0 && remap[static_cast<size_t>(r.parent)] < 0) continue;  // parent was cut
      UiRaw c = r;
      c.parent = r.parent < 0 ? -1 : remap[static_cast<size_t>(r.parent)];
      remap[i] = static_cast<int>(s.nodes.size());
      s.nodes.push_back(c);
    }
    s.backend_truncated = s.backend_truncated || src.backend_truncated;
    return s;
  }

  UiOpResult act(const UiTarget& t, UiOp op, const std::string& text) override {
    const std::string n = op_name(op);
    calls.push_back(n + ":" + t.runtime_id);
    if (op == UiOp::SetValue) text_lengths.push_back(text.size());
    if (on_act) on_act(t, op);
    UiOpResult r;
    if (auto f = failing.find(n); f != failing.end()) {
      r.status = UiOpStatus::Failed;
      r.detail = f->second;
      return r;
    }
    if (accept.count(n)) {
      r.status = UiOpStatus::Done;
      if (op == UiOp::ReadValue) r.value = value_text;
      return r;
    }
    return r;  // NotSupported
  }

  std::optional<UiFocus> focused() override { return focus; }
  bool is_own_window(int64_t h) override { return own.count(h) != 0 || h == 0; }
};

/// Appends a node and returns its index.  The runtime id is "7.<index+1>".
int add(UiSnapshot& s, int parent, const char* type, const char* name, const char* id = "", uint32_t pats = 0) {
  UiRaw r;
  r.parent = parent;
  r.depth = parent < 0 ? 0 : s.nodes[static_cast<size_t>(parent)].depth + 1;
  r.control_type = type;
  r.name = name;
  r.automation_id = id;
  r.patterns = pats;
  r.runtime_id = "7." + std::to_string(s.nodes.size() + 1);
  s.nodes.push_back(r);
  return static_cast<int>(s.nodes.size()) - 1;
}

/// A calculator-like window: root, a nameless pane, two buttons, a value field, a checkbox, an offscreen group.
UiSnapshot calc_tree() {
  UiSnapshot s;
  const int root = add(s, -1, "Window", "Calculator");
  const int pane = add(s, root, "Pane", "");
  add(s, pane, "Button", "Two", "num2Button", kPatInvoke);
  add(s, pane, "Button", "Plus", "plusButton", kPatInvoke);
  const int disp = add(s, pane, "Edit", "Display", "CalculatorResults", kPatValue);
  s.nodes[static_cast<size_t>(disp)].has_value = true;
  s.nodes[static_cast<size_t>(disp)].value = "5";
  const int cb = add(s, root, "CheckBox", "Remember", "", kPatToggle);
  s.nodes[static_cast<size_t>(cb)].toggle_state = "On";
  const int off = add(s, root, "Group", "Offscreen group");
  s.nodes[static_cast<size_t>(off)].offscreen = true;
  add(s, off, "Button", "Hidden", "", kPatInvoke);
  const int dis = add(s, root, "Button", "Greyed", "", kPatInvoke);
  s.nodes[static_cast<size_t>(dis)].enabled = false;
  return s;
}

struct Fixture {
  std::shared_ptr<FakeWin> be = std::make_shared<FakeWin>();
  std::shared_ptr<FakeUi> ui = std::make_shared<FakeUi>();
  UiRefTable refs;

  Fixture() {
    be->wins = {Win{kWin, "Calculator", "calc.exe", 100, false, false, false}, Win{kOther, "Other", "other.exe", 300, false, false, false},
                Win{kOwn, "Max", "max_desktop.exe", 200, false, false, false}};
    be->fg = Foreground{kWin, "calc.exe", "Calculator", "", 100};
    ui->trees[kWin] = calc_tree();
    ui->trees[kOther] = calc_tree();
    ui->own.insert(kOwn);
    ui->trees[kOwn] = calc_tree();
  }

  UiEnv env(std::optional<int64_t> approved = std::nullopt) {
    UiEnv e;
    e.be = be.get();
    e.ui = ui.get();
    e.refs = &refs;
    e.approved = approved;
    return e;
  }
};

/// The reference id on the outline line of the control with this name ("  e3 Button \"Two\"" -> "e3").
std::string ref_of(const std::string& text, const std::string& name) {
  const size_t p = text.find("\"" + name + "\"");
  if (p == std::string::npos) return "";
  size_t ls = text.rfind('\n', p);
  ls = ls == std::string::npos ? 0 : ls + 1;
  std::istringstream in(text.substr(ls, p - ls));
  std::string ref;
  in >> ref;
  return ref;
}

std::string rid_of(const UiSnapshot& s, const std::string& name) {
  for (const auto& r : s.nodes)
    if (r.name == name) return r.runtime_id;
  return "";
}

}  // namespace

// ------------------------------------------------------------------ classifier

namespace {
enum Want { S, D, N };
struct Case {
  const char* name;
  const char* id;
  Want want;
};
UiActionRisk to_risk(Want w) { return w == S ? UiActionRisk::Send : w == D ? UiActionRisk::Delete : UiActionRisk::Normal; }
}  // namespace

TEST_CASE("ui: classifier table (send, delete and near-miss names)") {
  static const Case table[] = {
      // Send: the owner's list
      {"Send", "", S}, {"Reply", "", S}, {"Reply all", "", S}, {"Forward", "", S}, {"Post", "", S}, {"Publish", "", S},
      {"Tweet", "", S}, {"Share", "", S}, {"Submit", "", S}, {"Pay now", "", S}, {"Buy now", "", S}, {"Purchase", "", S},
      {"Place order", "", S}, {"Checkout", "", S}, {"Donate", "", S}, {"Transfer", "", S}, {"Confirm payment", "", S},
      {"Sign", "", S}, {"Subscribe", "", S},
      // Send: decided (erring toward Send)
      {"Send email", "", S}, {"Share screen", "", S}, {"Post comment", "", S}, {"Send feedback", "", S}, {"Retweet", "", S},
      {"Check out", "", S}, {"Sign up", "", S}, {"Sign with Microsoft", "", S}, {"Reply to all", "", S}, {"Forward message", "", S},
      {"Confirm payment and send", "", S}, {"Donate now", "", S}, {"Send/Receive", "", S}, {"Submit order", "", S},
      {"", "SendButton", S}, {"", "btnSubmit", S}, {"", "submit-form", S}, {"Send", "btnSend", S}, {"Repost", "", S},
      {"SEND", "", S}, {"send", "", S}, {"Reply.", "", S}, {"(Share)", "", S},
      // Delete: the owner's list
      {"Delete", "", D}, {"Remove", "", D}, {"Erase", "", D}, {"Empty", "", D}, {"Empty Recycle Bin", "", D},
      {"Trash", "", D}, {"Move to Trash", "", D}, {"Uninstall", "", D}, {"Format", "", D}, {"Clear all", "", D},
      {"Permanently delete", "", D},
      // Delete: decided
      {"Delete file", "", D}, {"", "btnDelete", D},
      {"Remove from list", "", D}, {"Clear history", "", D}, {"Format disk", "", D}, {"Erase data", "", D}, {"Empty space", "", D},
      {"Clear cache", "", D}, {"Delete", "btnRemove", D},
      // Not deletes: dialog buttons that throw away an unsaved scratch document (the owner asks only for delete and send)
      {"Don't save", "", N}, {"Don" "\xE2\x80\x99" "t Save", "", N}, {"Do not save", "", N},
      {"Without saving", "", N}, {"Close without saving", "", N}, {"", "SecondaryButton_DontSave", N},
      // ...but Discard destroys uncommitted work (VS Code / GitHub Desktop "Discard Changes", a mail draft): it asks
      {"Discard", "", D}, {"Discard Changes", "", D}, {"Discard all changes", "", D}, {"Delete without saving", "", D}, {"Discard and close", "", D},
      // ...while real delete buttons beside them still are
      {"Delete file", "SecondaryButton", D}, {"Remove", "DontSave", D}, {"Move to Recycle Bin", "", D},
      // Near misses: Normal
      {"Send to back", "", N}, {"Send to front", "", N}, {"Clear search", "", N}, {"Clear", "", N}, {"Clear filter", "", N},
      {"Remove filter", "", N}, {"Remove filters", "", N}, {"Clear all filters", "", N}, {"Sign in", "", N}, {"Sign out", "", N},
      {"Sign-in", "", N}, {"Signature", "", N}, {"Signed in", "", N}, {"Shared with me", "", N}, {"Sent items", "", N},
      {"Deleted items", "", N}, {"Postal code", "", N}, {"Payment method", "", N}, {"Payments", "", N}, {"Buyer", "", N},
      {"Order", "", N}, {"Place", "", N}, {"Confirm", "", N}, {"OK", "", N}, {"Cancel", "", N}, {"Save", "", N}, {"Open", "", N},
      {"Print", "", N}, {"Undo", "", N}, {"Redo", "", N}, {"Two", "", N}, {"Plus", "", N}, {"Equals", "", N}, {"Settings", "", N},
      {"Format painter", "", N}, {"Format cells", "", N}, {"Unsubscribe", "", N}, {"Resend", "", N}, {"Reformat", "", N},
      {"Template", "", N}, {"Removed", "", N}, {"Discarded", "", N}, {"Retrieve", "", N}, {"Calculator", "", N},
      {"Forwarded", "", N}, {"Donation history", "", N}, {"Publisher", "", N}, {"Posts", "", N}, {"Transfers", "", N},
      {"Subscriptions", "", N}, {"Trashed", "", N}, {"Share", "btnSettings", S}, {"Emptying", "", N}, {"Preview", "", N},
  };
  CHECK(sizeof table / sizeof table[0] >= 60u);
  Foreground win;
  win.title = "Calculator";
  for (const auto& c : table) {
    CAPTURE(c.name);
    CAPTURE(c.id);
    UiElementInfo e;
    e.name = c.name;
    e.automation_id = c.id;
    e.control_type = "Button";
    CHECK(classify_ui_action("desktop_ui_click", e, win) == to_risk(c.want));
    CHECK(classify_ui_action("mcp__max__desktop_ui_set_text", e, win) == to_risk(c.want));
  }
}

TEST_CASE("ui: classifier uses the window title only for unnamed click and select targets") {
  UiElementInfo unnamed;
  unnamed.control_type = "Button";
  Foreground trash;
  trash.title = "Trash";
  Foreground inbox;
  inbox.title = "Inbox - Mail";
  CHECK(classify_ui_action("desktop_ui_click", unnamed, trash) == UiActionRisk::Delete);
  CHECK(classify_ui_action("desktop_ui_click", unnamed, inbox) == UiActionRisk::Normal);
  UiElementInfo named;
  named.name = "Two";
  CHECK(classify_ui_action("desktop_ui_click", named, trash) == UiActionRisk::Normal);
  CHECK(classify_ui_action("desktop_ui_set_text", unnamed, trash) == UiActionRisk::Normal);
}

TEST_CASE("ui: tokenizer splits camelCase and punctuation") {
  CHECK(ui_tokens("SendButton") == std::vector<std::string>{"send", "button"});
  CHECK(ui_tokens("btnSend") == std::vector<std::string>{"btn", "send"});
  CHECK(ui_tokens("submit-form") == std::vector<std::string>{"submit", "form"});
  CHECK(ui_tokens("Don't save") == std::vector<std::string>{"don", "t", "save"});
  CHECK(ui_tokens("XMLSend") == std::vector<std::string>{"xml", "send"});
}

// ------------------------------------------------------------------ tree, filter, truncation

TEST_CASE("ui: tree lists named controls with references, skips nameless and offscreen ones") {
  Fixture f;
  UiEnv env = f.env();
  const Outcome r = do_ui_tree(env, json{{"window", std::to_string(kWin)}});
  CHECK(r.ok);
  CHECK(r.text.find("\"Two\"") != std::string::npos);
  CHECK(r.text.find("\"Plus\"") != std::string::npos);
  CHECK(r.text.find("id=num2Button") != std::string::npos);
  CHECK(r.text.find("value=\"5\"") != std::string::npos);
  CHECK(r.text.find("Remember") != std::string::npos);
  CHECK(r.text.find(" on") != std::string::npos);
  CHECK(r.text.find("disabled") != std::string::npos);  // "Greyed"
  CHECK(r.text.find("Hidden") == std::string::npos);    // offscreen subtree
  CHECK(r.text.find("Pane") == std::string::npos);      // nameless decorative element is not listed
  CHECK(!ref_of(r.text, "Two").empty());
  CHECK(!ref_of(r.text, "Plus").empty());
  CHECK(r.text.find("(Outline truncated") == std::string::npos);
}

TEST_CASE("ui: tree truncates at the element limit and at the depth limit, and says so") {
  Fixture f;
  UiEnv env = f.env();
  const Outcome few = do_ui_tree(env, json{{"window", std::to_string(kWin)}, {"max_elements", 2}});
  CHECK(few.ok);
  CHECK(few.text.find("(Outline truncated: element limit 2") != std::string::npos);
  CHECK(few.text.find("\"Remember\"") == std::string::npos);
  // depth 1: the root's direct children only (the pane's children are deeper)
  const Outcome shallow = do_ui_tree(env, json{{"window", std::to_string(kWin)}, {"depth", 1}});
  CHECK(shallow.text.find("\"Two\"") == std::string::npos);
  CHECK(shallow.text.find("\"Remember\"") != std::string::npos);
  CHECK(shallow.text.find("(Outline truncated: the reader stopped at the depth limit 1") != std::string::npos);
}

TEST_CASE("ui: a filter returns only the matching controls, by name or control type") {
  Fixture f;
  UiEnv env = f.env();
  const Outcome r = do_ui_tree(env, json{{"window", std::to_string(kWin)}, {"filter", "button"}});
  CHECK(r.ok);
  CHECK(r.text.find("\"Two\"") != std::string::npos);
  CHECK(r.text.find("\"Plus\"") != std::string::npos);
  CHECK(r.text.find("\"Remember\"") == std::string::npos);
  CHECK(r.text.find("\"Display\"") == std::string::npos);
  const Outcome none = do_ui_tree(env, json{{"window", std::to_string(kWin)}, {"filter", "zzz"}});
  CHECK(none.text.find("0 control(s) shown") != std::string::npos);
}

TEST_CASE("ui: a new tree call for a window invalidates the references issued for it") {
  Fixture f;
  UiEnv env = f.env();
  const Outcome first = do_ui_tree(env, json{{"window", std::to_string(kWin)}});
  const std::string old_ref = ref_of(first.text, "Two");
  REQUIRE(!old_ref.empty());
  CHECK(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).ok);
  const Outcome r = do_ui_click(env, json{{"ref", old_ref}});
  CHECK(!r.ok);
  CHECK(r.text.find("Unknown or expired reference") != std::string::npos);
  // references of another window survive
  const Outcome other = do_ui_tree(env, json{{"window", std::to_string(kOther)}});
  const std::string other_ref = ref_of(other.text, "Two");
  CHECK(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).ok);
  f.ui->accept = {"Invoke"};
  CHECK(do_ui_click(env, json{{"ref", other_ref}}).ok);
}

TEST_CASE("ui: find matches by name part and control type with references") {
  Fixture f;
  UiEnv env = f.env();
  const Outcome r = do_ui_find(env, json{{"name", "plu"}, {"window", std::to_string(kWin)}});  // "Display" also has "pl"
  CHECK(r.ok);
  CHECK(r.text.find("Found 1 control(s)") != std::string::npos);
  CHECK(r.text.find("\"Plus\"") != std::string::npos);
  const Outcome typed = do_ui_find(env, json{{"control_type", "edit"}, {"window", std::to_string(kWin)}});
  CHECK(typed.text.find("\"Display\"") != std::string::npos);
  CHECK(!do_ui_find(env, json::object()).ok);
}

// ------------------------------------------------------------------ acting

TEST_CASE("ui: click by reference uses the Invoke pattern and reports it") {
  Fixture f;
  UiEnv env = f.env();
  const std::string ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "Two");
  f.ui->accept = {"Invoke"};
  const Outcome r = do_ui_click(env, json{{"ref", ref}});
  CHECK(r.ok);
  CHECK(r.text == "Clicked 'Two' (Button) using the Invoke pattern.");
  REQUIRE(f.ui->calls.size() == 1);
  CHECK(f.ui->calls[0] == "Invoke:" + rid_of(f.ui->trees[kWin], "Two"));
}

TEST_CASE("ui: pattern fallback order is Invoke, Toggle, SelectionItem, ExpandCollapse, legacy, then a click") {
  Fixture f;
  UiEnv env = f.env();
  UiSnapshot s;
  const int root = add(s, -1, "Window", "Win");
  const int all = add(s, root, "Button", "All", "", kPatInvoke | kPatToggle | kPatSelect | kPatExpand | kPatLegacy);
  s.nodes[static_cast<size_t>(all)].bounds = UiRect{10, 10, 50, 30};
  f.ui->trees[kWin] = s;
  const std::string rid = s.nodes[static_cast<size_t>(all)].runtime_id;
  const std::string ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "All");
  REQUIRE(!ref.empty());

  SUBCASE("Invoke fails, Toggle succeeds: Toggle is used and Invoke was tried first") {
    f.ui->failing["Invoke"] = "refused";
    f.ui->accept = {"Toggle"};
    const Outcome r = do_ui_click(env, json{{"ref", ref}});
    CHECK(r.ok);
    CHECK(r.text == "Clicked 'All' (Button) using the Toggle pattern.");
    REQUIRE(f.ui->calls.size() == 2);
    CHECK(f.ui->calls[0] == "Invoke:" + rid);
    CHECK(f.ui->calls[1] == "Toggle:" + rid);
  }
  SUBCASE("only the legacy default action succeeds: every earlier pattern was tried first, in order") {
    f.ui->accept = {"LegacyDefault"};
    const Outcome r = do_ui_click(env, json{{"ref", ref}});
    CHECK(r.text == "Clicked 'All' (Button) using the LegacyIAccessible default action.");
    REQUIRE(f.ui->calls.size() == 5);
    CHECK(f.ui->calls[0] == "Invoke:" + rid);
    CHECK(f.ui->calls[1] == "Toggle:" + rid);
    CHECK(f.ui->calls[2] == "Select:" + rid);
    CHECK(f.ui->calls[3] == "Expand:" + rid);
    CHECK(f.ui->calls[4] == "LegacyDefault:" + rid);
  }
  SUBCASE("no pattern works: the click at the centre is the last resort") {
    f.ui->accept = {"ClickCenter"};
    const Outcome r = do_ui_click(env, json{{"ref", ref}});
    CHECK(r.text == "Clicked 'All' (Button) using the click at its centre (SendInput, last resort).");
    CHECK(f.ui->calls.back() == "ClickCenter:" + rid);
  }
  SUBCASE("nothing works and there is no visible area: a clear failure") {
    s.nodes[static_cast<size_t>(all)].bounds = UiRect{};
    f.ui->trees[kWin] = s;
    const std::string ref2 = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "All");
    const Outcome r = do_ui_click(env, json{{"ref", ref2}});
    CHECK(!r.ok);
    CHECK(r.text.find("Could not activate 'All' (Button)") != std::string::npos);
  }
}

TEST_CASE("ui: pattern order only tries patterns the element has") {
  Fixture f;
  UiEnv env = f.env();
  UiSnapshot s;
  const int root = add(s, -1, "Window", "Win");
  const int tog = add(s, root, "CheckBox", "Agree", "", kPatToggle);
  s.nodes[static_cast<size_t>(tog)].bounds = UiRect{1, 1, 5, 5};
  f.ui->trees[kWin] = s;
  const std::string ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "Agree");
  f.ui->accept = {"Invoke", "Toggle", "ClickCenter"};
  const Outcome r = do_ui_click(env, json{{"ref", ref}});
  CHECK(r.text == "Clicked 'Agree' (CheckBox) using the Toggle pattern.");
  REQUIRE(f.ui->calls.size() == 1);  // Invoke was not even attempted: the element has no Invoke pattern
}

TEST_CASE("ui: a reference whose element changed name or type is refused (stale)") {
  Fixture f;
  UiEnv env = f.env();
  const std::string ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "Two");
  // the application renamed the button after the tree was read
  for (auto& n : f.ui->trees[kWin].nodes)
    if (n.name == "Two") n.name = "Three";
  f.ui->accept = {"Invoke"};
  const Outcome r = do_ui_click(env, json{{"ref", ref}});
  CHECK(!r.ok);
  CHECK(r.text.find("changed since the window was read") != std::string::npos);
  CHECK(f.ui->calls.empty());  // nothing was acted on
}

TEST_CASE("ui: a reference whose element disappeared is refused") {
  Fixture f;
  UiEnv env = f.env();
  const std::string ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "Plus");
  // the element no longer exists: no node carries its runtime id any more
  for (auto& n : f.ui->trees[kWin].nodes)
    if (n.name == "Plus") n.runtime_id = "gone";
  f.ui->accept = {"Invoke"};
  const Outcome r = do_ui_click(env, json{{"ref", ref}});
  CHECK(!r.ok);
  CHECK(r.text.find("is gone") != std::string::npos);
  CHECK(f.ui->calls.empty());
}

TEST_CASE("ui: an approval for another window refuses the action, the tree still reads") {
  Fixture f;
  UiEnv env = f.env(kOther);  // the gate approved the other window, the element is in kWin
  const std::string ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "Two");
  f.ui->accept = {"Invoke"};
  const Outcome r = do_ui_click(env, json{{"ref", ref}});
  CHECK(!r.ok);
  CHECK(r.text.find("not the one that was approved") != std::string::npos);
  CHECK(f.ui->calls.empty());
  CHECK(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).ok);
}

TEST_CASE("ui: Max's own windows are refused for acting, but may be read") {
  Fixture f;
  UiEnv env = f.env();
  f.ui->accept = {"Invoke"};
  const Outcome r = do_ui_click(env, json{{"name", "Two"}, {"window", std::to_string(kOwn)}});
  CHECK(!r.ok);
  CHECK(r.text.find("Max's own windows") != std::string::npos);
  CHECK(f.ui->calls.empty());
  CHECK(do_ui_tree(env, json{{"window", std::to_string(kOwn)}}).ok);
}

TEST_CASE("ui: password fields are refused for click, set_text and read") {
  Fixture f;
  UiSnapshot s;
  const int root = add(s, -1, "Window", "Login");
  const int pw = add(s, root, "Edit", "Password", "pwd", kPatValue);
  s.nodes[static_cast<size_t>(pw)].password = true;
  s.nodes[static_cast<size_t>(pw)].has_value = false;
  f.ui->trees[kWin] = s;
  UiEnv env = f.env();
  const std::string tree = do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text;
  CHECK(tree.find("password") != std::string::npos);
  const std::string ref = ref_of(tree, "Password");
  REQUIRE(!ref.empty());
  f.ui->accept = {"Invoke", "SetValue", "ReadValue", "Focus"};
  f.ui->value_text = "hunter2";
  CHECK(!do_ui_click(env, json{{"ref", ref}}).ok);
  CHECK(!do_ui_set_text(env, json{{"ref", ref}, {"text", "x"}}).ok);
  const Outcome read = do_ui_read(env, json{{"ref", ref}});
  CHECK(!read.ok);
  CHECK(read.text.find("password field") != std::string::npos);
  CHECK(read.text.find("hunter2") == std::string::npos);
  CHECK(f.ui->calls.empty());
}

TEST_CASE("ui: set_text uses the Value pattern and never echoes the text") {
  Fixture f;
  UiEnv env = f.env();
  const std::string ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "Display");
  f.ui->accept = {"SetValue"};
  const Outcome r = do_ui_set_text(env, json{{"ref", ref}, {"text", "Max 42"}});
  CHECK(r.ok);
  CHECK(r.text == "Set the text of 'Display' (Edit) to 6 characters using the Value pattern.");
  CHECK(r.text.find("Max 42") == std::string::npos);
  REQUIRE(f.ui->text_lengths.size() == 1);
  CHECK(f.ui->text_lengths[0] == 6);
  CHECK(f.be->sent.empty());  // no typing when the Value pattern worked
}

TEST_CASE("ui: set_text without a Value pattern focuses the field, selects all and types") {
  Fixture f;
  UiSnapshot s;
  const int root = add(s, -1, "Window", "Notes");
  add(s, root, "Edit", "Body", "body", 0);
  f.ui->trees[kWin] = s;
  UiEnv env = f.env();
  const std::string ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "Body");
  f.ui->accept = {"Focus"};
  const Outcome r = do_ui_set_text(env, json{{"ref", ref}, {"text", "secret words"}});
  CHECK(r.ok);
  CHECK(r.text == "Set the text of 'Body' (Edit) to 12 characters by typing (it has no Value pattern).");
  CHECK(r.text.find("secret") == std::string::npos);
  CHECK(!f.be->sent.empty());  // ctrl+a, then the text
  CHECK(f.ui->calls.back() == "Focus:" + rid_of(s, "Body"));
}

TEST_CASE("ui: set_text refuses a read-only field instead of typing into it") {
  Fixture f;
  UiEnv env = f.env();
  const std::string ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "Display");
  f.ui->failing["SetValue"] = "the field is read-only";
  const Outcome r = do_ui_set_text(env, json{{"ref", ref}, {"text", "x"}});
  CHECK(!r.ok);
  CHECK(r.text.find("read-only") != std::string::npos);
  CHECK(f.be->sent.empty());
}

TEST_CASE("ui: set_text refuses text over the typing limit") {
  Fixture f;
  UiEnv env = f.env();
  const std::string ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "Display");
  const std::string big(static_cast<size_t>(MAX_TYPE_CHARS) + 1, 'a');
  CHECK(!do_ui_set_text(env, json{{"ref", ref}, {"text", big}}).ok);
  CHECK(f.ui->calls.empty());
}

TEST_CASE("ui: read returns the value by reference, or the focused control with no arguments") {
  Fixture f;
  UiEnv env = f.env();
  const std::string ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "Display");
  f.ui->value_text = "5";
  f.ui->accept = {"ReadValue"};
  const Outcome r = do_ui_read(env, json{{"ref", ref}});
  CHECK(r.ok);
  CHECK(r.text == "The value of 'Display' (Edit) is: \"5\"");
  f.ui->focus = UiFocus{kWin, rid_of(f.ui->trees[kWin], "Display")};
  const Outcome focused = do_ui_read(env, json::object());
  CHECK(focused.ok);
  CHECK(focused.text == "The value of 'Display' (Edit) is: \"5\"");
  const Outcome name = do_ui_read(env, json{{"ref", ref}, {"property", "name"}});
  CHECK(name.text == "The name of 'Display' (Edit) is: \"Display\"");
  f.ui->focus.reset();
  CHECK(!do_ui_read(env, json::object()).ok);
}

TEST_CASE("ui: select chooses a list item by name under its container and refuses ambiguity") {
  Fixture f;
  UiSnapshot s;
  const int root = add(s, -1, "Window", "Dialog");
  const int list = add(s, root, "List", "Items", "items", kPatExpand);
  add(s, list, "ListItem", "Alpha", "", kPatSelect);
  add(s, list, "ListItem", "Beta", "", kPatSelect);
  add(s, root, "ListItem", "Beta", "", kPatSelect);  // a second "Beta" outside the list
  f.ui->trees[kWin] = s;
  UiEnv env = f.env();
  const std::string list_ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "Items");
  REQUIRE(!list_ref.empty());
  f.ui->accept = {"Select"};
  const Outcome r = do_ui_select(env, json{{"ref", list_ref}, {"item", "Alpha"}});
  CHECK(r.ok);
  CHECK(r.text == "Selected 'Alpha' (ListItem) using the SelectionItem pattern.");
  // "Beta" is under the list and outside it: found under the container first, so it is not ambiguous
  const Outcome beta = do_ui_select(env, json{{"ref", list_ref}, {"item", "Beta"}});
  CHECK(beta.ok);
  // without a container the window is searched and two "Beta" items are ambiguous
  const Outcome whole = do_ui_select(env, json{{"item", "Beta"}, {"window", std::to_string(kWin)}});
  CHECK(!whole.ok);
  CHECK(whole.text.find("2 items are named 'Beta'") != std::string::npos);
  CHECK(!do_ui_select(env, json{{"ref", list_ref}, {"item", "Gamma"}}).ok);
}

TEST_CASE("ui: select expands a collapsed menu when the item is not shown yet") {
  Fixture f;
  UiSnapshot s;
  const int root = add(s, -1, "Window", "Editor");
  add(s, root, "MenuItem", "File", "file", kPatExpand);
  f.ui->trees[kWin] = s;
  f.ui->on_act = [&](const UiTarget& t, UiOp op) {
    if (op == UiOp::Expand && t.name == "File") {
      // the popup appears once File is expanded (it is a sibling of the menu in this fake)
      UiSnapshot& tree = f.ui->trees[kWin];
      const int r0 = 0;
      add(tree, r0, "MenuItem", "Save As", "saveAs", kPatInvoke);
    }
  };
  f.ui->accept = {"Expand", "Invoke"};
  UiEnv env = f.env();
  const Outcome r = do_ui_select(env, json{{"name", "File"}, {"control_type", "MenuItem"}, {"item", "Save As"}});
  CHECK(r.ok);
  CHECK(r.text == "Selected 'Save As' (MenuItem) using the Invoke pattern.");
  REQUIRE(!f.ui->calls.empty());
  CHECK(f.ui->calls[0].rfind("Expand:", 0) == 0);
}

TEST_CASE("ui: a named control is looked up in the window in front by default") {
  Fixture f;
  UiEnv env = f.env();
  f.ui->accept = {"Invoke"};
  const Outcome r = do_ui_click(env, json{{"name", "Two"}});
  CHECK(r.ok);
  CHECK(r.text == "Clicked 'Two' (Button) using the Invoke pattern.");
  const Outcome none = do_ui_click(env, json{{"name", "Nope"}});
  CHECK(!none.ok);
  CHECK(none.text.find("No visible control named 'Nope'") != std::string::npos);
  CHECK(!do_ui_click(env, json{{"name", "Hidden"}}).ok);  // offscreen
}

TEST_CASE("ui: a disabled control is refused") {
  Fixture f;
  UiEnv env = f.env();
  f.ui->accept = {"Invoke"};
  const Outcome r = do_ui_click(env, json{{"name", "Greyed"}});
  CHECK(!r.ok);
  CHECK(r.text.find("is disabled") != std::string::npos);
  CHECK(f.ui->calls.empty());
}

TEST_CASE("ui: resolve_ui_target resolves without acting and matches the tool's view") {
  Fixture f;
  set_ui_runtime(f.be, f.ui);
  ui_refs().clear();
  UiEnv env{f.be.get(), f.ui.get(), &ui_refs(), std::nullopt};
  const std::string ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "Two");
  const auto info = resolve_ui_target("mcp__max__desktop_ui_click", json{{"ref", ref}});
  REQUIRE(info.has_value());
  CHECK(info->name == "Two");
  CHECK(info->control_type == "Button");
  CHECK(info->hwnd == kWin);
  CHECK(info->process == "calc.exe");
  CHECK(info->window_title == "Calculator");
  CHECK(info->ref == ref);
  CHECK(f.ui->calls.empty());  // no side effects
  CHECK(resolve_ui_target("desktop_ui_click", json{{"name", "Plus"}}).has_value());
  CHECK(!resolve_ui_target("desktop_ui_click", json{{"name", "Nope"}}).has_value());
  CHECK(!resolve_ui_target("desktop_ui_tree", json::object()).has_value());  // read-only tool: nothing to gate
  CHECK(!resolve_ui_target("desktop_ui_click", json{{"ref", "e999999"}}).has_value());
  set_ui_runtime(nullptr, nullptr);
  ui_refs().clear();
}

TEST_CASE("ui: resolve_ui_target refuses password fields and Max's own windows") {
  Fixture f;
  UiSnapshot s;
  const int root = add(s, -1, "Window", "Login");
  const int pw = add(s, root, "Edit", "Password", "pwd", kPatValue);
  s.nodes[static_cast<size_t>(pw)].password = true;
  f.ui->trees[kWin] = s;
  set_ui_runtime(f.be, f.ui);
  ui_refs().clear();
  UiEnv env{f.be.get(), f.ui.get(), &ui_refs(), std::nullopt};
  const std::string ref = ref_of(do_ui_tree(env, json{{"window", std::to_string(kWin)}}).text, "Password");
  CHECK(!resolve_ui_target("desktop_ui_set_text", json{{"ref", ref}, {"text", "x"}}).has_value());
  CHECK(!resolve_ui_target("desktop_ui_read", json{{"ref", ref}}).has_value());
  CHECK(!resolve_ui_target("desktop_ui_click", json{{"name", "Two"}, {"window", std::to_string(kOwn)}}).has_value());
  set_ui_runtime(nullptr, nullptr);
  ui_refs().clear();
}

TEST_CASE("ui: reference table keeps the number and the window, and forgets per window") {
  UiRefTable t;
  UiRefEntry a;
  a.target.hwnd = kWin;
  UiRefEntry b;
  b.target.hwnd = kOther;
  const std::string ra = t.add(a);
  const std::string rb = t.add(b);
  CHECK(ra != rb);
  CHECK(ra.size() > 1);
  CHECK(ra[0] == 'e');
  CHECK(t.get(ra).has_value());
  CHECK(!t.get("e0x").has_value());
  CHECK(!t.get("x1").has_value());
  CHECK(!t.get("").has_value());
  t.clear_window(kWin);
  CHECK(!t.get(ra).has_value());
  CHECK(t.get(rb).has_value());
}
