#include "gate/pyre.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iterator>
#include <map>
#include <mutex>

#include <pcre2.h>

#include "gate/unicode_tables.inc"

namespace max::gate::py {

namespace {

// ---------------------------------------------------------------- Python `re` semantics that PCRE2 does not share
// \s, \w, \d use CPython's Unicode tables (kRe*), \b is built from \w, and re.IGNORECASE follows CPython's sre rules
// (simple lower-casing plus the _EXTRA_CASES equivalences).  The last is done by folding pattern AND subject to the
// minimum member of each equivalence class (kIgnoreFold), so PCRE2 itself always runs case-sensitively.

using Ranges = std::vector<std::pair<char32_t, char32_t>>;

template <size_t N>
Ranges to_ranges(const uint32_t (&tab)[N][2]) {
  Ranges r;
  r.reserve(N);
  for (size_t i = 0; i < N; ++i) r.push_back({tab[i][0], tab[i][1]});
  return r;
}

const Ranges& word_ranges() { static const Ranges r = to_ranges(utab::kReWord); return r; }
const Ranges& digit_ranges() { static const Ranges r = to_ranges(utab::kReDigit); return r; }
const Ranges& space_ranges() { static const Ranges r = to_ranges(utab::kReSpace); return r; }

char32_t fold_cp(char32_t c) {
  if (c < 0x80) return (c >= 'a' && c <= 'z') ? c - 32 : c;
  size_t lo = 0, hi = std::size(utab::kIgnoreFold);
  while (lo < hi) {
    size_t mid = (lo + hi) / 2;
    if (c < utab::kIgnoreFold[mid][0]) hi = mid;
    else if (c > utab::kIgnoreFold[mid][0]) lo = mid + 1;
    else return utab::kIgnoreFold[mid][1];
  }
  return c;
}

bool in_ranges(const Ranges& r, char32_t c) {
  for (const auto& x : r) if (c >= x.first && c <= x.second) return true;
  return false;
}

void normalise(Ranges& r) {
  std::sort(r.begin(), r.end());
  Ranges out;
  for (const auto& x : r) {
    if (!out.empty() && x.first <= out.back().second + 1) out.back().second = std::max(out.back().second, x.second);
    else out.push_back(x);
  }
  r.swap(out);
}

std::string hexcp(char32_t c) {
  char buf[24];
  std::snprintf(buf, sizeof buf, "\\x{%x}", static_cast<unsigned>(c));
  return buf;
}

std::string class_text(Ranges r, bool negate) {
  normalise(r);
  if (r.empty()) return negate ? "[\\x{0}-\\x{10ffff}]" : "(?!)";
  std::string out = negate ? "[^" : "[";
  for (const auto& x : r) {
    out += hexcp(x.first);
    if (x.second != x.first) { out += "-"; out += hexcp(x.second); }
  }
  return out + "]";
}

unsigned hexval(char32_t c) {
  if (c >= U'0' && c <= U'9') return static_cast<unsigned>(c - U'0');
  if (c >= U'a' && c <= U'f') return static_cast<unsigned>(c - U'a' + 10);
  if (c >= U'A' && c <= U'F') return static_cast<unsigned>(c - U'A' + 10);
  throw ValueError("bad hex escape");
}

// Parse the body of "[...]" (p[i] is the first character after the "["); returns the position after the "]".
size_t parse_class(const u32string& p, size_t i, bool caseless, std::string& out) {
  bool negate = false;
  if (i < p.size() && p[i] == U'^') { negate = true; ++i; }
  Ranges set;
  bool first = true;
  // reads one class item; returns true when it was a shorthand (\s \w \d) that already added its ranges to `set`
  auto item = [&](char32_t& cp) -> bool {
    char32_t c = p[i++];
    if (c != U'\\') { cp = c; return false; }
    if (i >= p.size()) throw ValueError("bad escape at end of pattern");
    char32_t n = p[i++];
    switch (n) {
      case U's': set.insert(set.end(), space_ranges().begin(), space_ranges().end()); return true;
      case U'w': set.insert(set.end(), word_ranges().begin(), word_ranges().end()); return true;
      case U'd': set.insert(set.end(), digit_ranges().begin(), digit_ranges().end()); return true;
      case U'S': case U'W': case U'D': throw ValueError("unsupported negated shorthand inside a class");
      case U'n': cp = 10; return false;
      case U't': cp = 9; return false;
      case U'r': cp = 13; return false;
      case U'f': cp = 12; return false;
      case U'v': cp = 11; return false;
      case U'a': cp = 7; return false;
      case U'b': cp = 8; return false;
      case U'x': {
        unsigned v = 0;
        if (i < p.size() && p[i] == U'{') {
          ++i;
          while (i < p.size() && p[i] != U'}') v = v * 16 + hexval(p[i++]);
          ++i;
        } else {
          for (int k = 0; k < 2 && i < p.size(); ++k) v = v * 16 + hexval(p[i++]);
        }
        cp = v;
        return false;
      }
      default: cp = n; return false;  // escaped punctuation
    }
  };
  while (i < p.size() && (first || p[i] != U']')) {
    first = false;
    char32_t lo = 0, hi = 0;
    if (item(lo)) continue;
    if (i + 1 < p.size() && p[i] == U'-' && p[i + 1] != U']') {
      ++i;
      if (item(hi)) throw ValueError("bad character range");
      set.push_back({lo, hi});
    } else {
      set.push_back({lo, lo});
    }
  }
  if (i >= p.size()) throw ValueError("unterminated character set");
  ++i;  // the "]"
  if (caseless) {
    normalise(set);
    Ranges extra;
    for (size_t k = 0; k < std::size(utab::kIgnoreFold); ++k)
      if (in_ranges(set, utab::kIgnoreFold[k][0])) extra.push_back({utab::kIgnoreFold[k][1], utab::kIgnoreFold[k][1]});
    set.insert(set.end(), extra.begin(), extra.end());
  }
  out += class_text(std::move(set), negate);
  return i;
}

// Under re.IGNORECASE the subject is folded to the minimum member of each case-equivalence class, but \w /  must still test the
// ORIGINAL character (Python never folds the subject).  A class can mix word and non-word members (U+1FBE is \w, its fold target
// U+0345 is not), so in caseless mode the word set also contains the fold targets of its members.
const Ranges& caseless_word_ranges() {
  static const Ranges r = [] {
    Ranges x = word_ranges();
    for (size_t k = 0; k < std::size(utab::kIgnoreFold); ++k)
      if (in_ranges(word_ranges(), utab::kIgnoreFold[k][0])) x.push_back({utab::kIgnoreFold[k][1], utab::kIgnoreFold[k][1]});
    normalise(x);
    return x;
  }();
  return r;
}

std::string word_class(bool caseless = false) { return class_text(caseless ? caseless_word_ranges() : word_ranges(), false); }

std::string translate(std::string_view pat, bool caseless) {
  u32string p = decode(pat);
  std::string out;
  size_t i = 0;
  while (i < p.size()) {
    char32_t c = p[i++];
    if (c == U'\\') {
      if (i >= p.size()) throw ValueError("bad escape at end of pattern");
      char32_t n = p[i++];
      switch (n) {
        case U's': out += class_text(space_ranges(), false); break;
        case U'S': out += class_text(space_ranges(), true); break;
        case U'w': out += word_class(caseless); break;
        case U'W': out += class_text(caseless ? caseless_word_ranges() : word_ranges(), true); break;
        case U'd': out += class_text(digit_ranges(), false); break;
        case U'D': out += class_text(digit_ranges(), true); break;
        case U'b': {
          std::string w = word_class(caseless);
          out += "(?:(?<=" + w + ")(?!" + w + ")|(?<!" + w + ")(?=" + w + "))";
          break;
        }
        case U'Z': out += "\\z"; break;
        case U'n': out += "\\n"; break;
        case U'r': out += "\\r"; break;
        case U't': out += "\\t"; break;
        case U'f': out += "\\f"; break;
        case U'v': out += "\\x0b"; break;
        case U'a': out += "\\x07"; break;
        case U'x':  // \xHH or \x{H...}: kept as PCRE syntax
          out += "\\x";
          if (i < p.size() && p[i] == U'{') {
            while (i < p.size() && p[i] != U'}') out.push_back(static_cast<char>(p[i++]));
            out.push_back('}');
            ++i;
          } else {
            for (int k = 0; k < 2 && i < p.size(); ++k) out.push_back(static_cast<char>(p[i++]));
          }
          break;
        default:
          if ((n >= U'a' && n <= U'z') || (n >= U'A' && n <= U'Z') || (n >= U'0' && n <= U'9')) throw ValueError("unsupported escape");
          out.push_back('\\');
          out += encode(u32string(1, n));
      }
    } else if (c == U'[') {
      i = parse_class(p, i, caseless, out);
    } else if (c == U'(' && i < p.size() && p[i] == U'?') {
      out += "(?";
      ++i;
      if (i + 1 < p.size() && p[i] == U'<' && (p[i + 1] == U'=' || p[i + 1] == U'!')) {
        out.push_back('<');
        out.push_back(static_cast<char>(p[i + 1]));
        i += 2;
      } else if (i < p.size() && (p[i] == U':' || p[i] == U'=' || p[i] == U'!')) {
        out.push_back(static_cast<char>(p[i]));
        ++i;
      } else {
        throw ValueError("unsupported group syntax");
      }
    } else if (c == U'{') {  // quantifier {n}, {n,}, {n,m}
      out.push_back('{');
      while (i < p.size() && p[i] != U'}') out.push_back(static_cast<char>(p[i++]));
      out.push_back('}');
      ++i;
    } else if (c == U'.' || c == U'^' || c == U'$' || c == U'*' || c == U'+' || c == U'?' || c == U'|' || c == U'(' || c == U')') {
      out.push_back(static_cast<char>(c));
    } else {
      out += encode(u32string(1, caseless ? fold_cp(c) : c));
    }
  }
  return out;
}

struct Folded {
  std::string text;
  std::vector<uint32_t> f2o;  // folded byte offset -> original byte offset (empty = identity)
  std::vector<uint32_t> o2f;  // original byte offset -> folded byte offset (empty = identity)
};

Folded fold_subject(std::string_view s) {
  Folded f;
  if (is_ascii(s)) {
    f.text.assign(s);
    for (char& ch : f.text) if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 32);
    return f;
  }
  f.o2f.assign(s.size() + 1, 0);
  size_t ob = 0;
  std::vector<std::pair<size_t, size_t>> bounds;  // (folded offset, original offset) after each character
  bounds.push_back({0, 0});
  for (char32_t c : decode(s)) {
    ob += encode(u32string(1, c)).size();
    f.text += encode(u32string(1, fold_cp(c)));
    bounds.push_back({f.text.size(), ob});
  }
  f.f2o.assign(f.text.size() + 1, 0);
  for (const auto& b : bounds) {
    f.f2o[b.first] = static_cast<uint32_t>(b.second);
    f.o2f[b.second] = static_cast<uint32_t>(b.first);
  }
  return f;
}

}  // namespace

// ---------------------------------------------------------------- resource bounds (native-only: Python has none and can hang)
// Every pcre2_match() runs with a match limit, a heap limit and (via ScopedBudget, assess()) a wall-clock deadline for the
// whole call.  Hitting any of them throws ValueError, which assess() turns into the fail-closed GATE-ERR / DENY.
namespace {
using Clock = std::chrono::steady_clock;
thread_local Clock::time_point t_deadline{};
thread_local bool t_has_deadline = false;
std::atomic<uint32_t> g_match_limit{0};  // 0 = use kDefaultMatchLimit
std::atomic<uint32_t> g_budget_ms{4000};
constexpr uint32_t kDefaultMatchLimit = 3'000'000;

uint32_t match_limit() {
  uint32_t v = g_match_limit.load();
  if (v) return v;
  static const uint32_t env = [] {
    const char* e = std::getenv("MAX_GATE_MATCH_LIMIT");
    return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 10)) : 0u;
  }();
  return env ? env : kDefaultMatchLimit;
}

struct MatchCtx {  // one cheap context per call so set_match_limit() takes effect immediately
  pcre2_match_context* c;
  MatchCtx() : c(pcre2_match_context_create(nullptr)) {
    if (c) {
      pcre2_set_match_limit(c, match_limit());
      pcre2_set_depth_limit(c, match_limit());
      pcre2_set_heap_limit(c, 20000);  // KiB
    }
  }
  ~MatchCtx() { pcre2_match_context_free(c); }
  MatchCtx(const MatchCtx&) = delete;
  MatchCtx& operator=(const MatchCtx&) = delete;
};
}  // namespace

void set_match_limit(uint32_t limit) { g_match_limit = limit; }
void set_time_budget_ms(uint32_t ms) { g_budget_ms = ms; }

ScopedBudget::ScopedBudget() : prev_set_(t_has_deadline), prev_(t_deadline) {
  uint32_t ms = g_budget_ms.load();
  if (ms && !t_has_deadline) {  // nested budgets (authorize -> assess) keep the outer deadline
    t_deadline = Clock::now() + std::chrono::milliseconds(ms);
    t_has_deadline = true;
    owns_ = true;
  }
}
ScopedBudget::~ScopedBudget() {
  if (owns_) { t_has_deadline = prev_set_; t_deadline = prev_; }
}
bool budget_expired() { return t_has_deadline && Clock::now() > t_deadline; }

struct Regex::Impl {
  pcre2_code* code = nullptr;
  bool caseless = false;
};

Regex::Regex(std::string_view pattern, uint32_t flags) : impl_(new Impl) {
  if (pattern.substr(0, 4) == "(?i)") { flags |= RE_I; pattern.remove_prefix(4); }
  uint32_t opts = PCRE2_UTF;
  if (flags & RE_S) opts |= PCRE2_DOTALL;
  if (flags & RE_M) opts |= PCRE2_MULTILINE;
  impl_->caseless = (flags & RE_I) != 0;
  std::string t = translate(pattern, impl_->caseless);
  int err = 0;
  PCRE2_SIZE off = 0;
  impl_->code = pcre2_compile(reinterpret_cast<PCRE2_SPTR>(t.data()), t.size(), opts, &err, &off, nullptr);
  if (!impl_->code) {
    PCRE2_UCHAR msg[256];
    pcre2_get_error_message(err, msg, sizeof msg);
    throw ValueError("regex compile error '" + std::string(reinterpret_cast<char*>(msg)) + "' in: " + std::string(pattern));
  }
}

Regex::~Regex() {
  if (impl_ && impl_->code) pcre2_code_free(impl_->code);
}

const Regex& Regex::get(std::string_view pattern, uint32_t flags) {
  static std::mutex mu;
  static std::map<std::pair<std::string, uint32_t>, std::unique_ptr<Regex>> cache;
  std::lock_guard<std::mutex> lock(mu);
  auto key = std::make_pair(std::string(pattern), flags);
  auto it = cache.find(key);
  if (it == cache.end()) it = cache.emplace(key, std::make_unique<Regex>(pattern, flags)).first;
  return *it->second;
}

std::optional<ReMatch> Regex::run(std::string_view s, size_t pos, uint32_t options, bool notempty_atstart) const {
  Folded folded;
  std::string_view subject = s;
  size_t fpos = pos;
  if (impl_->caseless) {
    folded = fold_subject(s);
    subject = folded.text;
    if (!folded.o2f.empty()) fpos = folded.o2f[pos];
  }
  pcre2_match_data* md = pcre2_match_data_create_from_pattern(impl_->code, nullptr);
  if (!md) throw ValueError("out of memory");
  uint32_t o = options | PCRE2_NO_UTF_CHECK;
  if (notempty_atstart) o |= PCRE2_NOTEMPTY_ATSTART;
  if (budget_expired()) { pcre2_match_data_free(md); throw ValueError("gate time budget exceeded"); }
  MatchCtx mc;
  int rc = pcre2_match(impl_->code, reinterpret_cast<PCRE2_SPTR>(subject.data()), subject.size(), fpos, o, md, mc.c);
  if (rc == PCRE2_ERROR_NOMATCH) { pcre2_match_data_free(md); return std::nullopt; }
  if (rc < 0) { pcre2_match_data_free(md); throw ValueError("regex match error " + std::to_string(rc)); }
  ReMatch m;
  m.subject = s;
  PCRE2_SIZE* ov = pcre2_get_ovector_pointer(md);
  uint32_t count = pcre2_get_ovector_count(md);
  auto back = [&](PCRE2_SIZE v) -> long { return static_cast<long>(folded.f2o.empty() ? v : folded.f2o[v]); };
  for (uint32_t i = 0; i < count; ++i) {
    if (ov[2 * i] == PCRE2_UNSET) m.groups.push_back({-1, -1});
    else m.groups.push_back({back(ov[2 * i]), back(ov[2 * i + 1])});
  }
  m.start = static_cast<size_t>(m.groups[0].first);
  m.end = static_cast<size_t>(m.groups[0].second);
  pcre2_match_data_free(md);
  return m;
}

std::optional<ReMatch> Regex::search(std::string_view s, size_t pos) const { return run(s, pos, 0, false); }
std::optional<ReMatch> Regex::match(std::string_view s, size_t pos) const { return run(s, pos, PCRE2_ANCHORED, false); }
std::optional<ReMatch> Regex::fullmatch(std::string_view s) const { return run(s, 0, PCRE2_ANCHORED | PCRE2_ENDANCHORED, false); }

std::vector<ReMatch> Regex::finditer(std::string_view s) const {
  std::vector<ReMatch> out;
  size_t pos = 0;
  bool empty_prev = false;
  while (pos <= s.size()) {
    auto m = run(s, pos, 0, empty_prev);
    if (!m) break;
    out.push_back(*m);
    empty_prev = m->end == m->start;
    pos = m->end;
  }
  return out;
}

std::string Regex::sub(std::string_view s, const std::function<std::string(const ReMatch&)>& fn) const {
  std::string out;
  size_t last = 0;
  for (const ReMatch& m : finditer(s)) {
    out.append(s.substr(last, m.start - last));
    out += fn(m);
    last = m.end;
  }
  out.append(s.substr(last));
  return out;
}

std::string Regex::sub(std::string_view s, std::string_view literal) const {
  return sub(s, [&](const ReMatch&) { return std::string(literal); });
}

std::vector<std::string> Regex::split(std::string_view s) const {
  std::vector<std::string> out;
  size_t last = 0;
  for (const ReMatch& m : finditer(s)) {
    if (m.end == m.start) continue;  // none of the gate patterns can match empty
    out.emplace_back(s.substr(last, m.start - last));
    for (size_t g = 1; g < m.groups.size(); ++g) out.push_back(m.matched(g) ? m.str(g) : std::string());
    last = m.end;
  }
  out.emplace_back(s.substr(last));
  return out;
}

std::string re_escape(std::string_view s) {
  std::string out;
  for (char c : s) {
    if (c != '\0' && std::string_view("()[]{}?*+-|^$\\.&~# \t\n\r\v\f").find(c) != std::string_view::npos) out.push_back('\\');
    out.push_back(c);
  }
  return out;
}

}  // namespace max::gate::py
