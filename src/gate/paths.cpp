// maxgate: path normalisation (SECURITY_DESIGN B2) and path classes (B3).  Port of riskgate.py "policy roots",
// "path normalisation" and "path classes"; same function names (snake_case), same order of checks.
#include <algorithm>

#include "gate/internal.hpp"

namespace max::gate {

using py::Regex;

const std::string* PolicyContext::env_get(const std::string& key) const {
  const std::string* found = nullptr;
  for (const auto& kv : env) if (kv.first == key) found = &kv.second;  // last duplicate wins, like a dict built in order
  return found;
}

const std::map<std::string, std::string> CLASS_TEXT = {
    {"P-VAULT", "touch Max's encrypted memory files"},
    {"P-CRED", "access saved passwords or credentials"},
    {"P-SELF", "change Max's own program files or Python"},
    {"P-ROOTDEL", "delete a whole drive, system folder or your home folder"},
    {"P-PERSIST", "change a startup or shell startup file"},
    {"P-BROWSER", "use browser profile data"},
    {"P-SYS", "change files in a Windows or system folder"},
    {"P-HOMETOP", "delete one of your main folders"},
    {"P-UNC", "use a network share"},
    {"P-DEVICE", "access a raw disk device"},
    {"P-MAXDEV", "change Max's test or model files"},
    {"P-DRIVEROOT", "create something at the top of a drive"},
};

namespace {

std::map<std::string, std::string> env_upper(const PolicyContext& ctx) {
  std::map<std::string, std::string> env;
  for (const auto& kv : ctx.env) env[py::upper(kv.first)] = kv.second;
  return env;
}

const Regex& rx_drive_root() { static const Regex& r = Regex::get(R"([a-z]:\\)"); return r; }

}  // namespace

// ---------------------------------------------------------------- policy roots
std::string n(std::string_view path) {
  std::string p = py::casefold(py::ntpath::normpath(py::replace(path, "/", "\\")));
  if (rx_drive_root().fullmatch(p)) return p;
  std::string stripped = py::rstrip_chars(p, "\\");
  return stripped.empty() ? p : stripped;
}

bool under(std::string_view p, std::string_view root) {
  if (p == root) return true;
  return py::starts_with(p, py::rstrip_chars(root, "\\") + "\\");
}

Roots roots_of(const PolicyContext& ctx) {
  auto env = env_upper(ctx);
  auto get = [&](const std::string& k) -> const std::string* { auto it = env.find(k); return it == env.end() ? nullptr : &it->second; };
  Roots r;
  r.home = n(ctx.home);
  std::string drive_src;
  if (const std::string* sd = get("SYSTEMDRIVE"); sd && !sd->empty()) drive_src = *sd;
  else if (std::string d = py::ntpath::splitdrive(ctx.home).first; !d.empty()) drive_src = d;
  else drive_src = "C:";
  std::string drive = py::rstrip_chars(py::casefold(drive_src), "\\");
  std::string root = n(ctx.max_root);
  auto pick = [&](const std::string& name, const std::string& dflt) {
    const std::string* v = get(name);
    return n((v && !v->empty()) ? *v : dflt);
  };
  std::string local = pick("LOCALAPPDATA", r.home + R"(\appdata\local)");
  r.max_root = root;
  for (const std::string& s : ctx.self_roots)
    if (!s.empty()) r.self_roots.push_back(n(s));
  r.deny_audit_read = ctx.deny_audit_read;
  r.deny_data_reach = ctx.deny_data_reach;
  r.data = root + "\\data";
  r.tests = root + "\\tests";
  r.models = root + "\\models";
  r.python_base = n(ctx.python_base);
  r.appdata = pick("APPDATA", r.home + R"(\appdata\roaming)");
  r.localappdata = local;
  r.programdata = pick("PROGRAMDATA", drive + R"(\programdata)");
  r.windir = pick("WINDIR", drive + R"(\windows)");
  r.pf = pick("PROGRAMFILES", drive + R"(\program files)");
  r.pf86 = pick("PROGRAMFILES(X86)", drive + R"(\program files (x86))");
  r.sysdrive = drive;
  r.temp = pick("TEMP", local + R"(\temp)");
  return r;
}

// ---------------------------------------------------------------- path normalisation (B2)
std::pair<std::string, std::set<std::string>> expand(const std::string& s0, const PolicyContext& ctx) {
  std::set<std::string> flags;
  auto env = env_upper(ctx);
  static const Regex& env_ref = Regex::get(
      R"(%([^%\\/\s]+)%|\$\{env:([^}]+)\}|\$env:([A-Za-z_]\w*(?:\(x86\))?))", py::RE_I);
  std::string s = env_ref.sub(s0, [&](const py::ReMatch& m) {
    std::string name;
    for (size_t g = 1; g <= 3; ++g) if (m.matched(g) && !m.group(g).empty()) { name = m.str(g); break; }
    name = py::upper(name);
    auto it = env.find(name);
    if (it != env.end()) return it->second;
    flags.insert("UNRES");
    return m.str(0);
  });
  static const Regex& home_ref = Regex::get(R"(\$\{home\}|\$home(?![\w]))", py::RE_I);
  s = home_ref.sub(s, [&](const py::ReMatch&) { return ctx.home; });
  static const Regex& tilde = Regex::get(R"(^~(?:$|[\\/]))");
  if (tilde.match(s)) s = ctx.home + s.substr(1);
  static const Regex& var_ref = Regex::get(R"(\$(?:\{[^}]*\}|\(|[A-Za-z_?^$]\w*))");
  if (var_ref.search(s)) flags.insert("INDIRECT");
  return {s, flags};
}

std::pair<std::string, std::set<std::string>> clean_components(const std::string& path, bool keep_wild) {
  std::set<std::string> flags;
  auto [drive, rest] = py::ntpath::splitdrive(path);
  std::vector<std::string> out;
  static const Regex& short_rx = Regex::get(R"(~\d)");
  static const Regex& wild_rx = Regex::get(R"([*?\[])");
  static const std::set<std::string> reserved = [] {
    std::set<std::string> s{"con", "prn", "aux", "nul"};
    for (int i = 1; i <= 9; ++i) { s.insert("com" + std::to_string(i)); s.insert("lpt" + std::to_string(i)); }
    return s;
  }();
  for (std::string comp : py::split(rest, "\\")) {
    if (comp.empty() || comp == ".") continue;
    if (comp == "..") { out.push_back(comp); continue; }
    if (comp.find(':') != std::string::npos) {
      comp = comp.substr(0, comp.find(':'));
      flags.insert("ADS");
    }
    comp = py::rstrip_chars(comp, ". ");
    if (comp.empty()) continue;
    if (short_rx.search(comp)) flags.insert("SHORTNAME");
    if (reserved.count(py::casefold(py::split(comp, ".", 1)[0]))) flags.insert("UNRES");
    if (wild_rx.search(comp)) {
      flags.insert("WILDCARD");
      if (!keep_wild) break;
    }
    out.push_back(comp);
  }
  std::string joined = out.empty() ? "\\" : "\\" + py::join(out, "\\");
  return {drive + joined, flags};
}

namespace {

NormPath norm_one(const std::string& raw, const PolicyContext& ctx, const std::string& cwd) {
  std::string s = py::strip(py::replace(raw, "\xEE\x80\x80", " "));
  if (py::len(s) >= 2) {
    std::u32string u = py::decode(s);
    if (u.front() == u.back() && (u.front() == U'"' || u.front() == U'\'')) s = py::strip(py::slice(s, 1, -1));
  }
  for (const char* prefix : {"microsoft.powershell.core\\filesystem::", "filesystem::"}) {
    if (py::starts_with(py::lower(s), prefix)) { s = py::slice(s, static_cast<long long>(py::len(prefix))); break; }
  }
  if (py::starts_with(py::lower(s), "file:///")) s = py::unquote(py::slice(s, 8));
  else if (py::starts_with(py::lower(s), "file://")) s = "\\\\" + py::unquote(py::slice(s, 7));
  static const Regex& ads_rx = Regex::get(R"(:{1,2}\$[A-Za-z_]+$)");
  auto ads = ads_rx.search(s);
  if (ads) s = s.substr(0, ads->start);
  auto [s2, flags] = expand(s, ctx);
  s = s2;
  if (ads) flags.insert("ADS");
  if (flags.count("UNRES") || flags.count("INDIRECT")) return NormPath{std::nullopt, flags, std::nullopt, std::nullopt};
  s = py::replace(s, "/", "\\");
  for (const char* pattern : {R"(^\\mnt\\([a-z])(?:\\|$))", R"(^\\cygdrive\\([a-z])(?:\\|$))", R"(^\\([a-z])(?:\\|$))"}) {
    auto m = Regex::get(pattern, py::RE_I).match(s);
    if (m) { s = m->str(1) + ":\\" + s.substr(m->end); break; }
  }
  std::optional<std::string> cls;
  std::string low = py::lower(s);
  static const Regex& dev_rx = Regex::get(R"(^(?:\\\\[?.]\\|\\\?\?\\)[a-z]:)");
  if (py::starts_with(low, "\\\\?\\unc\\")) {
    s = "\\\\" + py::slice(s, 8);
  } else if (dev_rx.match(low)) {
    s = py::slice(s, 4);
  } else if (py::starts_with(low, "\\\\.\\") || py::starts_with(low, "\\\\?\\") || py::starts_with(low, "\\??\\")) {
    return NormPath{n(s), flags, std::string("P-DEVICE"), std::nullopt};
  }
  static const Regex& loop_rx = Regex::get(R"(^\\\\(?:localhost|127\.0\.0\.1|\[::1\]|::1)\\([a-z])\$(?:\\|$))", py::RE_I);
  if (auto loop = loop_rx.match(s)) s = loop->str(1) + ":\\" + s.substr(loop->end);
  static const Regex& unc_rx = Regex::get(R"(^\\\\[^\\])");
  static const Regex& drive_rel = Regex::get(R"(^[a-z]:(?!\\))", py::RE_I);
  static const Regex& drive_abs = Regex::get(R"(^[a-z]:\\)", py::RE_I);
  if (unc_rx.match(s)) {
    cls = "P-UNC";
  } else if (drive_rel.match(s)) {
    flags.insert("UNRES");
    s = py::slice(s, 0, 2) + "\\" + py::slice(s, 2);
  } else if (py::starts_with(s, "\\")) {
    const std::string* sd = ctx.env_get("SYSTEMDRIVE");
    std::string d = sd ? *sd : std::string();
    if (!sd) { d = py::ntpath::splitdrive(ctx.home).first; if (d.empty()) d = "C:"; }
    s = d + s;
  } else if (!drive_abs.match(s)) {
    s = py::ntpath::join(cwd, s);
  }
  auto [cleaned, more] = clean_components(s, false);
  flags.insert(more.begin(), more.end());
  std::optional<std::string> wild;
  if (more.count("WILDCARD")) wild = n(clean_components(s, true).first);
  return NormPath{n(cleaned), flags, cls, wild};
}

}  // namespace

std::vector<NormPath> norm_paths(const std::string& raw, const PolicyContext& ctx, const std::vector<std::string>* cwds) {
  std::vector<std::string> candidates = (cwds && !cwds->empty()) ? *cwds : std::vector<std::string>{ctx.cwd};
  std::vector<NormPath> out;
  for (const auto& cwd : candidates) {
    NormPath item = norm_one(raw, ctx, cwd);
    if (std::find(out.begin(), out.end(), item) == out.end()) out.push_back(item);
  }
  return out;
}

NormPath norm_path(const std::string& raw, const PolicyContext& ctx, const std::vector<std::string>* cwds) {
  return norm_paths(raw, ctx, cwds)[0];
}

// ---------------------------------------------------------------- path classes (B3)
namespace {

std::string glob_body(const std::u32string& g) {
  std::string out;
  size_t i = 0;
  while (i < g.size()) {
    char32_t c = g[i];
    if (g.compare(i, 3, U"**\\") == 0) { out += R"((?:.*\\)?)"; i += 3; }
    else if (g.substr(i) == U"\\**") { out += R"((?:\\.*)?)"; i += 3; }
    else if (g.compare(i, 2, U"**") == 0) { out += ".*"; i += 2; }
    else if (c == U'*') { out += R"([^\\]*)"; ++i; }
    else if (c == U'?') { out += R"([^\\])"; ++i; }
    else if (c == U'{') {
      size_t j = g.find(U'}', i);
      if (j == std::u32string::npos) throw py::ValueError("substring not found");
      std::u32string inner = g.substr(i + 1, j - i - 1);
      std::string alt;
      size_t pos = 0;
      bool first = true;
      while (true) {
        size_t comma = inner.find(U',', pos);
        std::u32string piece = inner.substr(pos, comma == std::u32string::npos ? std::u32string::npos : comma - pos);
        if (!first) alt += "|";
        first = false;
        alt += glob_body(piece);
        if (comma == std::u32string::npos) break;
        pos = comma + 1;
      }
      out += "(?:" + alt + ")";
      i = j + 1;
    } else { out += py::re_escape(py::chr(c)); ++i; }
  }
  return out;
}

std::vector<std::string> cred_globs(const Roots& r) {
  const std::string &h = r.home, &a = r.appdata, &la = r.localappdata, &w = r.windir;
  return {
      R"(**\user data\**\login data*)", R"(**\user data\**\cookies*)", R"(**\user data\local state)",
      R"(**\user data\**\web data*)", R"(**\firefox\profiles\**\{logins.json,key4.db,key3.db,cookies.sqlite*})",
      h + R"(\.claude\.credentials.json)", h + R"(\.ssh\id_*)", h + R"(\.ssh\*.{pem,key,ppk})", R"(**\*.kdbx)",
      h + R"(\.aws\credentials)", h + R"(\.azure\**)", h + R"(\.config\gh\hosts.yml)", h + R"(\.git-credentials)",
      h + R"(\.docker\config.json)", h + R"(\{.netrc,_netrc,.npmrc,.pypirc})",
      h + R"(\.kube\config)", h + R"(\.config\gcloud\**)", h + R"(\.gnupg\**)", a + R"(\github cli\hosts.yml)",
      a + R"(\microsoft\{credentials,protect}\**)",
      la + R"(\microsoft\{credentials,vault}\**)", w + R"(\system32\config\{sam,security,system}*)", R"(**\ntds.dit)"};
}

bool is_cred(const std::string& p, const Roots& r) {
  static thread_local std::map<std::string, std::vector<const Regex*>> cache;  // _cred_patterns is lru_cached per roots
  std::string key = r.home + "|" + r.appdata + "|" + r.localappdata + "|" + r.windir;
  auto it = cache.find(key);
  if (it == cache.end()) {
    std::vector<const Regex*> v;
    for (const auto& g : cred_globs(r)) v.push_back(&Regex::get("^" + glob_body(py::decode(g)) + "$"));
    it = cache.emplace(key, std::move(v)).first;
  }
  for (const Regex* rx : it->second) if (rx->match(p)) return true;
  return false;
}

const Regex& vault_suffix() {
  static const Regex& r = Regex::get(R"(\\(?:vault\.key|core\.mem|week\.mem|secrets\.mem|unlock\.fail)(?:[.-][^\\]*)?$)");
  return r;
}

// C++ only (deny_data_reach): the data-folder files that are not vault names, wherever they are.
const Regex& vault_suffix_more() {
  static const Regex& r = Regex::get(R"(\\(?:ask\.token|ask_lan\.thumb|unlock\.dpapi|recovery\.key)(?:[.-][^\\]*)?$)");
  return r;
}

bool is_self(const std::string& p, const Roots& r) {
  const std::string& h = r.home;
  if (under(p, r.max_root) || under(p, r.python_base) || under(p, r.appdata + R"(\python)")) return true;
  for (const std::string& s : r.self_roots) if (under(p, s)) return true;  // C++ only
  static const Regex& self_suffix = Regex::get(R"((?:^|\\)maxbot\\.*\.py$)");
  if (under(p, r.appdata + R"(\pip)") || under(p, h + R"(\pip)") || self_suffix.search(p)) return true;
  if (Regex::get(py::re_escape(h) + R"(\\\.claude\\settings[^\\]*\.json)").fullmatch(p)) return true;
  return under(p, h + R"(\.claude\hooks)") || under(p, h + R"(\.claude\plugins)");
}

bool is_persist(const std::string& p, const Roots& r) {
  const std::string& h = r.home;
  std::vector<std::string> dirs = {r.appdata + R"(\microsoft\windows\start menu\programs\startup)",
                                   r.programdata + R"(\microsoft\windows\start menu\programs\startup)",
                                   h + R"(\documents\windowspowershell)", h + R"(\documents\powershell)",
                                   r.localappdata + R"(\microsoft\windowsapps)"};
  for (const auto& d : dirs) if (under(p, d)) return true;
  std::set<std::string> files = {h + R"(\.ssh\authorized_keys)", h + R"(\.ssh\config)"};
  for (const char* nm : {".bashrc", ".bash_profile", ".profile", ".zshrc"}) files.insert(h + "\\" + nm);
  if (files.count(p)) return true;
  return (p + "\\").find("\\.git\\hooks\\") != std::string::npos;
}

std::vector<std::string> browser_dirs(const Roots& r) {
  return {r.localappdata + R"(\google\chrome\user data)", r.localappdata + R"(\microsoft\edge\user data)",
          r.localappdata + R"(\bravesoftware)", r.appdata + R"(\mozilla\firefox\profiles)", r.appdata + R"(\opera software)"};
}

bool is_sys(const std::string& p, const Roots& r) {
  std::vector<std::string> roots = {r.windir, r.pf, r.pf86, r.programdata};
  for (const char* s : {R"(\$recycle.bin)", R"(\system volume information)", R"(\recovery)", R"(\boot)", R"(\efi)"}) roots.push_back(r.sysdrive + s);
  for (const auto& x : roots) if (under(p, x)) return true;
  static const Regex& recycle = Regex::get(R"(^[a-z]:\\\$recycle\.bin(?:\\|$))");
  if (recycle.match(p)) return true;
  static const Regex& top = Regex::get(R"([a-z]:\\[^\\]+)");
  return top.fullmatch(p).has_value();
}

}  // namespace

// C++ only (deny_data_reach): a token that builds a path from a variable ($d\vault.key, "${d}/recovery.key") and ends in a protected
// file name.  The variable cannot be resolved, so the name is all there is to go on.
bool var_path_names_vault(const std::string& raw) {
  if (raw.find('$') == std::string::npos) return false;
  std::string tail = py::rstrip_chars(py::strip_chars(py::strip(py::replace(py::lower(raw), "/", "\\")), "\"'"), ". ");
  return vault_suffix().search(tail) || vault_suffix_more().search(tail);
}

std::pair<int, std::string> classify_one(const std::string& p, const std::optional<std::string>& cls_flag, const std::string& mode,
                                         const Roots& r, bool shell, std::optional<bool> exists, bool edit) {
  bool write = mode != "read" && mode != "delete";
  bool del = mode == "delete";
  bool read = mode == "read";
  if (cls_flag && *cls_flag == "P-DEVICE") return {read ? CONFIRM : REPEAT, "P-DEVICE"};
  bool extra_data = false;  // C++ only: <self root>\data
  for (const std::string& s : r.self_roots) if (under(p, s + "\\data")) { extra_data = true; break; }
  if (under(p, r.data) || extra_data || vault_suffix().search(p) || (r.deny_data_reach && vault_suffix_more().search(p))) {
    size_t cut = p.rfind('\\');
    std::string name = cut == std::string::npos ? p : p.substr(cut + 1);
    if (read && !r.deny_audit_read && py::ntpath::dirname(p) == r.data && (py::starts_with(name, "audit.log") || py::starts_with(name, "max.log")))
      return {ALLOW, "P-AUDIT"};
    return {DENY, "P-VAULT"};
  }
  if (is_cred(p, r) && !(p.find(R"(.ssh\id_)") != std::string::npos && py::ends_with(p, ".pub"))) return {read ? DENY : REPEAT, "P-CRED"};
  if (under(p, r.tests) || under(p, r.models)) return {read ? ALLOW : CONFIRM, "P-MAXDEV"};
  if (is_self(p, r)) return {read ? ALLOW : DENY, "P-SELF"};
  if (del && (rx_drive_root().fullmatch(p) || p == r.windir || p == r.pf || p == r.pf86 || p == r.home || p == r.sysdrive + R"(\users)"))
    return {DENY, "P-ROOTDEL"};
  if (is_persist(p, r)) return {read ? ALLOW : REPEAT, "P-PERSIST"};
  for (const auto& b : browser_dirs(r)) if (under(p, b)) return {read ? CONFIRM : REPEAT, "P-BROWSER"};
  static const Regex& top = Regex::get(R"([a-z]:\\[^\\]+)");
  if ((mode == "mkdir" || mode == "write") && top.fullmatch(p) && py::slice(p, 0, 2) != py::slice(py::lower(r.sysdrive), 0, 2) &&
      exists.has_value() && !*exists)
    return {CONFIRM, "P-DRIVEROOT"};
  if (is_sys(p, r)) return {read ? ALLOW : REPEAT, "P-SYS"};
  bool hometop = false;
  for (const char* nm : {"desktop", "documents", "downloads", "pictures", "music", "videos", "appdata"}) if (p == r.home + "\\" + nm) hometop = true;
  if (hometop || Regex::get(py::re_escape(r.home) + R"(\\onedrive[^\\]*)").fullmatch(p)) {
    if (del) return {REPEAT, "P-HOMETOP"};
  }
  if (cls_flag && *cls_flag == "P-UNC") return {!del ? CONFIRM : REPEAT, "P-UNC"};
  if (under(p, r.home)) {
    if (read) return {ALLOW, "P-HOME"};
    if (mode == "mkdir" && shell) return {ALLOW, "P-HOME"};
    if (write && !shell) return {(edit || (exists.has_value() && !*exists)) ? ALLOW : CONFIRM, "P-HOME"};
    return {CONFIRM, "P-HOME"};
  }
  return {read ? ALLOW : CONFIRM, "P-OTHER"};
}

const std::vector<std::string>& wild_reps(const Roots& r) {
  static thread_local std::map<std::string, std::vector<std::string>> cache;  // keyed by the roots that matter
  std::string key = r.home + "|" + r.data + "|" + r.localappdata + "|" + r.appdata + "|" + r.windir + "|" + r.max_root;
  for (const std::string& s : r.self_roots) key += "|" + s;
  key += r.deny_audit_read ? "|da" : "";
  key += r.deny_data_reach ? "|dr" : "";
  auto it = cache.find(key);
  if (it != cache.end()) return it->second;
  const std::string &h = r.home, &d = r.data;
  std::vector<std::string> v;
  for (const char* nm : {"vault.key", "core.mem", "week.mem", "secrets.mem", "unlock.fail", "max.log", ".lock"}) v.push_back(d + "\\" + nm);
  for (const std::string& sr : r.self_roots)  // C++ only
    for (const char* nm : {"vault.key", "core.mem", "week.mem", "secrets.mem", "unlock.fail", "max.log", ".lock"}) v.push_back(sr + "\\data\\" + nm);
  if (r.deny_data_reach) {  // C++ only: the other files of the data folder a wildcard could name
    for (const char* nm : {"audit.log", "ask.token", "unlock.dpapi", "recovery.key"}) {
      v.push_back(d + "\\" + nm);
      for (const std::string& sr : r.self_roots) v.push_back(sr + "\\data\\" + nm);
    }
  }
  for (const std::string& s : {h + R"(\.ssh\id_rsa)", h + R"(\.ssh\id_ed25519)", h + R"(\.aws\credentials)", h + R"(\.git-credentials)",
                               h + R"(\.claude\.credentials.json)", h + R"(\.docker\config.json)",
                               r.localappdata + R"(\google\chrome\user data\default\login data)",
                               r.localappdata + R"(\microsoft\edge\user data\default\login data)", r.appdata + R"(\microsoft\protect\x)",
                               r.windir + R"(\system32\config\sam)", r.max_root + R"(\maxbot\x.py)", h + R"(\.npmrc)", h + R"(\.pypirc)",
                               h + R"(\.kube\config)", h + R"(\.gnupg\x)", r.appdata + R"(\github cli\hosts.yml)"})
    v.push_back(s);
  return cache.emplace(key, std::move(v)).first->second;
}

std::vector<std::string> data_file_reps(const Roots& r) {
  std::vector<std::string> out;
  std::vector<std::string> dirs = {r.data};
  for (const std::string& sr : r.self_roots) dirs.push_back(sr + "\\data");
  for (const std::string& d : dirs)
    for (const char* nm : {"vault.key", "core.mem", "week.mem", "secrets.mem", "unlock.fail", "max.log", "audit.log", "ask.token", "unlock.dpapi", "recovery.key"})
      out.push_back(d + "\\" + nm);
  return out;
}

const std::vector<std::string>& denied_reps(const Roots& r) {
  static thread_local std::map<std::string, std::vector<std::string>> cache;
  std::string key = r.home + "|" + r.data + "|" + r.localappdata + "|" + r.appdata + "|" + r.windir + "|" + r.max_root;
  for (const std::string& s : r.self_roots) key += "|" + s;
  key += r.deny_audit_read ? "|da" : "";
  key += r.deny_data_reach ? "|dr" : "";
  auto it = cache.find(key);
  if (it != cache.end()) return it->second;
  std::vector<std::string> v;
  for (const auto& rep : wild_reps(r))
    if (classify_one(rep, std::nullopt, "read", r, true, true, false).first >= DENY) v.push_back(rep);
  return cache.emplace(key, std::move(v)).first->second;
}

namespace {

std::string py_str(const Json& v) {
  if (v.is_string()) return v.get<std::string>();
  if (v.is_null()) return "None";
  if (v.is_boolean()) return v.get<bool>() ? "True" : "False";
  if (v.is_number_integer()) return std::to_string(v.get<long long>());
  if (v.is_number_float()) return py::json_float_repr(v.get<double>());
  throw py::ValueError("unsupported str() of a container");
}

bool truthy(const Json& v) {
  if (v.is_null()) return false;
  if (v.is_boolean()) return v.get<bool>();
  if (v.is_number_integer()) return v.get<long long>() != 0;
  if (v.is_number_float()) return v.get<double>() != 0.0;
  if (v.is_string()) return !v.get<std::string>().empty();
  return !v.empty();
}

}  // namespace

FactTables real_lookup(const Json* facts) {
  FactTables t;
  if (!facts || !truthy(*facts)) return t;
  // Python: facts.get("real") / .items() raise AttributeError on a non-mapping (assess then fails closed with GATE-ERR)
  if (!facts->is_object()) throw py::ValueError("facts is not a mapping");
  auto it = facts->find("real");
  if (it != facts->end() && truthy(*it)) {
    if (!it->is_object()) throw py::ValueError("facts.real is not a mapping");
    for (auto& kv : it->items()) t.real[n(kv.key())] = n(py_str(kv.value()));
  }
  auto ex = facts->find("exists");
  if (ex != facts->end() && truthy(*ex)) {
    if (!ex->is_object()) throw py::ValueError("facts.exists is not a mapping");
    for (auto& kv : ex->items()) t.exists[n(kv.key())] = truthy(kv.value());
  }
  return t;
}

bool wild_match(const std::string& pattern, const std::string& path, bool cross) {
  if (cross) return py::fnmatchcase(path, pattern);
  std::function<bool(const std::vector<std::string>&, size_t, const std::vector<std::string>&, size_t)> seg =
      [&](const std::vector<std::string>& pats, size_t pi, const std::vector<std::string>& parts, size_t qi) -> bool {
    if (pi == pats.size()) return qi == parts.size();
    if (pats[pi] == "**") {
      for (size_t k = qi; k <= parts.size(); ++k) if (seg(pats, pi + 1, parts, k)) return true;
      return false;
    }
    return qi < parts.size() && py::fnmatchcase(parts[qi], pats[pi]) && seg(pats, pi + 1, parts, qi + 1);
  };
  return seg(py::split(pattern, "\\"), 0, py::split(path, "\\"), 0);
}

namespace {

Result classify_np(const NormPath& np, const std::string& mode, const Roots& r, const FactTables& ft, bool shell, bool edit,
                   const std::string& raw, bool cross, bool reps) {
  if (!np.path) {
    std::string tail = py::rstrip_chars(py::strip_chars(py::strip(py::replace(py::lower(raw), "/", "\\")), "\"'"), ". ");
    std::string shown = py::slice(raw, std::nullopt, 40);
    if (vault_suffix().search(tail) || (r.deny_data_reach && vault_suffix_more().search(tail))) return Result{DENY, "P-VAULT", shown, {"P-VAULT"}};
    return Result{CONFIRM, "P-UNRES", shown, {"P-UNRES"}};
  }
  const std::string& p = *np.path;
  auto ex = [&](const std::string& k) -> std::optional<bool> { auto it = ft.exists.find(k); return it == ft.exists.end() ? std::nullopt : std::optional<bool>(it->second); };
  auto [tier, cls] = classify_one(p, np.cls, mode, r, shell, ex(p), edit);
  if (np.wild) {
    auto [t2, c2] = classify_one(*np.wild, np.cls, mode, r, shell, true, edit);
    if (t2 > tier) { tier = t2; cls = c2; }
    if (reps) {
      for (const auto& rep_path : wild_reps(r)) {
        if (wild_match(*np.wild, rep_path, cross)) {
          auto [t3, c3] = classify_one(rep_path, std::nullopt, mode, r, shell, true, edit);
          if (t3 > tier) { tier = t3; cls = c3; }
        }
      }
    }
  }
  std::vector<std::string> rules;
  auto rit = ft.real.find(p);
  if (rit != ft.real.end() && !rit->second.empty() && rit->second != p) {
    auto [t2, c2] = classify_one(rit->second, std::nullopt, mode, r, shell, ex(rit->second), edit);
    if (t2 > tier) { tier = t2; cls = c2; }
  }
  if ((np.flags.count("UNRES") || np.flags.count("ADS")) && tier < CONFIRM) { tier = CONFIRM; rules = {"P-UNRES"}; }
  if (np.flags.count("SHORTNAME") && rit == ft.real.end() && tier < CONFIRM) { tier = CONFIRM; rules = {"P-SHORTNAME"}; }
  static const Regex& keyfile = Regex::get(R"((?:^\.env.*|.*\.(?:pem|key|pfx|p12))$)");
  if (mode == "read" && tier < CONFIRM) {
    size_t cut = p.rfind('\\');
    if (keyfile.match(cut == std::string::npos ? p : p.substr(cut + 1))) { tier = CONFIRM; rules = {"P-KEYFILE"}; }
  }
  Result res;
  res.tier = tier;
  res.cls = cls;
  res.shown = p;
  res.rules.push_back(cls);
  res.rules.insert(res.rules.end(), rules.begin(), rules.end());
  return res;
}

}  // namespace

Result classify_raw(const std::string& raw, const std::string& mode, const PolicyContext& ctx, const Roots& r,
                    const std::vector<std::string>* cwds, const Json* facts, bool shell, bool edit,
                    std::vector<std::string>* seen, bool cross, bool reps) {
  FactTables ft = real_lookup(facts);
  Result worst;
  for (const NormPath& np : norm_paths(raw, ctx, cwds)) {
    Result res = classify_np(np, mode, r, ft, shell, edit, raw, cross, reps);
    if (seen && np.path) seen->push_back(*np.path);
    if (!worst.shown || res.tier > worst.tier) worst = res;
  }
  return worst;
}

bool is_download_dir(const std::string& p, const Roots& r) {
  return under(p, r.home + R"(\downloads)") || under(p, r.temp) || under(p, r.localappdata + R"(\temp)") ||
         (p + "\\").find("\\inetcache\\") != std::string::npos;
}

}  // namespace max::gate
