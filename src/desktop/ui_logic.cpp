// UI Automation tool logic: the reference table, outline and filter, re-resolution checks, pattern fallback order, the six
// tools and the action classifier.  Native calls go through UiBackend (ui_win32.cpp); window listing, the foreground
// window and typing go through the existing Backend, so the existing approval rule (the window in front) applies too.
#include <algorithm>
#include <cctype>
#include <exception>
#include <memory>
#include <mutex>
#include <utility>

#include "desktop/ui_automation.hpp"

namespace max::desktop {

using nlohmann::json;

namespace {

constexpr int kMaxDepth = 30;
constexpr int kReadNodes = 1500;
constexpr int kTimeoutMs = 2500;
constexpr size_t kNameShown = 100;
constexpr size_t kValueShown = 80;
constexpr size_t kReadShown = 2000;
constexpr const char* kReadOnly = "the field is read-only";
constexpr const char* kPasswordRefusal =
    "Refused: that is a password field; these tools do not read or change it.";
constexpr const char* kOwnRefusal = "Refused: that is one of Max's own windows; nothing was done.";

Outcome ufail(std::string t) { return Outcome{false, std::move(t), {}}; }
Outcome ugood(std::string t) { return Outcome{true, std::move(t), {}}; }

std::string lower(std::string s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
  return s;
}
bool ci_equal(const std::string& a, const std::string& b) { return lower(a) == lower(b); }
bool ci_contains(const std::string& hay, const std::string& needle) {
  return lower(hay).find(lower(needle)) != std::string::npos;
}
std::string one_line(std::string s) {
  for (char& c : s)
    if (c == '\r' || c == '\n' || c == '\t') c = ' ';
  return s;
}
std::string shorten(const std::string& s, size_t n) {
  const std::string t = one_line(s);
  return cp_length(t) > n ? cp_prefix(t, n) + "..." : t;
}
std::string label_of(const UiElementInfo& e) { return e.name.empty() ? std::string("(no name)") : shorten(e.name, kNameShown); }
std::string type_of(const UiElementInfo& e) { return e.control_type.empty() ? std::string("Unknown") : e.control_type; }

std::string normalize_tool(const std::string& name) {
  const std::string p = "mcp__max__";
  return name.rfind(p, 0) == 0 ? name.substr(p.size()) : name;
}

std::optional<std::string> str_arg(const json& a, const char* key) {
  if (!a.is_object()) return std::nullopt;
  auto it = a.find(key);
  if (it == a.end() || !it->is_string() || it->get_ref<const std::string&>().empty()) return std::nullopt;
  return it->get<std::string>();
}

int int_arg(const json& a, const char* key, int def, int lo, int hi) {
  if (!a.is_object()) return def;
  auto it = a.find(key);
  if (it == a.end() || !it->is_number()) return def;
  return static_cast<int>(std::clamp(it->get<double>(), static_cast<double>(lo), static_cast<double>(hi)));
}

bool all_digits(const std::string& s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

/// The window named by 'window' (handle id or title / program part), else the window in front.
std::pair<std::optional<Win>, std::string> pick_window(Backend& be, const json& a) {
  auto wins = be.windows();
  if (auto w = str_arg(a, "window")) {
    if (all_digits(*w)) return match_window(wins, std::nullopt, json(*w));
    return match_window(wins, w);
  }
  auto fg = be.foreground();
  if (!fg) return {std::nullopt, "no window is in front"};
  for (const auto& w : wins)
    if (w.hwnd == fg->hwnd) return {w, ""};
  return {std::nullopt, "the window in front is not a listed window"};
}

std::pair<std::string, std::string> window_meta(Backend& be, int64_t hwnd) {
  for (const auto& w : be.windows())
    if (w.hwnd == hwnd) return {w.title, w.process};
  return {"", ""};
}

/// The snapshot of a window, or nullptr with `err` set (the window exposes no tree, or did not answer in time).
std::shared_ptr<const UiSnapshot> read_window(UiEnv& env, int64_t hwnd, std::string& err, int depth = kMaxDepth) {
  try {
    return std::make_shared<UiSnapshot>(env.ui->snapshot(hwnd, depth, kReadNodes, kTimeoutMs));
  } catch (const std::exception&) {
    err = "Could not read the controls of that window (it may not expose them to Windows UI Automation). Use desktop_screenshot instead.";
    return nullptr;
  }
}

std::optional<size_t> find_runtime(const UiSnapshot& s, const std::string& rid) {
  for (size_t i = 0; i < s.nodes.size(); ++i)
    if (s.nodes[i].runtime_id == rid) return i;
  return std::nullopt;
}

bool is_under(const UiSnapshot& s, size_t i, size_t c) {
  for (int p = s.nodes[i].parent; p >= 0; p = s.nodes[static_cast<size_t>(p)].parent)
    if (static_cast<size_t>(p) == c) return true;
  return false;
}

UiRefEntry make_entry(const UiSnapshot& s, size_t i, int64_t hwnd, const std::string& title, const std::string& process) {
  const UiRaw& r = s.nodes[i];
  UiRefEntry e;
  e.target = UiTarget{hwnd, r.runtime_id, r.name, r.control_type, r.automation_id};
  e.info = UiElementInfo{hwnd, process, title, "", r.name, r.automation_id, r.control_type, r.password};
  e.patterns = r.patterns;
  e.enabled = r.enabled;
  e.offscreen = r.offscreen;
  e.bounds = r.bounds;
  return e;
}

// ------------------------------------------------------------------ outline

struct TreeOptions {
  int depth = 12;
  int max_elements = 250;
  std::string filter;
};

struct Outline {
  std::vector<size_t> shown;
  bool truncated = false;
  std::string reason;
};

/// Controls that are worth showing even without a name (fields and value controls).
bool input_like(const std::string& ct) {
  return ct == "Edit" || ct == "Document" || ct == "ComboBox" || ct == "Slider" || ct == "Spinner" || ct == "CheckBox" ||
         ct == "RadioButton";
}

/// Control view only: offscreen subtrees and nameless decorative elements are skipped (their children are still looked at),
/// elements deeper than the depth limit are dropped, the element limit and an optional filter apply.
Outline select_outline(const UiSnapshot& s, const TreeOptions& o) {
  Outline out;
  const size_t n = s.nodes.size();
  std::vector<char> hidden(n, 0);
  for (size_t i = 0; i < n; ++i) {
    const UiRaw& r = s.nodes[i];
    if (r.parent >= 0 && hidden[static_cast<size_t>(r.parent)]) {
      hidden[i] = 1;
      continue;
    }
    if (r.offscreen) {
      hidden[i] = 1;
      continue;
    }
    if (r.depth > o.depth) {
      hidden[i] = 1;
      out.truncated = true;
      out.reason = "depth limit " + std::to_string(o.depth);
      continue;
    }
    const bool nameless = r.name.empty() && r.automation_id.empty() && !input_like(r.control_type);
    if (nameless) continue;
    const bool passes = o.filter.empty() || ci_contains(r.name, o.filter) || ci_contains(r.control_type, o.filter);
    if (!passes) continue;
    if (out.shown.size() >= static_cast<size_t>(o.max_elements)) {
      out.truncated = true;
      out.reason = "element limit " + std::to_string(o.max_elements);
      continue;
    }
    out.shown.push_back(i);
  }
  if (s.backend_truncated && !out.truncated) {
    out.truncated = true;
    out.reason = "the reader stopped at the depth limit " + std::to_string(o.depth) + " or at its size cap";
  }
  return out;
}

/// An element is offscreen when it or any ancestor says so (the outline and the name lookups skip whole subtrees).
bool offscreen_in(const UiSnapshot& s, size_t i) {
  for (int p = static_cast<int>(i); p >= 0; p = s.nodes[static_cast<size_t>(p)].parent)
    if (s.nodes[static_cast<size_t>(p)].offscreen) return true;
  return false;
}

std::string render_line(const std::string& ref, const UiRaw& r, int indent) {
  std::string line(static_cast<size_t>(std::min(indent, 20)) * 2, ' ');
  line += ref + " " + (r.control_type.empty() ? std::string("Unknown") : r.control_type);
  line += " \"" + (r.name.empty() ? std::string("") : shorten(r.name, kNameShown)) + "\"";
  if (!r.automation_id.empty()) line += " id=" + shorten(r.automation_id, 60);
  if (!r.enabled) line += " disabled";
  if (r.focused) line += " focused";
  if (r.password) {
    line += " password";
  } else if (r.has_value) {
    line += " value=\"" + shorten(r.value, kValueShown) + "\"";
  }
  if (!r.toggle_state.empty()) line += " " + lower(r.toggle_state);
  return line;
}

// ------------------------------------------------------------------ locating an element

struct Located {
  UiTarget target;
  UiElementInfo info;
  std::shared_ptr<const UiSnapshot> snap;
  size_t index = 0;
  bool enabled = true, offscreen = false;
  UiRect bounds;
  uint32_t patterns = 0;
};
using LocateResult = std::pair<std::optional<Located>, std::string>;

Located make_located(std::shared_ptr<const UiSnapshot> snap, size_t idx, int64_t hwnd, const std::string& title,
                     const std::string& process, const std::string& ref) {
  const UiRaw& r = snap->nodes[idx];
  Located L;
  L.target = UiTarget{hwnd, r.runtime_id, r.name, r.control_type, r.automation_id};
  L.info = UiElementInfo{hwnd, process, title, ref, r.name, r.automation_id, r.control_type, r.password};
  L.enabled = r.enabled;
  L.offscreen = r.offscreen;
  L.bounds = r.bounds;
  L.patterns = r.patterns;
  L.index = idx;
  L.snap = std::move(snap);
  return L;
}

/// Acting calls: the window must be the approved one (when the gate gave one) and must not be Max's own.
bool window_ok_for_act(UiEnv& env, int64_t hwnd, std::string& err) {
  if (env.approved && *env.approved != hwnd) {
    err = "Refused: the window is not the one that was approved; nothing was done.";
    return false;
  }
  if (env.ui->is_own_window(hwnd)) {
    err = kOwnRefusal;
    return false;
  }
  return true;
}

LocateResult locate_by_ref(UiEnv& env, const std::string& ref, bool acting) {
  auto e = env.refs->get(ref);
  if (!e) return {std::nullopt, "Unknown or expired reference '" + ref + "'. Call desktop_ui_tree or desktop_ui_find on the window first."};
  std::string err;
  if (acting && !window_ok_for_act(env, e->target.hwnd, err)) return {std::nullopt, err};
  if (e->info.is_password) return {std::nullopt, kPasswordRefusal};
  auto sp = read_window(env, e->target.hwnd, err);
  if (!sp) return {std::nullopt, err};
  auto idx = find_runtime(*sp, e->target.runtime_id);
  if (!idx) return {std::nullopt, "The element '" + ref + "' is gone; call desktop_ui_tree again."};
  const UiRaw& r = sp->nodes[*idx];
  if (r.name != e->target.name || r.control_type != e->target.control_type || r.automation_id != e->target.automation_id)
    return {std::nullopt, "Refused: the element '" + ref + "' changed since the window was read (name, type or id differs); call desktop_ui_tree again."};
  if (r.password) return {std::nullopt, kPasswordRefusal};
  auto meta = window_meta(*env.be, e->target.hwnd);
  return {make_located(sp, *idx, e->target.hwnd, meta.first, meta.second, ref), ""};
}

LocateResult locate_by_name(UiEnv& env, const json& a, const std::string& name, bool acting) {
  auto [win, why] = pick_window(*env.be, a);
  if (!win) return {std::nullopt, "Could not find the window: " + why + "."};
  std::string err;
  if (acting && !window_ok_for_act(env, win->hwnd, err)) return {std::nullopt, err};
  auto sp = read_window(env, win->hwnd, err);
  if (!sp) return {std::nullopt, err};
  const auto type = str_arg(a, "control_type");
  std::vector<size_t> hits;
  for (size_t i = 0; i < sp->nodes.size(); ++i) {
    const UiRaw& r = sp->nodes[i];
    if (!ci_equal(r.name, name) || offscreen_in(*sp, i)) continue;
    if (type && !ci_equal(r.control_type, *type)) continue;
    hits.push_back(i);
  }
  const std::string where = "'" + shorten(win->title, 60) + "'";
  if (hits.empty())
    return {std::nullopt, "No visible control named '" + shorten(name, 60) + "' in " + where + ". Use desktop_ui_find to see its controls."};
  if (hits.size() > 1)
    return {std::nullopt, std::to_string(hits.size()) + " controls are named '" + shorten(name, 60) + "' in " + where +
                              "; use a reference id from desktop_ui_find to pick one."};
  if (sp->nodes[hits[0]].password) return {std::nullopt, kPasswordRefusal};
  return {make_located(sp, hits[0], win->hwnd, win->title, win->process, ""), ""};
}

LocateResult locate_focused(UiEnv& env) {
  auto f = env.ui->focused();
  if (!f) return {std::nullopt, "No control has the keyboard focus."};
  std::string err;
  auto sp = read_window(env, f->hwnd, err);
  if (!sp) return {std::nullopt, err};
  auto idx = find_runtime(*sp, f->runtime_id);
  if (!idx) return {std::nullopt, "The focused control could not be found in its window."};
  if (sp->nodes[*idx].password) return {std::nullopt, kPasswordRefusal};
  auto meta = window_meta(*env.be, f->hwnd);
  return {make_located(sp, *idx, f->hwnd, meta.first, meta.second, ""), ""};
}

/// ref, else name (+ control_type, + window), else (when allowed) the focused control.
LocateResult locate(UiEnv& env, const json& a, bool acting, bool allow_focus) {
  if (auto ref = str_arg(a, "ref")) return locate_by_ref(env, *ref, acting);
  if (auto name = str_arg(a, "name")) return locate_by_name(env, a, *name, acting);
  if (allow_focus) return locate_focused(env);
  return {std::nullopt, "Give a reference id ('ref' from desktop_ui_tree or desktop_ui_find) or a control 'name'."};
}

/// The item for desktop_ui_select: searched under the container (ref or name) first, then in the whole window; a collapsed
/// container is expanded once and searched again.
LocateResult locate_select_item(UiEnv& env, const json& a) {
  auto item = str_arg(a, "item");
  if (!item) return {std::nullopt, "Give the item's name in 'item'."};
  const bool has_container = str_arg(a, "ref") || str_arg(a, "name");
  std::optional<Located> container;
  int64_t hwnd = 0;
  std::string title, process, err;
  std::shared_ptr<const UiSnapshot> sp;
  if (has_container) {
    auto c = locate(env, a, true, false);
    if (!c.first) return {std::nullopt, c.second};
    container = std::move(c.first);
    hwnd = container->target.hwnd;
    title = container->info.window_title;
    process = container->info.process;
    sp = container->snap;
  } else {
    auto [win, why] = pick_window(*env.be, a);
    if (!win) return {std::nullopt, "Could not find the window: " + why + "."};
    if (!window_ok_for_act(env, win->hwnd, err)) return {std::nullopt, err};
    hwnd = win->hwnd;
    title = win->title;
    process = win->process;
    sp = read_window(env, hwnd, err);
    if (!sp) return {std::nullopt, err};
  }
  auto search = [&](const UiSnapshot& s, std::optional<size_t> under) {
    std::vector<size_t> hits;
    for (size_t i = 0; i < s.nodes.size(); ++i) {
      if (!ci_equal(s.nodes[i].name, *item) || offscreen_in(s, i)) continue;
      if (under && !is_under(s, i, *under)) continue;
      hits.push_back(i);
    }
    return hits;
  };
  std::optional<size_t> cidx;
  if (container) cidx = container->index;
  auto hits = search(*sp, cidx);
  if (hits.empty() && container) hits = search(*sp, std::nullopt);
  if (hits.empty() && container && container->enabled && (container->patterns & kPatExpand)) {
    if (env.ui->act(container->target, UiOp::Expand, "").status == UiOpStatus::Done) {
      auto s2 = read_window(env, hwnd, err);
      if (!s2) return {std::nullopt, err};
      const auto c2 = find_runtime(*s2, container->target.runtime_id);
      hits = search(*s2, c2);
      if (hits.empty()) hits = search(*s2, std::nullopt);
      sp = s2;
    }
  }
  const std::string where = "'" + shorten(title, 60) + "'";
  if (hits.empty()) return {std::nullopt, "No item named '" + shorten(*item, 60) + "' in " + where + "."};
  if (hits.size() > 1)
    return {std::nullopt, std::to_string(hits.size()) + " items are named '" + shorten(*item, 60) + "' in " + where +
                              "; use desktop_ui_find to get a reference id for the one you want."};
  if (sp->nodes[hits[0]].password) return {std::nullopt, kPasswordRefusal};
  return {make_located(sp, hits[0], hwnd, title, process, ""), ""};
}

// ------------------------------------------------------------------ pattern fallback order

struct Step {
  UiOp op;
  uint32_t pattern;  // 0 = no pattern needed (the click)
  const char* label;
};

// Activation: Invoke, then Toggle / SelectionItem / ExpandCollapse / LegacyIAccessible, and a click in the centre last.
constexpr Step kActivate[] = {
    {UiOp::Invoke, kPatInvoke, "Invoke pattern"},
    {UiOp::Toggle, kPatToggle, "Toggle pattern"},
    {UiOp::Select, kPatSelect, "SelectionItem pattern"},
    {UiOp::Expand, kPatExpand, "ExpandCollapse pattern"},
    {UiOp::LegacyDefault, kPatLegacy, "LegacyIAccessible default action"},
    {UiOp::ClickCenter, 0, "click at its centre (SendInput, last resort)"},
};
// Choosing an item: SelectionItem first (list, tab, combo), then Invoke (menu items), then the rest.
constexpr Step kSelect[] = {
    {UiOp::Select, kPatSelect, "SelectionItem pattern"},
    {UiOp::Invoke, kPatInvoke, "Invoke pattern"},
    {UiOp::Expand, kPatExpand, "ExpandCollapse pattern"},
    {UiOp::Toggle, kPatToggle, "Toggle pattern"},
    {UiOp::LegacyDefault, kPatLegacy, "LegacyIAccessible default action"},
    {UiOp::ClickCenter, 0, "click at its centre (SendInput, last resort)"},
};

struct ChainOutcome {
  bool done = false;
  std::string label;
  std::string why;
};

ChainOutcome run_chain(UiEnv& env, const Located& L, const Step* steps, size_t n) {
  ChainOutcome out;
  for (size_t k = 0; k < n; ++k) {
    const Step& s = steps[k];
    if (s.op == UiOp::ClickCenter) {
      if (!L.enabled || L.offscreen || L.bounds.empty()) continue;
    } else if ((L.patterns & s.pattern) == 0) {
      continue;
    }
    const UiOpResult r = env.ui->act(L.target, s.op, "");
    if (r.status == UiOpStatus::Done) {
      out.done = true;
      out.label = s.label;
      return out;
    }
    if (r.status == UiOpStatus::Failed)
      out.why += (out.why.empty() ? "" : "; ") + std::string(s.label) + ": " + one_line(r.detail);
  }
  return out;
}

// ------------------------------------------------------------------ process-wide runtime (for resolve_ui_target)

struct Runtime {
  std::mutex mu;
  std::shared_ptr<Backend> be;
  std::shared_ptr<UiBackend> ui;
  UiRefTable refs;
};
Runtime& rt() {
  static Runtime r;
  return r;
}

// ------------------------------------------------------------------ action classifier

// Phrases that are NOT a send / delete even though they contain one: they are neutralised before matching.
const std::vector<std::vector<std::string>> kNeutral = {
    {"send", "to", "back"},       {"send", "to", "front"},     {"send", "backward"},      {"send", "backwards"},
    {"sign", "in"},               {"sign", "out"},             {"sign", "off"},           {"remove", "filter"},
    {"remove", "filters"},        {"clear", "all", "filter"},  {"clear", "all", "filters"}, {"format", "painter"},
    {"format", "cells"},
};
// Send: the words of the owner's list, plus check out and the re-share words.
const std::vector<std::vector<std::string>> kSendPhrases = {
    {"send"},    {"reply"},     {"reply", "all"}, {"forward"},  {"post"},     {"publish"},   {"tweet"},     {"retweet"},
    {"repost"},  {"share"},     {"submit"},       {"pay"},      {"buy"},      {"purchase"},  {"place", "order"},
    {"checkout"}, {"check", "out"}, {"donate"},   {"transfer"}, {"confirm", "payment"}, {"sign"}, {"subscribe"},
};
// Delete: the words of the owner's list, plus discard (Discard Changes destroys uncommitted work) and clear history / cache / data.  "Don't Save" and "Without saving"
// are NOT deletes (closing an unsaved scratch document), unless combined with a delete word ("Delete without saving").
const std::vector<std::vector<std::string>> kDeletePhrases = {
    {"delete"},  {"remove"},        {"erase"},            {"empty"},       {"trash"},     {"uninstall"},
    {"format"},  {"discard"},  {"clear", "all"},  {"permanently"},      {"clear", "history"}, {"clear", "cache"}, {"clear", "data"},
    {"to", "recycle", "bin"},
};

bool matches_at(const std::vector<std::string>& toks, size_t at, const std::vector<std::string>& phrase) {
  if (at + phrase.size() > toks.size()) return false;
  for (size_t k = 0; k < phrase.size(); ++k)
    if (toks[at + k] != phrase[k]) return false;
  return true;
}

std::vector<std::string> neutralise(const std::vector<std::string>& toks) {
  std::vector<std::string> out;
  for (size_t i = 0; i < toks.size();) {
    bool hit = false;
    for (const auto& p : kNeutral) {
      if (matches_at(toks, i, p)) {
        out.push_back("_neutral_");
        i += p.size();
        hit = true;
        break;
      }
    }
    if (!hit) out.push_back(toks[i++]);
  }
  return out;
}

bool has_phrase(const std::vector<std::string>& toks, const std::vector<std::vector<std::string>>& list) {
  for (const auto& p : list)
    for (size_t i = 0; i < toks.size(); ++i)
      if (matches_at(toks, i, p)) return true;
  return false;
}

}  // namespace

// ============================================================================================ public API

std::string UiRefTable::add(const UiRefEntry& entry) {
  std::lock_guard<std::mutex> lk(mu_);
  const uint64_t n = next_++;
  const std::string ref = "e" + std::to_string(n);
  entries_.emplace(n, std::make_pair(ref, entry));
  while (entries_.size() > kMaxEntries) entries_.erase(entries_.begin());
  return ref;
}

std::optional<UiRefEntry> UiRefTable::get(const std::string& ref) const {
  if (ref.size() < 2 || ref.size() > 20 || ref[0] != 'e') return std::nullopt;
  uint64_t n = 0;
  for (size_t i = 1; i < ref.size(); ++i) {
    if (ref[i] < '0' || ref[i] > '9') return std::nullopt;
    n = n * 10 + static_cast<uint64_t>(ref[i] - '0');
  }
  std::lock_guard<std::mutex> lk(mu_);
  auto it = entries_.find(n);
  if (it == entries_.end() || it->second.first != ref) return std::nullopt;
  return it->second.second;
}

void UiRefTable::clear_window(int64_t hwnd) {
  std::lock_guard<std::mutex> lk(mu_);
  for (auto it = entries_.begin(); it != entries_.end();) {
    if (it->second.second.target.hwnd == hwnd)
      it = entries_.erase(it);
    else
      ++it;
  }
}

void UiRefTable::clear() {
  std::lock_guard<std::mutex> lk(mu_);
  entries_.clear();
}

void set_ui_runtime(std::shared_ptr<Backend> be, std::shared_ptr<UiBackend> ui) {
  Runtime& r = rt();
  std::lock_guard<std::mutex> lk(r.mu);
  r.be = std::move(be);
  r.ui = std::move(ui);
}

UiRefTable& ui_refs() { return rt().refs; }

std::vector<std::string> ui_tokens(const std::string& text) {
  // camelCase / PascalCase split: "SendButton" -> "Send Button", "btnSend" -> "btn Send", "XMLSend" -> "XML Send"
  std::string spaced;
  for (size_t i = 0; i < text.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (i > 0 && std::isupper(c)) {
      const unsigned char p = static_cast<unsigned char>(text[i - 1]);
      const bool next_lower = i + 1 < text.size() && std::islower(static_cast<unsigned char>(text[i + 1]));
      if (std::islower(p) || std::isdigit(p) || (std::isupper(p) && next_lower)) spaced += ' ';
    }
    spaced += static_cast<char>(c);
  }
  std::vector<std::string> out;
  std::string cur;
  for (unsigned char c : spaced) {
    if (c < 0x80 && std::isalnum(c)) {
      cur += static_cast<char>(std::tolower(c));
    } else if (!cur.empty()) {
      out.push_back(cur);
      cur.clear();
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

UiActionRisk classify_ui_action(const std::string& tool_name, const UiElementInfo& el, const Foreground& window) {
  const std::string tn = normalize_tool(tool_name);
  const bool unnamed = el.name.empty() && el.automation_id.empty();
  // An unnamed control gives nothing to classify: for a click or a choice, the window's title is the only context.
  const std::string text = (unnamed && (tn == "desktop_ui_click" || tn == "desktop_ui_select")) ? window.title
                                                                                              : el.name + " " + el.automation_id;
  const auto toks = neutralise(ui_tokens(text));
  if (has_phrase(toks, kSendPhrases)) return UiActionRisk::Send;
  if (has_phrase(toks, kDeletePhrases)) return UiActionRisk::Delete;
  return UiActionRisk::Normal;
}

std::optional<UiElementInfo> resolve_ui_target(const std::string& tool_name, const json& input) {
  const std::string tn = normalize_tool(tool_name);
  if (tn != "desktop_ui_click" && tn != "desktop_ui_set_text" && tn != "desktop_ui_select" && tn != "desktop_ui_read")
    return std::nullopt;
  Runtime& r = rt();
  std::shared_ptr<Backend> be;
  std::shared_ptr<UiBackend> ui;
  {
    std::lock_guard<std::mutex> lk(r.mu);
    be = r.be;
    ui = r.ui;
  }
  if (!be || !ui) return std::nullopt;
  UiEnv env{be.get(), ui.get(), &r.refs, std::nullopt};
  const json a = input.is_object() ? input : json::object();
  try {
    LocateResult res;
    if (tn == "desktop_ui_select")
      res = locate_select_item(env, a);
    else if (tn == "desktop_ui_read")
      res = locate(env, a, false, true);
    else
      res = locate(env, a, true, false);
    if (!res.first) return std::nullopt;
    return res.first->info;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

// ============================================================================================ tools

Outcome do_ui_tree(UiEnv& env, const json& a) {
  auto [win, why] = pick_window(*env.be, a);
  if (!win) return ufail("Could not read the controls: " + why + ".");
  TreeOptions opt;
  opt.depth = int_arg(a, "depth", 12, 1, kMaxDepth);
  opt.max_elements = int_arg(a, "max_elements", 250, 1, 500);
  opt.filter = str_arg(a, "filter").value_or("");
  std::shared_ptr<const UiSnapshot> sp;
  std::string err;
  try {
    sp = std::make_shared<UiSnapshot>(env.ui->snapshot(win->hwnd, opt.depth, kReadNodes, kTimeoutMs));
  } catch (const std::exception&) {
    return ufail("Could not read the controls of '" + shorten(win->title, 60) +
                 "': it does not expose them to Windows UI Automation (or did not answer in time). Use desktop_screenshot instead.");
  }
  const Outline ol = select_outline(*sp, opt);
  env.refs->clear_window(win->hwnd);  // references from the previous read of this window are no longer valid
  std::string text = "Window '" + shorten(win->title, 80) + "' (" + (win->process.empty() ? "?" : win->process) + ", handle " +
                     std::to_string(win->hwnd) + "): " + std::to_string(ol.shown.size()) + " control(s) shown" +
                     (opt.filter.empty() ? "" : " matching '" + shorten(opt.filter, 40) + "'") + ".";
  if (sp->nodes.empty()) return ugood(text + " The window exposes no controls.");
  for (size_t i : ol.shown) {
    const std::string ref = env.refs->add(make_entry(*sp, i, win->hwnd, win->title, win->process));
    text += "\n" + render_line(ref, sp->nodes[i], opt.filter.empty() ? sp->nodes[i].depth : 0);
  }
  if (ol.truncated) text += "\n(Outline truncated: " + ol.reason + ". Raise max_elements or depth, or give a filter.)";
  text += "\nUse these reference ids with desktop_ui_click, desktop_ui_set_text, desktop_ui_read or desktop_ui_select; "
          "they stay valid until the next desktop_ui_tree call for this window.";
  return ugood(text);
}

Outcome do_ui_find(UiEnv& env, const json& a) {
  const auto name = str_arg(a, "name");
  const auto type = str_arg(a, "control_type");
  if (!name && !type) return ufail("Give a 'name' (part of the control's name) or a 'control_type' to look for.");
  const int max_results = int_arg(a, "max_results", 20, 1, 50);
  auto [win, why] = pick_window(*env.be, a);
  if (!win) return ufail("Could not search: " + why + ".");
  std::string err;
  auto sp = read_window(env, win->hwnd, err);
  if (!sp) return ufail(err);
  std::vector<size_t> hits;
  for (size_t i = 0; i < sp->nodes.size(); ++i) {
    const UiRaw& r = sp->nodes[i];
    if (offscreen_in(*sp, i)) continue;
    if (name && !ci_contains(r.name, *name)) continue;
    if (type && !ci_equal(r.control_type, *type)) continue;
    hits.push_back(i);
  }
  const std::string where = "'" + shorten(win->title, 60) + "'";
  if (hits.empty()) return ugood("No visible control matches in " + where + ".");
  std::string text = "Found " + std::to_string(hits.size()) + " control(s) in " + where + ":";
  for (size_t k = 0; k < hits.size() && k < static_cast<size_t>(max_results); ++k) {
    const std::string ref = env.refs->add(make_entry(*sp, hits[k], win->hwnd, win->title, win->process));
    text += "\n" + render_line(ref, sp->nodes[hits[k]], 0);
  }
  if (hits.size() > static_cast<size_t>(max_results)) text += "\n(+" + std::to_string(hits.size() - static_cast<size_t>(max_results)) + " more; narrow the search)";
  return ugood(text);
}

Outcome do_ui_click(UiEnv& env, const json& a) {
  auto loc = locate(env, a, true, false);
  if (!loc.first) return ufail(loc.second);
  const Located& L = *loc.first;
  const std::string who = "'" + label_of(L.info) + "' (" + type_of(L.info) + ")";
  if (!L.enabled) return ufail(who + " is disabled; nothing was done.");
  const ChainOutcome c = run_chain(env, L, kActivate, sizeof kActivate / sizeof kActivate[0]);
  if (c.done) return ugood("Clicked " + who + " using the " + c.label + ".");
  return ufail("Could not activate " + who + (c.why.empty() ? ": it has no usable pattern and no visible area." : ": " + c.why + "."));
}

Outcome do_ui_set_text(UiEnv& env, const json& a) {
  if (!a.is_object() || !a.contains("text") || !a["text"].is_string()) return ufail("Give the text to set in 'text'.");
  const std::string text = a["text"].get<std::string>();
  const size_t n = cp_length(text);
  if (n > static_cast<size_t>(MAX_TYPE_CHARS)) return ufail("Refused: text is longer than " + std::to_string(MAX_TYPE_CHARS) + " characters.");
  auto loc = locate(env, a, true, false);
  if (!loc.first) return ufail(loc.second);
  const Located& L = *loc.first;
  const std::string who = "'" + label_of(L.info) + "' (" + type_of(L.info) + ")";
  if (!L.enabled) return ufail(who + " is disabled; nothing was done.");
  const UiOpResult r = env.ui->act(L.target, UiOp::SetValue, text);  // the text is never echoed back
  if (r.status == UiOpStatus::Done)
    return ugood("Set the text of " + who + " to " + std::to_string(n) + " characters using the Value pattern.");
  if (r.status == UiOpStatus::Failed && r.detail == kReadOnly) return ufail("Could not set " + who + ": " + kReadOnly + ".");
  if (text.empty()) return ufail("Could not clear " + who + ": it has no usable Value pattern.");
  // Fallback: focus the control, select its old text and type through the existing typing code (which re-checks the window).
  const int64_t hwnd = L.target.hwnd;
  if (env.ui->act(L.target, UiOp::Focus, "").status != UiOpStatus::Done)
    return ufail("Could not focus " + who + " to type into it.");
  const auto fg = env.be->foreground();
  if (!fg || fg->hwnd != hwnd) {
    env.be->raise_window(hwnd);
    env.be->sleep_ms(150);
  }
  const Outcome k = do_keys(*env.be, json("ctrl+a"), hwnd);
  if (!k.ok) return ufail("Could not select the old text in " + who + ": " + k.text);
  const Outcome ty = do_type(*env.be, json(text), hwnd);
  if (!ty.ok) return ufail("Could not type into " + who + ": " + ty.text);
  return ugood("Set the text of " + who + " to " + std::to_string(n) + " characters by typing (it has no Value pattern).");
}

Outcome do_ui_read(UiEnv& env, const json& a) {
  const std::string prop = str_arg(a, "property").value_or("value");
  if (prop != "value" && prop != "text" && prop != "name") return ufail("Invalid property: use 'value', 'text' or 'name'.");
  auto loc = locate(env, a, false, true);
  if (!loc.first) return ufail(loc.second);
  const Located& L = *loc.first;
  std::string kind = "name";
  std::string value = L.info.name;
  if (prop != "name" && (L.patterns & kPatValue)) {
    const UiOpResult r = env.ui->act(L.target, UiOp::ReadValue, "");
    if (r.status == UiOpStatus::Done) {
      kind = "value";
      value = r.value;
    }
  }
  const std::string shown = cp_length(value) > kReadShown ? cp_prefix(value, kReadShown) + "..." : value;
  return ugood("The " + kind + " of '" + label_of(L.info) + "' (" + type_of(L.info) + ") is: " + (value.empty() ? "(empty)" : "\"" + shown + "\""));
}

Outcome do_ui_select(UiEnv& env, const json& a) {
  auto loc = locate_select_item(env, a);
  if (!loc.first) return ufail(loc.second);
  const Located& L = *loc.first;
  const std::string who = "'" + label_of(L.info) + "' (" + type_of(L.info) + ")";
  if (!L.enabled) return ufail(who + " is disabled; nothing was done.");
  const ChainOutcome c = run_chain(env, L, kSelect, sizeof kSelect / sizeof kSelect[0]);
  if (c.done) return ugood("Selected " + who + " using the " + c.label + ".");
  return ufail("Could not select " + who + (c.why.empty() ? ": it has no usable pattern and no visible area." : ": " + c.why + "."));
}

// ============================================================================================ classifier helpers (tests)

}  // namespace max::desktop
