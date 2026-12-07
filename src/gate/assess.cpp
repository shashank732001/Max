// maxgate: non-shell tool rules (B4), the verdict builder and the strict-profile `assess` (riskgate.py sections
// "non-shell tools (B4)", "_verdict", "assess", "extract_paths").  The relaxed profile is not ported yet (see assess_relaxed).
#include "gate/assess.hpp"

#include <algorithm>

#include "core/scrub.hpp"
#include "gate/shell.hpp"

namespace max::gate {

using py::Regex;

namespace {

bool in(const StrSet& s, const std::string& w) { return s.count(w) != 0; }

const StrSet kAllowTools = {"todowrite", "toolsearch", "bashoutput", "killshell", "killbash", "taskoutput", "taskstop", "skill", "exitplanmode"};
const StrSet kMcpRepeat = {"delete", "remove", "trash", "purge", "destroy", "wipe", "empty", "drop", "revoke", "uninstall", "transfer", "pay", "payment",
                           "purchase", "buy", "checkout", "order", "withdraw", "trade", "sell", "wire", "upload"};
const StrSet kMcpConfirm = {"send", "reply", "forward", "post", "publish", "create", "update", "edit", "write", "set", "move", "rename", "share", "invite",
                            "schedule", "click", "type", "key", "press", "fill", "drag", "javascript", "evaluate", "script", "form", "install", "run",
                            "execute", "download", "label", "mark"};
const StrSet kMcpAllow = {"get", "list", "search", "read", "query", "fetch", "view", "show", "find", "describe", "status", "screenshot", "snapshot", "page",
                          "text", "context", "tabs", "scroll", "zoom", "wait"};
const char* const kGlobBad[] = {"login data", ".credentials", "id_rsa", "id_ed25519", ".mem", "vault.key", ".kdbx"};

bool truthy(const Json& v) {
  if (v.is_null()) return false;
  if (v.is_boolean()) return v.get<bool>();
  if (v.is_number_integer()) return v.get<long long>() != 0;
  if (v.is_number_unsigned()) return v.get<unsigned long long>() != 0;
  if (v.is_number_float()) return v.get<double>() != 0.0;
  if (v.is_string()) return !v.get<std::string>().empty();
  if (v.is_binary()) return true;
  return !v.empty();
}

const Json* get(const Json& inp, const char* key) {
  auto it = inp.find(key);
  return it == inp.end() ? nullptr : &*it;
}

std::vector<Hit> one(int tier, const std::string& rule, const std::string& summary) {
  Hit h;
  h.tier = tier; h.rule = rule; h.summary = summary;
  return {h};
}

std::vector<Hit> unparseable(const std::string& tool, const std::string& what) {
  return one(CONFIRM, "UNPARSEABLE", "use the " + shorten(tool, 30) + " tool with input I couldn't read (" + what + ")");
}

}  // namespace

std::optional<std::string> field(const Json& inp, std::initializer_list<const char*> names) {
  for (const char* name : names) {
    const Json* v = get(inp, name);
    if (v && v->is_string() && !py::strip(v->get<std::string>()).empty()) return v->get<std::string>();
  }
  return std::nullopt;
}

std::vector<Hit> file_hits(const std::string& tool, const std::string& raw, const std::string& mode, const PolicyContext& ctx, const Roots& r,
                           const Json* facts, bool edit) {
  std::vector<std::string> cwd = {ctx.cwd};
  Result res = classify_raw(raw, mode, ctx, r, &cwd, facts, false, edit);
  std::string verb = mode;
  std::string lt = py::lower(tool);
  if (lt == "edit" || lt == "multiedit" || lt == "notebookedit") verb = "edit";
  std::string text;
  auto it = CLASS_TEXT.find(res.cls);
  if (res.cls == "P-HOME" || res.cls == "P-OTHER" || it == CLASS_TEXT.end())
    text = py::strip(verb + " " + (verb != "read" ? "the file " : "") + speak_path(res.shown, ctx));
  else
    text = it->second + ": " + verb + " " + speak_path(res.shown, ctx);
  if (res.tier == ALLOW) return {};
  Hit h;
  h.tier = res.tier; h.rule = res.rules.size() > 1 ? res.rules.back() : res.cls; h.summary = text; h.seg = -1; h.cls = res.cls; h.mode = mode; h.path = res.shown;
  return {h};
}

// C++ only (PolicyContext::deny_data_reach): `a{b,c}d` -> {abd, acd} (one level is enough for a file filter)
static std::vector<std::string> brace_variants(const std::string& s) {
  size_t o = s.find('{');
  size_t c = o == std::string::npos ? o : s.find('}', o);
  if (c == std::string::npos) return {s};
  std::vector<std::string> out;
  std::string body = s.substr(o + 1, c - o - 1);
  size_t start = 0;
  while (true) {
    size_t comma = body.find(',', start);
    std::string alt = body.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
    for (const auto& rest : brace_variants(s.substr(0, o) + alt + s.substr(c + 1))) out.push_back(rest);
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return out;
}

// C++ only: does a Grep (recursive content search) or Glob rooted at an ancestor of Max's data folder reach a protected file?
static bool search_reaches_data(const std::string& root_raw, const std::string& filter, bool is_grep, const PolicyContext& ctx, const Roots& r) {
  std::vector<std::string> cwd = {ctx.cwd};
  const std::vector<std::string> reps = data_file_reps(r);
  static const Regex& absolute = Regex::get(R"(^(?:[a-z]:|\\\\))", py::RE_I);
  for (const NormPath& np : norm_paths(root_raw, ctx, &cwd)) {
    if (!np.path) continue;
    const std::string& q = *np.path;
    for (const std::string& rep : reps) {
      if (!under(rep, q)) continue;
      if (filter.empty()) { if (is_grep) return true; continue; }
      if (is_grep && filter[0] == '!') return true;  // an exclusion-only filter still includes everything else
      for (const std::string& f : brace_variants(py::lower(py::replace(filter, "/", "\\")))) {
        if (is_grep) {
          size_t cut = rep.rfind('\\');
          if (f.find('\\') == std::string::npos ? py::fnmatchcase(rep.substr(cut + 1), f) : wild_match("**\\" + f, rep, false)) return true;
        } else if (wild_match(absolute.search(f) ? f : q + "\\" + f, rep, false)) {
          return true;
        }
      }
    }
  }
  return false;
}

static std::vector<Hit> glob_hits(const Json& inp, const PolicyContext& ctx, const Roots& r, const Json* facts, bool is_grep) {
  std::vector<Hit> hits;
  if (r.deny_data_reach) {  // C++ only
    const Json* pv = get(inp, "path");
    std::string root = (pv && pv->is_string() && !py::strip(pv->get<std::string>()).empty()) ? pv->get<std::string>() : ctx.cwd;
    const Json* fv = get(inp, is_grep ? "glob" : "pattern");
    std::string filter = (fv && fv->is_string()) ? py::strip(fv->get<std::string>()) : "";
    if (search_reaches_data(root, filter, is_grep, ctx, r))
      hits.push_back(one(DENY, "P-VAULT", "search a folder that contains Max's private data; pick a narrower folder or a file filter that leaves it out")[0]);
  }
  static const Regex& pathlike = Regex::get(R"([\\/]|^[a-z]:)", py::RE_I);
  for (const char* key : {"path", "pattern", "glob"}) {
    const Json* v = get(inp, key);
    if (!v || !v->is_string()) continue;
    const std::string& s = v->get<std::string>();
    std::string k = key;
    if (k != "path") {
      std::string low = py::lower(s);
      for (const char* bad : kGlobBad)
        if (low.find(bad) != std::string::npos || (r.deny_data_reach && (low.find("unlock.dpapi") != std::string::npos || low.find("ask.token") != std::string::npos || low.find("recovery.key") != std::string::npos))) { hits.push_back(one(DENY, "GLOB-SECRET", "search for credential or Max memory files")[0]); break; }
    }
    if (k == "path" || pathlike.search(s)) {
      std::vector<std::string> cwd = {ctx.cwd};
      Result res = classify_raw(s, "read", ctx, r, &cwd, facts, false);
      if (res.cls == "P-VAULT" || res.cls == "P-CRED") hits.push_back(one(DENY, res.cls, CLASS_TEXT.at(res.cls))[0]);
    }
  }
  return hits;
}

std::vector<std::string> mcp_words(const std::string& name) {
  static const Regex& camel = Regex::get(R"(([a-z0-9])([A-Z]))");
  static const Regex& sep = Regex::get(R"([\s_.\-]+)");
  std::string spaced = camel.sub(name, [](const py::ReMatch& m) { return m.str(1) + " " + m.str(2); });
  std::vector<std::string> out;
  for (auto& w : sep.split(py::lower(spaced))) if (!w.empty()) out.push_back(w);
  return out;
}

static std::vector<Hit> mcp_hits(const std::string& tool, const Json& inp, const PolicyContext& ctx, const Roots& r, const Json* facts) {
  std::vector<std::string> parts = py::split(tool, "__", 2);
  std::string server = parts.size() == 3 ? parts[1] : "", name = parts.size() == 3 ? parts[2] : tool;
  if (py::lower(server) == "max") {
    std::string ln = py::lower(name);
    if (ln == "recall" || ln == "remember") return {};
    if (ctx.allow_watch_tools && (ln == "watch_until" || ln == "watch_list" || ln == "watch_cancel")) return {};
    if (ctx.allow_screen_share && ln == "screen_share") return {};
    if (ctx.allow_assistant_tools && (ln == "reminder_set" || ln == "reminder_list" || ln == "reminder_cancel" || ln == "desktop_system_status")) return {};
    if (ln == "forget_all") return one(CONFIRM, "MCP-MAX", "erase everything Max remembers about you");
    return one(CONFIRM, "MCP-MAX", ln == "forget" ? "forget one remembered fact" : "use Max's " + name + " tool");
  }
  std::vector<std::string> wl = mcp_words(name);
  std::set<std::string> words(wl.begin(), wl.end());
  std::string spoken = py::slice(py::join(wl, " "), std::nullopt, 40);
  auto intersects = [&](const StrSet& s) { for (const auto& w : words) if (s.count(w)) return true; return false; };
  std::vector<Hit> hits;
  std::string what = "use the " + server + " tool to " + spoken;
  if (intersects(kMcpRepeat)) hits = one(REPEAT, "MCP-REPEAT", what);
  else if (intersects(kMcpConfirm)) hits = one(CONFIRM, "MCP-CONFIRM", what);
  else if (intersects(kMcpAllow)) hits = {};
  else hits = one(CONFIRM, "MCP-UNKNOWN", what);
  for (auto it = inp.begin(); it != inp.end(); ++it) {
    if (!it->is_string()) continue;
    const std::string& val = it->get<std::string>();
    const std::string key = it.key();
    if (key == "url" || key == "navigate" || key == "uri") {
      std::vector<Hit> add = py::starts_with(py::lower(val), "file:") ? file_hits(tool, val, "read", ctx, r, facts) : url_hits(val);
      hits.insert(hits.end(), add.begin(), add.end());
    } else if (key == "text" && (words.count("type") || words.count("key") || words.count("press") || words.count("fill"))) {
      std::vector<Hit> add = shell_hits(val, ctx, r, facts);
      hits.insert(hits.end(), add.begin(), add.end());
    }
  }
  return hits;
}

std::vector<Hit> assess_hits(const std::string& tool, const Json& inp, const PolicyContext& ctx, const Json* facts) {
  Roots r = roots_of(ctx);
  std::string low = py::lower(tool);
  std::vector<Hit> hits;
  auto cat = [&](std::vector<Hit> more) { hits.insert(hits.end(), more.begin(), more.end()); return hits; };
  if (std::find(ctx.extra_confirm_tools.begin(), ctx.extra_confirm_tools.end(), tool) != ctx.extra_confirm_tools.end())
    hits.push_back(one(CONFIRM, "CFG-CONFIRM", "use the " + shorten(tool, 30) + " tool")[0]);
  if (!inp.is_object()) return cat(unparseable(tool, "not a dictionary"));
  if (low == "bash" || low == "powershell") {
    const Json* cmd = get(inp, "command");
    if (!cmd || !cmd->is_string() || py::strip(cmd->get<std::string>()).empty()) return cat(unparseable(tool, "no command"));
    const Json* bg = get(inp, "run_in_background");
    if (bg && truthy(*bg)) hits.push_back(one(CONFIRM, "SH-BACKGROUND", "run a command in the background")[0]);
    return cat(shell_hits(cmd->get<std::string>(), ctx, r, facts));
  }
  if (low == "read" || low == "notebookread") {
    auto path = field(inp, {"file_path", "notebook_path", "path"});
    return cat(path ? file_hits(tool, *path, "read", ctx, r, facts) : unparseable(tool, "no path"));
  }
  if (low == "write" || low == "edit" || low == "multiedit" || low == "notebookedit") {
    auto path = field(inp, {"file_path", "notebook_path"});
    if (!path) return cat(unparseable(tool, "no path"));
    return cat(file_hits(tool, *path, "write", ctx, r, facts, low != "write"));
  }
  if (low == "glob" || low == "grep") return cat(glob_hits(inp, ctx, r, facts, low == "grep"));
  if (low == "webfetch") {
    auto url = field(inp, {"url"});
    if (!url) return cat(unparseable(tool, "no url"));
    return cat(py::starts_with(py::lower(*url), "file:") ? file_hits(tool, *url, "read", ctx, r, facts) : url_hits(*url));
  }
  if (low == "websearch") {
    const Json* q = get(inp, "query");
    if (!q || !q->is_string()) return cat(unparseable(tool, "no query"));
    return cat(py::len(q->get<std::string>()) <= 300 ? std::vector<Hit>{} : one(CONFIRM, "WEBSEARCH-LONG", "search the web with a very long query"));
  }
  if (in(kAllowTools, low)) return hits;
  if (low == "task" || low == "agent") return cat(one(CONFIRM, "TASK-AGENT", "start a helper agent"));
  if (py::starts_with(low, "mcp__")) return cat(mcp_hits(tool, inp, ctx, r, facts));
  return cat(one(CONFIRM, "UNKNOWN-TOOL", "use the " + shorten(tool, 30) + " tool"));
}

Verdict make_verdict(const std::vector<Hit>& hits, const std::string& tool, const Json& inp) {
  std::vector<Hit> real;
  for (const Hit& h : hits) if (h.tier > ALLOW) real.push_back(h);
  Verdict v;
  if (real.empty()) {
    v.decision = Decision::Allow;
    v.reason = "OK";
    v.spoken_summary = "use the " + shorten(tool, 30) + " tool";
    return v;
  }
  int tier = ALLOW;
  for (const Hit& h : real) tier = std::max(tier, h.tier);
  const Hit* first = nullptr;
  for (const Hit& h : real) if (h.tier == tier) { first = &h; break; }
  std::set<int> seg_ids;
  std::set<std::string> rule_set;
  for (const Hit& h : real) { if (h.seg >= 0) seg_ids.insert(h.seg); rule_set.insert(h.rule); }
  size_t steps = seg_ids.empty() ? rule_set.size() : seg_ids.size();
  std::string summary = first->summary;
  if (steps > 1) summary += ", plus " + std::to_string(steps - 1) + " more step" + (steps != 2 ? "s" : "");
  summary = limit_words(strip_ctl(scrub(summary)));
  for (const Hit& h : real) if (std::find(v.rules.begin(), v.rules.end(), h.rule) == v.rules.end()) v.rules.push_back(h.rule);
  v.decision = static_cast<Decision>(tier);
  std::string reason;
  for (size_t i = 0; i < v.rules.size(); ++i) { if (i) reason += "; "; reason += v.rules[i]; }
  v.reason = reason;
  v.spoken_summary = summary;
  if (tier == REPEAT) v.challenge = placeholder_challenge(tool, inp);
  return v;
}

Verdict assess(const std::string& tool, const Json& input, const PolicyContext& ctx, const Json* facts, const RelaxState* state) {
  std::vector<Hit> hits;
  {
    py::ScopedBudget budget;  // wall-clock bound for the policy walk (native-only protection; Python can hang on such inputs)
    try {
      hits = ctx.profile == "relaxed" ? assess_relaxed(tool, input, ctx, facts, state) : assess_hits(tool, input, ctx, facts);
    } catch (const NotPorted&) {
      throw;
    } catch (...) {  // fail closed (std::exception, bad_alloc, budget/match-limit ValueError, anything else)
      hits.clear();
      hits.push_back(one(DENY, "GATE-ERR", "do something the security check could not understand")[0]);
    }
  }  // the budget is disarmed here: building the verdict (scrub / summary regexes) must never fail on the deadline
  try {
    return make_verdict(hits, tool, input);
  } catch (...) {  // Python lets e.g. a RecursionError escape _verdict; natively every failure ends in the closed verdict
    Verdict v;
    v.decision = Decision::Deny;
    v.rules = {"GATE-ERR"};
    v.reason = "GATE-ERR";
    v.spoken_summary = "do something the security check could not understand";
    return v;
  }
}

std::vector<std::string> extract_paths(const std::string& tool, const Json& input, const PolicyContext& ctx) {
  Roots r = roots_of(ctx);
  std::string low = py::lower(tool);
  std::vector<std::string> seen;
  try {
    if ((low == "bash" || low == "powershell") && input.is_object()) {
      const Json* cmd = get(input, "command");
      if (cmd && cmd->is_string()) shell_hits(cmd->get<std::string>(), ctx, r, nullptr, &seen);
    } else if (input.is_object()) {
      for (const char* key : {"file_path", "notebook_path", "path"}) {
        const Json* v = get(input, key);
        if (v && v->is_string() && !py::strip(v->get<std::string>()).empty()) {
          std::vector<std::string> cwd = {ctx.cwd};
          classify_raw(v->get<std::string>(), "read", ctx, r, &cwd, nullptr, false, false, &seen);
        }
      }
    }
  } catch (const std::exception&) {
  }
  std::vector<std::string> out;
  for (const auto& s : seen) {
    if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
    if (out.size() == 40) break;
  }
  return out;
}

}  // namespace max::gate
