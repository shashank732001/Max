// maxgate: shell text views and tokenizer (riskgate.py "shell vocabulary (B5)": _views, _tokenize, _canon, _is_flag, ...).
#include <algorithm>

#include "gate/internal.hpp"

namespace max::gate {

using py::Regex;

namespace {

std::string translate_dashes_quotes(const std::string& s) {
  std::u32string out;
  for (char32_t c : py::decode(s)) {
    if (c == 0x2013 || c == 0x2014 || c == 0x2015 || c == 0x2212) c = U'-';
    else if (c == 0x2018 || c == 0x2019 || c == 0x201A || c == 0x201B) c = U'\'';
    else if (c == 0x201C || c == 0x201D || c == 0x201E || c == 0x201F) c = U'"';
    out.push_back(c);
  }
  return py::encode(out);
}

const Regex& hidden_rx() {
  static const Regex& r = Regex::get(R"([\x{200b}-\x{200f}\x{2060}\x{feff}]|[\x00-\x08\x0b\x0c\x0e-\x1f])");
  return r;
}

}  // namespace

std::string strip_inner_backslash(const std::string& text) {
  static const Regex& rx = Regex::get(R"((?<![^\s;|&(){}])([A-Za-z0-9_-]+)\\([A-Za-z0-9_-]+)(?![^\s;|&(){}]))");
  return rx.sub(text, [](const py::ReMatch& m) { return m.str(1) + m.str(2); });
}

Views views_raw(const std::string& cmd) {
  std::string a = translate_dashes_quotes(py::nfkc(cmd));
  bool hidden = hidden_rx().search(a).has_value();
  a = hidden_rx().sub(a, "");
  a = py::replace(a, "` ", "\xEE\x80\x80");
  static const Regex& esc_space = Regex::get(R"((?<=[^\\\s])\\ (?=\w))");
  a = esc_space.sub(a, "\xEE\x80\x80");
  static const Regex& env_br = Regex::get(R"(\$\{env:([^}]+)\})", py::RE_I);
  a = env_br.sub(a, [](const py::ReMatch& m) { return "$env:" + m.str(1); });
  static const Regex& home_br = Regex::get(R"(\$\{home\})", py::RE_I);
  a = home_br.sub(a, "$home");
  std::string b = py::replace(py::replace(a, "`", ""), "^", "");
  static const Regex& empty_quotes = Regex::get(R"((?<=\w)(?:''|\"\")(?=\w))");
  b = empty_quotes.sub(b, "");
  b = strip_inner_backslash(b);
  return {a, b, hidden};
}

Views views(const std::string& cmd) {
  Views v = views_raw(cmd);
  v.a = py::lower(v.a);
  v.b = py::lower(v.b);
  return v;
}

bool quotes_balanced(const std::string& text) {
  char q = 0;
  for (char ch : text) {
    if (q) { if (ch == q) q = 0; }
    else if (ch == '"' || ch == '\'') q = ch;
  }
  return q == 0;
}

std::vector<Tok> tokenize(const std::string& seg) {
  std::vector<Tok> toks;
  std::u32string cur;
  char32_t q = 0;
  bool quoted = false;
  int gid = 0;
  auto flush = [&]() {
    if (!cur.empty() || quoted) {
      std::string text = py::encode(cur);
      std::vector<std::string> parts = quoted ? py::split_ws(text) : std::vector<std::string>{text};
      for (size_t k = 0; k < parts.size(); ++k) {
        if (parts[k].empty()) continue;
        Tok t;
        t.text = parts[k];
        t.quoted = quoted;
        t.gid = gid;
        if (quoted && k == 0 && parts.size() > 1) t.whole = text;
        toks.push_back(t);
      }
      ++gid;
    }
    cur.clear();
    quoted = false;
  };
  for (char32_t ch : py::decode(seg)) {
    if (q) {
      if (ch == q) q = 0; else cur.push_back(ch);
    } else if (ch == U'"' || ch == U'\'') {
      q = ch;
      quoted = true;
    } else if (py::isspace_cp(ch)) {
      flush();
    } else {
      cur.push_back(ch);
    }
  }
  flush();
  return split_glued(std::move(toks));
}

std::vector<Tok> split_glued(std::vector<Tok> toks) {
  static const Regex& glued = Regex::get(R"(^([a-z][\w-]*)((?:/[a-z?]{1,2})+)$)");
  static const StrSet extra = {"dir", "cmd", "del", "rd", "md", "format", "chkdsk"};
  std::vector<Tok> out;
  for (const Tok& tok : toks) {
    auto m = glued.match(tok.text);
    bool known = false;
    if (m) {
      std::string c = canon(m->str(1));
      known = vocab::kDelete.count(c) || vocab::kWrite.count(c) || vocab::kMkdir.count(c) || extra.count(c);
    }
    if (m && known) {
      Tok head = tok;
      head.text = m->str(1);
      out.push_back(head);
      for (const std::string& s : py::split(m->str(2), "/")) {
        if (s.empty()) continue;
        Tok t;
        t.text = "/" + s;
        t.quoted = tok.quoted;
        t.gid = tok.gid;
        out.push_back(t);
      }
    } else {
      out.push_back(tok);
    }
  }
  return out;
}

std::vector<Tok> drop_commit_message(const std::vector<Tok>& toks) {
  std::vector<std::string> texts;
  for (size_t i = 0; i < toks.size() && i < 8; ++i) texts.push_back(toks[i].text);
  if (texts.empty() || canon(texts[0]) != "git") return toks;
  if (std::find(texts.begin(), texts.end(), "commit") == texts.end() && std::find(texts.begin(), texts.end(), "tag") == texts.end()) return toks;
  std::vector<Tok> out;
  std::optional<int> skip_gid;
  static const Regex& msg_flag = Regex::get(R"(-[a-z]*m|--message)");
  for (size_t k = 0; k < toks.size(); ++k) {
    const Tok& tok = toks[k];
    if (skip_gid && tok.gid == *skip_gid) continue;
    out.push_back(tok);
    if (msg_flag.fullmatch(tok.text) && k + 1 < toks.size()) skip_gid = toks[k + 1].gid;
  }
  return out;
}

std::string canon(const std::string& tok) {
  std::string t = py::lstrip_chars(py::lower(py::strip(tok)), "&@");
  for (const char* prefix : {".\\", "./"}) if (py::starts_with(t, prefix)) t = t.substr(std::string_view(prefix).size());
  static const Regex& ext = Regex::get(R"(\.(?:exe|com|cmd|bat|ps1)$)");
  if (auto m = ext.search(t)) {
    static const Regex& sep = Regex::get(R"([\\/])");
    t = sep.split(t.substr(0, m->start)).back();
  }
  return t;
}

bool is_flag(const std::string& tok, const std::string& cmd) {
  static const Regex& long_flag = Regex::get(R"(--?[a-z][\w-]*(?::.*)?)");
  if (long_flag.fullmatch(tok)) return true;
  if (vocab::kUnixCmds.count(cmd)) return false;
  if (vocab::kSlashCmds.count(cmd)) {
    static const Regex& slash = Regex::get(R"(/[a-z?][\w:-]*)");
    return slash.fullmatch(tok).has_value();
  }
  static const Regex& short_slash = Regex::get(R"(/[a-z?]{1,2})");
  return short_slash.fullmatch(tok).has_value();
}

bool path_like(const std::string& tok) {
  static const Regex& scp = Regex::get(R"(^[^\\/@\s:]+@[^\\/@\s:]+(?::|$))");
  static const Regex& scheme = Regex::get(R"(^[a-z][a-z0-9+.-]*://)");
  static const Regex& psdrive = Regex::get(R"(^(?:hk\w+|registry|env|cert|function|alias|variable|wsman):)");
  if ((scheme.match(tok) && !py::starts_with(tok, "file:")) || scp.match(tok) || psdrive.match(tok)) return false;
  static const Regex& hk = Regex::get(R"(^hk(?:lm|cu|cr|u|cc|ey_\w+)(?:\\|$))");
  if (hk.match(tok)) return false;
  static const Regex& envhome = Regex::get(R"(^\$(?:env:|home))");
  if (py::starts_with(tok, "$") && !envhome.match(tok)) return false;
  static const Regex& drive = Regex::get(R"(^[a-z]:)");
  static const Regex& ext = Regex::get(R"(\.\w{1,5}$)");
  static const Regex& wild = Regex::get(R"([*?])");
  static const Regex& only_wild = Regex::get(R"([*?]+)");
  return tok.find('\\') != std::string::npos || tok.find('/') != std::string::npos || drive.match(tok) || py::starts_with(tok, "~") ||
         py::starts_with(tok, ".") || py::starts_with(tok, "%") || py::starts_with(tok, "$env:") || py::starts_with(tok, "$home") ||
         ext.search(tok) || (wild.search(tok) && !only_wild.fullmatch(tok));
}

std::optional<std::string> flag_value(const std::string& tok) {
  static const Regex& rx = Regex::get(R"(-{1,2}[a-z][\w-]*[:=](.+))", py::RE_I | py::RE_S);
  auto m = rx.fullmatch(tok);
  if (!m) return std::nullopt;
  std::string v = py::strip_chars(py::strip(m->str(1)), "\"'");
  if (v.empty()) return std::nullopt;
  return v;
}

bool is_relative(const std::string& raw) {
  std::string t = py::strip_chars(py::strip(raw), "\"'");
  static const Regex& rx = Regex::get(R"(^(?:[a-z]:|[\\/]|~|%|\$env:|\$home|\$\{|file:|microsoft\.powershell|filesystem::))", py::RE_I);
  return !t.empty() && !rx.match(t);
}

std::vector<std::string> pieces(const std::string& tok) {
  if (auto v = flag_value(tok)) return {*v};
  std::vector<std::string> out = {tok};
  if (tok.find(',') != std::string::npos)
    for (auto& p : py::split(tok, ",")) if (!p.empty()) out.push_back(p);
  if (size_t eq = tok.find('='); eq != std::string::npos) out.push_back(tok.substr(eq + 1));
  {
    std::vector<std::string> snap = out;
    for (auto& p : snap) if (py::starts_with(p, "@") && py::len(p) > 1) out.push_back(p.substr(1));
  }
  {
    std::vector<std::string> snap = out;
    for (auto& p : snap) if (py::starts_with(p, "<") && py::len(p) > 1) out.push_back(py::lstrip_chars(p, "<"));
  }
  return out;
}

}  // namespace max::gate
