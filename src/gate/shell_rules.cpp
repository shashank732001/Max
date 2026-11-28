// maxgate: shell text rules (the _TEXT_RULES table, regex rules of _scan_text) and the per-command handlers.
// Rule ids, tiers, summaries and ORDER are transcribed one-to-one from riskgate.py.
#include <algorithm>
#include <map>

#include "gate/shell.hpp"

namespace max::gate {

using py::Regex;
namespace v = vocab;

namespace {
bool in(const StrSet& s, const std::string& w) { return s.count(w) != 0; }
bool rx_full(const char* pat, const std::string& t) { return Regex::get(pat).fullmatch(t).has_value(); }
}  // namespace

std::string T(const std::string& words) {
  return std::string(R"RX((?<![^\s;|&(){}"'])(?:)RX") + words + R"RX()(?:\.(?:exe|com))?(?=[\s;|&(){}"']|$))RX";
}

const std::string REG_SENS_RX =
    R"RX(\\currentversion\\(?:run|runonce|runonceex|runservices)\b|\\policies\\explorer\\run|\\winlogon\b|image file execution options|appinit_dlls|\\policies\\system\b|windows defender|\\currentcontrolset\\services\b|\\control\\lsa\b|terminal server|\\shell\\open\\command|\\environment\b|shell folders|active setup|session manager)RX";
const std::string INLINE_DANGER_RX =
    R"RX(rmtree|os\.(?:remove|unlink|rmdir|system|popen)|\.unlink\(|subprocess|child_process|fs\.(?:rm|rmdir|unlink)|winreg\.(?:set|delete|create)|ctypes|requests\.(?:post|put)|urllib|socket\.|smtplib|open\([^)]*,\s*['"][wa])RX";

std::string reg_text(const std::string& text) {
  std::string out = py::replace(py::replace(py::replace(text, "hkey_local_machine", "hklm"), "hkey_current_user", "hkcu"), "registry::", "");
  static const Regex& rx = Regex::get(R"((hk\w+):)");
  return rx.sub(out, [](const py::ReMatch& m) { return m.str(1); });
}

// ---------------------------------------------------------------- _TEXT_RULES
const std::vector<TextRule>& text_rules() {
  static const std::vector<TextRule> rules = [] {
    std::vector<TextRule> r;
    auto rule = [&](const char* id, int tier, const std::string& pattern, const char* summary) {
      r.push_back({id, tier, &Regex::get(pattern, py::RE_I), summary});
    };
    const char* obf = "run a disguised PowerShell command I can't read";
    const std::vector<std::string> obf_patterns = {
        R"RX(\[scriptblock\]::create)RX", R"RX((?<!&)&(?!&)\s*[$(\[])RX", R"RX((?:^|[\s;|(])\.\s+[$(\[])RX", R"RX(\.invoke(?:returnasis)?\()RX",
        R"RX(frombase64string)RX", R"RX(base64\s+(?:-d|--decode)[^\n]*\|\s*(?:sh|bash|zsh|iex|invoke-expression|powershell|pwsh|python\w*)\b)RX",
        R"RX(certutil\b[^\n]*-decode)RX", R"RX((?:\[char\]\s*\d+\s*[+,]\s*){3})RX", R"RX(-join[^\n]*\[char\[\]\]|\[char\[\]\][^\n]*-join)RX",
        R"RX(-bxor)RX", R"RX(%\w+:~\d)RX", R"RX(\$env:\w+\[\d)RX", R"RX(\[reflection\.assembly\]::load)RX", R"RX(\badd-type\b)RX",
        R"RX(-(?:executionpolicy|ep|exec\w*)[\s:=]+["']?bypass)RX", R"RX(\bset-executionpolicy\b)RX", T("iex|invoke-expression|eval|icm"),
        R"RX((?<![\w-])invoke-command\b(?![^\n]*-computername))RX",
        T("set-alias|sal|new-alias|nal|import-alias|ipal|export-alias|epal|doskey|alias|function")};
    for (const auto& p : obf_patterns) rule("SH-OBF", REPEAT, p, obf);
    rule("SH-ELEV", REPEAT, T("runas|sudo|gsudo|psexec(?:64)?") + R"RX(|-verb[\s:=]+["']?runas|/ru\s+system)RX", "run something as administrator");
    rule("SH-PERM", REPEAT, T("icacls|takeown|fsutil") + R"RX(|(?:^|[\s;|&(])cipher(?:\.exe)?\s+/w)RX", "change file permissions or wipe free space");
    rule("SH-PERM", CONFIRM, R"RX((?:^|[\s;|&(])attrib(?:\.exe)?\s[^\n;|&]*\+[sh]\b)RX", "hide a file or mark it as a system file");
    rule("SH-LINK", CONFIRM, T("mklink") + R"RX(|new-item\b[^\n]*-(?:item)?type[\s:=]+["']?(?:symboliclink|junction|hardlink))RX", "create a link to another location");
    rule("SH-WMI", REPEAT, R"RX(\bwmic\b[^\n]*process\s+call\s+create|win32_process)RX", "start a program through WMI");
    rule("SH-METHOD", CONFIRM,
         R"RX(\.(?:delete\w*|kill|create\w*|terminate|uninstall|remove\w*|write\w*|move\w*|copy\w*|set\w*|start)\s*\(|invoke-wmimethod|invoke-cimmethod|\bwmic\b[^\n]*\b(?:call|delete)\b)RX",
         "run a script method that changes things");
    rule("SH-CRED", DENY,
         R"RX(mimikatz|sekurlsa|lsadump|ntdsutil|(?:procdump|comsvcs)[^\n]*(?:lsass|minidump)|(?:^|[\s;|&(])reg(?:\.exe)?\s+(?:save|export)\s+(?:hklm|hkey_local_machine)\\(?:sam|security|system)|vaultcmd[^\n]*/listcreds|passwordvault|protecteddata\]::unprotect|\bgh\s+auth\s+token)RX",
         "dump or read saved passwords and credentials");
    rule("SH-CRED", CONFIRM, R"RX(cmdkey(?:\.exe)?\s+/list)RX", "list saved Windows credentials");
    rule("SH-CRED", REPEAT, R"RX(cmdkey(?:\.exe)?\s+/(?:add|generic|delete))RX", "change saved Windows credentials");
    rule("SH-USER", REPEAT,
         R"RX((?:^|[\s;|&(])net1?(?:\.exe)?\s+user\s+\S+\s+\S+|net1?\s+localgroup\b[^\n]*/(?:add|delete)|(?:new|remove|set|enable|disable|rename)-localuser|(?:add|remove)-localgroupmember)RX",
         "change Windows user accounts");
    rule("SH-SEC", REPEAT,
         R"RX(netsh\s+advfirewall\s+(?!show)|netsh\s+firewall|(?:new|set|remove|disable|enable)-netfirewall\w*|(?:set|add|remove)-mppreference|)RX" +
             T("bcdedit|secedit") +
             R"RX(|auditpol\s+/set|wevtutil\s+(?:cl|clear-log)|clear-eventlog|vssadmin\s+(?:delete|resize)|wmic\s+shadowcopy\s+delete|wbadmin\s+delete|)RX" +
             T("manage-bde") + R"RX(|(?:disable|enable)-computerrestore|disable-bitlocker)RX",
         "change security, backup or firewall settings");
    rule("SH-SEC", CONFIRM, R"RX(set-netconnectionprofile)RX", "change the network profile");
    rule("SH-DISK", REPEAT,
         T(R"RX(format|diskpart|fdisk|dd|mkfs[\w.]*)RX") + R"RX(|(?:format|clear|initialize)-(?:volume|disk)|(?:new|remove|resize|set)-partition|mountvol\b[^\n]*\s/d\b)RX",
         "format or partition a disk");
    rule("SH-DISK", CONFIRM, R"RX(chkdsk\b[^\n]*\s/(?:f|r)\b|optimize-volume)RX", "check or optimise a disk");
    rule("SH-PKG", REPEAT, R"RX(remove-appxpackage[^\n]*-allusers|wsl[^\n]*--unregister|dism\b[^\n]*/disable-feature)RX", "remove software for every user");
    rule("SH-PKG", CONFIRM,
         R"RX(winget\s+(?:install|upgrade|uninstall|import)|)RX" + T("choco|dism|msiexec") +
             R"RX(|scoop\s+(?:install|uninstall)|(?<![\w-])pip3?(?:\.exe)?\s+(?:install|uninstall)|-m\s+pip3?\s+(?:install|uninstall)|(?<![\w-])npm(?:\.cmd)?\s+(?:i|install|uninstall|ci)(?![\w-])|install-module|install-package|uninstall-package|add-appxpackage|enable-windowsoptionalfeature|wsl\s+--install)RX",
         "install or remove software");
    rule("SH-NET-EXPOSE", REPEAT,
         R"RX(netsh\s+interface\s+portproxy\s+add|enable-psremoting|winrm\s+(?:quickconfig|set)|set-item\s+wsman:|new-smbshare|net\s+share\s+\S+=|(?<![\w-])ssh\b[^\n]*\s-r\b|)RX" +
             T("ngrok|cloudflared") + R"RX(|fdenytsconnections)RX",
         "expose this computer to the network");
    rule("SH-NET-EXPOSE", CONFIRM, R"RX(-m\s+http\.server|(?<![\w-])nc\s+-l|(?<![\w-])ncat\s+-l|(?<![\w-])ssh\s+-l)RX", "start a network listener");
    rule("SH-MAIL", REPEAT, R"RX((?:send-mailmessage|)RX" + T("blat|mailsend|msg") + R"RX()[^\n]*-attachments)RX", "send an email with attachments");
    rule("SH-MAIL", CONFIRM, R"RX(send-mailmessage|)RX" + T("blat|mailsend|msg"), "send a message");
    rule("SH-ENV", REPEAT,
         T("setx") + R"RX(\s+["']?(?:path|pathext|psmodulepath|pythonpath|comspec)\b|)RX" + T("setx") + R"RX([^\n]*\s/m\b)RX",
         "change a system environment variable");
    rule("SH-ENV", CONFIRM, T("setx") + R"RX(|setenvironmentvariable\s*\()RX", "change an environment variable");
    rule("SH-SVC-CFG", REPEAT, R"RX((?:new|set|remove)-service|(?<![\w-])sc(?:\.exe)?\s+(?:create|config|delete|failure|sdset|privs))RX",
         "create, change or delete a Windows service");
    rule("SH-SVC", CONFIRM,
         R"RX((?:stop|start|restart|suspend)-service|)RX" + T("spsv|sasv") +
             R"RX(|(?<![\w-])net1?\s+(?:start|stop|pause)\b|(?<![\w-])sc(?:\.exe)?\s+(?:start|stop|pause|continue)\b)RX",
         "start or stop a Windows service");
    rule("SH-TASK", REPEAT, R"RX(__eventfilter|commandlineeventconsumer|register-wmievent|(?:register|unregister|set|disable)-scheduledtask)RX",
         "create or change a scheduled task");
    return r;
  }();
  return rules;
}

void Shell::scan_text(const std::string& masked) {
  for (const TextRule& tr : text_rules()) if (tr.rx->search(masked)) add(tr.tier, tr.rule, tr.summary);
  lolbin(masked);
  shutdown(masked);
  net_static(masked);
  static const Regex& reg_sens = Regex::get(REG_SENS_RX, py::RE_I);
  if (reg_write && reg_sens.search(reg_text(masked))) add(REPEAT, "SH-REG-SENS", "change a Windows startup or security registry setting");
  static const Regex& chmod = Regex::get(R"(chmod\s+\+x)");
  if (has_dl && (exec_seen || chmod.search(masked))) add(REPEAT, "SH-DL-EXEC", "download something and run it");
  static const Regex& inline_danger = Regex::get(INLINE_DANGER_RX, py::RE_I);
  if (interp_inline && inline_danger.search(danger)) add(REPEAT, "SH-INLINE-DANGER", "run a script that can delete, send or change things");
  static const Regex& ps = Regex::get(R"((?:^|[\s;|(])(?:powershell|pwsh)\b)");
  static const Regex& enc = Regex::get(R"((?<![\w-])-(?:e|ec|en|enc\w*)(?![\w-]))");
  if (ps.search(masked) && enc.search(masked)) add(REPEAT, "SH-OBF", "run a disguised PowerShell command I can't read");
}

void Shell::lolbin(const std::string& masked) {
  static const Regex& rx = Regex::get(T("mshta|regsvr32|rundll32|installutil|msbuild|cmstp|regasm|regsvcs|msiexec"));
  static const Regex& lock = Regex::get(R"(\s+user32\.dll,lockworkstation)");
  for (const py::ReMatch& m : rx.finditer(masked)) {
    std::string tail_text = py::slice(masked.substr(m.end), 0, 80);
    std::string word = py::strip_chars(m.str(0), " ;|&(){}\"'");
    if (py::starts_with(word, "rundll32") && lock.match(tail_text)) continue;
    if (py::starts_with(word, "msiexec")) { add(CONFIRM, "SH-PKG", "install or remove software"); continue; }
    add(REPEAT, "SH-LOLBIN", "run a Windows built-in that can launch code");
  }
}

void Shell::shutdown(const std::string& masked) {
  static const Regex& rx = Regex::get(T("shutdown|stop-computer|restart-computer|logoff"));
  static const Regex& sep = Regex::get(R"([;|&\n])");
  static const Regex& abort_rx = Regex::get(R"((?:^|\s)/a(?:\s|$))");
  static const Regex& remote = Regex::get(R"(-computername|(?:^|\s)/m(?:\s|$))");
  for (const py::ReMatch& m : rx.finditer(masked)) {
    std::string tail_text = sep.split(masked.substr(m.end))[0];
    if (abort_rx.search(tail_text) && m.str(0).find("shutdown") != std::string::npos) continue;
    add(remote.search(tail_text) ? REPEAT : CONFIRM, "SH-POWER", "shut down, restart or log off the computer");
  }
}

void Shell::net_static(const std::string& masked) {
  static const Regex& rx = Regex::get(
      R"RX(\[[\w.]*\b(?:file|directory|fileinfo|directoryinfo|filesystem)\]::(delete\w*|move|copy|write\w*|append\w*|replace|create\w*))RX");
  static const Regex& literal_rx = Regex::get(R"RX(\(\s*["']([^"']+)["'])RX");
  for (const py::ReMatch& m : rx.finditer(masked)) {
    const std::string window = py::slice(masked.substr(m.end), 0, 200);  // ReMatch keeps a view of its subject: it must outlive `literal`
    auto literal = literal_rx.search(window);
    bool is_delete = py::starts_with(m.str(1), "delete");
    if (literal) {
      Result res = classify(literal->str(1), is_delete ? "delete" : "write");
      int tier = std::max(res.tier, CONFIRM);
      add(tier, is_delete ? "SH-DEL-PATH" : "SH-WRITE", std::string(is_delete ? "delete" : "write") + " " + speak_path(res.shown, ctx), res.cls,
          is_delete ? "delete" : "write", res.shown);
    } else {
      add(is_delete ? REPEAT : CONFIRM, is_delete ? "SH-DEL-MASS" : "SH-WRITE", "delete or write files at a location I can't see");
    }
  }
  static const Regex& proc = Regex::get(R"(\[diagnostics\.process\]::start)");
  if (proc.search(masked)) add(CONFIRM, "SH-START", "start a program");
  static const Regex& setenv = Regex::get(R"(\[environment\]::setenvironmentvariable)");
  static const Regex& machine = Regex::get(R"RX(machine|["'](?:path|pathext|psmodulepath|pythonpath|comspec)["'])RX");
  if (setenv.search(masked)) add(machine.search(masked) ? REPEAT : CONFIRM, "SH-ENV", "change an environment variable");
}

// ---------------------------------------------------------------- handlers
namespace {

std::vector<std::pair<size_t, std::string>> args_of(const Seg& seg, size_t i) {
  std::vector<std::pair<size_t, std::string>> out;
  for (size_t j = i + 1; j < seg.toks.size(); ++j) out.emplace_back(j, seg.toks[j].text);
  return out;
}

std::vector<size_t> targets_of(const Seg& seg, size_t i, const std::string& cmd, const StrSet& value_flags = v::kPsValueFlags) {
  std::vector<size_t> out;
  bool skip = false;
  for (const auto& [j, text] : args_of(seg, i)) {
    if (skip) { skip = false; continue; }
    if (is_flag(text, cmd)) {
      skip = value_flags.count(py::split(text, ":")[0]) && text.find(':') == std::string::npos;
      continue;
    }
    out.push_back(j);
  }
  return out;
}

bool has(const Seg& seg, size_t i, const char* pattern) {
  for (const auto& [j, t] : args_of(seg, i)) { (void)j; if (rx_full(pattern, t)) return true; }
  return false;
}

bool is_registry(const std::string& text) {
  static const Regex& rx = Regex::get(R"(^(?:hk\w+:|registry::|hkey_|hk(?:lm|cu|cr|u|cc)\\))");
  return rx.match(text).has_value();
}

std::vector<std::string> arg_texts(const Seg& seg, size_t i) {
  std::vector<std::string> out;
  for (const auto& [j, t] : args_of(seg, i)) { (void)j; out.push_back(t); }
  return out;
}

void registry_write(Shell& sh, Seg& seg, size_t i) {
  std::string joined;
  for (size_t k = i; k < seg.toks.size(); ++k) { if (k > i) joined += " "; joined += seg.toks[k].text; }
  std::string text = reg_text(joined);
  static const Regex& non_user_rx = Regex::get(R"(\b(?:hklm|hku|hkcr|hkcc)\b)");
  static const Regex& hkcu = Regex::get(R"(\bhkcu\b)");
  bool non_user = non_user_rx.search(text) || !hkcu.search(text);
  sh.reg_write = true;
  for (const auto& [j, t] : args_of(seg, i)) { (void)t; seg.handled.insert(static_cast<int>(j)); }
  sh.add(non_user ? REPEAT : CONFIRM, "SH-REG-W", "change a Windows registry setting");
  static const Regex& sens = Regex::get(REG_SENS_RX, py::RE_I);
  if (sens.search(text)) sh.add(REPEAT, "SH-REG-SENS", "change a Windows startup or security registry setting");
}

DelGroup delete_targets(Shell& sh, const Seg& seg, size_t i, const std::vector<size_t>& targets) {
  std::vector<std::string> raws;
  for (size_t j : targets) raws.push_back(seg.toks[j].text);
  for (const auto& [j, t] : args_of(seg, i)) { (void)j; if (auto fv = flag_value(t)) raws.push_back(*fv); }
  if (raws.empty()) return {DelCand{{std::nullopt, std::nullopt}}};
  DelGroup out;
  for (const auto& raw : raws) {
    DelCand cands;
    for (const NormPath& c : norm_paths(raw, sh.ctx, &sh.cwds)) cands.emplace_back(c.path, c.wild);
    if (cands.empty()) cands.emplace_back(std::nullopt, std::nullopt);
    out.push_back(cands);
  }
  return out;
}

void h_delete(Shell& sh, Seg& seg, size_t i, const std::string& c) {
  if (c == "clear-recyclebin") { sh.add(REPEAT, "SH-DEL-MASS", "empty the recycle bin"); return; }
  std::vector<size_t> targets = targets_of(seg, i, c);
  for (size_t j : targets) if (is_registry(seg.toks[j].text)) { registry_write(sh, seg, i); return; }
  for (size_t j : targets) seg.handled.insert(static_cast<int>(j));
  bool recursive = has(seg, i, RECURSE_RX), force = has(seg, i, FORCE_RX);
  bool indirect = targets.empty();
  for (size_t j : targets) if (py::starts_with(seg.toks[j].text, "$")) indirect = true;
  static const Regex& wild = Regex::get(R"([*?\[])");
  bool wildcard = false;
  for (size_t j : targets) if (wild.search(seg.toks[j].text)) wildcard = true;
  std::optional<std::string> first;
  if (!targets.empty() && !indirect) first = speak_path(sh.classify(seg.toks[targets[0]].text, "delete").shown, sh.ctx);
  std::string unseen = "delete files I can't see listed";
  if (sh.ctx.extra_delete_shapes)  // C++ only: name the variable path instead of "files I can't see listed"
    for (size_t j : targets)
      if (py::starts_with(seg.toks[j].text, "$")) { unseen = "delete files at a path I can't check, " + seg.toks[j].text; break; }
  sh.info.del.push_back(delete_targets(sh, seg, i, targets));
  if (recursive || indirect || wildcard || targets.size() > 3) {
    sh.add(REPEAT, "SH-DEL-MASS", first ? "delete " + *first + " and everything inside it" : unseen, "", "", std::nullopt, "rm");
  }
  sh.add(CONFIRM, "SH-DEL", "delete " + (first ? *first : std::string("files")) + (force ? ", including hidden or read-only files" : ""), "", "", std::nullopt, "rm");
  for (size_t j : targets) {
    if (py::starts_with(seg.toks[j].text, "$")) continue;
    Result res = sh.classify(seg.toks[j].text, "delete");
    if ((res.cls != "P-HOME" && res.cls != "P-OTHER") || res.tier > CONFIRM) {
      auto it = CLASS_TEXT.find(res.cls);
      sh.add(res.tier, "SH-DEL-PATH", it != CLASS_TEXT.end() ? it->second : "delete " + speak_path(res.shown, sh.ctx), res.cls, "delete", res.shown);
    }
  }
}

void h_write(Shell& sh, Seg& seg, size_t i, const std::string& c) {
  auto args = args_of(seg, i);
  if (c == "sc" && !args.empty() && in(v::kScSubs, args[0].second)) return;
  if (c == "robocopy" && has(seg, i, R"(/(?:mir|purge|move))")) sh.add(REPEAT, "SH-DEL-MASS", "mirror or move files, which can delete the destination");
  std::vector<size_t> targets = targets_of(seg, i, c);
  bool any_reg = false;
  for (size_t j : targets) if (is_registry(seg.toks[j].text)) any_reg = true;
  if (any_reg && (c == "new-item" || c == "ni" || c == "set-item" || c == "si")) { registry_write(sh, seg, i); return; }
  for (size_t j : targets) seg.handled.insert(static_cast<int>(j));
  std::vector<size_t> usable;
  for (size_t j : targets) if (!py::starts_with(seg.toks[j].text, "$")) usable.push_back(j);
  if (targets.empty() || usable.size() != targets.size()) sh.add(CONFIRM, "SH-WRITE", "write to a location I can't see");
  for (size_t j : usable) {
    Result res = sh.classify(seg.toks[j].text, "write");
    std::string text;
    if (res.cls != "P-HOME" && res.cls != "P-OTHER") { auto it = CLASS_TEXT.find(res.cls); if (it != CLASS_TEXT.end()) text = it->second; }
    else text = "write " + speak_path(res.shown, sh.ctx);
    sh.add(std::max(res.tier, CONFIRM), "SH-WRITE", text.empty() ? "write a file" : text, res.cls, "write", res.shown);
  }
  if (in(v::kCopyEnum, c)) {
    std::vector<size_t> sources;
    if (targets.size() == 1 || in(v::kArchivers, c)) sources = targets;
    else if (!targets.empty()) sources.assign(targets.begin(), targets.end() - 1);
    for (size_t j : sources) {
      Result read = sh.classify(seg.toks[j].text, "read");
      if (read.tier >= DENY) sh.path_hit(read, "read");
    }
  }
}

void h_mkdir(Shell& sh, Seg& seg, size_t i, const std::string& c) {
  std::vector<size_t> targets = targets_of(seg, i, c);
  for (size_t j : targets) seg.handled.insert(static_cast<int>(j));
  for (size_t j : targets) {
    Result res = sh.classify(seg.toks[j].text, "mkdir");
    if (res.tier > ALLOW) {
      auto it = CLASS_TEXT.find(res.cls);
      sh.add(res.tier, "SH-WRITE", it != CLASS_TEXT.end() ? it->second : "create the folder " + speak_path(res.shown, sh.ctx), res.cls, "write", res.shown);
    }
  }
}

void h_kill(Shell& sh, Seg& seg, size_t i, const std::string& c) {
  std::vector<std::string> args = arg_texts(seg, i);
  std::set<std::string> stems;
  static const Regex& exe = Regex::get(R"(\.exe$)");
  for (const auto& a : args) if (!is_flag(a, c)) stems.insert(exe.sub(py::strip_chars(a, "\"'"), ""));
  bool id_arg = false;
  for (size_t k = 0; k < args.size(); ++k)
    if ((args[k] == "-id" || args[k] == "/pid") && k + 1 < args.size() && (args[k + 1] == "0" || args[k + 1] == "4")) id_arg = true;
  bool risky = std::find(args.begin(), args.end(), "*") != args.end() || std::any_of(args.begin(), args.end(), [](const std::string& a) { return a == "/t" || a == "/fi"; }) ||
               id_arg || std::any_of(stems.begin(), stems.end(), [](const std::string& s) { return in(v::kSensitiveProcs, s); });
  sh.add(risky ? REPEAT : CONFIRM, "SH-KILL", risky ? "stop a Windows system process" : "stop a running program");
  for (const auto& [j, t] : args_of(seg, i)) { (void)t; seg.handled.insert(static_cast<int>(j)); }
}

void h_reg(Shell& sh, Seg& seg, size_t i, const std::string& c) {
  std::vector<std::string> args = arg_texts(seg, i);
  if (c == "reg") {
    std::string sub = args.empty() ? "" : args[0];
    if (sub == "query") return;
    if (sub == "save" || sub == "export") { sh.add(CONFIRM, "SH-REG-W", "export part of the Windows registry to a file"); return; }
    static const StrSet writes = {"add", "delete", "import", "copy", "restore", "load", "unload"};
    if (writes.count(sub)) { registry_write(sh, seg, i); return; }
    sh.add(CONFIRM, "SH-UNKNOWN", "run the command: " + shorten(seg.text));
    return;
  }
  if (c == "regedit" || c == "regini") { sh.reg_write = true; sh.add(REPEAT, "SH-REG-W", "change the Windows registry"); return; }
  bool any = false;
  for (const auto& t : args) if (is_registry(t)) any = true;
  if (any) registry_write(sh, seg, i);
  else h_write(sh, seg, i, "set-content");
}

bool path_like_local(const std::string& tok) {
  static const Regex& rx = Regex::get(R"(^(?:[a-z]:|\\|\.|~|\$))");
  return rx.match(tok).has_value();
}

void h_dl(Shell& sh, Seg& seg, size_t i, const std::string& c) {
  sh.has_dl = true;
  std::vector<std::string> args = arg_texts(seg, i);
  for (const auto& [j, t] : args_of(seg, i)) { (void)t; seg.handled.insert(static_cast<int>(j)); }
  static const Regex& remote_rx = Regex::get(R"(@|:(?!\\))");
  static const Regex& drive_sep = Regex::get(R"(^[a-z]:[\\/])");
  static const Regex& drive_bs = Regex::get(R"(^[a-z]:\\)");
  if (c == "scp" || c == "sftp" || c == "ftp" || c == "rsync") {
    for (const auto& a : args)
      if (!is_flag(a, c) && (!remote_rx.search(a) || drive_sep.match(a))) sh.classify_tok(a, "read", "read");
    bool remote = false;
    for (const auto& a : args) if (!is_flag(a, c) && remote_rx.search(a) && !drive_bs.match(a)) remote = true;
    bool local_first = !args.empty() && !remote_rx.search(args[0]);
    sh.add((remote && local_first && (c == "scp" || c == "rsync")) ? REPEAT : CONFIRM, "SH-UPLOAD", "copy files to another computer");
    return;
  }
  static const Regex& scheme = Regex::get(R"(^[a-z][a-z0-9+.-]*://)");
  std::optional<std::string> url;
  for (const auto& a : args) if (scheme.match(a)) { url = a; break; }
  for (const auto& a : args) if (py::starts_with(a, "file:")) sh.path_hit(sh.classify(a, "read"), "read");
  if (!url) for (const auto& a : args) if (!is_flag(a, c) && !path_like_local(a)) { url = "http://" + a; break; }
  std::set<std::string> flags_set(args.begin(), args.end());
  for (size_t k = 0; k < args.size(); ++k) {
    const std::string& a = args[k];
    if (py::starts_with(a, "@") || a.find("=@") != std::string::npos) sh.classify_tok(a, "read", "read");
    else if ((a == "-infile" || a == "-t" || a == "--upload-file") && k + 1 < args.size()) sh.classify_tok(args[k + 1], "read", "read");
  }
  bool uploads = flags_set.count("-infile") || flags_set.count("-t") || flags_set.count("--upload-file") || flags_set.count("--form") || c == "uploadfile";
  for (size_t k = 0; k < args.size() && !uploads; ++k) {
    static const StrSet data_flags = {"-f", "-d", "--data", "--data-binary", "--data-raw", "--data-urlencode"};
    if (data_flags.count(args[k]) && k + 1 < args.size() && py::starts_with(args[k + 1], "@")) uploads = true;
  }
  if (uploads) sh.add(REPEAT, "SH-UPLOAD", "upload a file from this computer");
  bool method_post = false;
  for (size_t k = 0; k < args.size(); ++k) {
    static const StrSet methods = {"post", "put", "patch", "delete"};
    if ((args[k] == "-method" || args[k] == "-x" || args[k] == "--request") && k + 1 < args.size() && methods.count(args[k + 1])) method_post = true;
  }
  static const StrSet post_flags = {"-d", "--data", "--data-raw", "--data-binary", "--data-urlencode", "-body"};
  bool post_flag = false;
  for (const auto& f : post_flags) if (flags_set.count(f)) post_flag = true;
  if (method_post || post_flag) sh.add(CONFIRM, "SH-POST", "send data to a web server");
  std::vector<size_t> out_idx;
  for (size_t k = 0; k < args.size(); ++k)
    if ((args[k] == "-o" || args[k] == "-outfile" || args[k] == "--output" || args[k] == "-out") && k + 1 < args.size()) out_idx.push_back(k);
  if (c == "downloadfile" || !out_idx.empty()) {
    sh.add(CONFIRM, "SH-DL", "download a file");
    for (size_t k : out_idx) {
      Result res = sh.classify(args[k + 1], "write");
      auto it = CLASS_TEXT.find(res.cls);
      sh.add(res.tier, "SH-DL", it != CLASS_TEXT.end() ? it->second : "save a download to " + speak_path(res.shown, sh.ctx), res.cls, "write", res.shown);
    }
  }
  if (url) { for (const Hit& hit : url_hits(*url)) sh.add(hit.tier, "SH-DL", hit.summary); }
  else sh.add(CONFIRM, "SH-DL", "download from an address I can't see");
}

void h_start(Shell& sh, Seg& seg, size_t i, const std::string& c) {
  std::vector<std::string> args = arg_texts(seg, i);
  std::vector<size_t> targets = targets_of(seg, i, c, v::kStartValueFlags);
  static const Regex& scheme = Regex::get(R"(^[a-z][a-z0-9+.-]*://)");
  if (c == "explorer") {
    bool url = false;
    for (size_t j : targets) if (scheme.match(seg.toks[j].text)) url = true;
    if (!url) return;
  }
  if (targets.empty()) { sh.add(CONFIRM, "SH-START", "start a program"); return; }
  std::string target = seg.toks[targets[0]].text;
  seg.handled.insert(static_cast<int>(targets[0]));
  sh.exec_seen = true;
  if (has(seg, i, R"(-argumentlist|-args)")) { sh.add(CONFIRM, "SH-START", "start " + shorten(target, 40) + " with extra arguments"); return; }
  static const Regex& safe = Regex::get(R"(^(?:ms-settings|spotify|mailto|ms-windows-store|calculator):)");
  if (safe.match(target)) return;
  static const Regex& http = Regex::get(R"(^https?://)");
  if (http.match(target)) { for (const Hit& hit : url_hits(target)) sh.add(hit.tier, "SH-START", hit.summary); return; }
  static const Regex& other_scheme = Regex::get(R"(^[a-z][a-z0-9+.-]+:)");
  static const Regex& drive = Regex::get(R"(^[a-z]:[\\/])");
  if (other_scheme.match(target) && !drive.match(target)) { sh.add(CONFIRM, "SH-START", "open a " + py::split(target, ":")[0] + " link"); return; }
  static const Regex& bare = Regex::get(R"([\w -]+(?:\.exe)?)");
  if (bare.fullmatch(target)) return;
  Result res = sh.classify(target, "read");
  if (res.tier >= DENY) { sh.path_hit(res, "open"); return; }
  const Roots& r = sh.r;
  std::vector<std::string> ok_dirs = {r.windir, r.pf, r.pf86, r.localappdata + R"(\microsoft\windowsapps)", r.localappdata + R"(\programs)"};
  if (res.shown) for (const auto& d : ok_dirs) if (under(*res.shown, d)) return;
  if (res.shown && is_download_dir(*res.shown, r)) { sh.add(REPEAT, "SH-EXEC-DL", "run a file from your Downloads or Temp folder"); return; }
  sh.add(CONFIRM, "SH-START", "open " + speak_path(res.shown, sh.ctx));
}

void h_interp(Shell& sh, Seg& seg, size_t i, const std::string& c) {
  std::vector<std::string> args = arg_texts(seg, i);
  if ((c == "python" || c == "python3" || c == "py") && !args.empty() && (args[0] == "--version" || args[0] == "-v" || args[0] == "-V") && args.size() == 1) return;
  static const StrSet inline_flags = {"-c", "-e", "--eval", "-command", "-encodedcommand", "/c", "/k"};
  for (const auto& a : args) if (inline_flags.count(a)) sh.interp_inline = true;
  sh.exec_seen = true;
  sh.add(CONFIRM, "SH-EXEC-SCRIPT", "run a script or command in another interpreter");
  for (const auto& [j, text] : args_of(seg, i)) {
    (void)j;
    if (!is_flag(text, c) && path_like(text)) {
      Result res = sh.classify(text, "read");
      if (res.shown && is_download_dir(*res.shown, sh.r)) sh.add(REPEAT, "SH-EXEC-DL", "run a file from your Downloads or Temp folder");
    }
  }
}

void h_execdyn(Shell& sh, Seg&, size_t, const std::string&) { sh.exec_seen = true; }

void h_lolbin(Shell& sh, Seg& seg, size_t i, const std::string& c) {
  static const Regex& sleep_rx = Regex::get(R"(^rundll32(?:\.exe)?\s+powrprof(?:\.dll)?,\s*setsuspendstate(?:\s+[01]\s*,\s*[01]\s*,\s*[01])?\s*$)", py::RE_I);
  if (c == "rundll32" && sleep_rx.match(py::strip(seg.text))) {
    if (!seg.mask) sh.add(CONFIRM, "SH-POWER", "put the computer to sleep");
    seg.mask = true;
    for (size_t k = 0; k < seg.toks.size(); ++k) seg.handled.insert(static_cast<int>(k));
    return;
  }
  if (c == "rundll32") {
    for (size_t k = i + 1; k < seg.toks.size(); ++k)
      if (py::starts_with(seg.toks[k].text, "user32.dll,lockworkstation")) {
        for (size_t m = 0; m < seg.toks.size(); ++m) seg.handled.insert(static_cast<int>(m));
        return;
      }
  }
  sh.exec_seen = true;
}

void h_task(Shell& sh, Seg& seg, size_t i, const std::string& c) {
  std::vector<std::string> args = arg_texts(seg, i);
  if (c == "schtasks") {
    if (!args.empty() && args[0] == "/query") return;
    sh.add((!args.empty() && args[0] == "/run") ? CONFIRM : REPEAT, "SH-TASK", "create, change or run a scheduled task");
  } else if (c == "at") {
    if (i == 0 || seg.cmd_or_empty() == "at") sh.add(REPEAT, "SH-TASK", "schedule a task");
  } else {
    sh.add(REPEAT, "SH-TASK", "create or change a scheduled task");
  }
}

void h_net(Shell& sh, Seg& seg, size_t i, const std::string&) {
  if (i != 0 && seg.cmd_or_empty() != "net") return;
  std::vector<std::string> args = arg_texts(seg, i);
  if (!args.empty() && (args[0] == "start" || args[0] == "stop" || args[0] == "pause")) return;
  sh.add(CONFIRM, "SH-UNKNOWN", "run the command: " + shorten(seg.text));
}

std::pair<int, std::string> git_tier(const std::string& sub, const std::vector<std::string>& low, const std::vector<std::string>& flags) {
  auto has_any = [&](std::initializer_list<const char*> xs) {
    for (const auto& f : low) for (const char* x : xs) if (f == x) return true;
    return false;
  };
  auto first_is = [&](const char* w) { return !low.empty() && low[0] == w; };
  if (sub == "push") {
    bool force = false;
    for (const auto& f : low) if (f == "-f" || f == "-d" || f == "--mirror" || f == "--delete" || py::starts_with(f, "--force")) force = true;
    for (const auto& a : low) if (!py::starts_with(a, "-") && (py::starts_with(a, "+") || py::starts_with(a, ":"))) force = true;
    return force ? std::pair<int, std::string>{REPEAT, "force-push or delete on a git remote"} : std::pair<int, std::string>{CONFIRM, "push to a git remote"};
  }
  if (sub == "reset" && has_any({"--hard", "--merge", "--keep"})) return {REPEAT, "reset git history and discard changes"};
  static const Regex& clean_f = Regex::get(R"(-[a-z]*f[a-z]*)");
  if (sub == "clean") { for (const auto& f : low) if (clean_f.fullmatch(f) || f == "--force") return {REPEAT, "delete untracked files with git clean"}; }
  if (sub == "checkout" && (has_any({"-f", "--force", "--"}) || has_any({"."}))) return {REPEAT, "discard changes with git checkout"};
  if (sub == "restore") {
    bool staged_only = !low.empty() && has_any({"--staged"});
    if (staged_only) for (const auto& f : low) if (!(f == "--staged" || !py::starts_with(f, "-"))) staged_only = false;
    if (!staged_only) return {REPEAT, "discard changes with git restore"};
  }
  if (sub == "stash" && first_is("clear")) return {REPEAT, "delete all git stashes"};
  bool prune = false;
  for (const auto& f : low) if (py::starts_with(f, "--prune")) prune = true;
  if (sub == "filter-branch" || sub == "filter-repo" || (sub == "reflog" && first_is("expire")) || (sub == "gc" && prune) || (sub == "update-ref" && has_any({"-d"})))
    return {REPEAT, "rewrite or permanently prune git history"};
  if (sub == "config") {
    std::string joined = py::join(low, " ");
    static const Regex& dangerous = Regex::get(R"(core\.(?:hookspath|sshcommand|fsmonitor|editor)|credential\.helper|alias\.\S+)");
    if (dangerous.search(joined)) return {REPEAT, "change a git setting that can run programs"};
    return {CONFIRM, "change git configuration"};
  }
  if (sub == "branch") {
    bool del = false;
    for (const auto& f : flags) if (f == "-D" || f == "-d") del = true;
    for (const auto& f : low) if (f == "-D" || f == "-d") del = true;
    if (del) return {CONFIRM, "delete a git branch"};
  }
  if (sub == "stash" && first_is("drop")) return {CONFIRM, "drop a git stash"};
  if (sub == "rebase" || sub == "merge" || sub == "pull" || sub == "clone") return {CONFIRM, "run git " + sub};
  static const StrSet safe = {"status", "log", "diff", "show", "rev-parse", "describe", "blame", "shortlog", "ls-files", "fetch", "add", "commit", "switch"};
  if (safe.count(sub)) return {ALLOW, ""};
  if (sub == "branch") { bool pos = false; for (const auto& a : low) if (!py::starts_with(a, "-")) pos = true; if (!pos) return {ALLOW, ""}; }
  if (sub == "remote" && (low.empty() || (low.size() == 1 && low[0] == "-v"))) return {ALLOW, ""};
  if (sub == "tag" && (low.empty() || low[0] == "-l" || low[0] == "--list")) return {ALLOW, ""};
  if (sub == "stash" && (low.empty() || low[0] == "push")) return {ALLOW, ""};
  return {CONFIRM, py::strip("run git " + sub)};
}

void h_git(Shell& sh, Seg& seg, size_t i, const std::string&) {
  if (i != 0 && seg.cmd_or_empty() != "git") return;
  std::vector<std::string> texts;
  for (size_t k = i + 1; k < seg.toks.size(); ++k) texts.push_back(seg.toks[k].text);
  std::vector<std::string> rest;
  int skip = 0;
  for (const auto& t : texts) {
    if (skip) { --skip; continue; }
    if (t == "-C" || t == "-c") skip = 1; else rest.push_back(t);
  }
  std::vector<std::string> flags, pos;
  for (const auto& t : rest) (py::starts_with(t, "-") ? flags : pos).push_back(t);
  std::string sub = pos.empty() ? "" : pos[0];
  auto it = std::find(rest.begin(), rest.end(), sub);
  std::vector<std::string> after;
  if (!sub.empty() && it != rest.end()) after.assign(it + 1, rest.end());
  sh.info.git.emplace_back(sub, after);
  auto [tier, why] = git_tier(sub, after, flags);
  if (tier) sh.add(tier, "SH-GIT", why);
}

void h_gh(Shell& sh, Seg& seg, size_t i, const std::string&) {
  if (i != 0 && seg.cmd_or_empty() != "gh") return;
  std::vector<std::string> texts;
  for (size_t k = i + 1; k < seg.toks.size(); ++k) texts.push_back(seg.toks[k].text);
  std::string joined = py::join(texts, " ");
  sh.info.gh.push_back(texts);
  static const Regex& auth = Regex::get(R"(\bauth\s+token\b)");
  static const Regex& del = Regex::get(R"(\b(?:repo|release)\s+delete\b)");
  static const Regex& api_del = Regex::get(R"((?:-x|--method)[\s=]+delete)");
  static const Regex& change = Regex::get(R"(\b(?:create|edit|merge|close|comment|review|delete)\b)");
  bool api = !texts.empty() && texts[0] == "api";
  if (auth.search(joined)) sh.add(DENY, "SH-CRED", "print a saved GitHub token");
  else if (del.search(joined) || (api && api_del.search(joined))) sh.add(REPEAT, "SH-GH", "delete something on GitHub");
  else if (api || change.search(joined)) sh.add(CONFIRM, "SH-GH", "change something on GitHub");
  else if (std::any_of(texts.begin(), texts.end(), [](const std::string& t) { return t == "list" || t == "view" || t == "status" || t == "checks" || t == "diff"; })) return;
  else sh.add(CONFIRM, "SH-GH", "run a GitHub command");
}

void h_pkgcmd(Shell& sh, Seg& seg, size_t i, const std::string& c) {
  if (i != 0 && seg.cmd_or_empty() != c) return;
  std::vector<std::string> args = arg_texts(seg, i);
  std::vector<std::string> ok;
  if (c == "winget") ok = {"list", "search", "show"};
  else if (c == "pip" || c == "pip3") ok = {"list", "show", "freeze"};
  if (!args.empty() && std::find(ok.begin(), ok.end(), args[0]) != ok.end()) return;
  if (!args.empty() && (args[0] == "install" || args[0] == "uninstall" || args[0] == "upgrade" || args[0] == "import")) return;
  sh.add(CONFIRM, "SH-UNKNOWN", "run the command: " + shorten(seg.text));
}

}  // namespace

Handler find_handler(const std::string& w) {
  static const std::map<std::string, Handler> table = [] {
    std::map<std::string, Handler> m;
    for (const auto& c : v::kDelete) m[c] = h_delete;
    for (const auto& c : v::kWrite) m[c] = h_write;
    for (const auto& c : v::kMkdir) m[c] = h_mkdir;
    for (const auto& c : v::kKill) m[c] = h_kill;
    for (const auto& c : v::kReg) m[c] = h_reg;
    for (const auto& c : v::kDl) m[c] = h_dl;
    for (const auto& c : v::kStart) m[c] = h_start;
    for (const auto& c : v::kInterp) m[c] = h_interp;
    for (const auto& c : v::kExecdyn) m[c] = h_execdyn;
    for (const auto& c : v::kLolbin) m[c] = h_lolbin;
    for (const auto& c : v::kTaskcmd) m[c] = h_task;
    m["net"] = h_net;
    m["git"] = h_git;
    m["gh"] = h_gh;
    for (const char* c : {"winget", "pip", "pip3"}) m[c] = h_pkgcmd;
    return m;
  }();
  auto it = table.find(w);
  return it == table.end() ? nullptr : it->second;
}

}  // namespace max::gate
