#include "brain/speech.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>

#include "core/text.hpp"

namespace max::brain {

using S = std::u32string;

// ------------------------------------------------------------------------------------------ UTF-8

S to_u32(std::string_view s) {
  S out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    char32_t cp;
    size_t n;
    if (c < 0x80) { cp = c; n = 1; }
    else if ((c >> 5) == 6) { cp = c & 0x1Fu; n = 2; }
    else if ((c >> 4) == 14) { cp = c & 0x0Fu; n = 3; }
    else if ((c >> 3) == 30) { cp = c & 0x07u; n = 4; }
    else { out.push_back(0xFFFD); ++i; continue; }
    if (i + n > s.size()) { out.push_back(0xFFFD); break; }
    for (size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3Fu);
    out.push_back(cp);
    i += n;
  }
  return out;
}

std::string to_utf8(std::u32string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char32_t cp : s) {
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  return out;
}

// ------------------------------------------------------------------------------------------ character classes
// Python str semantics for the BMP; characters outside the BMP are treated as symbols (never letters or spaces).

static bool bmp(char32_t c) { return c < 0xD800 || (c > 0xDFFF && c < 0x10000); }
static WORD ctype1(char32_t c) {
  WORD t = 0;
  wchar_t w = static_cast<wchar_t>(c);
  GetStringTypeW(CT_CTYPE1, &w, 1, &t);
  return t;
}
static bool is_space(char32_t c) { return c < 0x10000 && text::is_space_char(static_cast<wchar_t>(c)); }
static bool is_word(char32_t c) { return bmp(c) && text::is_word_char(static_cast<wchar_t>(c)); }
static bool is_alpha(char32_t c) {
  if (c < 0x80) return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  return bmp(c) && (ctype1(c) & C1_ALPHA) != 0;
}
static bool is_alnum(char32_t c) { return is_word(c) && c != U'_'; }
static bool is_upper(char32_t c) {
  if (c < 0x80) return c >= 'A' && c <= 'Z';
  return bmp(c) && (ctype1(c) & C1_UPPER) != 0;
}
static bool is_lower(char32_t c) {
  if (c < 0x80) return c >= 'a' && c <= 'z';
  return bmp(c) && (ctype1(c) & C1_LOWER) != 0;
}
static bool is_digit_py(char32_t c) { return bmp(c) && text::is_digit_char(static_cast<wchar_t>(c)); }
// \d in Python's re: decimal digits (Nd); approximated as "digit" minus superscripts/circled numbers.
static bool is_nd(char32_t c) {
  if (c < 0x80) return c >= '0' && c <= '9';
  if (!is_digit_py(c)) return false;
  if (c == 0xB2 || c == 0xB3 || c == 0xB9) return false;
  if ((c >= 0x2070 && c <= 0x209F) || (c >= 0x2150 && c <= 0x218F) || (c >= 0x2460 && c <= 0x24FF) ||
      (c >= 0x2776 && c <= 0x2793))
    return false;
  return true;
}
static char32_t lower_cp(char32_t c) { return bmp(c) ? static_cast<char32_t>(text::lower(static_cast<wchar_t>(c))) : c; }

static bool is_emoji(char32_t c) {
  return (c >= 0x1F000 && c <= 0x1FAFF) || (c >= 0x2600 && c <= 0x27BF) || (c >= 0x2B00 && c <= 0x2BFF) ||
         (c >= 0x2190 && c <= 0x21FF) || (c >= 0x2300 && c <= 0x23FF) || (c >= 0x25A0 && c <= 0x25FF) || c == 0x200D ||
         c == 0xFE0F || c == 0x20E3 || c == 0xAD;
}

static bool in_set(char32_t c, std::u32string_view set) { return set.find(c) != std::u32string_view::npos; }

// ------------------------------------------------------------------------------------------ clean_for_speech

static size_t find_from(const S& s, char32_t c, size_t from) {
  for (size_t i = from; i < s.size(); ++i)
    if (s[i] == c) return i;
  return S::npos;
}

static S replace_all(S s, const S& from, const S& to) {
  S out;
  for (size_t i = 0; i < s.size();) {
    if (s.compare(i, from.size(), from) == 0) {
      out += to;
      i += from.size();
    } else out.push_back(s[i++]);
  }
  return out;
}

// !\[([^\]]*)\]\([^)]*\)  ->  \1
static S sub_image(const S& s) {
  S out;
  for (size_t i = 0; i < s.size();) {
    if (s[i] == U'!' && i + 1 < s.size() && s[i + 1] == U'[') {
      size_t j = find_from(s, U']', i + 2);
      if (j != S::npos && j + 1 < s.size() && s[j + 1] == U'(') {
        size_t k = find_from(s, U')', j + 2);
        if (k != S::npos) {
          out.append(s, i + 2, j - (i + 2));
          i = k + 1;
          continue;
        }
      }
    }
    out.push_back(s[i++]);
  }
  return out;
}

// \[([^\]]+)\]\([^)]*\)  ->  \1
static S sub_link(const S& s) {
  S out;
  for (size_t i = 0; i < s.size();) {
    if (s[i] == U'[') {
      size_t j = find_from(s, U']', i + 1);
      if (j != S::npos && j > i + 1 && j + 1 < s.size() && s[j + 1] == U'(') {
        size_t k = find_from(s, U')', j + 2);
        if (k != S::npos) {
          out.append(s, i + 1, j - (i + 1));
          i = k + 1;
          continue;
        }
      }
    }
    out.push_back(s[i++]);
  }
  return out;
}

// <(https?://[^>\s]+)>  ->  \1
static S sub_autolink(const S& s) {
  S out;
  for (size_t i = 0; i < s.size();) {
    if (s[i] == U'<' && s.compare(i + 1, 4, U"http") == 0) {
      size_t p = i + 5;
      if (p < s.size() && s[p] == U's') ++p;
      if (s.compare(p, 3, U"://") == 0) {
        p += 3;
        size_t q = p;
        while (q < s.size() && s[q] != U'>' && !is_space(s[q])) ++q;
        if (q > p && q < s.size() && s[q] == U'>') {
          out.append(s, i + 1, q - (i + 1));
          i = q + 1;
          continue;
        }
      }
    }
    out.push_back(s[i++]);
  }
  return out;
}

static bool ci_prefix(const S& s, size_t i, std::u32string_view lit) {
  if (i + lit.size() > s.size()) return false;
  for (size_t k = 0; k < lit.size(); ++k) {
    char32_t c = s[i + k];
    if (c >= 'A' && c <= 'Z') c += 32;
    if (c != lit[k]) return false;
  }
  return true;
}

// urlparse(raw if "://" in raw else "http://" + raw).hostname
static S hostname_of(const S& raw) {
  S u = raw.find(U"://") != S::npos ? raw : S(U"http://") + raw;
  S rest = u;
  size_t colon = find_from(u, U':', 0);
  if (colon != S::npos && colon > 0 && is_alpha(u[0]) && u[0] < 0x80) {
    bool ok = true;
    for (size_t k = 0; k < colon; ++k) {
      char32_t c = u[k];
      if (!(c < 0x80 && (is_alpha(c) || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'))) ok = false;
    }
    if (ok) rest = u.substr(colon + 1);
  }
  if (rest.compare(0, 2, U"//") != 0) return {};
  size_t end = rest.size();
  for (size_t k = 2; k < rest.size(); ++k)
    if (rest[k] == U'/' || rest[k] == U'?' || rest[k] == U'#') { end = k; break; }
  S netloc = rest.substr(2, end - 2);
  size_t at = netloc.rfind(U'@');
  S hostinfo = at == S::npos ? netloc : netloc.substr(at + 1);
  S host;
  size_t br = find_from(hostinfo, U'[', 0);
  if (br != S::npos) {
    S b = hostinfo.substr(br + 1);
    size_t cl = find_from(b, U']', 0);
    host = cl == S::npos ? b : b.substr(0, cl);
  } else {
    size_t c = find_from(hostinfo, U':', 0);
    host = c == S::npos ? hostinfo : hostinfo.substr(0, c);
  }
  for (auto& ch : host) ch = lower_cp(ch);
  return host;
}

static S url_to_speech(const S& match) {
  S raw = match, trail;
  while (!raw.empty() && in_set(raw.back(), U".,;:!?")) {
    trail.insert(trail.begin(), raw.back());
    raw.pop_back();
  }
  S host = hostname_of(raw);
  if (host.compare(0, 4, U"www.") == 0) host.erase(0, 4);
  return (host.empty() ? S(U"a link") : host) + trail;
}

// (?:https?://|www\.)[^\s<>"')\]]+  (case-insensitive)
static S sub_url(const S& s) {
  S out;
  for (size_t i = 0; i < s.size();) {
    size_t p = 0;
    if (ci_prefix(s, i, U"https://")) p = i + 8;
    else if (ci_prefix(s, i, U"http://")) p = i + 7;
    else if (ci_prefix(s, i, U"www.")) p = i + 4;
    if (p) {
      size_t q = p;
      while (q < s.size() && !is_space(s[q]) && !in_set(s[q], U"<>\"')]")) ++q;
      if (q > p) {
        out += url_to_speech(s.substr(i, q - i));
        i = q;
        continue;
      }
    }
    out.push_back(s[i++]);
  }
  return out;
}

// </?[A-Za-z][^>]*>  ->  " "
static S sub_tag(const S& s) {
  S out;
  for (size_t i = 0; i < s.size();) {
    if (s[i] == U'<') {
      size_t p = i + 1;
      if (p < s.size() && s[p] == U'/') ++p;
      if (p < s.size() && s[p] < 0x80 && is_alpha(s[p])) {
        size_t e = find_from(s, U'>', p + 1);
        if (e != S::npos) {
          out.push_back(U' ');
          i = e + 1;
          continue;
        }
      }
    }
    out.push_back(s[i++]);
  }
  return out;
}

static std::vector<S> splitlines(const S& s) {
  std::vector<S> lines;
  S cur;
  for (size_t i = 0; i < s.size(); ++i) {
    char32_t c = s[i];
    bool brk = c == U'\n' || c == U'\r' || c == 0x0B || c == 0x0C || c == 0x1C || c == 0x1D || c == 0x1E || c == 0x85 ||
               c == 0x2028 || c == 0x2029;
    if (!brk) { cur.push_back(c); continue; }
    if (c == U'\r' && i + 1 < s.size() && s[i + 1] == U'\n') ++i;
    lines.push_back(std::move(cur));
    cur.clear();
  }
  if (!cur.empty()) lines.push_back(std::move(cur));
  return lines;
}

static size_t skip_ws(const S& s, size_t i) {
  while (i < s.size() && is_space(s[i])) ++i;
  return i;
}

static bool is_rule(const S& line) {
  if (line.size() < 3) return false;
  for (char32_t c : line)
    if (!(is_space(c) || in_set(c, U"-*_=|:"))) return false;
  return true;
}

// ^\s*#{1,6}\s+
static size_t heading_len(const S& s) {
  size_t i = skip_ws(s, 0), h = i;
  while (i < s.size() && s[i] == U'#') ++i;
  size_t n = i - h;
  if (n < 1 || n > 6 || i >= s.size() || !is_space(s[i])) return 0;
  return skip_ws(s, i);
}
// ^\s*>+\s*
static size_t quote_len(const S& s) {
  size_t i = skip_ws(s, 0), h = i;
  while (i < s.size() && s[i] == U'>') ++i;
  if (i == h) return 0;
  return skip_ws(s, i);
}
// ^\s*(?:[-*+•▪◦‣·]|\d{1,3}[.)])\s+
static size_t list_len(const S& s) {
  size_t i = skip_ws(s, 0);
  if (i >= s.size()) return 0;
  if (in_set(s[i], U"-*+•▪◦‣·")) {
    size_t j = i + 1;
    if (j < s.size() && is_space(s[j])) return skip_ws(s, j);
    return 0;
  }
  size_t j = i;
  while (j < s.size() && is_nd(s[j])) ++j;
  size_t n = j - i;
  if (n < 1 || n > 3 || j >= s.size() || (s[j] != U'.' && s[j] != U')')) return 0;
  ++j;
  if (j < s.size() && is_space(s[j])) return skip_ws(s, j);
  return 0;
}
// ^\s*\[[ xX]\]\s*
static size_t checkbox_len(const S& s) {
  size_t i = skip_ws(s, 0);
  if (i + 2 < s.size() && s[i] == U'[' && (s[i + 1] == U' ' || s[i + 1] == U'x' || s[i + 1] == U'X') && s[i + 2] == U']')
    return skip_ws(s, i + 3);
  return 0;
}

// \*\*\*?(.+?)\*\*\*?  (DOTALL)
static S sub_bold(const S& s) {
  S out;
  const size_t n = s.size();
  for (size_t i = 0; i < n;) {
    if (i + 1 < n && s[i] == U'*' && s[i + 1] == U'*') {
      bool matched = false;
      for (size_t lead : {static_cast<size_t>(3), static_cast<size_t>(2)}) {
        if (lead == 3 && !(i + 2 < n && s[i + 2] == U'*')) continue;
        size_t start = i + lead;
        for (size_t j = start + 1; j + 1 < n; ++j) {
          if (s[j] == U'*' && s[j + 1] == U'*') {
            size_t end = (j + 2 < n && s[j + 2] == U'*') ? j + 3 : j + 2;
            out.append(s, start, j - start);
            i = end;
            matched = true;
            break;
          }
        }
        if (matched) break;
      }
      if (matched) continue;
    }
    out.push_back(s[i++]);
  }
  return out;
}

// (?<![\w*])\*(?=\S)(.+?)(?<=\S)\*(?![\w*])  (DOTALL)
static S sub_star(const S& s) {
  S out;
  const size_t n = s.size();
  for (size_t i = 0; i < n;) {
    if (s[i] == U'*' && (i == 0 || !(is_word(s[i - 1]) || s[i - 1] == U'*')) && i + 1 < n && !is_space(s[i + 1])) {
      bool matched = false;
      for (size_t j = i + 2; j < n; ++j) {
        if (s[j] == U'*' && !is_space(s[j - 1]) && (j + 1 >= n || !(is_word(s[j + 1]) || s[j + 1] == U'*'))) {
          out.append(s, i + 1, j - (i + 1));
          i = j + 1;
          matched = true;
          break;
        }
      }
      if (matched) continue;
    }
    out.push_back(s[i++]);
  }
  return out;
}

// (?<!\w)_{1,2}(?=\S)(.+?)(?<=\S)_{1,2}(?!\w)  (DOTALL)
static S sub_under(const S& s) {
  S out;
  const size_t n = s.size();
  for (size_t i = 0; i < n;) {
    if (s[i] == U'_' && (i == 0 || !is_word(s[i - 1]))) {
      bool matched = false;
      for (size_t lead : {static_cast<size_t>(2), static_cast<size_t>(1)}) {
        if (lead == 2 && !(i + 1 < n && s[i + 1] == U'_')) continue;
        size_t start = i + lead;
        if (start >= n || is_space(s[start])) continue;
        for (size_t j = start + 1; j < n; ++j) {
          if (s[j] != U'_' || is_space(s[j - 1])) continue;
          // closing run: greedy two underscores, else one; the character after must not be a word character
          size_t end = 0;
          if (j + 1 < n && s[j + 1] == U'_' && (j + 2 >= n || !is_word(s[j + 2]))) end = j + 2;
          else if (j + 1 >= n || !is_word(s[j + 1])) end = j + 1;
          if (end) {
            out.append(s, start, j - start);
            i = end;
            matched = true;
            break;
          }
        }
        if (matched) break;
      }
      if (matched) continue;
    }
    out.push_back(s[i++]);
  }
  return out;
}

// ~~(.+?)~~  (DOTALL)
static S sub_strike(const S& s) {
  S out;
  const size_t n = s.size();
  for (size_t i = 0; i < n;) {
    if (i + 1 < n && s[i] == U'~' && s[i + 1] == U'~') {
      bool matched = false;
      for (size_t j = i + 3; j + 1 < n; ++j) {
        if (s[j] == U'~' && s[j + 1] == U'~') {
          out.append(s, i + 2, j - (i + 2));
          i = j + 2;
          matched = true;
          break;
        }
      }
      if (matched) continue;
    }
    out.push_back(s[i++]);
  }
  return out;
}

static std::string clean_u32(const S& text) {
  S s = replace_all(text, U"```", U" ");
  s = sub_image(s);
  s = sub_link(s);
  s = sub_autolink(s);
  s = sub_url(s);
  s = sub_tag(s);
  std::vector<S> lines = splitlines(s);
  if (lines.empty()) lines.push_back(s);
  S joined;
  bool first = true;
  for (S line : lines) {
    if (is_rule(line)) continue;
    line.erase(0, heading_len(line));
    line.erase(0, quote_len(line));
    line.erase(0, list_len(line));
    line.erase(0, checkbox_len(line));
    for (auto& c : line)
      if (c == U'|') c = U' ';
    if (!first) joined.push_back(U' ');
    first = false;
    joined += line;
  }
  s = std::move(joined);
  s = sub_bold(s);
  s = sub_star(s);
  s = sub_under(s);
  s = sub_strike(s);
  S t;
  for (char32_t c : s) {
    if (c == U'`') continue;
    if (c == U'*') t.push_back(U' ');
    else if (is_emoji(c)) t.push_back(U' ');
    else t.push_back(c);
  }
  // \s+ -> " ", strip
  S w;
  bool pending = false;
  for (char32_t c : t) {
    if (is_space(c)) pending = !w.empty();
    else {
      if (pending) w.push_back(U' ');
      pending = false;
      w.push_back(c);
    }
  }
  // \s+([,.;:!?]) -> \1
  S u;
  for (size_t i = 0; i < w.size(); ++i) {
    if (w[i] == U' ' && i + 1 < w.size() && in_set(w[i + 1], U",.;:!?")) continue;
    u.push_back(w[i]);
  }
  if (!std::any_of(u.begin(), u.end(), is_alnum)) return {};
  return to_utf8(u);
}

std::string clean_for_speech(std::string_view text) { return clean_u32(to_u32(text)); }

static bool contains_ci(const S& s, std::u32string_view lit) {
  for (size_t i = 0; i + lit.size() <= s.size(); ++i)
    if (ci_prefix(s, i, lit)) return true;
  return false;
}

bool is_gate_imitation(std::string_view sentence) {
  S s = to_u32(sentence);
  size_t a = 0, b = s.size();
  while (a < b && is_space(s[a])) ++a;
  while (b > a && is_space(s[b - 1])) --b;
  size_t i = a;
  while (i < b && (!is_word(s[i]) || s[i] == U'_')) ++i;
  S rest = s.substr(i, b - i);
  // The gate's newer prompt ("Heads up, I'm about to ... Cool? Yes or no.") must not be spoken by the model either.
  if (ci_prefix(rest, 0, U"heads up, ") && contains_ci(rest, U"yes or no")) return true;
  if (!ci_prefix(rest, 0, U"security")) return false;
  size_t j = 8, k = j;
  while (k < rest.size() && is_space(rest[k])) ++k;
  return k > j && ci_prefix(rest, k, U"check");
}

// ------------------------------------------------------------------------------------------ sentence splitting

namespace {

const std::u32string_view kNeverEnd[] = {
    U"mr",  U"mrs", U"ms",   U"mx",  U"dr",   U"prof", U"sr",   U"jr",  U"st",  U"mt",   U"vs",  U"fig", U"approx", U"dept",
    U"inc", U"ltd", U"co",   U"corp", U"gen", U"gov",  U"sen",  U"rep", U"rev", U"hon",  U"lt",  U"col", U"capt",   U"sgt",
    U"cmdr", U"adm", U"no.", U"e.g", U"i.e",  U"cf",   U"viz",  U"al",  U"ave", U"blvd", U"est", U"misc"};
const std::u32string_view kEndIfCapital[] = {U"etc", U"a.m", U"p.m", U"am", U"pm"};
constexpr size_t kMaxChunk = 220;

bool contains(const std::u32string_view* b, const std::u32string_view* e, const S& v) {
  for (; b != e; ++b)
    if (*b == v) return true;
  return false;
}

bool is_acronym(const S& tok) {  // ^(?:[a-z]\.)+[a-z]$  (case-insensitive)
  auto letter = [](char32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == 0x17F || c == 0x212A; };
  if (tok.size() < 3 || tok.size() % 2 == 0) return false;
  for (size_t i = 0; i + 1 < tok.size(); i += 2)
    if (!letter(tok[i]) || tok[i + 1] != U'.') return false;
  return letter(tok.back());
}

bool all_digits(const S& s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), is_digit_py);
}

S token_before(const S& buf, size_t pos) {
  size_t start = pos;
  while (start > 0 && !is_space(buf[start - 1])) --start;
  size_t a = start;
  while (a < pos && in_set(buf[a], U"\"'(“‘[")) ++a;
  return buf.substr(a, pos - a);
}

// 1 = boundary, 0 = no, -1 = need more text
int is_boundary(const S& tok, const S& term, const S& rest, bool at_chunk_start, bool final_) {
  if (term.find(U'.') == S::npos && term.find(U'…') == S::npos) return 1;
  const char32_t nxt = rest.empty() ? 0 : rest[0];
  const bool has_nxt = !rest.empty();
  if (term.compare(0, 2, U"..") == 0 || term.find(U'…') != S::npos) {
    if (!has_nxt) return final_ ? 1 : -1;
    return is_upper(nxt) ? 1 : 0;
  }
  S base;
  for (char32_t c : tok) base.push_back(lower_cp(c));
  if (contains(std::begin(kNeverEnd), std::end(kNeverEnd), base)) return 0;
  if (contains(std::begin(kEndIfCapital), std::end(kEndIfCapital), base)) {
    if (!has_nxt) return final_ ? 1 : -1;
    return is_upper(nxt) ? 1 : 0;
  }
  if (is_acronym(tok)) return 0;
  if (tok.size() == 1 && is_alpha(tok[0]) && tok[0] != U'I' && is_upper(tok[0])) return 0;
  if (all_digits(tok) && at_chunk_start) return 0;
  if (has_nxt && (is_lower(nxt) || in_set(nxt, U",;:)"))) return 0;
  return 1;
}

// Index just past the first complete sentence in buf, -1 for none, -2 for "need more text" (None from is_boundary).
long long find_boundary(const S& buf, bool final_) {
  const size_t n = buf.size();
  for (size_t i = 0; i < n;) {
    size_t mstart = i, mend;
    if (in_set(buf[i], U".!?…")) {
      size_t j = i;
      while (j < n && in_set(buf[j], U".!?…")) ++j;
      while (j < n && in_set(buf[j], U"\"'”’)]")) ++j;
      mend = j;
    } else if (buf[i] == U'\n') {
      mend = i + 1;
      return static_cast<long long>(mend);
    } else {
      ++i;
      continue;
    }
    i = mend;
    if (mend >= n || !is_space(buf[mend])) {
      if (mend >= n) break;  // terminator at the very end: wait for more text
      continue;              // "3.5", "example.com": not a boundary
    }
    S tok = token_before(buf, mstart);
    size_t r = skip_ws(buf, mend);
    S rest = buf.substr(r);
    bool at_start = false;
    if (!tok.empty()) {
      size_t upto = mstart - tok.size();
      at_start = true;
      for (size_t k = 0; k < upto; ++k)
        if (!is_space(buf[k])) { at_start = false; break; }
    }
    int v = is_boundary(tok, buf.substr(mstart, mend - mstart), rest, at_start, final_);
    if (v < 0) return -2;
    if (v > 0) return static_cast<long long>(mend);
  }
  if (n > kMaxChunk) {  // very long run-on: split at a comma for latency
    S window = buf.substr(0, kMaxChunk);
    long long cut = -1;
    auto rf = [&](std::u32string_view pat) {
      size_t p = window.rfind(pat);
      if (p != S::npos) cut = std::max(cut, static_cast<long long>(p));
    };
    rf(U", ");
    rf(U"; ");
    rf(U": ");
    rf(U" — ");
    if (cut > 60) return cut + 1;
  }
  return -1;
}

}  // namespace

std::vector<std::string> SentenceStream::feed(std::string_view text) {
  buf_ += to_u32(text);
  return drain(false);
}

std::vector<std::string> SentenceStream::flush() {
  auto out = drain(true);
  buf_.clear();
  in_fence_ = false;
  return out;
}

std::vector<std::string> SentenceStream::drain(bool final_) {
  std::vector<std::string> out;
  auto append = [&](const S& chunk) {
    std::string c = clean_u32(chunk);
    if (!c.empty()) out.push_back(std::move(c));
  };
  auto strip = [](const S& s) {
    size_t a = 0, b = s.size();
    while (a < b && is_space(s[a])) ++a;
    while (b > a && is_space(s[b - 1])) --b;
    return s.substr(a, b - a);
  };
  while (!buf_.empty()) {
    if (in_fence_) {
      size_t nl = find_from(buf_, U'\n', 0);
      if (nl == S::npos) {
        if (final_) buf_.clear();
        break;
      }
      S line = buf_.substr(0, nl);
      buf_.erase(0, nl + 1);
      if (strip(line).compare(0, 3, U"```") == 0) in_fence_ = false;
      continue;
    }
    size_t lead = 0;
    while (lead < buf_.size() && (buf_[lead] == U' ' || buf_[lead] == U'\t')) ++lead;
    S stripped = buf_.substr(lead);
    if (stripped.compare(0, 3, U"```") == 0) {
      size_t nl = find_from(buf_, U'\n', 0);
      if (nl == S::npos) {
        if (final_) buf_.clear();
        break;
      }
      buf_.erase(0, nl + 1);
      in_fence_ = true;
      continue;
    }
    if (!stripped.empty() && !final_ && S(U"```").compare(0, stripped.size(), stripped) == 0) break;  // maybe a fence
    long long idx = find_boundary(buf_, final_);
    if (idx < 0) break;
    S chunk = buf_.substr(0, static_cast<size_t>(idx));
    buf_.erase(0, static_cast<size_t>(idx));
    append(chunk);
  }
  if (final_ && !buf_.empty() && !in_fence_) {
    append(buf_);
    buf_.clear();
  }
  return out;
}

std::vector<std::string> split_sentences(std::string_view text) {
  SentenceStream st;
  auto out = st.feed(text);
  auto rest = st.flush();
  out.insert(out.end(), rest.begin(), rest.end());
  return out;
}

namespace {
std::string ascii_lower(std::string_view s) {
  std::string o(s);
  for (auto& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return o;
}

bool says_trouble(const std::string& s) {
  const std::string l = ascii_lower(s);
  static const char* const kMarks[] = {"couldn't", "could not", "can't", "cannot", "wasn't", "weren't", "didn't", "don't", "doesn't", "isn't",
                                       "won't", "failed", "unable", "blocked", "denied", "not allowed", "refus", "sorry", "unfortunately",
                                       "instead", "error", "problem", "not found", "no luck", "?"};
  for (const char* m : kMarks)
    if (l.find(m) != std::string::npos) return true;
  return false;
}
}  // namespace

namespace {
/// Lower case, without the app's leading bracketed notes ("[It is now ...]", "[Earlier fragments ...]").
std::string owner_body(std::string_view owner_text) {
  std::string t = ascii_lower(owner_text);
  while (!t.empty()) {
    const size_t a = t.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    t.erase(0, a);
    if (t[0] != '[') break;
    const size_t nl = t.find('\n');
    if (nl == std::string::npos) break;
    t.erase(0, nl + 1);
  }
  return t;
}

bool has_any_of(const std::string& t, std::initializer_list<const char*> needles) {
  for (const char* n : needles)
    if (t.find(n) != std::string::npos) return true;
  return false;
}

/// A first-person failure or refusal ("I couldn't", "sorry", "blocked"): never cut.  Narrower than says_trouble: an explanation
/// may well contain "isn't" or "instead".
bool reports_failure(const std::string& s) {
  const std::string l = ascii_lower(s);
  return has_any_of(l, {"i couldn't", "i could not", "i can't", "i cannot", "i wasn't able", "i'm unable", "i am unable", "unable to", "sorry",
                        "unfortunately", "failed", "blocked", "denied", "not allowed", "refus"});
}
}  // namespace

bool owner_wants_depth(std::string_view owner_text) {
  const std::string t = owner_body(owner_text);
  return has_any_of(t, {"research", "deep dive", "in depth", "in-depth", "thorough", "investigate", "investigation", "comprehensive",
                        "in detail", "detailed", "go deep", "elaborate", "at length"});
}

bool owner_wants_long_content(std::string_view owner_text) {
  const std::string t = owner_body(owner_text);
  if (has_any_of(t, {"a list", "list of", "list the", "list all", "list my", "list every", "list some", "list me", "make a list", "read it to me",
                     "read this", "read that", "read me", "read out", "read aloud", "read the", "step by step", "step-by-step", "all the"}))
    return true;
  static const char* const kWords[] = {"story", "stories", "poem", "poems", "essay", "haiku", "limerick", "song", "lyrics", "speech", "recite",
                                       "dictate", "dictation", "dictating", "bullets"};
  size_t i = 0;
  while (i < t.size()) {
    while (i < t.size() && !std::isalpha(static_cast<unsigned char>(t[i]))) ++i;
    size_t j = i;
    while (j < t.size() && std::isalpha(static_cast<unsigned char>(t[j]))) ++j;
    if (j > i) {
      const std::string w = t.substr(i, j - i);
      for (const char* k : kWords)
        if (w == k) return true;
    }
    i = j;
  }
  return false;
}

bool owner_asks_for_content(std::string_view owner_text) {
  std::string t = owner_body(owner_text);
  size_t i = 0;
  while (i < t.size() && !std::isalnum(static_cast<unsigned char>(t[i]))) ++i;
  size_t j = i;
  while (j < t.size() && (std::isalnum(static_cast<unsigned char>(t[j])) || t[j] == '\'')) ++j;
  const std::string first = t.substr(i, j - i);
  static const char* const kLead[] = {"what", "what's", "whats", "which", "who", "whom", "where", "when", "why", "how", "is", "are", "was",
                                      "were", "does", "did", "tell", "show", "list", "read", "give", "check", "find", "search", "summarize",
                                      "summarise", "explain", "describe", "count", "look", "get"};
  for (const char* l : kLead)
    if (first == l) return true;
  // "I want to know why ...", "I'm curious ...", "suggest something to watch": the answer is the content.
  return has_any_of(t, {"want to know", "wonder", "curious", "suggest", "recommend", "should i "});
}

std::vector<std::string> condense_reply(std::vector<std::string> sentences, const ReplyContext& ctx) {
  size_t limit = sentences.size();
  const char* offer = nullptr;  // appended when the reply was cut because it ran long
  bool narrow_check = false;    // an ordinary answer: only real failures and a closing question stop the cut
  if (ctx.quick) {
    limit = 2;
  } else if (ctx.used_tools && !ctx.owner_asked_content && sentences.size() > 2) {
    limit = 1;
  } else if (!ctx.long_content) {
    limit = ctx.deep ? 8 : 3;
    offer = ctx.deep ? "Want me to go deeper?" : "Want more?";
    narrow_check = true;
  }
  if (sentences.size() <= limit) return sentences;
  if (narrow_check) {
    if (!sentences.empty() && !sentences.back().empty() && sentences.back().back() == '?') return sentences;  // a question for the owner
    for (const auto& s : sentences)
      if (reports_failure(s)) return sentences;
  } else {
    for (const auto& s : sentences)
      if (says_trouble(s)) return sentences;  // failures, refusals and questions are never cut
  }
  sentences.resize(limit);
  if (offer) sentences.emplace_back(offer);
  return sentences;
}

}  // namespace max::brain
