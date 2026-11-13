// maxgate: difflib.SequenceMatcher.ratio (with autojunk) and fnmatch.fnmatchcase, ported from CPython 3.13.
#include <algorithm>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "gate/pylib.hpp"

namespace max::gate::py {

namespace {

struct Match { long long i, j, k; };

struct Matcher {
  const u32string& a;
  const u32string& b;
  std::unordered_map<char32_t, std::vector<long long>> b2j;

  Matcher(const u32string& a_, const u32string& b_) : a(a_), b(b_) {
    for (size_t i = 0; i < b.size(); ++i) b2j[b[i]].push_back(static_cast<long long>(i));
    size_t n = b.size();
    if (n >= 200) {  // autojunk: elements that appear in more than 1% of b (+1) are "popular" and dropped
      size_t ntest = n / 100 + 1;
      for (auto it = b2j.begin(); it != b2j.end();) it = it->second.size() > ntest ? b2j.erase(it) : std::next(it);
    }
  }

  Match find_longest_match(long long alo, long long ahi, long long blo, long long bhi) const {
    long long besti = alo, bestj = blo, bestsize = 0;
    std::unordered_map<long long, long long> j2len;
    for (long long i = alo; i < ahi; ++i) {
      std::unordered_map<long long, long long> newj2len;
      auto it = b2j.find(a[static_cast<size_t>(i)]);
      if (it != b2j.end()) {
        for (long long j : it->second) {
          if (j < blo) continue;
          if (j >= bhi) break;
          auto p = j2len.find(j - 1);
          long long k = (p == j2len.end() ? 0 : p->second) + 1;
          newj2len[j] = k;
          if (k > bestsize) { besti = i - k + 1; bestj = j - k + 1; bestsize = k; }
        }
      }
      j2len.swap(newj2len);
    }
    while (besti > alo && bestj > blo && a[static_cast<size_t>(besti - 1)] == b[static_cast<size_t>(bestj - 1)]) { --besti; --bestj; ++bestsize; }
    while (besti + bestsize < ahi && bestj + bestsize < bhi &&
           a[static_cast<size_t>(besti + bestsize)] == b[static_cast<size_t>(bestj + bestsize)]) ++bestsize;
    return {besti, bestj, bestsize};
  }
};

}  // namespace

double difflib_ratio(std::string_view as, std::string_view bs) {
  u32string a = decode(as), b = decode(bs);
  size_t total = a.size() + b.size();
  if (total == 0) return 1.0;
  Matcher m(a, b);
  struct Q { long long alo, ahi, blo, bhi; };
  std::vector<Q> queue{{0, static_cast<long long>(a.size()), 0, static_cast<long long>(b.size())}};
  long long matched = 0;
  while (!queue.empty()) {
    Q q = queue.back();
    queue.pop_back();
    Match x = m.find_longest_match(q.alo, q.ahi, q.blo, q.bhi);
    if (x.k) {
      matched += x.k;
      if (q.alo < x.i && q.blo < x.j) queue.push_back({q.alo, x.i, q.blo, x.j});
      if (x.i + x.k < q.ahi && x.j + x.k < q.bhi) queue.push_back({x.i + x.k, q.ahi, x.j + x.k, q.bhi});
    }
  }
  return 2.0 * static_cast<double>(matched) / static_cast<double>(total);
}

// ---------------------------------------------------------------- fnmatch
namespace {

struct ClassSet {
  bool negate = false;
  bool fail = false;  // "(?!)": the empty class matches nothing
  std::vector<std::pair<char32_t, char32_t>> ranges;
  bool contains(char32_t c) const {
    bool in = false;
    for (auto& r : ranges) if (c >= r.first && c <= r.second) { in = true; break; }
    return in != negate;
  }
};

struct Tok {
  enum Kind { Lit, Any, Star, Set, Never } kind;
  char32_t ch = 0;
  ClassSet set;
};

// fnmatch.translate (3.13): the contents of a "[...]" group, transformed exactly like CPython, then read back the way
// sre parses a character class (escapes, ranges).
ClassSet parse_class(const u32string& pat, size_t i, size_t j, bool& is_dot) {
  is_dot = false;
  u32string stuff = pat.substr(i, j - i);
  auto esc_bs = [](const u32string& s) { u32string o; for (char32_t c : s) { if (c == U'\\') o += U"\\\\"; else o.push_back(c); } return o; };
  if (stuff.find(U'-') == u32string::npos) {
    stuff = esc_bs(stuff);
  } else {
    std::vector<u32string> chunks;
    size_t k = (pat[i] == U'!') ? i + 2 : i + 1;
    size_t start = i;
    while (true) {
      size_t f = pat.find(U'-', k);
      if (f == u32string::npos || f >= j) break;
      chunks.push_back(pat.substr(start, f - start));
      start = f + 1;
      k = f + 3;
    }
    u32string chunk = pat.substr(start, j - start);
    if (!chunk.empty()) chunks.push_back(chunk);
    else if (chunks.empty()) throw ValueError("IndexError");
    else chunks.back() += U'-';
    for (size_t kk = chunks.size(); kk-- > 1;) {
      if (chunks[kk - 1].empty() || chunks[kk].empty()) throw ValueError("IndexError");
      if (chunks[kk - 1].back() > chunks[kk][0]) {
        chunks[kk - 1] = chunks[kk - 1].substr(0, chunks[kk - 1].size() - 1) + chunks[kk].substr(1);
        chunks.erase(chunks.begin() + static_cast<std::ptrdiff_t>(kk));
      }
    }
    u32string joined;
    for (size_t c = 0; c < chunks.size(); ++c) {
      if (c) joined.push_back(U'-');
      for (char32_t ch : chunks[c]) {
        if (ch == U'\\') joined += U"\\\\";
        else if (ch == U'-') joined += U"\\-";
        else joined.push_back(ch);
      }
    }
    stuff = joined;
  }
  u32string esc;  // escape set operations (&&, ~~ and ||)
  for (char32_t c : stuff) { if (c == U'&' || c == U'~' || c == U'|') esc.push_back(U'\\'); esc.push_back(c); }
  stuff = esc;
  ClassSet cs;
  if (stuff.empty()) { cs.fail = true; return cs; }
  if (stuff == U"!") { is_dot = true; return cs; }
  if (stuff[0] == U'!') { cs.negate = true; stuff = stuff.substr(1); }
  else if (stuff[0] == U'^' || stuff[0] == U'[') stuff = U"\\" + stuff;
  // read the class back as sre does
  size_t p = 0;
  auto item = [&](char32_t& out) {
    char32_t c = stuff[p++];
    if (c == U'\\' && p < stuff.size()) c = stuff[p++];
    out = c;
  };
  while (p < stuff.size()) {
    char32_t lo;
    item(lo);
    if (p + 1 < stuff.size() && stuff[p] == U'-') {
      ++p;
      char32_t hi;
      item(hi);
      if (hi < lo) throw ValueError("bad character range");
      cs.ranges.push_back({lo, hi});
    } else {
      cs.ranges.push_back({lo, lo});
    }
  }
  return cs;
}

std::vector<Tok> translate(const u32string& pat) {
  std::vector<Tok> parts;
  size_t i = 0, n = pat.size();
  while (i < n) {
    char32_t c = pat[i++];
    if (c == U'*') {
      if (parts.empty() || parts.back().kind != Tok::Star) parts.push_back({Tok::Star});
    } else if (c == U'?') {
      parts.push_back({Tok::Any});
    } else if (c == U'[') {
      size_t j = i;
      if (j < n && pat[j] == U'!') ++j;
      if (j < n && pat[j] == U']') ++j;
      while (j < n && pat[j] != U']') ++j;
      if (j >= n) {
        Tok t{Tok::Lit};
        t.ch = U'[';
        parts.push_back(t);
      } else {
        bool dot = false;
        ClassSet cs = parse_class(pat, i, j, dot);
        i = j + 1;
        Tok t{Tok::Set};
        if (dot) t.kind = Tok::Any;
        else if (cs.fail) t.kind = Tok::Never;
        else t.set = cs;
        parts.push_back(t);
      }
    } else {
      Tok t{Tok::Lit};
      t.ch = c;
      parts.push_back(t);
    }
  }
  return parts;
}

bool one(const Tok& t, char32_t c) {
  switch (t.kind) {
    case Tok::Lit: return t.ch == c;
    case Tok::Any: return true;
    case Tok::Set: return t.set.contains(c);
    default: return false;
  }
}

bool match_from(const std::vector<Tok>& toks, size_t ti, const u32string& s, size_t si) {
  while (ti < toks.size()) {
    const Tok& t = toks[ti];
    if (t.kind == Tok::Star) {
      if (ti + 1 == toks.size()) return true;
      for (size_t k = si; k <= s.size(); ++k) if (match_from(toks, ti + 1, s, k)) return true;
      return false;
    }
    if (si >= s.size() || !one(t, s[si])) return false;
    ++ti;
    ++si;
  }
  return si == s.size();
}

}  // namespace

bool fnmatchcase(std::string_view name, std::string_view pat) {
  return match_from(translate(decode(pat)), 0, decode(name), 0);
}

}  // namespace max::gate::py
