// maxgate: Python str semantics on UTF-8 (lower/upper/casefold/isprintable/strip/split/NFKC) from generated tables.
#include <algorithm>
#include <functional>
#include <iterator>

#include "gate/pylib.hpp"
#include "gate/unicode_tables.inc"

namespace max::gate::py {

namespace {

template <size_t N>
bool in_ranges(const uint32_t (&tab)[N][2], char32_t c) {
  size_t lo = 0, hi = N;
  while (lo < hi) {
    size_t mid = (lo + hi) / 2;
    if (c < tab[mid][0]) hi = mid;
    else if (c > tab[mid][1]) lo = mid + 1;
    else return true;
  }
  return false;
}

template <size_t N>
const uint32_t* find_map(const uint32_t (&tab)[N][3], char32_t c) {
  size_t lo = 0, hi = N;
  while (lo < hi) {
    size_t mid = (lo + hi) / 2;
    if (c < tab[mid][0]) hi = mid;
    else if (c > tab[mid][0]) lo = mid + 1;
    else return tab[mid];
  }
  return nullptr;
}

void append_mapped(u32string& out, const uint32_t* row) {
  for (uint32_t k = 0; k < row[2]; ++k) out.push_back(static_cast<char32_t>(utab::kPool[row[1] + k]));
}

bool is_cased(char32_t c) { return in_ranges(utab::kCased, c); }
bool is_case_ignorable(char32_t c) { return in_ranges(utab::kCaseIgnorable, c); }

}  // namespace

u32string decode(std::string_view s) {
  u32string out;
  out.reserve(s.size());
  size_t i = 0, n = s.size();
  while (i < n) {
    unsigned char b = static_cast<unsigned char>(s[i]);
    char32_t cp;
    int extra;
    if (b < 0x80) { cp = b; extra = 0; }
    else if (b >= 0xC2 && b <= 0xDF) { cp = b & 0x1F; extra = 1; }
    else if (b >= 0xE0 && b <= 0xEF) { cp = b & 0x0F; extra = 2; }
    else if (b >= 0xF0 && b <= 0xF4) { cp = b & 0x07; extra = 3; }
    else throw ValueError("invalid UTF-8");
    if (extra > 0 && i + static_cast<size_t>(extra) >= n) throw ValueError("truncated UTF-8");
    for (int k = 1; k <= extra; ++k) {
      unsigned char c = static_cast<unsigned char>(s[i + static_cast<size_t>(k)]);
      if ((c & 0xC0) != 0x80) throw ValueError("invalid UTF-8");
      cp = (cp << 6) | (c & 0x3F);
    }
    if ((extra == 2 && cp < 0x800) || (extra == 3 && (cp < 0x10000 || cp > 0x10FFFF)))  // lone surrogates (WTF-8) are legal: a Python str can hold them
      throw ValueError("invalid UTF-8");
    out.push_back(cp);
    i += static_cast<size_t>(extra) + 1;
  }
  return out;
}

std::string encode(std::u32string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char32_t c : s) {
    if (c < 0x80) out.push_back(static_cast<char>(c));
    else if (c < 0x800) { out.push_back(static_cast<char>(0xC0 | (c >> 6))); out.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
    else if (c < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (c >> 12))); out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (c >> 18))); out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
  }
  return out;
}

size_t len(std::string_view s) {
  size_t n = 0;
  for (char c : s) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
  return n;
}

std::string chr(char32_t cp) { return encode(u32string(1, cp)); }

std::string slice(std::string_view s, std::optional<long long> start, std::optional<long long> stop) {
  u32string u = decode(s);
  long long n = static_cast<long long>(u.size());
  auto norm = [n](long long v) { if (v < 0) v += n; return std::clamp<long long>(v, 0, n); };
  long long a = start ? norm(*start) : 0, b = stop ? norm(*stop) : n;
  if (b <= a) return {};
  return encode(std::u32string_view(u).substr(static_cast<size_t>(a), static_cast<size_t>(b - a)));
}

std::string lower(std::string_view s) {
  u32string u = decode(s), out;
  for (size_t i = 0; i < u.size(); ++i) {
    char32_t c = u[i];
    if (c == 0x3A3) {  // GREEK CAPITAL SIGMA: final-sigma rule (CPython handle_capital_sigma)
      size_t j = i;
      bool before = false;
      while (j > 0) { --j; if (is_case_ignorable(u[j])) continue; before = is_cased(u[j]); break; }
      bool after = false;
      for (size_t k = i + 1; k < u.size(); ++k) { if (is_case_ignorable(u[k])) continue; after = is_cased(u[k]); break; }
      out.push_back(before && !after ? 0x3C2 : 0x3C3);
      continue;
    }
    if (const uint32_t* r = find_map(utab::kLower, c)) append_mapped(out, r); else out.push_back(c);
  }
  return encode(out);
}

std::string upper(std::string_view s) {
  u32string u = decode(s), out;
  for (char32_t c : u) { if (const uint32_t* r = find_map(utab::kUpper, c)) append_mapped(out, r); else out.push_back(c); }
  return encode(out);
}

std::string casefold(std::string_view s) {
  u32string u = decode(s), out;
  for (char32_t c : u) { if (const uint32_t* r = find_map(utab::kCasefold, c)) append_mapped(out, r); else out.push_back(c); }
  return encode(out);
}

bool isprintable(std::string_view s) {
  for (char32_t c : decode(s)) if (!in_ranges(utab::kPrintable, c)) return false;
  return true;
}

bool isspace_cp(char32_t c) { return in_ranges(utab::kSpace, c); }
bool isdigit_cp(char32_t c) { return in_ranges(utab::kIsDigit, c); }
bool isalpha_cp(char32_t c) { return in_ranges(utab::kIsAlpha, c); }

namespace {
std::string strip_impl(std::string_view s, bool left, bool right, const std::function<bool(char32_t)>& drop) {
  u32string u = decode(s);
  size_t a = 0, b = u.size();
  if (left) while (a < b && drop(u[a])) ++a;
  if (right) while (b > a && drop(u[b - 1])) --b;
  return encode(std::u32string_view(u).substr(a, b - a));
}
}  // namespace

std::string strip(std::string_view s) { return strip_impl(s, true, true, isspace_cp); }

std::string strip_chars(std::string_view s, std::string_view chars) {
  u32string set = decode(chars);
  return strip_impl(s, true, true, [&](char32_t c) { return set.find(c) != u32string::npos; });
}
std::string lstrip_chars(std::string_view s, std::string_view chars) {
  u32string set = decode(chars);
  return strip_impl(s, true, false, [&](char32_t c) { return set.find(c) != u32string::npos; });
}
std::string rstrip_chars(std::string_view s, std::string_view chars) {
  u32string set = decode(chars);
  return strip_impl(s, false, true, [&](char32_t c) { return set.find(c) != u32string::npos; });
}

std::vector<std::string> split_ws(std::string_view s) {
  u32string u = decode(s);
  std::vector<std::string> out;
  size_t i = 0;
  while (i < u.size()) {
    while (i < u.size() && isspace_cp(u[i])) ++i;
    size_t j = i;
    while (j < u.size() && !isspace_cp(u[j])) ++j;
    if (j > i) out.push_back(encode(std::u32string_view(u).substr(i, j - i)));
    i = j;
  }
  return out;
}

std::vector<std::string> split(std::string_view s, std::string_view sep, long long maxsplit) {
  if (sep.empty()) throw ValueError("empty separator");
  std::vector<std::string> out;
  size_t pos = 0;
  while (maxsplit < 0 || static_cast<long long>(out.size()) < maxsplit) {
    size_t f = s.find(sep, pos);
    if (f == std::string_view::npos) break;
    out.emplace_back(s.substr(pos, f - pos));
    pos = f + sep.size();
  }
  out.emplace_back(s.substr(pos));
  return out;
}

std::string join(const std::vector<std::string>& parts, std::string_view sep) {
  std::string out;
  for (size_t i = 0; i < parts.size(); ++i) { if (i) out += sep; out += parts[i]; }
  return out;
}

std::string replace(std::string_view s, std::string_view from, std::string_view to) {
  if (from.empty()) throw ValueError("empty pattern");
  std::string out;
  size_t pos = 0;
  while (true) {
    size_t f = s.find(from, pos);
    if (f == std::string_view::npos) break;
    out.append(s.substr(pos, f - pos));
    out.append(to);
    pos = f + from.size();
  }
  out.append(s.substr(pos));
  return out;
}

bool starts_with(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.compare(0, p.size(), p) == 0; }
bool ends_with(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0; }
bool is_ascii(std::string_view s) { return std::all_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; }); }

// ---------------------------------------------------------------- NFKC
namespace {

uint32_t ccc_of(char32_t c) {
  size_t lo = 0, hi = std::size(utab::kCcc);
  while (lo < hi) {
    size_t mid = (lo + hi) / 2;
    if (c < utab::kCcc[mid][0]) hi = mid;
    else if (c > utab::kCcc[mid][0]) lo = mid + 1;
    else return utab::kCcc[mid][1];
  }
  return 0;
}

constexpr char32_t SBase = 0xAC00, LBase = 0x1100, VBase = 0x1161, TBase = 0x11A7;
constexpr int LCount = 19, VCount = 21, TCount = 28, NCount = VCount * TCount, SCount = LCount * NCount;

void decompose(char32_t c, u32string& out) {
  if (c >= SBase && c < SBase + SCount) {  // Hangul syllable
    int si = static_cast<int>(c - SBase);
    out.push_back(LBase + static_cast<char32_t>(si / NCount));
    out.push_back(VBase + static_cast<char32_t>((si % NCount) / TCount));
    if (si % TCount) out.push_back(TBase + static_cast<char32_t>(si % TCount));
    return;
  }
  if (const uint32_t* r = find_map(utab::kNfkd, c)) { append_mapped(out, r); return; }
  out.push_back(c);
}

char32_t compose_pair(char32_t a, char32_t b) {
  if (a >= LBase && a < LBase + LCount && b >= VBase && b < VBase + VCount)
    return SBase + (static_cast<char32_t>(a - LBase) * VCount + static_cast<char32_t>(b - VBase)) * TCount;
  if (a >= SBase && a < SBase + SCount && (a - SBase) % TCount == 0 && b > TBase && b < TBase + TCount) return a + (b - TBase);
  size_t lo = 0, hi = std::size(utab::kCompose);
  while (lo < hi) {
    size_t mid = (lo + hi) / 2;
    const auto& r = utab::kCompose[mid];
    if (a < r[0] || (a == r[0] && b < r[1])) hi = mid;
    else if (a > r[0] || b > r[1]) lo = mid + 1;
    else return r[2];
  }
  return 0;
}

}  // namespace

std::string nfkc(std::string_view s) {
  if (is_ascii(s)) return std::string(s);
  u32string u = decode(s), d;
  for (char32_t c : u) decompose(c, d);
  // canonical ordering
  for (size_t i = 1; i < d.size(); ++i) {
    uint32_t cc = ccc_of(d[i]);
    if (cc == 0) continue;
    size_t j = i;
    while (j > 0 && ccc_of(d[j - 1]) > cc) { std::swap(d[j], d[j - 1]); --j; }
  }
  // canonical composition
  u32string out;
  size_t starter = static_cast<size_t>(-1);
  uint32_t last_cc = 0;
  for (char32_t c : d) {
    uint32_t cc = ccc_of(c);
    if (starter != static_cast<size_t>(-1)) {
      bool adjacent = out.size() - 1 == starter;
      if (adjacent || last_cc < cc) {
        char32_t comp = compose_pair(out[starter], c);
        if (comp) { out[starter] = comp; continue; }
      }
    }
    if (cc == 0) { starter = out.size(); last_cc = 0; } else last_cc = cc;
    out.push_back(c);
  }
  return encode(out);
}

}  // namespace max::gate::py
