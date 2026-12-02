#include "wake/wake.hpp"

#include <algorithm>
#include <optional>
#include <set>
#include <tuple>

#include <nlohmann/json.hpp>

#include "core/text.hpp"
#include "core/util.hpp"

namespace max::wake {

using namespace max::text;

const std::vector<std::string> kDefaultAliases = {"hey max", "hay max", "hey macs", "hey mac's", "hey marks", "hey maxx",
                                                  "hi max",  "ok max",  "okay max", "yo max",     "hello max", "hey mac"};
// Moonshine hears "Hey Max" as these when the room is noisy.  Matched exactly (score 100), never fuzzily: "a max" would
// otherwise also catch "at max" ("at max volume") and "okay mask" would catch "okay mas".
const std::vector<std::string> kDefaultStrictAliases = {"a max", "amax", "hey mask", "okay mask", "a mask", "paymax", "kmax"};
const std::vector<std::string> kDefaultNames = {"max", "maxx", "maks"};
// Measured on the synthetic bare-"Max" set (tools/make_wake_wavs.ps1, max_wake_bench): what Moonshine says instead of "Max" when it
// misses, and that nobody says alone in a room.
// Rejected: mac (never came out of "Max" in the synthetic set, but 17 of 18 clips of the word "Mac" did: +1.4% false wakes), next, thanks,
// match, mask, marks, matt, yes, amen: common words or names, which come out of ordinary single words as often as out of "Max".
const std::vector<std::string> kDefaultShortAliases = {"amex", "amx", "mats", "mets"};

namespace {

const std::set<std::wstring> kLeadFillers = {L"uh", L"um", L"er", L"so", L"well", L"oh", L"and", L"but", L"then", L"yeah", L"hmm", L"right", L"in"};  // "in": Moonshine's "In Max" for a quiet call (12-01, score 100, rejected twice)

std::set<std::wstring> words(std::wstring_view s) {
  std::set<std::wstring> out;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && s[i] == L' ') ++i;
    size_t j = i;
    while (j < s.size() && s[j] != L' ') ++j;
    if (j > i) out.emplace(s.substr(i, j - i));
    i = j;
  }
  return out;
}

const std::set<std::wstring> kNotAddressedNext = words(
    L"is was has had said says always never loves likes wants got just also and who whose out volume speed level "
    L"power capacity size value brightness setting settings heart rate payne planck headroom limit length weight "
    L"temperature score points damage pane pain paint");  // "Max Payne" as Moonshine spells it
const std::set<std::wstring> kNotVocativePrev = words(
    L"to the a an at of for on in up full mad my his her its their our your with by from as than is was are were be "
    L"that this and or but too so very hey hi hello ok okay yo it's its volume speed level power brightness capacity "
    L"setting size value out");
const std::set<std::wstring> kDangling = words(
    L"open close to the a an and for search play switch show set turn increase decrease my of with into at type "
    L"write click select choose pick put start launch about is whats find watch make or but if your our his their "
    L"from by as than");
constexpr std::wstring_view kVocativePunct = L",?!.;:";
constexpr std::wstring_view kLeadingJunk = L",.;:!?-–—…";

struct Token {
  std::wstring tok;
  size_t start, end;
};

bool token_char(wchar_t c) { return c == L'\'' || c == 0x2019 || is_word_char(c); }

std::vector<Token> tokenize(std::wstring_view s) {
  std::vector<Token> out;
  size_t i = 0;
  while (i < s.size()) {
    if (!token_char(s[i])) {
      ++i;
      continue;
    }
    size_t j = i;
    while (j < s.size() && token_char(s[j])) ++j;
    std::wstring t;
    for (size_t k = i; k < j; ++k) {
      wchar_t c = s[k];
      if (c == L'\'' || c == 0x2019 || c == L'_') continue;
      t.push_back(lower(c));
    }
    if (!t.empty()) out.push_back({t, i, j});
    i = j;
  }
  return out;
}

bool leading_junk(wchar_t c) { return is_space_char(c) || kLeadingJunk.find(c) != std::wstring_view::npos; }

// _LEADING_JUNK_RE.sub("", transcript[end:]).strip()
std::wstring remainder_after(std::wstring_view s, size_t end_char) {
  std::wstring_view rest = s.substr(end_char);
  size_t a = 0;
  while (a < rest.size() && leading_junk(rest[a])) ++a;
  return strip(rest.substr(a));
}

struct M {
  bool matched = false;
  std::wstring remainder;
  int words = 0;
  bool trailing = false;
  const char* via = "";
};

std::wstring join_tokens(const std::vector<Token>& t, size_t a, size_t b) {
  std::wstring s;
  for (size_t i = a; i < b; ++i) s += t[i].tok;
  return s;
}

M match_alias(std::wstring_view transcript, const std::vector<Token>& tokens, const std::vector<std::string>& aliases,
              double threshold, int max_lead_words) {
  std::vector<std::vector<std::wstring>> alias_tokens;
  std::set<std::wstring> seen;
  for (const auto& alias : aliases) {
    auto toks = tokenize(widen(alias));
    if (toks.empty()) continue;
    std::wstring key;
    std::vector<std::wstring> ts;
    for (size_t i = 0; i < toks.size(); ++i) {
      key += (i ? L" " : L"") + toks[i].tok;
      ts.push_back(toks[i].tok);
    }
    if (seen.insert(key).second) alias_tokens.push_back(std::move(ts));
  }
  std::optional<std::pair<double, size_t>> best;
  long last_start = std::min<long>(max_lead_words, static_cast<long>(tokens.size()) - 1);
  for (long start = 0; start <= last_start; ++start) {
    for (const auto& toks : alias_tokens) {
      std::wstring flat;
      for (const auto& t : toks) flat += t;
      if (start > 0 && flat == L"amax") continue;  // "a max" is the greeting only at the very start ("set a max of 5")
      // Python iterates the set {len(toks), 1} in ascending order (small ints hash to themselves).
      std::vector<size_t> sizes{toks.size()};
      if (flat.size() >= 6 && toks.size() > 1) sizes.insert(sizes.begin(), 1);
      for (size_t size : sizes) {
        if (static_cast<size_t>(start) + size > tokens.size()) continue;
        std::wstring window = join_tokens(tokens, static_cast<size_t>(start), static_cast<size_t>(start) + size);
        double score = fuzzy_ratio(window, flat);
        if (score >= threshold && (!best || score > best->first)) best = {score, static_cast<size_t>(start) + size};
      }
    }
    if (best) break;
  }
  if (!best) return {};
  size_t end_index = best->second;
  M m;
  m.matched = true;
  m.remainder = remainder_after(transcript, tokens[end_index - 1].end);
  m.words = static_cast<int>(end_index);
  return m;
}

bool explicit_vocative(std::wstring_view t, size_t end_char) {
  return end_char < t.size() && kVocativePunct.find(t[end_char]) != std::wstring_view::npos;
}

bool in_names(const std::wstring& tok, const std::vector<std::wstring>& names) {
  return std::find(names.begin(), names.end(), tok) != names.end();
}

M match_leading_name(std::wstring_view transcript, const std::vector<Token>& tokens, const std::vector<std::wstring>& names,
                     int max_lead_words) {
  long last = std::min<long>(max_lead_words, static_cast<long>(tokens.size()) - 1);
  for (long lead = 0; lead <= last; ++lead) {
    bool bad = false;
    for (long i = 0; i < lead; ++i)
      if (!kLeadFillers.count(tokens[static_cast<size_t>(i)].tok)) bad = true;
    if (bad) break;
    const Token& t = tokens[static_cast<size_t>(lead)];
    if (!in_names(t.tok, names)) continue;
    if (static_cast<size_t>(lead) + 1 < tokens.size() && !explicit_vocative(transcript, t.end)) {
      if (kNotAddressedNext.count(tokens[static_cast<size_t>(lead) + 1].tok)) return {};
    }
    M m;
    m.matched = true;
    m.remainder = remainder_after(transcript, t.end);
    m.words = static_cast<int>(lead) + 1;
    return m;
  }
  return {};
}

M match_trailing_name(std::wstring_view transcript, const std::vector<Token>& tokens,
                      const std::vector<std::wstring>& names, int max_words) {
  if (tokens.size() < 2 || tokens.size() > static_cast<size_t>(std::max(max_words, 0)) || !in_names(tokens.back().tok, names))
    return {};
  const Token& prev = tokens[tokens.size() - 2];
  size_t name_start = tokens.back().start;
  bool comma = transcript.substr(prev.end, name_start - prev.end).find(L',') != std::wstring_view::npos;
  if (prev.tok == L"mad" || (kNotVocativePrev.count(prev.tok) && !comma)) return {};
  M m;
  m.matched = true;
  m.remainder = strip(rstrip_chars(transcript.substr(0, name_start), L" \t,;:-–—…"));
  m.words = static_cast<int>(tokens.size());
  m.trailing = true;
  return m;
}

const std::set<std::wstring> kGreetings = {L"hey", L"hi", L"hello", L"ok", L"okay", L"yo", L"hay"};

// The name anywhere in a sentence ("Thanks, Max. Open Chrome", "so hey Max what time is it", "what is that Max").  Stricter than the leading and
// trailing forms because a mid-sentence "max" is often a noun: it needs a comma or sentence punctuation next to it, or a greeting before it,
// or to be the last word; the usual rejections (kNotAddressedNext, kNotVocativePrev, "mad max") apply.  The remainder is what was said around it.
M match_name_anywhere(std::wstring_view transcript, const std::vector<Token>& tokens, const std::vector<std::wstring>& names) {
  for (size_t i = 0; i < tokens.size(); ++i) {
    if (!in_names(tokens[i].tok, names)) continue;
    const bool last = i + 1 == tokens.size();
    const bool punct_after = explicit_vocative(transcript, tokens[i].end);
    bool comma_before = false;
    std::wstring prev;
    if (i > 0) {
      prev = tokens[i - 1].tok;
      comma_before = transcript.substr(tokens[i - 1].end, tokens[i].start - tokens[i - 1].end).find(L',') != std::wstring_view::npos;
    }
    const bool greeting = kGreetings.count(prev) > 0;
    if (prev == L"mad") continue;
    if (!greeting && !comma_before && kNotVocativePrev.count(prev)) continue;
    if (!last && !punct_after && kNotAddressedNext.count(tokens[i + 1].tok)) continue;
    if (!(punct_after || comma_before || greeting || (last && i > 0))) continue;
    const size_t pre_end = greeting ? tokens[i - 1].start : tokens[i].start;
    std::wstring pre = strip(rstrip_chars(transcript.substr(0, pre_end), L" \t,;:-\u2013\u2014\u2026"));
    std::wstring post = remainder_after(transcript, tokens[i].end);
    M m;
    m.matched = true;
    m.remainder = pre.empty() ? post : (post.empty() ? pre : pre + L" " + post);
    m.words = static_cast<int>(i) + 1;
    m.trailing = true;  // the remainder is built from both sides: never strip leading words of a re-transcript
    m.via = "name anywhere";
    return m;
  }
  return {};
}

}  // namespace

double fuzzy_ratio(std::wstring_view a, std::wstring_view b) {
  size_t la = a.size(), lb = b.size();
  size_t lensum = la + lb;
  if (lensum == 0) return 100.0;
  std::vector<size_t> prev(lb + 1, 0), cur(lb + 1, 0);
  for (size_t i = 1; i <= la; ++i) {
    for (size_t j = 1; j <= lb; ++j) cur[j] = a[i - 1] == b[j - 1] ? prev[j - 1] + 1 : std::max(prev[j], cur[j - 1]);
    std::swap(prev, cur);
  }
  size_t lcs = prev[lb];
  size_t dist = lensum - 2 * lcs;
  double norm_dist = static_cast<double>(dist) / static_cast<double>(lensum);
  return (1.0 - norm_dist) * 100.0;
}

std::string normalize(std::string_view text) {
  std::wstring out;
  for (const auto& t : tokenize(widen(text))) {
    if (!out.empty()) out.push_back(L' ');
    out += t.tok;
  }
  return narrow(out);
}

WakeMatch match_wake_detail(std::string_view transcript_utf8, const std::vector<std::string>& aliases, double threshold,
                            int max_lead_words, const std::vector<std::string>& names, int trailing_max_words,
                            const std::vector<std::string>& strict_aliases) {
  std::wstring transcript = widen(transcript_utf8);
  auto tokens = tokenize(transcript);
  WakeMatch out;
  if (tokens.empty()) return out;
  std::vector<std::wstring> wnames;
  for (const auto& n : names) wnames.push_back(widen(n));
  M m = match_alias(transcript, tokens, aliases, threshold, max_lead_words);
  m.via = "alias";
  if (!m.matched && !strict_aliases.empty()) {
    m = match_alias(transcript, tokens, strict_aliases, 100.0, max_lead_words);
    m.via = "strict alias";
  }
  if (!m.matched && !names.empty()) {
    m = match_leading_name(transcript, tokens, wnames, max_lead_words);
    m.via = "name";
    if (!m.matched) {
      m = match_trailing_name(transcript, tokens, wnames, trailing_max_words);
      m.via = "trailing name";
    }
  }
  out.matched = m.matched;
  out.remainder = narrow(m.remainder);
  out.words = m.words;
  out.trailing = m.trailing;
  if (m.matched) out.via = m.via;
  return out;
}

bool ends_with_dangling_word(std::string_view text, const std::vector<std::string>& extra) {
  auto tokens = tokenize(widen(text));
  if (tokens.empty()) return false;
  const std::wstring& last = tokens.back().tok;
  if (kDangling.count(last)) return true;
  for (const auto& e : extra)
    if (widen(e) == last) return true;
  return false;
}

namespace {
const std::set<std::wstring> kTrailingOpen = words(
    L"in on um uh er erm hmm like then also because which who what where when how why can could would should will i you we "
    L"he she they there here some any each every than so plus not ");
const std::set<std::wstring> kOpeners = words(
    L"what whats what's when where who whos who's how hows how's why which is are was do does did can could will would should have has "
    L"open close play pause resume stop skip next previous mute unmute search google find look show tell give read set turn put "
    L"switch launch start remind add create make send call text email write take go increase decrease volume what's "
    L"yes yeah yep no nope okay ok sure cancel thanks thank please and but");
const std::set<std::wstring> kBareComplete = words(L"yes yeah yep no nope stop cancel okay ok sure thanks pause resume mute unmute next previous");
}  // namespace

Completeness utterance_completeness(std::string_view text) {
  std::wstring w = widen(text);
  const auto trimmed = strip(w);
  if (trimmed.empty()) return Completeness::Neutral;
  const wchar_t tail = trimmed.back();
  if (tail == L',' || tail == L':' || tail == L';' || tail == 0x2026 || trimmed.ends_with(L"..") || tail == L'-') return Completeness::Unfinished;
  const auto tokens = tokenize(trimmed);
  if (tokens.empty()) return Completeness::Neutral;
  const std::wstring& last = tokens.back().tok;
  if (kDangling.count(last) || kTrailingOpen.count(last)) return Completeness::Unfinished;
  if (tokens.size() == 1) return kBareComplete.count(last) ? Completeness::Complete : Completeness::Neutral;
  const std::wstring& first = tokens.front().tok;
  // "and tomorrow?" / "but why?": a follow-up that starts on a conjunction counts when it is a question or a sentence end.
  if (first == L"and" || first == L"but") return (tail == L'?' || tail == L'.') && tokens.size() >= 2 ? Completeness::Complete : Completeness::Neutral;
  if (kOpeners.count(first) && tokens.size() >= 2) return Completeness::Complete;
  return Completeness::Neutral;
}

std::string strip_leading_words(std::string_view text_utf8, int n) {
  std::wstring text = widen(text_utf8);
  auto tokens = tokenize(text);
  if (n <= 0) return narrow(strip(text));
  if (static_cast<size_t>(n) >= tokens.size()) return {};
  return narrow(remainder_after(text, tokens[static_cast<size_t>(n) - 1].end));
}

WakeMatcher WakeMatcher::from_config(const nlohmann::json& cfg) {
  WakeMatcher m;
  nlohmann::json wake = nlohmann::json::object();
  if (cfg.is_object() && cfg.contains("wake") && cfg["wake"].is_object()) wake = cfg["wake"];
  bool has_aliases = wake.contains("aliases") && wake["aliases"].is_array() && !wake["aliases"].empty();
  if (has_aliases) m.aliases = wake["aliases"].get<std::vector<std::string>>();
  m.strict_aliases = has_aliases ? std::vector<std::string>{} : kDefaultStrictAliases;
  if (wake.contains("strict_aliases") && wake["strict_aliases"].is_array()) m.strict_aliases = wake["strict_aliases"].get<std::vector<std::string>>();
  std::vector<std::string> default_names = has_aliases ? std::vector<std::string>{} : kDefaultNames;
  std::vector<std::string> names = default_names;
  if (wake.contains("names")) {
    names.clear();
    if (wake["names"].is_array())
      for (const auto& n : wake["names"]) names.push_back(narrow(lower(widen(n.get<std::string>()))));
  } else {
    names.clear();
    for (const auto& n : default_names) names.push_back(narrow(lower(widen(n))));
  }
  m.names = names;
  m.threshold = wake.value("threshold", kDefaultThreshold);
  m.max_lead_words = wake.value("max_lead_words", kDefaultMaxLeadWords);
  m.trailing_max_words = wake.value("trailing_max_words", kDefaultTrailingMaxWords);
  if (wake.contains("short_aliases") && wake["short_aliases"].is_array()) {
    m.short_aliases.clear();
    for (const auto& a : wake["short_aliases"]) m.short_aliases.push_back(narrow(lower(widen(a.get<std::string>()))));
  }
  m.short_max_ms = wake.value("short_max_ms", kDefaultShortMaxMs);
  m.short_max_words = wake.value("short_max_words", kDefaultShortMaxWords);
  m.name_anywhere = wake.value("name_anywhere", true);
  m.repeat_wake = wake.value("repeat_wake", true);
  m.near_miss_score = wake.value("repeat_min_score", kDefaultNearMissScore);
  m.repeat_window_s = wake.value("repeat_window_s", kDefaultRepeatWindowS);
  return m;
}

namespace {
// Best fuzzy score of any greeting / name window near the start (for the diagnostics line; not used to decide).
void best_window_score(std::string_view transcript, const std::vector<std::string>& aliases, const std::vector<std::string>& names,
                       int max_lead_words, double& score, std::string& alias) {
  const auto tokens = tokenize(widen(transcript));
  score = 0;
  if (tokens.empty()) return;
  const long last_start = std::min<long>(max_lead_words, static_cast<long>(tokens.size()) - 1);
  for (long start = 0; start <= last_start; ++start) {
    const size_t st = static_cast<size_t>(start);
    for (const auto& a : aliases) {
      const auto at = tokenize(widen(a));
      if (at.empty() || st + at.size() > tokens.size()) continue;
      std::wstring flat;
      for (const auto& t : at) flat += t.tok;
      const double sc = fuzzy_ratio(join_tokens(tokens, st, st + at.size()), flat);
      if (sc > score) {
        score = sc;
        alias = a;
      }
    }
    for (const auto& n : names) {
      const double sc = fuzzy_ratio(tokens[st].tok, widen(n));
      if (sc > score) {
        score = sc;
        alias = n;
      }
    }
  }
}
}  // namespace

// "Max, Max" / "Hey Max Max": the name said twice is one call, not a command that starts with "Max".
void strip_repeated_names(std::string_view transcript, const std::vector<std::string>& names, WakeMatch& r) {
  if (!r.matched || r.trailing || names.empty()) return;
  const std::wstring t = widen(transcript);
  const auto tokens = tokenize(t);
  std::vector<std::wstring> wnames;
  for (const auto& n : names) wnames.push_back(widen(n));
  size_t idx = static_cast<size_t>(r.words);
  bool stripped = false;
  while (idx < tokens.size() && in_names(tokens[idx].tok, wnames) && !(idx + 1 < tokens.size() && kNotAddressedNext.count(tokens[idx + 1].tok))) {
    ++idx;
    stripped = true;
  }
  if (!stripped) return;
  r.words = static_cast<int>(idx);
  r.remainder = narrow(remainder_after(t, tokens[idx - 1].end));
}

// The plain matcher: exactly the Python behaviour (pinned by the exported corpus).
WakeMatch WakeMatcher::match(std::string_view transcript) const {
  WakeMatch r = match_wake_detail(transcript, aliases, threshold, max_lead_words, names, trailing_max_words, strict_aliases);
  if (r.matched && r.via.empty()) r.via = "name";
  best_window_score(transcript, aliases, names, max_lead_words, r.best_score, r.best_alias);
  return r;
}

bool WakeMatcher::is_short_near_miss(const WakeMatch& m, std::string_view transcript, double speech_s) const {
  if (!repeat_wake || m.matched || speech_s <= 0 || speech_s * 1000.0 > short_max_ms) return false;
  const auto tokens = tokenize(widen(transcript));
  return !tokens.empty() && tokens.size() <= static_cast<size_t>(std::max(short_max_words, 0)) && m.best_score >= near_miss_score;
}

WakeMatch WakeMatcher::match(std::string_view transcript, double speech_s) const {
  WakeMatch r = match(transcript);
  strip_repeated_names(transcript, names, r);
  if (!r.matched && name_anywhere && !names.empty()) {
    const std::wstring wt = widen(transcript);
    std::vector<std::wstring> wnames;
    for (const auto& n : names) wnames.push_back(widen(n));
    M m = match_name_anywhere(wt, tokenize(wt), wnames);
    if (m.matched) {
      r.matched = true;
      r.remainder = narrow(m.remainder);
      r.words = m.words;
      r.trailing = true;
      r.via = m.via;
      r.best_score = std::max(r.best_score, 100.0);
    }
  }
  if (!r.matched && !short_aliases.empty() && speech_s > 0 && speech_s * 1000.0 <= short_max_ms) {
    const auto tokens = tokenize(widen(transcript));
    if (!tokens.empty() && tokens.size() <= static_cast<size_t>(std::max(short_max_words, 0))) {
      bool all = true;
      for (const auto& t : tokens) {
        bool in = false;
        for (const auto& a : short_aliases)
          if (widen(a) == t.tok) in = true;
        if (!in) all = false;
      }
      if (all) {
        r.matched = true;
        r.remainder.clear();
        r.words = static_cast<int>(tokens.size());
        r.via = "short alias";
        r.best_score = std::max(r.best_score, 100.0);
        r.best_alias = narrow(tokens.front().tok);
      }
    }
  }
  return r;
}

}  // namespace max::wake
