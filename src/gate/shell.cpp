// maxgate: the shell classifier core (riskgate.py class _Shell and _shell_hits).  Same method names and order of checks.
#include "gate/shell.hpp"

#include <algorithm>

namespace max::gate {

using py::Regex;
namespace v = vocab;

namespace {
bool in(const StrSet& s, const std::string& w) { return s.count(w) != 0; }
}  // namespace

std::vector<std::string> joined_texts(const std::vector<Tok>& toks) {
  std::vector<std::string> out;
  std::optional<int> skip;
  for (const Tok& t : toks) {
    if (skip && t.gid == *skip && t.quoted && !t.whole) continue;
    skip = t.whole ? std::optional<int>(t.gid) : std::nullopt;
    out.push_back(t.whole ? *t.whole : t.text);
  }
  return out;
}

size_t cmd_index(const Seg& seg) {
  size_t k = 0;
  while (k + 1 < seg.toks.size() && (seg.toks[k].text == "." || seg.toks[k].text == "&")) ++k;
  return k;
}

Shell::Shell(const PolicyContext& c, const Roots& roots, const Json* f, std::string danger_text)
    : ctx(c), r(roots), facts(f), danger(std::move(danger_text)), cwds{c.cwd} {}

void Shell::add(int tier, const std::string& rule, const std::string& summary, const std::string& cls, const std::string& mode,
                const std::optional<std::string>& path, const std::string& tag) {
  Hit h;
  h.tier = tier; h.rule = rule; h.summary = summary; h.seg = cur; h.cls = cls; h.mode = mode; h.path = path; h.tag = tag;
  hits.push_back(std::move(h));
}

Result Shell::classify(const std::string& raw, const std::string& mode) {
  Result res = classify_raw(raw, mode, ctx, r, &cwds, facts, true, false, &seen, cross, !listing);
  if (unknown_cwd && res.tier < CONFIRM && is_relative(raw)) {
    Result out;
    out.tier = CONFIRM; out.cls = res.cls; out.shown = res.shown; out.rules = {res.cls, "P-UNRES"};
    return out;
  }
  return res;
}

void Shell::path_hit(const Result& res, const std::string& verb, const char* /*rule*/) {
  bool extra_rule = false;
  for (const auto& rl : res.rules) if (rl != res.cls) extra_rule = true;
  if (res.tier <= ALLOW && !extra_rule) return;
  auto it = CLASS_TEXT.find(res.cls);
  bool home_other = res.cls == "P-HOME" || res.cls == "P-OTHER";
  std::string what = (home_other || it == CLASS_TEXT.end()) ? verb + " " + speak_path(res.shown, ctx) : it->second;
  add(res.tier, res.rules.size() > 1 ? res.rules.back() : res.cls, what, res.cls, (verb == "read" || verb == "open") ? "read" : "write", res.shown);
}

void Shell::classify_tok(const std::string& raw, const std::string& mode, const std::string& verb) {
  for (const std::string& piece : pieces(raw)) if (path_like(piece)) path_hit(classify(piece, mode), verb);
}

// ---------------------------------------------------------------- driver
static bool has_reader(const std::vector<Seg>& segs, const std::string& text) {
  static const Regex& rx = Regex::get(R"(\[(?:system\.)?io\.(?:file|streamreader)\]|new-object\s+(?:system\.)?io\.streamreader|-infile\b)");
  if (rx.search(text)) return true;
  for (const Seg& seg : segs) {
    if (seg.data) continue;
    for (const Tok& t : seg.toks) if (in(v::kReaders, canon(t.text))) return true;
  }
  return false;
}

std::vector<Hit> Shell::run(const std::string& text0) {
  std::string text = text0;
  if (py::len(text) > 8000 || !quotes_balanced(text)) add(CONFIRM, "SH-LIMIT", "run a very long or oddly quoted command");
  static const Regex& redir = Regex::get(R"(>&\d)");
  text = py::replace(redir.sub(text, " "), "&>", ">");
  std::vector<Seg> segs = segments(text);
  if (segs.size() > 64) add(CONFIRM, "SH-LIMIT", "run a command with many steps");
  readers = has_reader(segs, text);
  std::string masked = scan_segments(segs);
  enum_pipelines(segs);
  scan_text(masked);
  redirections(text);
  return hits;
}

bool Shell::is_own(const std::string& body, const std::string& sep) {
  if (sep == "&") return true;
  std::u32string u = py::decode(body);
  char32_t first = u[0];
  if (first == U'"' || first == U'\'' || first == U'$' || first == U'-' || py::isdigit_cp(first)) return false;
  return !(first == U'.' && u.size() > 1 && py::isalpha_cp(u[1]));
}

std::optional<std::string> Shell::command_word(const std::vector<Tok>& toks, bool strip_assign) {
  std::vector<std::string> items;
  for (const Tok& t : toks) items.push_back(t.text);
  while (!items.empty() && (items[0] == "." || items[0] == "&")) items.erase(items.begin());
  if (strip_assign) {
    if (!items.empty() && py::starts_with(items[0], "$")) {
      std::string head = items[0];
      size_t eq = head.find('=');
      if (eq != std::string::npos && eq + 1 < head.size()) {
        std::vector<std::string> n2 = {head.substr(eq + 1)};
        n2.insert(n2.end(), items.begin() + 1, items.end());
        items = n2;
      } else {
        std::vector<std::string> n2;
        for (size_t k = 1; k < items.size(); ++k) if (items[k] != "=") n2.push_back(items[k]);
        items = n2;
      }
    } else {
      return std::nullopt;
    }
  }
  if (items.empty()) return std::nullopt;
  return canon(items[0]);
}

std::vector<Seg> Shell::segments(const std::string& text) {
  static const Regex& split_rx = Regex::get(R"((\r?\n|;|&&|\|\||\||&|\$\(|[(){}]|`))");
  std::vector<std::string> pieces_ = split_rx.split(text);
  std::vector<Seg> segs;
  std::string sep, raw_sep;
  std::optional<std::string> last_cmd;
  for (size_t i = 0; i < pieces_.size(); ++i) {
    if (i % 2 == 1) { sep = pieces_[i]; raw_sep += pieces_[i]; continue; }
    std::string body = py::strip(pieces_[i]);
    if (body.empty()) continue;
    std::vector<Tok> toks = drop_commit_message(tokenize(body));
    bool own = is_own(body, sep);
    std::optional<std::string> cmd = own ? command_word(toks) : last_cmd;
    if (!cmd && !own) {
      cmd = command_word(toks, true);
      own = cmd.has_value();
    }
    if (cmd && own) last_cmd = cmd;
    Seg seg;
    seg.text = body; seg.sep = sep; seg.own = own; seg.cmd = cmd; seg.toks = toks; seg.raw_sep = raw_sep;
    seg.next_sep = i + 1 < pieces_.size() ? pieces_[i + 1] : "";
    seg.data = cmd && in(v::kData, *cmd);
    segs.push_back(std::move(seg));
    sep.clear();
    raw_sep.clear();
  }
  tail = raw_sep;
  for (const Seg& seg : segs) note_cd(seg);
  return segs;
}

void Shell::note_cd(const Seg& seg) {
  for (size_t i = 0; i < seg.toks.size(); ++i) {
    std::string word = canon(seg.toks[i].text);
    if (!in(v::kCd, word)) continue;
    bool first = seg.own && i == cmd_index(seg);
    if (first || (i > 0 && in(v::kShellCFlags, seg.toks[i - 1].text))) apply_cd(seg, i, word);
  }
}

void Shell::apply_cd(const Seg& seg, size_t i, const std::string& word) {
  if (word == "popd" || word == "pop-location") { unknown_cwd = true; return; }
  std::vector<std::string> args = joined_texts(std::vector<Tok>(seg.toks.begin() + static_cast<std::ptrdiff_t>(i) + 1, seg.toks.end()));
  std::vector<std::string> targets;
  for (const auto& a : args) if (!is_flag(a)) targets.push_back(a);
  for (const auto& a : args) if (is_flag(a)) if (auto fv = flag_value(a)) targets.push_back(*fv);
  if (targets.empty()) {
    unknown_cwd = unknown_cwd || seg.next_sep == "(" || seg.next_sep == "$(";
    return;
  }
  if (targets[0] == "-") { unknown_cwd = true; return; }
  for (const NormPath& cand : norm_paths(targets[0], ctx, &cwds)) {
    if (!cand.path || cand.flags.count("WILDCARD")) unknown_cwd = true;
    if (cand.path && std::find(cwds.begin(), cwds.end(), *cand.path) == cwds.end()) cwds.push_back(*cand.path);
  }
}

// ---------------------------------------------------------------- per segment
static bool seg_recurses(const Seg& seg) {
  if (in(v::kAlwaysRecursive, seg.cmd_or_empty())) return true;
  for (size_t k = 1; k < seg.toks.size(); ++k) {
    const std::string& t = seg.toks[k].text;
    if (Regex::get(RECURSE_RX).fullmatch(t) || Regex::get(DEPTH_RX).fullmatch(t)) return true;
  }
  return false;
}

static bool is_exec_name(const std::string& t) {
  static const Regex& rx = Regex::get(R"(\.(?:exe|msi|ps1|bat|cmd|vbs|scr)$)");
  return rx.search(t).has_value();
}

std::string Shell::scan_segments(std::vector<Seg>& segs) {
  std::string masked;
  for (size_t index = 0; index < segs.size(); ++index) {
    Seg& seg = segs[index];
    cur = static_cast<int>(index);
    cross = seg_recurses(seg);
    listing = in(v::kListing, seg.cmd_or_empty()) && !readers && !cross;
    extra_paths(seg);
    if (ctx.deny_data_reach)  // C++ only: `$d\vault.key` after a variable is never allowed
      for (const Tok& tok : seg.toks)
        if (var_path_names_vault(tok.text) || (tok.whole && var_path_names_vault(*tok.whole))) {
          add(DENY, "P-VAULT", "touch Max's encrypted memory files", "P-VAULT", "read", tok.text);
          break;
        }
    if (seg.data) {
      masked += seg.raw_sep + std::string(py::len(seg.text), ' ');
      data_paths(seg);
      continue;
    }
    if (seg.own && !seg.toks.empty() && is_exec_name(seg.toks[0].text)) exec_seen = true;
    if (seg.own && !seg.toks.empty() && path_like(seg.toks[0].text) && !is_flag(seg.toks[0].text) && seg.toks[0].text != "%" && seg.toks[0].text != "?") {
      Result first = classify(seg.toks[0].text, "read");
      if (first.shown && is_download_dir(*first.shown, r)) add(REPEAT, "SH-EXEC-DL", "run a file from your Downloads or Temp folder");
    }
    scan_tokens(seg);
    cd_target(seg);
    indirect_read(seg);
    if (seg.own) floor_(seg);
    generic_paths(seg);
    if (seg.sep == "|" && seg.own && (in(v::kInterp, seg.cmd_or_empty()) || in(v::kExecdyn, seg.cmd_or_empty())))
      add(REPEAT, "SH-PIPE-EXEC", "pipe text straight into a shell or interpreter");
    masked += seg.raw_sep + (seg.mask ? std::string(py::len(seg.text), ' ') : seg.text);
  }
  cur = -1;
  cross = listing = false;
  return masked + tail;
}

void Shell::enum_pipelines(std::vector<Seg>& segs) {
  bool readers_ = readers;
  for (size_t index = 0; index < segs.size(); ++index) {
    Seg& seg = segs[index];
    if (seg.data && !in(v::kDataReaders, seg.cmd_or_empty())) continue;
    for (size_t i = 0; i < seg.toks.size(); ++i) {
      std::string word = canon(seg.toks[i].text);
      if (in(v::kEnumCmds, word) || in(v::kCopyEnum, word) || (seg.data && in(v::kDataReaders, word) && i == cmd_index(seg)))
        enum_one(segs, index, i, word, readers_);
    }
  }
  cur = -1;
}

void Shell::enum_one(std::vector<Seg>& segs, size_t index, size_t i, const std::string& word, bool readers_) {
  const Seg& seg = segs[index];
  std::vector<std::string> texts = joined_texts(std::vector<Tok>(seg.toks.begin() + static_cast<std::ptrdiff_t>(i) + 1, seg.toks.end()));
  std::vector<std::string> targets;
  static const Regex& digits = Regex::get(R"(\d+)");
  if (word == "find") {
    for (const auto& t : texts) {
      if (py::starts_with(t, "-") || py::starts_with(t, "(") || py::starts_with(t, "!")) break;
      targets.push_back(t);
    }
  } else {
    for (const auto& t : texts) if (!is_flag(t, word) && !digits.fullmatch(t)) targets.push_back(t);
  }
  for (const auto& t : texts) if (is_flag(t, word)) if (auto fv = flag_value(t)) targets.push_back(*fv);
  auto any_text = [&](const std::function<bool(const std::string&)>& f) { for (const auto& t : texts) if (f(t)) return true; return false; };
  static const Regex& ls_flags = Regex::get(R"(-[a-z]{2,6})");
  static const Regex& rs = Regex::get(R"(/(?:s|e|mir))");
  static const Regex& grep_r = Regex::get(R"(-[a-z]*r[a-z]*|--recursive)");
  static const Regex& findstr_s = Regex::get(R"(/[a-z]*s[a-z]*)");
  bool recursive = in(v::kAlwaysRecursive, word) ||
                   any_text([](const std::string& t) { return Regex::get(RECURSE_RX).fullmatch(t) || Regex::get(DEPTH_RX).fullmatch(t); }) ||
                   (word == "ls" && any_text([&](const std::string& t) { return ls_flags.fullmatch(t) && t.find('r') != std::string::npos; })) ||
                   ((word == "robocopy" || word == "xcopy") && any_text([&](const std::string& t) { return rs.fullmatch(t).has_value(); })) ||
                   word == "rg" ||
                   ((word == "grep" || word == "egrep" || word == "fgrep") && any_text([&](const std::string& t) { return grep_r.fullmatch(t).has_value(); })) ||
                   (word == "findstr" && any_text([&](const std::string& t) { return findstr_s.fullmatch(t).has_value(); })) ||
                   std::any_of(targets.begin(), targets.end(), [](const std::string& t) { return t.find("**") != std::string::npos; });
  if (!recursive) return;
  bool self_reading = in(v::kCopyEnum, word) || in(v::kDataReaders, word);
  if (!(self_reading || readers_ || reader_follows(segs, index))) return;
  std::vector<std::string> paths;
  bool unresolved = unknown_cwd && targets.empty();
  for (const auto& raw : targets) {
    for (const NormPath& cand : norm_paths(raw, ctx, &cwds)) {
      if (cand.path) paths.push_back(*cand.path); else unresolved = true;
    }
  }
  if (targets.empty()) paths = cwds;
  const auto& reps = denied_reps(r);
  cur = static_cast<int>(index);
  bool found = false;
  std::vector<std::string> uniq;
  for (const auto& p : paths) if (std::find(uniq.begin(), uniq.end(), p) == uniq.end()) uniq.push_back(p);
  for (const auto& q : uniq) {
    std::vector<std::string> inside;
    for (const auto& rep : reps) if (under(rep, q)) inside.push_back(rep);
    if (inside.empty()) continue;
    found = true;
    if (under(q, r.max_root)) {
      add(DENY, "P-VAULT", "read Max's encrypted memory files");
    } else if (!under(r.home, q) && std::any_of(inside.begin(), inside.end(), [&](const std::string& rep) { return !under(rep, r.data); })) {
      add(DENY, "P-CRED", CLASS_TEXT.at("P-CRED"));
    } else {
      add(CONFIRM, "SH-ENUM-DATA", "read every file under " + speak_path(q, ctx) + ", including Max's key file");
    }
  }
  if (unresolved && !found) add(CONFIRM, "SH-ENUM-DATA", "read every file under a location I can't see, including Max's key file");
}

bool Shell::reader_follows(const std::vector<Seg>& segs, size_t index) {
  for (size_t k = index + 1; k < segs.size(); ++k) {
    const Seg& later = segs[k];
    if (later.sep == ";" || later.sep == "&&" || later.sep == "||" || later.sep == "&" || later.sep.find('\n') != std::string::npos) return false;
    if (later.sep == "|" && later.own && !in(v::kPipeMeta, later.cmd_or_empty())) return true;
  }
  return false;
}

void Shell::extra_paths(const Seg& seg) {
  std::string cmd = seg.cmd_or_empty();
  if (seg.data && !in(v::kDataReaders, cmd)) return;
  bool allowlisted = in(v::kAllowlist, cmd) || cmd == "git" || cmd == "gh" || in(v::kStart, cmd) || in(v::kDl, cmd);
  std::string mode = allowlisted ? "read" : (in(v::kMkdir, cmd) ? "mkdir" : "write");
  std::string verb = mode == "read" ? "read" : "change";
  for (const Tok& tok : seg.toks) {
    auto value = flag_value(tok.text);
    if (value && !tok.whole) classify_tok(*value, mode, verb);
    if (tok.whole) {
      auto fv = flag_value(*tok.whole);
      std::string whole = (fv && !fv->empty()) ? *fv : *tok.whole;
      classify_tok(whole, mode, verb);
      if (mode != "read" && (in(v::kCopyEnum, cmd) || !in(v::kKnown, cmd) || in(v::kInterp, cmd))) {
        for (const std::string& piece : pieces(whole)) {
          if (!path_like(piece)) continue;
          Result res = classify(piece, "read");
          if (res.tier >= DENY) path_hit(res, "read");
        }
      }
    }
  }
}

void Shell::data_paths(const Seg& seg) {
  bool reads = in(v::kDataReaders, seg.cmd_or_empty());
  static const Regex& bare_drive = Regex::get(R"([a-z]:)");
  for (const Tok& tok : seg.toks) {
    if (is_flag(tok.text) || !path_like(tok.text)) continue;
    if (!tok.quoted || (reads && !bare_drive.fullmatch(tok.text))) classify_tok(tok.text, "read", "read");
  }
}

void Shell::cd_target(const Seg& seg) {
  if (!seg.own || !in(v::kCd, seg.cmd_or_empty())) return;
  std::vector<Tok> rest(seg.toks.begin() + static_cast<std::ptrdiff_t>(cmd_index(seg)) + 1, seg.toks.end());
  for (const std::string& text : joined_texts(rest)) {
    if (!is_flag(text)) {
      bool any = false;
      for (const NormPath& np : norm_paths(text, ctx, &cwds)) if (np.path) any = true;
      if (any) path_hit(classify(text, "read"), "read");
      return;
    }
  }
}

void Shell::indirect_read(const Seg& seg) {
  if (!seg.own || !in(v::kFileReaders, seg.cmd_or_empty())) return;
  static const Regex& plain = Regex::get(R"(^\$(?:env:|home\b))", py::RE_I);
  bool computed = seg.next_sep == "(" || seg.next_sep == "$(";
  for (size_t k = cmd_index(seg) + 1; k < seg.toks.size() && !computed; ++k) {
    const std::string& a = seg.toks[k].text;
    std::string la = py::lower(a);
    if (py::starts_with(a, "$") && !plain.match(a) && la != "$true" && la != "$false" && la != "$null") computed = true;
  }
  if (computed) add(CONFIRM, "SH-INDIRECT-READ", "read a file whose name I can't see");
}

void Shell::generic_paths(Seg& seg) {
  std::string cmd = seg.cmd_or_empty();
  bool allowlisted = in(v::kAllowlist, cmd) || cmd == "git" || cmd == "gh" || in(v::kStart, cmd) || in(v::kDl, cmd);
  std::string mode = allowlisted ? "read" : (in(v::kMkdir, cmd) ? "mkdir" : "write");
  std::string verb = mode == "read" ? "read" : "change";
  static const Regex& stars = Regex::get(R"(\*+)");
  for (size_t i = 0; i < seg.toks.size(); ++i) {
    const Tok& tok = seg.toks[i];
    if (seg.handled.count(static_cast<int>(i)) || is_flag(tok.text, cmd)) continue;
    if (i == 0 && (tok.text == "%" || tok.text == "?")) continue;
    if (stars.fullmatch(tok.text) && in(v::kFileCmds, cmd)) { path_hit(classify(tok.text, mode), verb); continue; }
    classify_tok(tok.text, mode, verb);
    if (mode != "read" && (!in(v::kKnown, cmd) || in(v::kInterp, cmd))) {
      for (const std::string& piece : pieces(tok.text)) {
        if (!path_like(piece)) continue;
        Result res = classify(piece, "read");
        if (res.tier >= DENY) path_hit(res, "read");
      }
    }
  }
}

void Shell::floor_(const Seg& seg) {
  std::string cmd = seg.cmd_or_empty();
  if (in(v::kKnown, cmd) || py::starts_with(cmd, "new-scheduledtask")) return;
  add(CONFIRM, "SH-UNKNOWN", "run the command: " + shorten(seg.text));
}

void Shell::scan_tokens(Seg& seg) {
  for (size_t i = 0; i < seg.toks.size(); ++i) {
    std::string c = canon(seg.toks[i].text);
    Handler handler = find_handler(c);
    if (py::starts_with(c, "new-scheduledtask")) add(REPEAT, "SH-TASK", "create a Windows scheduled task");
    if (!handler) continue;
    handler(*this, seg, i, c);
  }
  std::string cmd = seg.cmd_or_empty();
  if (seg.own && in(v::kAllowlist, cmd)) allowlist_conditions(seg, cmd);
}

void Shell::allowlist_conditions(const Seg& seg, const std::string& cmd) {
  std::vector<std::string> texts;
  for (size_t k = 1; k < seg.toks.size(); ++k) texts.push_back(seg.toks[k].text);
  if (cmd == "ipconfig" && std::any_of(texts.begin(), texts.end(), [](const std::string& t) { return t == "/release" || t == "/renew"; }))
    add(CONFIRM, "SH-NET-CFG", "release or renew your network address");
  if (in(v::kForeachCmds, cmd)) {
    texts.clear();
    for (size_t k = cmd_index(seg) + 1; k < seg.toks.size(); ++k) texts.push_back(seg.toks[k].text);
    bool member = false;
    for (const auto& t : texts) if (Regex::get(MEMBERNAME_RX).fullmatch(t)) member = true;
    if (member || !texts.empty() || seg.next_sep != "{") add(CONFIRM, "SH-FOREACH-MEMBER", "call a method on each item");
  }
  if (cmd == "find") {
    if (std::find(texts.begin(), texts.end(), "-delete") != texts.end()) add(REPEAT, "SH-DEL-MASS", "delete every file that find matches");
    for (const auto& t : texts)
      if (t == "-exec" || t == "-execdir" || t == "-ok" || t == "-fprint") { add(CONFIRM, "SH-EXEC-SCRIPT", "run a command for each file found"); break; }
  }
}

void Shell::redirections(const std::string& text) {
  static const Regex& rx = Regex::get(R"((?<![-=<>])\d?\*?>>?\s*([^\s|;&]+))");
  for (const py::ReMatch& m : rx.finditer(text)) {
    std::string target = py::strip_chars(m.str(1), "\"'");
    if (target == "$null" || target == "nul" || target == "/dev/null" || target == "&1" || target == "&2" || target.empty()) continue;
    Result res = classify(target, "write");
    std::string txt;
    auto it = CLASS_TEXT.find(res.cls);
    if (res.cls != "P-HOME" && res.cls != "P-OTHER") txt = it == CLASS_TEXT.end() ? "" : it->second;
    else txt = "write to " + speak_path(res.shown, ctx);
    add(std::max(res.tier, CONFIRM), "SH-WRITE", txt.empty() ? "write to a file" : txt, res.cls, "write", res.shown);
  }
}

// ---------------------------------------------------------------- _shell_hits
std::vector<Hit> shell_hits(const std::string& command, const PolicyContext& ctx, const Roots& r, const Json* facts,
                            std::vector<std::string>* seen, ShellInfo* info) {
  Views vw = views(command);
  Shell scan_a(ctx, r, facts, vw.b);
  std::vector<Hit> hits_a = scan_a.run(vw.a);
  Shell scan_b(ctx, r, facts, vw.b);
  std::vector<Hit> hits_b = scan_b.run(vw.b);
  if (seen) {
    seen->insert(seen->end(), scan_a.seen.begin(), scan_a.seen.end());
    seen->insert(seen->end(), scan_b.seen.begin(), scan_b.seen.end());
  }
  if (info) {
    auto merge = [](auto& dst, const auto& a, const auto& b) {
      dst.insert(dst.end(), a.begin(), a.end());
      for (const auto& x : b) if (std::find(a.begin(), a.end(), x) == a.end()) dst.push_back(x);
    };
    merge(info->del, scan_a.info.del, scan_b.info.del);
    merge(info->git, scan_a.info.git, scan_b.info.git);
    merge(info->gh, scan_a.info.gh, scan_b.info.gh);
  }
  auto non_p = [](const std::vector<Hit>& hs) {
    std::set<std::string> s;
    for (const auto& h : hs) if (!py::starts_with(h.rule, "P-")) s.insert(h.rule);
    return s;
  };
  std::set<std::string> rules_a = non_p(hits_a), rules_b = non_p(hits_b);
  std::vector<Hit> merged = hits_a;
  for (const Hit& h : hits_b) if (std::find(hits_a.begin(), hits_a.end(), h) == hits_a.end()) merged.push_back(h);
  std::vector<Hit> hits;
  for (const Hit& h : merged) if (h.tier > ALLOW) hits.push_back(h);
  int top = ALLOW;
  for (const Hit& h : hits) top = std::max(top, h.tier);
  bool disguised = false;
  for (const auto& rb : rules_b) if (!rules_a.count(rb)) disguised = true;
  if (vw.hidden) {
    Hit h; h.tier = std::min(DENY, top + 1); h.rule = "OBF-HIDDEN"; h.summary = "run a command with hidden characters";
    hits.push_back(h);
  } else if (disguised) {
    Hit h; h.tier = std::min(DENY, top + 1); h.rule = "OBF-DISGUISED"; h.summary = "run a disguised command I can't read";
    hits.push_back(h);
  }
  return hits;
}

}  // namespace max::gate
