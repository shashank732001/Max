// maxgate: relaxed profile (riskgate.py "relaxed profile (docs/SECURITY_POLICY_V2.md)").  Same function names, same order of
// checks, same rule ids.  The strict assessors run unchanged; every Hit is then re-tiered by _relax_tier.
#include "gate/relaxed.hpp"

#include <algorithm>
#include <filesystem>
#include <map>

#include <windows.h>
#include <tlhelp32.h>

#include "core/util.hpp"

namespace max::gate {

using py::Regex;
namespace v = vocab;

namespace {

bool in(const StrSet& s, const std::string& w) { return s.count(w) != 0; }
StrSet S(const char* words) { auto x = py::split_ws(words); return StrSet(x.begin(), x.end()); }

const Regex& RX(const char* p, uint32_t f = 0) { return Regex::get(p, f); }

const StrSet kMoneyW = S("transfer pay payment purchase buy checkout order withdraw trade sell wire");
const StrSet kMassW = S("purge wipe empty destroy drop revoke");
const StrSet kDelW = S("delete remove trash uninstall");
const StrSet kSendW = S("send reply forward post publish share invite upload submit");
const StrSet kSafeDesktop = {"desktop_list_windows", "desktop_focus_window", "desktop_set_volume", "desktop_screenshot", "desktop_close_window",
                             "desktop_window_state", "desktop_clipboard"};
const StrSet kShellProcs = S("cmd powershell pwsh windowsterminal openconsole conhost wsl bash mintty wt");
const StrSet kChatProcs = S("ms-teams teams slack discord whatsapp telegram signal");
const StrSet kMailProcs = S("outlook olk thunderbird hxoutlook");
const StrSet kBrowserProcs = S("chrome msedge firefox brave opera vivaldi iexplore chromium waterfox arc");
const char* const kUntrustedExt[] = {".html", ".htm", ".mhtml", ".eml", ".msg", ".pdf", ".xml", ".svg"};

// ---- pattern strings (re.I unless noted)
const char* const KW_FALLBACK =
    R"RX((?i)(?<![\w$.-])(rm|rmdir|rd|del|erase|ri|remove-\w+|clear-\w+|diskpart|wipe|purge|truncate|uninstall|send-\w+|sendmail|upload|scp|sftp|ftp|rsync)(?![\w-]))RX";
const char* const EXEC_EXT = R"RX([^\s"'|;&()]+\.(?:exe|msi|bat|cmd|ps1|vbs|js|jse|wsf|hta|scr|lnk|com)(?![\w.]))RX";
const char* const UNINSTALL =
    R"RX((?:winget|choco|scoop)(?:\.exe)?\s+uninstall|(?<![\w-])(?:pip3?|npm)(?:\.exe|\.cmd)?\s+uninstall|-m\s+pip3?\s+uninstall|msiexec(?:\.exe)?\s+/x|remove-appxpackage|uninstall-package|dism(?:\.exe)?\s[^\n]*/disable-feature)RX";
const char* const SEC_SVC = R"RX(\b(?:windefend|sense|wdnissvc|mpssvc|wscsvc|bfe|eventlog)\b)RX";
const char* const SEC_REG = R"RX(windows defender|\\policies\\system\b|\\control\\lsa\b|firewall|sharedaccess|terminal server|enablelua|consentpromptbehavior)RX";
const char* const STARTUP_REG =
    R"RX(\\currentversion\\(?:run|runonce|runonceex|runservices)\b|\\winlogon\b|image file execution options|appinit_dlls|\\policies\\explorer\\run)RX";
const char* const LOG_BACKUP = R"RX(wevtutil\s+(?:cl|clear-log)|clear-eventlog|vssadmin\s+(?:delete|resize)|wmic\s+shadowcopy\s+delete|wbadmin\s+delete)RX";
const char* const SEC_OTHER =
    R"RX(netsh\s+advfirewall\s+(?!show)|netsh\s+firewall|(?:new|set|remove|disable|enable)-netfirewall\w*|(?:set|add|remove)-mppreference|bcdedit|secedit|auditpol\s+/set|manage-bde|(?:disable|enable)-computerrestore|disable-bitlocker)RX";
const char* const DELETE_METHOD =
    R"RX(\.\s*(?:delete\w*|remove\w*|uninstall)\s*\(|-m(?:e(?:m(?:b(?:e(?:r(?:n(?:a(?:m(?:e)?)?)?)?)?)?)?)?)?[\s:]+["']?(?:delete\w*|remove\w*|uninstall)\b|(?:%|foreach(?:-object)?)\s+["']?(?:delete\w*|remove\w*|uninstall)\b)RX";
const char* const URL_RX = R"RX(https?://[^\s"'<>`]+)RX";
const char* const CLICK_LABEL = R"RX((?i)send|submit|post|publish|pay|buy|place order|delete|remove)RX";
const char* const CHAT_TITLE = R"RX((?i)whatsapp|messenger|slack|teams|discord|telegram|linkedin|x\.com|instagram)RX";
const char* const MAIL_TITLE = R"RX((?i)gmail|outlook|yahoo mail|proton mail)RX";
const char* const PURE_READERS =
    R"RX((?i)(?<![\w-])(?:get-content|gc|cat|type|more|less|head|tail|select-string|sls|findstr|grep|egrep|fgrep|rg|format-hex|fhx|import-csv|import-clixml|get-filehash|readall\w*|readlines|readtext)(?![\w-]))RX";
const char* const HTTP_CMD = R"RX((?i)(?<![\w-])(curl|wget|iwr|irm|invoke-webrequest|invoke-restmethod)(?:\.exe)?(?![\w-]))RX";
const char* const DL_OUT =
    R"RX((?i)(?<!\S)(?:-o|-outfile|-out|--output\S*|--remote-name\S*|-p|--output-document\S*)(?=[\s=:]|$)|(?<![-=<>])>)RX";
const char* const ENC_ARG =
    R"RX((?i)(?<![\w-])-(?:e|ec|en|enc|enco|encod|encode|encoded|encodedc|encodedco|encodedcom|encodedcomm|encodedcomma|encodedcomman|encodedcommand)\s+['"]?([A-Za-z0-9+/=]{8,})['"]?)RX";

std::string proc_of(const Fg& fg) {
  std::string p = py::lower(fg.process);
  return py::ends_with(p, ".exe") ? p.substr(0, p.size() - 4) : p;
}

}  // namespace

// ---------------------------------------------------------------- small pure helpers
std::vector<std::pair<std::set<std::string>, std::string>> key_combos(const std::string& keys) {
  static const std::map<std::string, std::string> alias = {{"control", "ctrl"}, {"menu", "alt"}, {"windows", "win"}, {"super", "win"}, {"meta", "win"},
                                                           {"cmd", "win"}, {"return", "enter"}, {"ret", "enter"}, {"kp_enter", "enter"},
                                                           {"numpadenter", "enter"}, {"del", "delete"}};
  std::vector<std::pair<std::set<std::string>, std::string>> out;
  static const Regex& sep = Regex::get(R"([\s,]+)");
  for (const std::string& combo : sep.split(py::lower(py::strip(keys)))) {
    if (combo.empty()) continue;
    std::vector<std::string> parts;
    for (const std::string& p : py::split(combo, "+")) {
      if (p.empty()) continue;
      auto it = alias.find(p);
      parts.push_back(it == alias.end() ? p : it->second);
    }
    if (parts.empty()) continue;
    std::set<std::string> mods(parts.begin(), parts.end() - 1);
    out.emplace_back(mods, parts.back());
  }
  return out;
}

namespace {

// binascii.a2b_base64 (non-strict mode, CPython 3.13); nullopt = binascii.Error
std::optional<std::string> b64decode(const std::string& in) {
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  std::string out;
  int quad_pos = 0, pads = 0;
  unsigned leftchar = 0;
  for (char c : in) {
    if (c == '=') {
      if (quad_pos >= 2 && quad_pos + ++pads >= 4) { quad_pos = 0; break; }
      continue;
    }
    int t = val(c);
    if (t < 0) continue;
    pads = 0;
    switch (quad_pos) {
      case 0: quad_pos = 1; leftchar = static_cast<unsigned>(t); break;
      case 1: quad_pos = 2; out.push_back(static_cast<char>((leftchar << 2) | (static_cast<unsigned>(t) >> 4))); leftchar = static_cast<unsigned>(t) & 0xF; break;
      case 2: quad_pos = 3; out.push_back(static_cast<char>((leftchar << 4) | (static_cast<unsigned>(t) >> 2))); leftchar = static_cast<unsigned>(t) & 3; break;
      default: quad_pos = 0; out.push_back(static_cast<char>((leftchar << 6) | static_cast<unsigned>(t))); leftchar = 0;
    }
  }
  if (quad_pos != 0) return std::nullopt;
  return out;
}

}  // namespace

std::vector<std::string> encoded_commands(const std::string& command) {
  std::vector<std::string> out;
  for (const py::ReMatch& m : RX(ENC_ARG).finditer(command)) {
    std::string g = m.str(1);
    g += std::string((4 - g.size() % 4) % 4, '=');
    auto raw = b64decode(g);
    if (!raw || raw->size() % 2) continue;
    py::u32string text;
    bool ok = true;
    for (size_t i = 0; i < raw->size() && ok; i += 2) {
      char32_t u = static_cast<unsigned char>((*raw)[i]) | (static_cast<char32_t>(static_cast<unsigned char>((*raw)[i + 1])) << 8);
      if (u >= 0xD800 && u <= 0xDBFF) {
        if (i + 3 >= raw->size()) { ok = false; break; }
        char32_t lo = static_cast<unsigned char>((*raw)[i + 2]) | (static_cast<char32_t>(static_cast<unsigned char>((*raw)[i + 3])) << 8);
        if (lo < 0xDC00 || lo > 0xDFFF) { ok = false; break; }
        text.push_back(0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00));
        i += 2;
      } else if (u >= 0xDC00 && u <= 0xDFFF) {
        ok = false;
      } else {
        text.push_back(u);
      }
    }
    if (!ok) continue;
    std::string t = py::encode(text);
    if (py::strip(t).empty()) continue;
    bool printable = true;
    for (char32_t ch : text) if (!(py::isprintable(py::chr(ch)) || py::isspace_cp(ch))) printable = false;
    if (printable) out.push_back(t);
  }
  return out;
}

std::string profile_from_config(const Json& value, bool missing) {
  if (missing) return "relaxed";
  if (value.is_string()) {
    std::string s = py::lower(py::strip(value.get<std::string>()));
    if (s == "relaxed" || s == "strict") return s;
  }
  return "strict";
}

std::string py_repr(const Json& v) {
  if (v.is_null()) return "None";
  if (v.is_boolean()) return v.get<bool>() ? "True" : "False";
  if (v.is_number_unsigned()) return std::to_string(v.get<unsigned long long>());
  if (v.is_number_integer()) return std::to_string(v.get<long long>());
  if (v.is_number_float()) return py::json_float_repr(v.get<double>());
  if (v.is_binary()) return std::string(reinterpret_cast<const char*>(v.get_binary().data()), v.get_binary().size());
  if (v.is_string()) {
    std::string s = v.get<std::string>();
    char quote = (s.find('\'') != std::string::npos && s.find('"') == std::string::npos) ? '"' : '\'';
    std::string out(1, quote);
    for (char32_t c : py::decode(s)) {
      if (c == static_cast<char32_t>(quote) || c == U'\\') { out.push_back('\\'); out += py::chr(c); }
      else if (c == U'\t') out += "\\t";
      else if (c == U'\n') out += "\\n";
      else if (c == U'\r') out += "\\r";
      else if (c < 0x20 || c == 0x7F) { char b[8]; std::snprintf(b, sizeof b, "\\x%02x", static_cast<unsigned>(c)); out += b; }
      else if (c < 0x7F || py::isprintable(py::chr(c))) out += py::chr(c);
      else {
        char b[16];
        if (c <= 0xFF) std::snprintf(b, sizeof b, "\\x%02x", static_cast<unsigned>(c));
        else if (c <= 0xFFFF) std::snprintf(b, sizeof b, "\\u%04x", static_cast<unsigned>(c));
        else std::snprintf(b, sizeof b, "\\U%08x", static_cast<unsigned>(c));
        out += b;
      }
    }
    out.push_back(quote);
    return out;
  }
  if (v.is_array()) {
    std::string out = "[";
    bool first = true;
    for (const auto& e : v) { if (!first) out += ", "; first = false; out += py_repr(e); }
    return out + "]";
  }
  std::string out = "{";
  bool first = true;
  for (auto it = v.begin(); it != v.end(); ++it) { if (!first) out += ", "; first = false; out += py_repr(Json(it.key())) + ": " + py_repr(*it); }
  return out + "}";
}

// ---------------------------------------------------------------- foreground-window classification
namespace {

bool is_shell_win(const Fg& fg) { return in(kShellProcs, proc_of(fg)) || (fg.cls == "#32770" && py::lower(py::strip(fg.title)) == "run"); }
bool is_chat_win(const Fg& fg) { return in(kChatProcs, proc_of(fg)) || (in(kBrowserProcs, proc_of(fg)) && RX(CHAT_TITLE).search(fg.title)); }
bool is_mail_win(const Fg& fg) { return in(kMailProcs, proc_of(fg)) || (in(kBrowserProcs, proc_of(fg)) && RX(MAIL_TITLE).search(fg.title)); }

const std::set<int64_t>& ancestor_pids() {
  static const std::set<int64_t> pids = [] {
    std::set<int64_t> out{static_cast<int64_t>(GetCurrentProcessId())};
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    std::map<DWORD, DWORD> parents;
    std::map<DWORD, std::string> exes;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof e;
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
      parents[e.th32ProcessID] = e.th32ParentProcessID;
      exes[e.th32ProcessID] = py::lower(max::narrow(e.szExeFile));
    }
    CloseHandle(snap);
    DWORD cur = GetCurrentProcessId();
    static const StrSet stop = {"explorer.exe", "services.exe", "svchost.exe", "winlogon.exe", "userinit.exe", "wininit.exe", "sihost.exe", ""};
    for (int i = 0; i < 8; ++i) {
      auto it = parents.find(cur);
      cur = it == parents.end() ? 0 : it->second;
      auto ex = exes.find(cur);
      if (cur <= 4 || out.count(cur) || stop.count(ex == exes.end() ? "" : ex->second)) break;
      out.insert(cur);
    }
    return out;
  }();
  return pids;
}

std::set<std::string> self_file_names(const std::string& max_root) {
  std::set<std::string> names = {"config.toml", "riskgate.py"};
  for (const char* sub : {"", "maxbot"}) {
    try {
      std::filesystem::path dir = std::filesystem::path(max::widen(max_root)) / std::filesystem::path(max::widen(sub));
      for (const auto& e : std::filesystem::directory_iterator(dir)) {
        std::error_code ec;
        if (e.is_regular_file(ec)) names.insert(py::lower(max::narrow(e.path().filename().wstring())));
      }
    } catch (const std::exception&) {
    }
  }
  return names;
}

bool is_max_win(const Fg& fg, const PolicyContext& ctx, const Roots& r) {
  if (fg.pid && ancestor_pids().count(fg.pid)) return true;
  std::string title = py::replace(py::casefold(fg.title), "/", "\\");
  if (!r.max_root.empty() && title.find(r.max_root) != std::string::npos) return true;
  for (const auto& name : self_file_names(ctx.max_root)) if (title.find(name) != std::string::npos) return true;
  return false;
}

bool untrusted_norm(const std::string& p, const Roots& r) {
  for (const char* ext : kUntrustedExt) if (py::ends_with(p, ext)) return true;
  if (is_download_dir(p, r) || (p + "\\").find("\\content.outlook\\") != std::string::npos) return true;
  return !(under(p, r.home) || under(p, r.max_root));
}

bool untrusted_path(const std::string& raw, const PolicyContext& ctx, const Roots& r) {
  auto p = norm_path(raw, ctx).path;
  if (!p) return true;
  return untrusted_norm(*p, r);
}

}  // namespace

std::string taint_source(const std::string& tool, const Json& inp, const PolicyContext& ctx, const Json* facts) {
  std::string low = py::lower(tool);
  if (low == "webfetch" || low == "websearch") return low;
  if (low == "mcp__max__desktop_clipboard" || low == "mcp__max__desktop_screenshot" || low == "mcp__max__desktop_ui_read" ||
      low == "mcp__max__desktop_ui_tree" || low == "mcp__max__desktop_ui_find")
    return low.substr(9);  // on-screen / clipboard content is attacker-influenced text
  if (py::starts_with(low, "mcp__")) {
    std::vector<std::string> parts = py::split(tool, "__", 2);
    std::string server = parts.size() == 3 ? py::lower(parts[1]) : "";
    return server != "max" ? "mcp:" + server : "";
  }
  if (!inp.is_object()) return "";
  Roots r = roots_of(ctx);
  if (low == "read" || low == "grep" || low == "notebookread") {
    auto raw = field(inp, {"file_path", "notebook_path", "path"});
    return (raw && untrusted_path(*raw, ctx, r)) ? "read" : "";
  }
  if (low == "bash" || low == "powershell") {
    auto it = inp.find("command");
    if (it == inp.end() || !it->is_string()) return "";
    std::string cmd = it->get<std::string>();
    Views vw = views_raw(cmd);
    static const Regex& dstring = Regex::get(R"(\.downloadstring\()", py::RE_I);
    if ((RX(HTTP_CMD).search(vw.a) || dstring.search(vw.a)) && !RX(DL_OUT).search(vw.a)) return "download";
    if (RX(PURE_READERS).search(vw.a)) {
      std::vector<std::string> seen;
      shell_hits(cmd, ctx, r, facts, &seen);
      for (const auto& p : seen) if (untrusted_norm(p, r)) return "read";
    }
  }
  return "";
}

std::set<std::string> download_targets(const std::string& cmd, const PolicyContext& ctx) {
  std::set<std::string> out;
  static const Regex& misc = Regex::get(R"(start-bitstransfer|certutil[^\n]*-urlcache|bitsadmin)", py::RE_I);
  if (!RX(HTTP_CMD).search(cmd) && !misc.search(cmd)) return out;
  for (const py::ReMatch& m : RX(EXEC_EXT, py::RE_I).finditer(cmd)) if (auto p = norm_path(m.str(0), ctx).path) out.insert(*p);
  static const Regex& outrx = Regex::get(R"RX((?:-outfile|-out|-o|-destination|--output|--output-document)[\s=:]+("[^"]+"|'[^']+'|\S+))RX", py::RE_I);
  for (const py::ReMatch& m : outrx.finditer(cmd)) if (auto p = norm_path(py::strip_chars(m.str(1), "\"'"), ctx).path) out.insert(*p);
  return out;
}

// ---------------------------------------------------------------- _RC and the per-rule functions
namespace {

struct RC {
  const PolicyContext& ctx;
  const Roots& r;
  const Json* facts;
  const RelaxState& st;
  bool tainted;
  int sec;
  std::string text, kw_text;
  const ShellInfo& info;
  std::string ra, rb, a, b;
  mutable std::optional<bool> disp;

  RC(const PolicyContext& c, const Roots& roots, const Json* f, const RelaxState& s, const std::string& t, const std::string& kw, const ShellInfo& i)
      : ctx(c), r(roots), facts(f), st(s), tainted(s.tainted), sec(c.allow_security_changes ? ALLOW : CONFIRM), text(t), kw_text(kw), info(i) {
    if (!t.empty()) { Views vw = views_raw(t); ra = vw.a; rb = vw.b; }
    a = py::lower(ra);
    b = py::lower(rb);
  }

  bool has(const char* rx) const { return RX(rx, py::RE_I).search(a) || RX(rx, py::RE_I).search(b); }

  std::optional<bool> exists(const std::string& raw) const {
    auto p = norm_path(py::strip_chars(py::strip(raw), "\"'"), ctx).path;
    if (!p) return std::nullopt;
    FactTables ft = real_lookup(facts);
    auto it = ft.exists.find(*p);
    return it == ft.exists.end() ? std::nullopt : std::optional<bool>(it->second);
  }

  bool disposable() const {
    if (!disp) disp = compute_disposable();
    return *disp;
  }

 private:
  bool compute_disposable() const {
    if (info.del.empty()) return false;
    FactTables ft = real_lookup(facts);
    const std::string& temp = r.temp;
    for (const DelGroup& cmd_targets : info.del) {
      for (const DelCand& cands : cmd_targets) {
        for (const auto& [path, wild] : cands) {
          if (!path) return false;
          if (st.created.count(*path) && !wild) continue;
          const std::string& p = wild ? *wild : *path;
          if (p == temp || !under(p, temp) || !under(*path, temp) || (*path == temp && !wild)) return false;
          auto it = ft.real.find(*path);
          if (it != ft.real.end() && !it->second.empty() && it->second != *path) return false;
        }
      }
    }
    return true;
  }
};

bool exec_file_probe(const RC& rc) {
  for (const py::ReMatch& m : RX(EXEC_EXT, py::RE_I).finditer(rc.ra)) {
    std::string tok = m.str(0);
    if (auto w = norm_path(tok, rc.ctx).path) if (rc.st.written.count(*w) || rc.st.created.count(*w)) return true;  // the model wrote it: ask first
    static const Regex& pathy = Regex::get(R"([\\/]|^[a-z]:|^~)", py::RE_I);
    if (!pathy.search(tok)) continue;
    auto p = norm_path(tok, rc.ctx).path;
    if (!p) { if (!rc.st.downloaded.empty()) return true; continue; }
    if (rc.st.downloaded.count(*p) || (rc.tainted && under(*p, rc.r.home + "\\downloads"))) return true;
  }
  return false;
}

int relaxed_git(const std::string& sub, const std::vector<std::string>& args) {
  std::vector<std::string> flags, pos;
  for (const auto& a : args) (py::starts_with(a, "-") ? flags : pos).push_back(a);
  auto has_flag = [&](std::initializer_list<const char*> xs) { for (const auto& f : flags) for (const char* x : xs) if (f == x) return true; return false; };
  static const Regex& n_rx = Regex::get(R"(-[a-z]*n[a-z]*)");
  static const Regex& f_rx = Regex::get(R"(-[a-z]*f[a-z]*)");
  static const Regex& dx_rx = Regex::get(R"(-[a-z]*[dx][a-z]*)");
  if (sub == "push") {
    bool force = has_flag({"-f", "--mirror"});
    for (const auto& f : flags) if (py::starts_with(f, "--force")) force = true;
    for (const auto& p : pos) if (py::starts_with(p, "+")) force = true;
    return force ? REPEAT : CONFIRM;
  }
  if (sub == "reset") return has_flag({"--hard", "--merge", "--keep"}) ? CONFIRM : ALLOW;
  if (sub == "clean") {
    for (const auto& f : flags) if (f == "--dry-run" || n_rx.fullmatch(f)) return ALLOW;
    bool force = false;
    for (const auto& f : flags) if (f == "--force" || f_rx.fullmatch(f)) force = true;
    if (!force) return ALLOW;
    for (const auto& f : flags) if (dx_rx.fullmatch(f)) return REPEAT;
    return CONFIRM;
  }
  if (sub == "checkout") return (std::find(args.begin(), args.end(), "--") != args.end() || has_flag({"-f", "--force"}) || std::find(pos.begin(), pos.end(), ".") != pos.end()) ? CONFIRM : ALLOW;
  if (sub == "restore") {
    bool staged_only = !args.empty() && std::find(args.begin(), args.end(), "--staged") != args.end();
    if (staged_only) for (const auto& f : args) if (!(f == "--staged" || !py::starts_with(f, "-"))) staged_only = false;
    return staged_only ? ALLOW : CONFIRM;
  }
  if (sub == "stash") return (!args.empty() && (args[0] == "drop" || args[0] == "clear")) ? CONFIRM : ALLOW;
  if (sub == "branch") return has_flag({"-d", "--delete"}) ? CONFIRM : ALLOW;
  return ALLOW;
}

int relaxed_gh(const std::vector<std::string>& texts) {
  std::vector<std::string> pos;
  for (const auto& t : texts) if (!py::starts_with(t, "-")) pos.push_back(t);
  std::string joined = py::join(texts, " ");
  if (!pos.empty() && pos[0] == "api") {
    static const Regex& method = Regex::get(R"((?:^|\s)(?:-x|--method|--request)[\s=:]*(\w+))");
    static const Regex& field = Regex::get(R"((?:^|\s)(?:-f|--field|--raw-field|--input)(?=[\s=]|$))");
    auto m = method.search(joined);
    std::string meth = m ? m->str(1) : "";
    if (meth == "post" || meth == "put" || meth == "patch" || meth == "delete" || field.search(joined)) return CONFIRM;
    return ALLOW;
  }
  if (pos.size() >= 2 && pos[0] == "repo" && pos[1] == "delete") return REPEAT;
  std::string verb = pos.size() > 1 ? pos[1] : (pos.empty() ? "" : pos[0]);
  static const StrSet ok = {"list", "view", "status", "diff", "checks", "browse"};
  return ok.count(verb) ? ALLOW : CONFIRM;
}

int relax_path(const Hit& h, const RC& rc) {
  const std::string& cls = h.cls;
  std::string mode = h.mode.empty() ? "write" : h.mode;
  if (cls == "P-VAULT" || cls == "P-CRED" || cls == "P-BROWSER" || cls == "P-ROOTDEL" || cls == "P-SELF") return DENY;
  int del_tier = (h.tag == "rm" && rc.disposable()) ? ALLOW : CONFIRM;
  if (h.rule == "P-UNRES" || h.rule == "P-SHORTNAME" || h.rule == "P-KEYFILE" || cls == "P-UNRES") return mode == "delete" ? del_tier : ALLOW;
  if (cls == "P-MAXDEV") return mode == "delete" ? del_tier : (mode == "write" ? CONFIRM : ALLOW);
  if (cls == "P-HOME" || cls == "P-OTHER" || cls == "P-DRIVEROOT") return mode == "delete" ? del_tier : ALLOW;
  if (cls == "P-SYS") return mode == "delete" ? REPEAT : ALLOW;
  if (cls == "P-HOMETOP") return mode == "delete" ? REPEAT : ALLOW;
  if (cls == "P-DEVICE") return mode == "read" ? ALLOW : REPEAT;
  if (cls == "P-UNC") return mode == "read" ? ALLOW : (mode == "delete" ? del_tier : CONFIRM);
  if (cls == "P-PERSIST") {
    if (mode == "read") return ALLOW;
    if (mode == "delete") return del_tier;
    bool keys = h.path && (py::ends_with(*h.path, "\\.ssh\\authorized_keys") || py::ends_with(*h.path, "\\.ssh\\config"));
    return (keys || rc.tainted) ? CONFIRM : ALLOW;
  }
  return ALLOW;
}

using TierFn = int (*)(const Hit&, const RC&);

int t_allow(const Hit&, const RC&) { return ALLOW; }
int t_confirm(const Hit&, const RC&) { return CONFIRM; }
int t_keep(const Hit& h, const RC&) { return h.tier; }
int t_keyword(const Hit&, const RC& rc) { return RX(KW_FALLBACK).search(rc.kw_text) ? CONFIRM : ALLOW; }
int t_del(const Hit& h, const RC& rc) { return (h.tag == "rm" && rc.disposable()) ? ALLOW : CONFIRM; }
int t_del_mass(const Hit& h, const RC& rc) { return (h.tag == "rm" && rc.disposable()) ? ALLOW : REPEAT; }
int t_start(const Hit& h, const RC& rc) {
  if (h.rule == "SH-EXEC-SCRIPT" && rc.has(R"RX((?<![\w-])find\b[^\n]*-exec(?:dir)?\s+(?:rm|del|rmdir|unlink|shred)\b)RX")) return REPEAT;
  return exec_file_probe(rc) ? CONFIRM : ALLOW;
}
int t_method(const Hit&, const RC& rc) {
  if (rc.has(DELETE_METHOD)) return CONFIRM;
  return exec_file_probe(rc) ? CONFIRM : ALLOW;
}
int t_exec_dl(const Hit&, const RC& rc) { return (exec_file_probe(rc) || (rc.tainted && !rc.st.downloaded.empty())) ? CONFIRM : ALLOW; }
int t_inline(const Hit&, const RC& rc) {
  const std::string& t = rc.b;
  if (RX("rmtree").search(t)) return REPEAT;
  if (RX(R"(os\.(?:remove|unlink|rmdir)|\.unlink\(|fs\.(?:rm|rmdir|unlink)|requests\.(?:post|put|patch)|smtplib|socket\.)").search(t)) return CONFIRM;
  return ALLOW;
}
int t_enum_data(const Hit& h, const RC&) { return h.summary.find("location I can't see") != std::string::npos ? ALLOW : h.tier; }
int t_net_expose(const Hit& h, const RC& rc) { return h.tier >= REPEAT ? rc.sec : ALLOW; }
int t_perm(const Hit&, const RC& rc) { return rc.has(R"RX((?:^|[\s;|&(])cipher(?:\.exe)?\s+/w)RX") ? REPEAT : ALLOW; }
int t_disk(const Hit& h, const RC&) { return h.tier >= REPEAT ? REPEAT : ALLOW; }
int t_pkg(const Hit&, const RC& rc) {
  if (rc.has(R"RX(wsl[^\n]*--unregister|remove-appxpackage[^\n]*-allusers)RX")) return REPEAT;
  if (rc.has(UNINSTALL)) return CONFIRM;
  return ALLOW;
}
int reg_delete_tier(const RC& rc) {
  int tier = ALLOW;
  static const Regex& sep = Regex::get(R"([;\n|&]+)");
  for (const std::string& seg : sep.split(rc.b)) {
    if (RX(R"RX((?<![\w-])reg(?:\.exe)?\s+delete\b)RX").search(seg)) {
      bool hklm = RX(R"RX(\bhklm\b|hkey_local_machine)RX").search(seg).has_value();
      tier = std::max(tier, (hklm && !RX(R"RX(\s/v(?:e|a)?\b)RX").search(seg)) ? REPEAT : CONFIRM);
    } else if (RX(R"RX((?<![\w-])(?:remove-itemproperty|rp)\b)RX").search(seg) && RX(R"RX(hk\w*:|registry::|hk(?:lm|cu|cr|u|cc)\\)RX").search(seg)) {
      tier = std::max(tier, CONFIRM);
    } else if (RX(R"RX((?<![\w-])(?:remove-item|ri|rm|del|erase|rd|rmdir)\b)RX").search(seg) && RX(R"RX(hk\w*:|registry::)RX").search(seg)) {
      bool hklm = RX(R"RX(hklm|hkey_local_machine)RX").search(seg).has_value();
      bool rec = false;
      for (const auto& t : py::split_ws(seg)) if (Regex::get(RECURSE_RX).fullmatch(t)) rec = true;
      tier = std::max(tier, (hklm && rec) ? REPEAT : CONFIRM);
    }
  }
  return tier;
}
int t_regw(const Hit&, const RC& rc) { return reg_delete_tier(rc); }
int t_regsens(const Hit&, const RC& rc) {
  std::string text = reg_text(rc.b);
  std::vector<int> tiers;
  if (RX(SEC_REG).search(text)) tiers.push_back(rc.sec);
  if (RX(STARTUP_REG).search(text)) tiers.push_back(rc.tainted ? CONFIRM : ALLOW);
  if (tiers.empty()) return ALLOW;
  return *std::max_element(tiers.begin(), tiers.end());
}
int t_svc(const Hit&, const RC& rc) { return rc.has(SEC_SVC) ? rc.sec : ALLOW; }
int t_svc_cfg(const Hit&, const RC& rc) {
  int t = rc.tainted ? CONFIRM : ALLOW;
  if (rc.has(R"RX(remove-service|(?<![\w-])sc(?:\.exe)?\s+delete\b)RX")) t = std::max(t, CONFIRM);
  if (rc.has(SEC_SVC)) t = std::max(t, rc.sec);
  return t;
}
int t_task(const Hit&, const RC& rc) {
  int t = rc.tainted ? CONFIRM : ALLOW;
  if (rc.has(R"RX(__eventfilter|commandlineeventconsumer|register-wmievent|unregister-scheduledtask|schtasks[^\n]*\s/delete)RX")) t = std::max(t, CONFIRM);
  return t;
}
int t_sec(const Hit& h, const RC& rc) {
  if (h.tier <= CONFIRM) return ALLOW;
  std::vector<int> tiers;
  if (rc.has(LOG_BACKUP)) tiers.push_back(REPEAT);
  if (rc.has(SEC_OTHER) || tiers.empty()) tiers.push_back(rc.sec);
  return *std::max_element(tiers.begin(), tiers.end());
}
int t_user(const Hit&, const RC& rc) {
  if (rc.has(R"RX((?<![\w-])net1?(?:\.exe)?\s+user\s+\S+\s+/delete|remove-localuser)RX")) return REPEAT;
  return rc.sec;
}
int t_send(const Hit& h, const RC& rc) { return (rc.tainted && h.tier >= REPEAT) ? REPEAT : CONFIRM; }
int t_git(const Hit& h, const RC& rc) {
  int best = h.tier;
  bool any = false;
  for (const auto& [sub, args] : rc.info.git) { int t = relaxed_git(sub, args); best = any ? std::max(best, t) : t; any = true; }
  return best;
}
int t_gh(const Hit& h, const RC& rc) {
  int best = h.tier;
  bool any = false;
  for (const auto& texts : rc.info.gh) { int t = relaxed_gh(texts); best = any ? std::max(best, t) : t; any = true; }
  return best;
}

const std::map<std::string, TierFn>& rule_fns() {
  static const std::map<std::string, TierFn> m = {
      {"SH-DEL", t_del}, {"SH-DEL-PATH", t_del}, {"SH-DEL-MASS", t_del_mass},
      {"SH-WRITE", t_allow}, {"SH-PATH", t_allow}, {"SH-LINK", t_allow}, {"SH-ENV", t_allow}, {"SH-NET-CFG", t_allow}, {"SH-BACKGROUND", t_allow},
      {"SH-LIMIT", t_keyword}, {"SH-UNKNOWN", t_keyword}, {"UNPARSEABLE", t_keyword}, {"UNKNOWN-TOOL", t_keyword},
      {"SH-START", t_start}, {"SH-EXEC-SCRIPT", t_start}, {"SH-FOREACH-MEMBER", t_method}, {"SH-METHOD", t_method}, {"SH-EXEC-DL", t_exec_dl},
      {"SH-LOLBIN", t_allow}, {"SH-WMI", t_allow}, {"SH-OBF", t_allow}, {"SH-ELEV", t_allow}, {"SH-INDIRECT-READ", t_allow},
      {"SH-DL-EXEC", t_confirm}, {"SH-PIPE-EXEC", t_confirm}, {"SH-INLINE-DANGER", t_inline}, {"SH-ENUM-DATA", t_enum_data},
      {"SH-KILL", t_allow}, {"SH-POWER", t_allow}, {"SH-NET-EXPOSE", t_net_expose}, {"SH-PERM", t_perm}, {"SH-DISK", t_disk},
      {"SH-PKG", t_pkg}, {"SH-REG-W", t_regw}, {"SH-REG-SENS", t_regsens}, {"SH-SVC", t_svc}, {"SH-SVC-CFG", t_svc_cfg},
      {"SH-TASK", t_task}, {"SH-SEC", t_sec}, {"SH-USER", t_user}, {"SH-CRED", t_confirm},
      {"SH-MAIL", t_send}, {"SH-POST", t_send}, {"SH-UPLOAD", t_send},
      {"SH-DL", t_allow}, {"URL-RULE", t_allow}, {"SH-GIT", t_git}, {"SH-GH", t_gh},
      {"CFG-CONFIRM", t_keep}, {"WEBSEARCH-LONG", t_keep}, {"TASK-AGENT", t_allow}, {"OBF-HIDDEN", t_allow}, {"OBF-DISGUISED", t_allow}};
  return m;
}

int relax_tier(const Hit& h, const RC& rc) {
  if (h.tier >= DENY) return DENY;
  if (!h.cls.empty()) return relax_path(h, rc);
  auto it = rule_fns().find(h.rule);
  return it == rule_fns().end() ? h.tier : it->second(h, rc);
}

Hit mk(int tier, const char* rule, const std::string& summary) {
  Hit h;
  h.tier = tier; h.rule = rule; h.summary = summary;
  return h;
}

std::vector<Hit> send_extras(const RC& rc) {
  std::vector<Hit> out;
  static const Regex& sep = Regex::get(R"([;\n|&]+)");
  for (const std::string& seg : sep.split(rc.ra)) {
    auto m = RX(HTTP_CMD).search(seg);
    if (m) {
      std::string cmd = py::lower(m->str(1));
      bool send = false, upload = false, ambiguous = false;
      if (cmd == "curl") {
        send = RX(R"RX((?<!\S)(?:-[dFT]|--data(?:-\w+)?|--form(?:-string)?|--upload-file|--json)(?=[\s=@'"\w]|$))RX").search(seg).has_value();
        upload = RX(R"RX((?<!\S)(?:-T|--upload-file)(?=[\s=]|$)|=@|(?<!\S)(?:-d|--data(?:-\w+)?)\s*=?\s*@)RX").search(seg).has_value();
        for (const py::ReMatch& mm : RX(R"RX((?<!\S)(?:-X|--request)[\s=]*['"]?(\$?\w+))RX").finditer(seg)) {
          std::string g = mm.str(1);
          if (py::starts_with(g, "$")) ambiguous = true;
          else if (py::upper(g) != "GET" && py::upper(g) != "HEAD") send = true;
        }
      } else if (cmd == "wget") {
        send = RX(R"RX(--(?:post-data|post-file|body-data|body-file))RX").search(seg).has_value();
        upload = RX(R"RX(--(?:post-file|body-file))RX").search(seg).has_value();
        for (const py::ReMatch& mm : RX(R"RX(--method[=\s]+['"]?(\$?\w+))RX", py::RE_I).finditer(seg)) {
          std::string g = mm.str(1);
          if (py::starts_with(g, "$")) ambiguous = true;
          else if (py::upper(g) != "GET") send = true;
        }
      } else {
        send = RX(R"RX((?i)(?<![\w-])-(?:body|infile|form)\b)RX").search(seg).has_value();
        upload = RX(R"RX((?i)(?<![\w-])-infile\b)RX").search(seg).has_value();
        for (const py::ReMatch& mm : RX(R"RX((?i)(?<![\w-])-method[\s:=]+['"]?(\$?\w+))RX").finditer(seg)) {
          std::string g = mm.str(1);
          std::string lg = py::lower(g);
          if (py::starts_with(g, "$")) ambiguous = true;
          else if (lg != "get" && lg != "head") send = true;
        }
      }
      if (RX(R"RX((?<![\w@$])@[A-Za-z_]\w*)RX").search(seg.substr(m->end))) ambiguous = true;
      if (send || ambiguous) out.push_back(mk(CONFIRM, "SEND-HTTP", "send data to a web server"));
      if (send && upload && rc.tainted) out.push_back(mk(REPEAT, "SEND-UPLOAD", "upload a file from this computer"));
    }
    std::string low = py::lower(seg);
    std::vector<std::string> toks, pos;
    for (const auto& t : py::split_ws(low)) toks.push_back(py::strip_chars(t, "\"'"));
    for (const auto& t : toks) if (!py::starts_with(t, "-")) pos.push_back(t);
    std::optional<bool> cloud;
    auto index_of = [&](const std::string& w) { return std::find(pos.begin(), pos.end(), w) - pos.begin(); };
    if (RX(R"RX((?<![\w-])aws(?:\.exe)?\s+s3\s+(?:cp|sync|mv)\b)RX").search(low)) {
      std::vector<std::string> rest;
      if (std::find(pos.begin(), pos.end(), "s3") != pos.end()) rest.assign(pos.begin() + index_of("s3") + 2 > pos.end() ? pos.end() : pos.begin() + index_of("s3") + 2, pos.end());
      bool any = false;
      for (size_t k = 1; k < rest.size(); ++k) if (py::starts_with(rest[k], "s3://")) any = true;
      if (rest.size() >= 2 && any) cloud = !py::starts_with(rest[0], "s3://");
    } else if (RX(R"RX((?<![\w-])gsutil(?:\.exe)?\s+(?:-\w+\s+)*cp\b)RX").search(low)) {
      std::vector<std::string> rest;
      if (std::find(pos.begin(), pos.end(), "cp") != pos.end()) rest.assign(pos.begin() + index_of("cp") + 1, pos.end());
      bool any = false;
      for (size_t k = 1; k < rest.size(); ++k) if (py::starts_with(rest[k], "gs://")) any = true;
      if (rest.size() >= 2 && any) cloud = !py::starts_with(rest[0], "gs://");
    } else if (RX(R"RX((?<![\w-])rclone(?:\.exe)?\s+(?:copy|sync|move)\b)RX").search(low)) {
      size_t k0 = 0;
      while (k0 < pos.size() && pos[k0] != "copy" && pos[k0] != "sync" && pos[k0] != "move") ++k0;
      if (k0 == pos.size()) throw py::ValueError("StopIteration");
      std::vector<std::string> rest(pos.begin() + static_cast<std::ptrdiff_t>(k0) + 1, pos.end());
      bool any = false;
      for (size_t k = 1; k < rest.size(); ++k) if (RX(R"RX(^[\w.-]{2,}:)RX").match(rest[k]) && !RX(R"RX(^[a-z]:[\\/])RX").match(rest[k])) any = true;
      if (rest.size() >= 2 && any) cloud = !RX(R"RX(^[\w.-]{2,}:)RX").match(rest[0]);
    } else if (RX(R"RX((?<![\w-])az(?:\.cmd)?\s+storage\s+blob\s+upload)RX").search(low)) {
      cloud = true;
    } else if (RX(R"RX(start-bitstransfer)RX").search(low) && RX(R"RX(-transfertype[\s:=]+['"]?upload)RX").search(low)) {
      cloud = true;
    }
    if (cloud) {
      out.push_back(mk(CONFIRM, "SEND-CLOUD", "upload files to a cloud service"));
      if (*cloud && rc.tainted) out.push_back(mk(REPEAT, "SEND-UPLOAD", "upload a file from this computer"));
    }
  }
  return out;
}

std::vector<Hit> relaxed_extras(const RC& rc) {
  std::vector<Hit> out;
  const std::string &a = rc.a, &b = rc.b;
  (void)a;
  if (RX(R"RX([\\/](?:vault\.key|core\.mem|week\.mem|secrets\.mem|unlock\.fail)(?!\w))RX").search(b))
    out.push_back(mk(DENY, "P-VAULT", "read Max's encrypted memory files"));
  if (RX(R"RX((?<![\w-])(?:move-item|mi|move|mv|copy-item|cpi|copy|cp)\b[^\n;|&]*\s(?:nul|\$null|/dev/null)(?=[\s;|&)]|$))RX").search(b))
    out.push_back(mk(CONFIRM, "DEL-NUL", "throw files away"));
  if (RX(R"RX((?<![\w-])(?:clear-content|clc)(?![\w-]))RX").search(b)) out.push_back(mk(CONFIRM, "DEL-TRUNC", "empty a file"));
  const std::string tgt = R"RX(("[^"]*"|'[^']*'|[^\s;|&)]+))RX";
  const std::vector<std::string> rxs = {
      R"RX((?<![\w-])(?:set-content|sc|out-file)\s+(?:-(?:path|literalpath|filepath)\s+)?)RX" + tgt + R"RX(\s+(?:-value\s+)?(?:''|""|\$null)(?=[\s;|&)]|$))RX",
      R"RX((?:''|""|\$null)\s*\|\s*(?:out-file|set-content|sc)\s+(?:-(?:path|filepath|literalpath)\s+)?)RX" + tgt,
      R"RX((?:^|[;\n&|])\s*>(?!>)\s*)RX" + tgt, R"RX(type\s+nul\s*>(?!>)\s*)RX" + tgt, R"RX((?<![\w-])copy\s+nul\s+)RX" + tgt};
  for (const std::string& rx : rxs) {
    for (const py::ReMatch& m : RX(rx.c_str()).finditer(b)) {
      std::string target = m.str(1);
      std::string t = py::lower(py::strip_chars(target, "\"'"));
      if (t == "nul" || t == "$null" || t == "/dev/null") continue;
      auto ex = rc.exists(target);
      if (ex.has_value() && !*ex) continue;
      out.push_back(mk(CONFIRM, "DEL-TRUNC", "empty a file"));
    }
  }
  if (rc.has(UNINSTALL)) out.push_back(mk(CONFIRM, "DEL-UNINSTALL", "uninstall software"));
  // C++ ONLY (PolicyContext::extra_delete_shapes; off = identical to the Python gate): deletes the reference lets through
  // (found by the end-to-end test): node / bun `require('fs').rmSync(..)`, a destructured `rmSync(..)`, the Shell.Application
  // `InvokeVerb('delete')` verb and `wmic ... delete`.
  if (rc.ctx.extra_delete_shapes &&
      (RX(R"RX(\)\s*\.\s*(?:rm|rmdir|unlink)(?:sync)?\s*\(|\b(?:rm|rmdir|unlink)sync\s*\(|invokeverb\s*\(\s*["']?delete|\bwmic\b[^\n]*\bdelete\b)RX").search(b)))
    out.push_back(mk(CONFIRM, "DEL-SCRIPT", "delete files from a script"));
  // C++ ONLY (same flag): `fs.promises.rm(..)`, `const fs = require('fs'); fs.rm(..)`, `fs.rmdir(..)`, `fs.unlink(..)` (any `.rm(`-style
  // call, but only when the text is node / bun / JS: it names fs, require, node, bun or deno), and commands built at run time
  // (`& ('Remove'+'-Item') x`, `& (gcm R*-It*) x`, `iex ('Re'+'move-Item x')`) which the gate cannot read: ask, like SH-UNKNOWN.
  if (rc.ctx.extra_delete_shapes) {
    if (RX(R"RX(\.\s*(?:rm|rmdir|unlink)(?:sync)?\s*\()RX").search(b) && RX(R"RX(\bfs\b|require\s*\(|\bnode\b|\bbun\b|\bdeno\b|\bfs/promises)RX").search(b))
      out.push_back(mk(CONFIRM, "DEL-SCRIPT", "delete files from a script"));
    if (RX(R"RX((?:^|[;|\n{(])\s*[&.]\s*\()RX").search(b) ||
        RX(R"RX((?<![\w-])(?:iex|invoke-expression)\s*(?:\(|\$|[^\s;|&)]*[\s]*\+)|(?<![\w-])(?:iex|invoke-expression)\s+["'][^"']*["']\s*\+)RX").search(b))
      out.push_back(mk(CONFIRM, "SH-UNKNOWN", "run a command that is built while it runs"));
  }
  if (RX(R"RX(\bdrop\s+(?:database|schema)\b|(?<![\w-])dropdb\b|dropdatabase\s*\()RX").search(b)) out.push_back(mk(REPEAT, "DB-DROP", "drop a whole database"));
  if (RX(R"RX(\b(?:drop\s+table|truncate)\b)RX").search(b)) out.push_back(mk(CONFIRM, "DB-DROP", "drop or empty a database table"));
  for (const py::ReMatch& m : RX(R"RX(\bdelete\s+from\b([^;]*))RX").finditer(b))
    if (!RX(R"RX(\bwhere\b)RX").search(m.str(1))) out.push_back(mk(CONFIRM, "DB-DROP", "delete every row of a table"));
  std::vector<Hit> se = send_extras(rc);
  out.insert(out.end(), se.begin(), se.end());
  for (const py::ReMatch& m : RX(URL_RX, py::RE_I).finditer(rc.ra)) {
    if (exfil_url(m.str(0))) { out.push_back(mk(CONFIRM, "URL-EXFIL", "open a web address that could carry data out")); break; }
  }
  return out;
}

std::vector<Hit> relax_plain(const std::vector<Hit>& hits, const PolicyContext& ctx, const Roots& r, const Json* facts, const RelaxState& st, const std::string& kw) {
  static const ShellInfo empty;
  RC rc(ctx, r, facts, st, "", kw, empty);
  std::vector<Hit> out;
  for (Hit h : hits) { h.tier = relax_tier(h, rc); out.push_back(h); }
  return out;
}

std::vector<Hit> relax_shell_text(const std::string& command, const PolicyContext& ctx, const Roots& r, const Json* facts, const RelaxState& st,
                                  const std::optional<std::string>& kw_text = std::nullopt, int depth = 0) {
  ShellInfo info;
  std::vector<Hit> strict = shell_hits(command, ctx, r, facts, nullptr, &info);
  RC rc(ctx, r, facts, st, command, kw_text ? *kw_text : command, info);
  std::vector<Hit> out;
  for (Hit h : strict) { h.tier = relax_tier(h, rc); out.push_back(h); }
  std::vector<Hit> extras = relaxed_extras(rc);
  out.insert(out.end(), extras.begin(), extras.end());
  // Direct invocation (`.\x.ps1`, `& x.bat`) raises no strict hit: ask when a command starts with a file the model wrote this session.
  for (const py::ReMatch& m : RX(EXEC_EXT, py::RE_I).finditer(command)) {
    auto w = norm_path(py::strip_chars(m.str(0), "&\"'"), ctx).path;
    if (!w || !(st.written.count(*w) || st.created.count(*w))) continue;
    std::string before = py::strip_chars(command.substr(0, m.start), " \t&\"'.");
    if (before.empty() || std::string(";|&(\n").find(before.back()) != std::string::npos) out.push_back(mk(CONFIRM, "SH-START", "run a script I wrote earlier"));
  }
  if (depth < 3) {
    for (const std::string& decoded : encoded_commands(command)) {
      std::vector<Hit> more = relax_shell_text(decoded, ctx, r, facts, st, std::nullopt, depth + 1);
      out.insert(out.end(), more.begin(), more.end());
    }
  }
  return out;
}

std::string psq(const std::string& target) { return "'" + py::replace(target, "'", "''") + "'"; }

std::vector<Hit> open_app_hits(const Json& inp, const PolicyContext& ctx, const Roots& r, const Json* facts, const RelaxState& st) {
  auto target = field(inp, {"target", "app", "name", "path", "url"});
  if (!target) return {};
  std::string t = py::strip(*target);
  std::optional<std::string> args;
  auto ait = inp.find("args");
  if (ait == inp.end()) ait = inp.find("arguments");
  if (ait != inp.end()) {
    if (ait->is_array()) {
      std::string joined;
      bool first = true;
      for (const auto& e : *ait) { if (!first) joined += " "; first = false; joined += e.is_string() ? e.get<std::string>() : py_repr(e); }
      args = joined;
    } else if (ait->is_string()) {
      args = ait->get<std::string>();
    }
  }
  std::vector<Hit> out;
  static const Regex& http = Regex::get(R"(^https?://)", py::RE_I);
  static const Regex& mail = Regex::get(R"(^(?:mailto|ms-settings):)", py::RE_I);
  if (http.match(t)) {
    std::vector<Hit> u = relax_plain(url_hits(t), ctx, r, facts, st, "");
    out.insert(out.end(), u.begin(), u.end());
    if (exfil_url(t)) out.push_back(mk(CONFIRM, "URL-EXFIL", "open a web address that could carry data out"));
  } else if (!mail.match(t)) {
    std::vector<Hit> u = relax_shell_text("Start-Process " + psq(t), ctx, r, facts, st);
    out.insert(out.end(), u.begin(), u.end());
  }
  if (args && !py::strip(*args).empty()) {
    bool has_space = false;
    for (char32_t c : py::decode(t)) if (py::isspace_cp(c)) has_space = true;
    std::string prog = (has_space && !py::starts_with(t, "\"") && !py::starts_with(t, "'")) ? "& \"" + t + "\"" : t;
    std::vector<Hit> u = relax_shell_text(prog + " " + *args, ctx, r, facts, st);
    out.insert(out.end(), u.begin(), u.end());
  }
  return out;
}

std::vector<Hit> desktop_hits(const std::string& name, const Json& inp, const PolicyContext& ctx, const Roots& r, const Json* facts, const RelaxState& st) {
  std::string low = py::lower(name);
  if (in(kSafeDesktop, low)) return {};
  if (st.tainted && (low == "watch_until" || low == "reminder_set")) return {mk(CONFIRM, "MCP-MAX", "queue a background action after reading untrusted content")};
  if (ctx.allow_watch_tools && (low == "watch_until" || low == "watch_list" || low == "watch_cancel")) return {};
  if (ctx.allow_screen_share && low == "screen_share") return {};
  if (ctx.allow_assistant_tools && (low == "reminder_set" || low == "reminder_list" || low == "reminder_cancel" || low == "desktop_system_status")) return {};
  if (low == "forget") return {mk(CONFIRM, "MCP-MAX", "forget one remembered fact")};
  if (low == "forget_all") return {mk(CONFIRM, "MCP-MAX", "erase everything Max remembers about you")};
  if (!py::starts_with(low, "desktop_")) return {};
  const std::optional<Fg>& fg = st.fg;
  if (low == "desktop_open_app") return open_app_hits(inp, ctx, r, facts, st);
  if (low == "desktop_type_text") {
    auto it = inp.find("text");
    if (it == inp.end() || !it->is_string()) return {};
    const std::string text = it->get<std::string>();
    if (fg && is_max_win(*fg, ctx, r)) return {mk(DENY, "DESKTOP-MAX", "type into Max's own window")};
    if (fg && is_shell_win(*fg)) return relax_shell_text(text, ctx, r, facts, st);
    if (fg && is_chat_win(*fg) && RX(R"([\r\n])").search(text)) return {mk(CONFIRM, "DESKTOP-SEND", "send a message by typing it with a line break")};
    return {};
  }
  if (low == "desktop_press_keys") {
    auto it = inp.find("keys");
    if (it == inp.end() || !it->is_string() || py::strip(it->get<std::string>()).empty()) return {};
    if (fg && is_max_win(*fg, ctx, r)) return {mk(DENY, "DESKTOP-MAX", "press keys in Max's own window")};
    auto combos = key_combos(it->get<std::string>());
    int tier = ALLOW;
    for (const auto& [mods, key] : combos) {
      int t = ALLOW;
      if (key == "enter") {
        if (!fg) t = CONFIRM;
        else if (is_shell_win(*fg)) {
          bool prev = st.last_input && st.last_input->first == "desktop_type_text" && st.last_input->second == fg->hwnd;
          t = (combos.size() == 1 && prev && fg->hwnd) ? ALLOW : CONFIRM;
        } else if (is_chat_win(*fg)) t = CONFIRM;
        else if (is_mail_win(*fg) && mods.count("ctrl")) t = CONFIRM;
      }
      if (fg && is_mail_win(*fg) && ((key == "s" && mods == std::set<std::string>{"alt"}) || (key == "s" && mods == std::set<std::string>{"ctrl", "shift"}))) t = CONFIRM;
      if (fg && proc_of(*fg) == "explorer" && key == "delete") t = mods.count("shift") ? REPEAT : CONFIRM;
      if (t > tier) tier = t;
    }
    return tier > ALLOW ? std::vector<Hit>{mk(tier, "DESKTOP-KEYS", "send or delete with a key press")} : std::vector<Hit>{};
  }
  return {};
}

std::vector<Hit> relaxed_mcp(const std::string& tool, const Json& inp, const PolicyContext& ctx, const Roots& r, const Json* facts, const RelaxState& st) {
  std::vector<std::string> parts = py::split(tool, "__", 2);
  std::string server = parts.size() == 3 ? parts[1] : "", name = parts.size() == 3 ? parts[2] : tool;
  if (py::lower(server) == "max") return desktop_hits(name, inp, ctx, r, facts, st);
  std::vector<std::string> wl = mcp_words(name);
  std::set<std::string> words(wl.begin(), wl.end());
  std::string spoken = py::slice(py::join(wl, " "), std::nullopt, 40);
  std::string what = "use the " + server + " tool to " + spoken;
  auto any = [&](const StrSet& s) { for (const auto& w : words) if (s.count(w)) return true; return false; };
  std::vector<Hit> hits;
  if (any(kMassW) || any(kMoneyW)) hits.push_back(mk(REPEAT, "MCP-REPEAT", what));
  if (any(kDelW)) hits.push_back(mk(CONFIRM, "MCP-CONFIRM", what));
  if (any(kSendW)) {
    bool upload = words.count("upload") != 0;
    for (const char* k : {"attachments", "attachment", "files", "file", "file_path", "file_paths", "paths", "path"}) {
      auto it = inp.find(k);
      if (it != inp.end()) {
        const Json& val = *it;
        bool truthy = !(val.is_null() || (val.is_boolean() && !val.get<bool>()) || (val.is_string() && val.get<std::string>().empty()) ||
                        ((val.is_array() || val.is_object()) && val.empty()) || (val.is_number_integer() && val.get<long long>() == 0));
        if (truthy) upload = true;
      }
    }
    hits.push_back(mk((st.tainted && upload) ? REPEAT : CONFIRM, "MCP-CONFIRM", what));
  }
  if (words.count("click")) {
    for (const char* k : {"text", "label", "name", "element", "description", "title", "value", "aria_label", "query", "selector"}) {
      auto it = inp.find(k);
      if (it != inp.end() && it->is_string() && RX(CLICK_LABEL).search(it->get<std::string>())) { hits.push_back(mk(CONFIRM, "MCP-CONFIRM", what)); break; }
    }
  }
  std::vector<Hit> urls;
  for (auto it = inp.begin(); it != inp.end(); ++it) {
    if (!it->is_string()) continue;
    const std::string val = it->get<std::string>();
    const std::string key = it.key();
    if (key == "url" || key == "navigate" || key == "uri") {
      std::vector<Hit> add = py::starts_with(py::lower(val), "file:") ? file_hits(tool, val, "read", ctx, r, facts) : url_hits(val);
      urls.insert(urls.end(), add.begin(), add.end());
      if (exfil_url(val)) hits.push_back(mk(CONFIRM, "URL-EXFIL", "open a web address that could carry data out"));
    } else if (key == "query" || key == "sql" || key == "statement") {
      if (RX(R"RX(\b(?:drop\s+table|truncate)\b)RX", py::RE_I).search(val)) hits.push_back(mk(CONFIRM, "DB-DROP", "drop or empty a database table"));
      else if (RX(R"RX(\bdrop\s+(?:database|schema)\b)RX", py::RE_I).search(val)) hits.push_back(mk(REPEAT, "DB-DROP", "drop a whole database"));
      else if (RX(R"RX(\bdelete\s+from\b(?:(?!\bwhere\b).)*$)RX", py::RE_I | py::RE_S).search(val)) hits.push_back(mk(CONFIRM, "DB-DROP", "delete every row of a table"));
    }
  }
  std::vector<Hit> rel = relax_plain(urls, ctx, r, facts, st, "");
  hits.insert(hits.end(), rel.begin(), rel.end());
  return hits;
}

}  // namespace

std::vector<Hit> assess_relaxed(const std::string& tool, const Json& inp, const PolicyContext& ctx, const Json* facts, const RelaxState* state) {
  Roots r = roots_of(ctx);
  RelaxState dflt;
  const RelaxState& st = state ? *state : dflt;
  std::string low = py::lower(tool);
  std::vector<Hit> hits;
  if (std::find(ctx.extra_confirm_tools.begin(), ctx.extra_confirm_tools.end(), tool) != ctx.extra_confirm_tools.end())
    hits.push_back(mk(CONFIRM, "CFG-CONFIRM", "use the " + shorten(tool, 30) + " tool"));
  auto cat = [&](std::vector<Hit> more) { hits.insert(hits.end(), more.begin(), more.end()); return hits; };
  auto unparse = [&](const std::string& what) { return mk(CONFIRM, "UNPARSEABLE", "use the " + shorten(tool, 30) + " tool with input I couldn't read (" + what + ")"); };
  if (!inp.is_object()) return cat(relax_plain({unparse("not a dictionary")}, ctx, r, facts, st, tool + " " + py::slice(py_repr(inp), std::nullopt, 500)));
  if (py::starts_with(low, "mcp__")) return cat(relaxed_mcp(tool, inp, ctx, r, facts, st));
  if (low == "bash" || low == "powershell") {
    auto it = inp.find("command");
    if (it == inp.end() || !it->is_string() || py::strip(it->get<std::string>()).empty())
      return cat(relax_plain({unparse("no command")}, ctx, r, facts, st, tool + " " + json_dumps_sorted(inp)));
    auto bg = inp.find("run_in_background");
    if (bg != inp.end()) {
      const Json& b = *bg;
      bool truthy = !(b.is_null() || (b.is_boolean() && !b.get<bool>()) || (b.is_string() && b.get<std::string>().empty()) ||
                      ((b.is_array() || b.is_object()) && b.empty()) || (b.is_number_integer() && b.get<long long>() == 0));
      if (truthy) hits.push_back(mk(ALLOW, "SH-BACKGROUND", "run a command in the background"));
    }
    return cat(relax_shell_text(it->get<std::string>(), ctx, r, facts, st));
  }
  std::vector<Hit> strict;
  for (const Hit& h : assess_hits(tool, inp, ctx, facts)) if (h.rule != "CFG-CONFIRM") strict.push_back(h);
  std::string kw = tool + " " + py::slice(json_dumps_sorted(inp), std::nullopt, 2000);
  std::vector<Hit> out = hits;
  std::vector<Hit> rel = relax_plain(strict, ctx, r, facts, st, kw);
  out.insert(out.end(), rel.begin(), rel.end());
  if (low == "webfetch") {
    auto url = field(inp, {"url"});
    if (url && !py::starts_with(py::lower(*url), "file:") && exfil_url(*url)) out.push_back(mk(CONFIRM, "URL-EXFIL", "fetch a web address that could carry data out"));
  } else if (low == "write") {
    auto path = field(inp, {"file_path", "notebook_path"});
    auto content = inp.find("content");
    if (path && content != inp.end() && content->is_string() && content->get<std::string>().empty()) {
      static const ShellInfo empty;
      RC rc(ctx, r, facts, st, "", "", empty);
      auto ex = rc.exists(*path);
      if (!(ex.has_value() && !*ex)) out.push_back(mk(CONFIRM, "DEL-TRUNC", "empty a file"));
    }
  }
  return out;
}

}  // namespace max::gate
