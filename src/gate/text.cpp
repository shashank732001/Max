// maxgate: spoken-text helpers, URL rule (B4), answer / challenge classification (B6), audit redaction (B8).
// Ports of the corresponding sections of riskgate.py.
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <limits>
#include <set>

#include "core/scrub.hpp"
#include "gate/internal.hpp"
#include "vault/crypto.hpp"

namespace max::gate {

using py::Regex;

const char* decision_name(Decision d) {
  switch (d) {
    case Decision::Allow: return "ALLOW";
    case Decision::Confirm: return "CONFIRM";
    case Decision::Repeat: return "REPEAT";
    default: return "DENY";
  }
}

const char* const MSG_DENY =
    "This action is blocked by Max's security policy and cannot be performed even if the user asks. Do not attempt a workaround.";
const char* const MSG_DECLINED = "The user declined this action. Do not retry it or an equivalent action unless the user asks again.";
const char* const MSG_TIMEOUT = "No confirmation was received; the action was not performed.";
const char* const MSG_ERROR = "The security check failed, so the action was not performed.";

const std::vector<std::string> WORDS = py::split_ws(
    "amber anchor wizard arrow badger bamboo banjo beacon biscuit canyon carbon castle cedar cobalt comet copper "
    "coral crystal dolphin trumpet falcon forest glacier granite harbor helmet island jasmine jungle kettle lantern "
    "lemon magnet maple marble meadow mirror nickel orbit otter panda pepper pickle planet raven puzzle rocket "
    "saddle salmon silver tiger timber tomato tunnel velvet violin walnut window zebra yogurt cactus hammer pillow "
    "igloo");

// ---------------------------------------------------------------- spoken text helpers
std::string strip_ctl(const std::string& text) {
  std::u32string out;
  for (char32_t ch : py::decode(text)) if (py::isprintable(py::chr(ch)) || ch == U' ') out.push_back(ch);
  return py::strip(py::encode(out));
}

std::string shorten(const std::string& text, size_t limit) {
  std::string joined = py::join(py::split_ws(text), " ");
  return py::strip(py::slice(strip_ctl(scrub(joined)), std::nullopt, static_cast<long long>(limit)));
}

std::string limit_words(const std::string& text0, size_t max_words, size_t max_chars) {
  std::vector<std::string> words = py::split_ws(text0);
  if (words.size() > max_words) words.resize(max_words);
  std::string text = py::join(words, " ");
  if (py::len(text) <= max_chars) return text;
  std::string cut = py::slice(text, std::nullopt, static_cast<long long>(max_chars));
  size_t sp = cut.rfind(' ');
  return sp == std::string::npos ? cut : cut.substr(0, sp);
}

std::string speak_path(const std::optional<std::string>& path_opt, const PolicyContext& ctx) {
  if (!path_opt || path_opt->empty()) return "an unknown location";
  const std::string& path = *path_opt;
  Roots r = roots_of(ctx);
  static const std::map<std::string, std::string> names = {{"desktop", "Desktop"}, {"documents", "Documents"}, {"downloads", "Downloads"},
                                                           {"pictures", "Pictures"}, {"music", "Music"}, {"videos", "Videos"}, {"appdata", "AppData"}};
  auto name_of = [&](const std::string& c) { auto it = names.find(c); return it == names.end() ? c : it->second; };
  if (path == r.home) return "your home folder";
  if (path == r.windir) return "the Windows folder";
  if (path == r.pf || path == r.pf86) return "Program Files";
  if (Regex::get(R"([a-z]:\\)").fullmatch(path)) return "the " + py::upper(py::slice(path, 0, 1)) + " drive";
  std::vector<std::string> parts;
  for (auto& c : py::split(path, "\\")) if (!c.empty()) parts.push_back(c);
  if (parts.empty()) return "an unknown location";
  if (under(path, r.home)) {
    std::vector<std::string> rel;
    for (auto& c : py::split(path.substr(r.home.size()), "\\")) if (!c.empty()) rel.push_back(c);
    if (rel.size() == 1) {
      auto it = names.find(rel[0]);
      std::string text = it != names.end() ? it->second : rel[0] + " in your home folder";
      return py::slice(strip_ctl(scrub(text)), std::nullopt, 40);
    }
  }
  std::vector<std::string> shown;
  for (size_t i = parts.size() > 2 ? parts.size() - 2 : 0; i < parts.size(); ++i) shown.push_back(name_of(parts[i]));
  std::string text = shown.size() == 1 ? shown[0] : shown[1] + " in " + shown[0];
  return py::slice(strip_ctl(scrub(text)), std::nullopt, 40);
}

// ---------------------------------------------------------------- URL rule (B4)
namespace {
const char* const NET_BLOCKS[] = {"127.0.0.0/8", "10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "169.254.0.0/16",
                                  "0.0.0.0/8", "::1/128", "fc00::/7", "fe80::/10"};
bool in_blocks(const py::IpAddress& a) {
  for (const char* b : NET_BLOCKS) if (py::ip_in_network(a, b)) return true;
  return false;
}
}  // namespace

std::vector<Hit> url_hits(const std::string& url) {
  std::string scheme, host, path, query;
  bool userinfo = false;
  try {
    py::SplitResult parts = py::urlsplit(py::strip(url));
    host = py::lower(parts.hostname().value_or(""));
    scheme = py::lower(parts.scheme);
    userinfo = parts.netloc.find('@') != std::string::npos;
    path = parts.path;
    query = parts.query;
  } catch (const py::ValueError&) {
    return {Hit{CONFIRM, "URL-RULE", "open an unreadable web address"}};
  }
  if (!url_problem(url, scheme, host, userinfo, path, query)) return {};
  return {Hit{CONFIRM, "URL-RULE", "fetch a page from " + shorten(host.empty() ? url : host, 40)}};
}

std::optional<std::string> url_problem(const std::string&, const std::string& scheme, const std::string& host, bool userinfo,
                                       const std::string& path, const std::string& query) {
  if (scheme != "http" && scheme != "https") return "scheme";
  if (userinfo) return "userinfo";
  if (py::len(query) > 128) return "long query";
  static const Regex& run = Regex::get(R"([A-Za-z0-9+/_=-]{48,})");
  if (run.search(path + "?" + query)) return "exfil-looking run";
  if (host.empty() || host == "localhost" || py::ends_with(host, ".local") || host.find('.') == std::string::npos) return "local host";
  static const Regex& numeric = Regex::get(R"((?:^|\.)(?:0x[0-9a-f]+|\d+)$)");
  auto addr = py::ip_address(host);
  if (numeric.search(host)) {
    if (!addr) return "numeric host";
    return in_blocks(*addr) ? std::optional<std::string>("private ip") : std::nullopt;
  }
  if (!addr) return std::nullopt;
  return in_blocks(*addr) ? std::optional<std::string>("private ip") : std::nullopt;
}

bool exfil_url(const std::string& url) {
  if (py::len(url) > 400) return true;
  py::SplitResult parts;
  try { parts = py::urlsplit(py::strip(url)); } catch (const py::ValueError&) { return true; }
  static const Regex& sep = Regex::get(R"([&;])");
  static const Regex& run = Regex::get(R"([A-Za-z0-9+/=_-]{48,})");
  for (const std::string& chunk : sep.split(parts.query + "&" + parts.fragment)) {
    size_t eq = chunk.find('=');
    std::string value = eq == std::string::npos ? chunk : chunk.substr(eq + 1);
    if (run.search(value)) return true;
  }
  return false;
}

// ---------------------------------------------------------------- answers (B6)
namespace {
const std::set<std::string> FILLERS = {"uh", "um", "er", "hmm", "ah", "oh", "well", "so", "okay", "ok", "max", "hey"};
const std::set<std::string> NO_UNI = {"no", "nope", "nah", "stop", "cancel", "don't", "dont", "wait", "abort", "nevermind", "negative"};
const std::set<std::string> NO_BI = {"do not", "hold on", "never mind", "not now", "no way"};
const std::set<std::string> YES = {"yes", "yeah", "yep", "yup", "yes please", "sure", "sure go ahead", "go ahead", "do it", "yes do it", "go for it",
                                   "proceed", "confirm", "confirmed", "affirmative", "correct", "that's right", "yes go ahead", "ok go ahead",
                                   "okay go ahead", "yes that's right"};
const std::set<std::string> TRAIL = {"please", "max", "thanks"};
const std::set<std::string> QUALIFIERS = {"only", "instead", "except"};
const std::set<std::string> ECHO_WORDS = {"say", "says", "said", "confirm", "to"};

bool is_echo(const std::vector<std::string>& words, const std::vector<std::string>& prompts) {
  std::string heard = py::join(words, " ");
  for (const auto& p : prompts) if (!p.empty() && py::difflib_ratio(heard, prompt_key(p)) > 0.6) return true;
  return false;
}
}  // namespace

std::vector<std::string> normalise_answer(const std::string& answer) {
  static const Regex& rx = Regex::get(R"([^\w\s'])");
  std::vector<std::string> words = py::split_ws(rx.sub(py::lower(answer), " "));
  size_t k = 0;
  while (k < words.size() && FILLERS.count(words[k])) ++k;
  words.erase(words.begin(), words.begin() + static_cast<std::ptrdiff_t>(k));
  return words;
}

bool has_no_term(const std::vector<std::string>& words) {
  for (const auto& w : words) if (NO_UNI.count(w)) return true;
  for (size_t i = 0; i + 1 < words.size(); ++i) if (NO_BI.count(words[i] + " " + words[i + 1])) return true;
  return false;
}

std::string prompt_key(const std::string& prompt) {
  static const Regex& rx = Regex::get(R"([^\w\s'])");
  return py::join(py::split_ws(rx.sub(py::lower(prompt), " ")), " ");
}

std::string classify_answer(const std::string& answer, const std::string& prompt, const std::string& retry_prompt) {
  std::vector<std::string> words = normalise_answer(answer);
  if (words.empty()) return "unclear";
  if (is_echo(words, {prompt, retry_prompt})) return "unclear";
  if (has_no_term(words)) return "no";
  bool qual = false;
  for (const auto& w : words) if (QUALIFIERS.count(w)) qual = true;
  if (qual || (words.size() >= 2 && words[0] == "yes" && words[1] == "but") || words[0] == "but") return "no";
  while (words.size() > 1 && TRAIL.count(words.back())) words.pop_back();
  return (words.size() <= 6 && YES.count(py::join(words, " "))) ? "yes" : "unclear";
}

std::string declined_message(const std::string& reply) {
  std::vector<std::string> words = normalise_answer(reply);
  bool qual = false;
  for (const auto& w : words) if (QUALIFIERS.count(w)) qual = true;
  if (qual || (words.size() >= 2 && words[0] == "yes" && words[1] == "but"))
    return std::string(MSG_DECLINED) + " The user said: \"" + py::slice(scrub(reply), std::nullopt, 120) + "\"";
  return MSG_DECLINED;
}

bool tok_match(const std::string& tok, const std::string& word) { return py::difflib_ratio(tok, word) >= 0.75; }

// C++ only (GateCallbacks::lenient_answers).  Only ever asked after classify_answer found nothing clear, so it can turn an
// "unclear" into a yes or a no but never overrides a decline, a qualifier or an echo of Max's own question.
std::string classify_answer_lenient(const std::string& answer, const std::string& prompt, const std::string& retry_prompt) {
  static const std::set<std::string> kNo = {"never", "not", "skip", "leave", "wrong", "incorrect", "refuse", "deny", "negative", "nope", "nah"};
  // Words that say yes by themselves ...
  static const std::set<std::string> kCore = {"yes", "yeah", "yea", "yep", "yup", "ya", "yay", "sure", "ok", "okay", "k", "absolutely", "definitely",
                                              "certainly", "affirmative", "proceed", "confirm", "confirmed", "correct", "right", "alright", "fine",
                                              "ahead", "continue", "good", "works", "course"};
  // ... and words that may surround them.
  static const std::set<std::string> kSoft = {"do", "it", "go", "on", "for", "sir", "thanks", "thank", "you", "that's", "thats", "that", "is", "the", "a",
                                              "just", "now", "then", "so", "well", "max", "hey", "uh", "um", "er", "hmm", "ah", "oh", "sounds", "of",
                                              "i", "please", "yes", "this", "one", "go", "ahead", "me", "thing"};
  // Not normalise_answer(): it drops a leading "ok" / "okay" as filler, which would leave a bare "OK." with nothing in it.
  static const Regex& rx = Regex::get(R"([^\w\s'])");
  std::vector<std::string> words = py::split_ws(rx.sub(py::lower(answer), " "));
  if (words.empty() || words.size() > 8) return "unclear";
  if (is_echo(words, {prompt, retry_prompt})) return "unclear";
  if (has_no_term(words)) return "no";
  for (const auto& w : words) if (kNo.count(w)) return "no";
  for (const auto& w : words) if (QUALIFIERS.count(w)) return "no";
  if (words[0] == "but") return "no";
  bool core = false;
  for (size_t i = 0; i < words.size(); ++i) {
    const std::string& w = words[i];
    if (kCore.count(w)) core = true;
    else if (w == "it" && i > 0 && (words[i - 1] == "do" || words[i - 1] == "for")) core = true;  // "do it", "go for it"
    else if (!kSoft.count(w)) return "unclear";
  }
  return core ? "yes" : "unclear";
}

namespace {
bool challenge_matches_at(const std::string& answer, const std::string& challenge, const std::string& prompt, const std::string& retry_prompt,
                          double tok_min, double all_min) {
  std::vector<std::string> words = normalise_answer(answer);
  if (words.empty() || has_no_term(words)) return false;
  std::vector<std::string> targets = py::split_ws(challenge);
  std::set<size_t> used;
  std::vector<std::string> matched;
  for (const auto& target : targets) {
    std::optional<size_t> best;
    for (size_t k = 0; k < words.size(); ++k) if (!used.count(k) && py::difflib_ratio(words[k], target) >= tok_min) { best = k; break; }
    if (!best) return false;
    used.insert(*best);
    matched.push_back(words[*best]);
  }
  std::vector<std::string> rest;
  for (size_t k = 0; k < words.size(); ++k) if (!used.count(k)) rest.push_back(words[k]);
  if (rest.size() > 3) return false;
  for (const auto& w : rest) if (ECHO_WORDS.count(w)) return false;
  // _echoes_prompt_wording
  if (rest.size() >= 2) {
    std::set<std::string> challenge_words(targets.begin(), targets.end());
    std::string heard = py::join(rest, " ");
    for (const std::string* pr : {&prompt, &retry_prompt}) {
      std::vector<std::string> wording_words;
      for (const auto& w : py::split_ws(prompt_key(*pr))) if (!challenge_words.count(w)) wording_words.push_back(w);
      std::string wording = py::join(wording_words, " ");
      if (!wording.empty() && py::difflib_ratio(heard, wording) > 0.6) return false;
    }
  }
  return py::difflib_ratio(py::join(matched, " "), challenge) >= all_min;
}
}  // namespace

bool challenge_matches(const std::string& answer, const std::string& challenge, const std::string& prompt, const std::string& retry_prompt) {
  return challenge_matches_at(answer, challenge, prompt, retry_prompt, 0.75, 0.8);
}

// C++ only (GateCallbacks::lenient_answers): the same checks (no decline, nothing but the two words and a little filler, no echo of
// the prompt) with room for the small misspellings a speech decoder makes of a rare word ("ambar anker" for "amber anchor").
bool challenge_matches_lenient(const std::string& answer, const std::string& challenge, const std::string& prompt, const std::string& retry_prompt) {
  return challenge_matches_at(answer, challenge, prompt, retry_prompt, 0.6, 0.72);
}

// ---------------------------------------------------------------- canonical form / hashing / audit redaction (B8)
std::string sha256_hex(std::string_view data) {
  // Python: text.encode("utf-8", "replace") -- a lone surrogate (kept as 3-byte WTF-8 here) becomes "?"
  std::string fixed;
  fixed.reserve(data.size());
  for (size_t i = 0; i < data.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(data[i]);
    if (c == 0xED && i + 2 < data.size() + 0 && (static_cast<unsigned char>(data[i + 1]) & 0xE0) == 0xA0) { fixed.push_back('?'); i += 2; }
    else fixed.push_back(static_cast<char>(c));
  }
  max::crypto::ByteSpan span(reinterpret_cast<const uint8_t*>(fixed.data()), fixed.size());
  return max::hex(max::crypto::sha256(span).data(), 32);
}

namespace {

void dump_str(const std::string& s, std::string& out) {
  out.push_back('"');
  for (char32_t c : py::decode(s)) {
    switch (c) {
      case U'"': out += "\\\""; break;
      case U'\\': out += "\\\\"; break;
      case U'\n': out += "\\n"; break;
      case U'\r': out += "\\r"; break;
      case U'\t': out += "\\t"; break;
      case U'\b': out += "\\b"; break;
      case U'\f': out += "\\f"; break;
      default:
        if (c < 0x20 || c > 0x7E) {
          char buf[16];
          if (c >= 0x10000) {
            char32_t v = c - 0x10000;
            std::snprintf(buf, sizeof buf, "\\u%04x\\u%04x", 0xD800 + static_cast<unsigned>(v >> 10), 0xDC00 + static_cast<unsigned>(v & 0x3FF));
          } else {
            std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
          }
          out += buf;
        } else out.push_back(static_cast<char>(c));
    }
  }
  out.push_back('"');
}

void dump(const Json& v, std::string& out, bool sort_keys = true, int depth = 0) {
  if (depth > 1000) throw py::ValueError("RecursionError: JSON value nested too deeply");  // Python: RecursionError
  if (v.is_null()) out += "null";
  else if (v.is_boolean()) out += v.get<bool>() ? "true" : "false";
  else if (v.is_number_unsigned()) out += std::to_string(v.get<unsigned long long>());
  else if (v.is_number_integer()) out += std::to_string(v.get<long long>());
  else if (v.is_number_float()) out += py::json_float_repr(v.get<double>());
  else if (v.is_binary() && v.get_binary().has_subtype() && v.get_binary().subtype() == 0x42)
    out.append(reinterpret_cast<const char*>(v.get_binary().data()), v.get_binary().size());  // big integer literal
  else if (v.is_string()) dump_str(v.get<std::string>(), out);
  else if (v.is_array()) {
    out.push_back('[');
    bool first = true;
    for (const auto& e : v) { if (!first) out += ", "; first = false; dump(e, out, sort_keys, depth + 1); }
    out.push_back(']');
  } else {
    std::vector<std::pair<std::string, const Json*>> items;
    for (auto it = v.begin(); it != v.end(); ++it) items.emplace_back(it.key(), &*it);
    if (sort_keys) std::sort(items.begin(), items.end(), [](auto& a, auto& b) { return a.first < b.first; });
    out.push_back('{');
    bool first = true;
    for (auto& kv : items) {
      if (!first) out += ", ";
      first = false;
      dump_str(kv.first, out);
      out += ": ";
      dump(*kv.second, out, sort_keys, depth + 1);
    }
    out.push_back('}');
  }
}

}  // namespace

std::string json_dumps_sorted(const Json& v) {
  std::string out;
  dump(v, out);
  return out;
}

std::string json_dumps(const Json& v) {
  std::string out;
  dump(v, out, false);
  return out;
}

std::string canonical(const std::string& tool, const Json& inp) { return tool + json_dumps_sorted(inp); }

std::string placeholder_challenge(const std::string& tool, const Json& inp) {
  std::string s = canonical(tool, inp);
  const std::string h = sha256_hex(s);  // applies encode('utf-8','replace') like Python
  std::array<uint8_t, 2> digest{static_cast<uint8_t>(std::stoi(h.substr(0, 2), nullptr, 16)), static_cast<uint8_t>(std::stoi(h.substr(2, 2), nullptr, 16))};
  size_t n = WORDS.size();
  size_t first = digest[0] % n, second = digest[1] % n;
  if (first == second) second = (second + 1) % n;
  return WORDS[first] + " " + WORDS[second];
}

std::string hash_text(const Json& value) {
  std::string raw = value.is_string() ? value.get<std::string>() : json_dumps_sorted(value);
  return "<" + std::to_string(py::len(raw)) + " chars sha256:" + sha256_hex(raw).substr(0, 8) + ">";
}

Json redact_input(const std::string& tool, const Json& value, const std::string& key, int depth) {
  if (depth > 6) return "<nested>";
  if (value.is_object()) {
    Json out = Json::object();
    size_t count = 0;
    for (auto it = value.begin(); it != value.end() && count < 40; ++it, ++count)
      out[py::slice(it.key(), std::nullopt, 60)] = redact_input(tool, *it, it.key(), depth + 1);
    return out;
  }
  if (value.is_array()) {
    Json out = Json::array();
    size_t count = 0;
    for (auto it = value.begin(); it != value.end() && count < 40; ++it, ++count) out.push_back(redact_input(tool, *it, key, depth + 1));
    return out;
  }
  if (value.is_string()) {
    std::string low = py::lower(tool);
    if (key == "content" || key == "new_string" || key == "old_string" || key == "edits" || py::starts_with(low, "mcp__max__") ||
        (key == "text" && py::starts_with(low, "mcp__")))
      return hash_text(value);
    return py::slice(scrub(value.get<std::string>()), std::nullopt, key == "command" ? 500 : 300);
  }
  return value;  // bool / int / float / None
}

}  // namespace max::gate

namespace max::gate {

namespace {
// A json.loads()-compatible parser (CPython 3.13, strict=True) producing the same Json shapes the gate was ported against:
//  * lone UTF-16 surrogate escapes (\ud800) are kept, as WTF-8 (3-byte form), exactly like a Python str keeps them; py::decode and
//    py::encode round-trip them.  Raw (unescaped) invalid UTF-8 and raw surrogate bytes are errors (Python would fail to decode);
//  * NaN / Infinity / -Infinity are accepted (floats); integers beyond 64 bits become a binary value (subtype 0x42) holding the digits;
//  * duplicate object keys: the last value wins, the key keeps its first position (dict semantics);
//  * nesting deeper than kMaxDepth is an error (Python raises RecursionError at about this depth); the parser is recursive but
//    depth-bounded, so a hostile document cannot overflow the stack.
constexpr int kMaxDepth = 1000;

struct PyJson {
  std::string_view t;
  size_t i = 0;

  [[noreturn]] void fail(const char* why) const { throw py::ValueError(std::string("invalid JSON: ") + why); }
  void ws() { while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r')) ++i; }
  bool lit(std::string_view w) { if (t.substr(i, w.size()) == w) { i += w.size(); return true; } return false; }

  static void put_cp(std::string& out, uint32_t c) {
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
  uint32_t hex4(size_t at) const {
    if (at + 4 > t.size()) fail("bad \\u escape");
    uint32_t v = 0;
    for (size_t k = 0; k < 4; ++k) {
      char c = t[at + k];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
      else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
      else fail("bad \\u escape");
    }
    return v;
  }
  std::string str() {  // t[i] == '"'
    ++i;
    std::string out;
    while (true) {
      if (i >= t.size()) fail("unterminated string");
      unsigned char c = static_cast<unsigned char>(t[i]);
      if (c == '"') { ++i; return out; }
      if (c < 0x20) fail("control character in string");
      if (c != '\\') {
        // validate UTF-8 (strict: no surrogates, no overlongs, <= U+10FFFF)
        size_t n = c < 0x80 ? 1 : (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3 : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
        if (!n || i + n > t.size()) fail("invalid UTF-8");
        if (n > 1) {
          uint32_t cp = c & (0xFFu >> (n + 1));
          for (size_t k = 1; k < n; ++k) {
            unsigned char cc = static_cast<unsigned char>(t[i + k]);
            if ((cc & 0xC0) != 0x80) fail("invalid UTF-8");
            cp = (cp << 6) | (cc & 0x3F);
          }
          if ((n == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) || (n == 4 && (cp < 0x10000 || cp > 0x10FFFF))) fail("invalid UTF-8");
        }
        out.append(t.substr(i, n));
        i += n;
        continue;
      }
      if (++i >= t.size()) fail("bad escape");
      char e = t[i++];
      switch (e) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
          uint32_t u = hex4(i);
          i += 4;
          if (u >= 0xD800 && u <= 0xDBFF && t.substr(i, 2) == "\\u") {
            uint32_t lo = hex4(i + 2);
            if (lo >= 0xDC00 && lo <= 0xDFFF) { u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00); i += 6; }
          }
          put_cp(out, u);
          break;
        }
        default: fail("bad escape");
      }
    }
  }
  Json num() {
    size_t s = i;
    if (t[i] == '-') ++i;
    if (i >= t.size()) fail("bad number");
    if (t[i] == '0') ++i;
    else if (t[i] >= '1' && t[i] <= '9') while (i < t.size() && t[i] >= '0' && t[i] <= '9') ++i;
    else fail("bad number");
    bool is_float = false;
    if (i + 1 < t.size() && t[i] == '.' && t[i + 1] >= '0' && t[i + 1] <= '9') {
      is_float = true;
      ++i;
      while (i < t.size() && t[i] >= '0' && t[i] <= '9') ++i;
    }
    if (i < t.size() && (t[i] == 'e' || t[i] == 'E')) {
      size_t j = i + 1;
      if (j < t.size() && (t[j] == '+' || t[j] == '-')) ++j;
      if (j < t.size() && t[j] >= '0' && t[j] <= '9') {
        while (j < t.size() && t[j] >= '0' && t[j] <= '9') ++j;
        i = j;
        is_float = true;
      }
    }
    std::string text(t.substr(s, i - s));
    if (is_float) return Json(std::strtod(text.c_str(), nullptr));
    if (text == "-0") text = "0";
    errno = 0;
    long long v = std::strtoll(text.c_str(), nullptr, 10);
    if (errno != ERANGE) return Json(v);
    errno = 0;
    if (text[0] != '-') {
      unsigned long long uv = std::strtoull(text.c_str(), nullptr, 10);
      if (errno != ERANGE) return Json(uv);
    }
    return Json::binary(std::vector<uint8_t>(text.begin(), text.end()), 0x42);
  }
  Json value(int depth) {
    if (depth > kMaxDepth) fail("too deeply nested");
    ws();
    if (i >= t.size()) fail("unexpected end");
    char c = t[i];
    if (c == '"') return Json(str());
    if (c == '{') {
      ++i;
      Json o = Json::object();
      ws();
      if (i < t.size() && t[i] == '}') { ++i; return o; }
      while (true) {
        ws();
        if (i >= t.size() || t[i] != '"') fail("expected key");
        std::string k = str();
        ws();
        if (i >= t.size() || t[i] != ':') fail("expected ':'");
        ++i;
        o[k] = value(depth + 1);
        ws();
        if (i < t.size() && t[i] == ',') { ++i; continue; }
        if (i < t.size() && t[i] == '}') { ++i; return o; }
        fail("expected ',' or '}'");
      }
    }
    if (c == '[') {
      ++i;
      Json a = Json::array();
      ws();
      if (i < t.size() && t[i] == ']') { ++i; return a; }
      while (true) {
        a.push_back(value(depth + 1));
        ws();
        if (i < t.size() && t[i] == ',') { ++i; continue; }
        if (i < t.size() && t[i] == ']') { ++i; return a; }
        fail("expected ',' or ']'");
      }
    }
    if (c == 't' && lit("true")) return Json(true);
    if (c == 'f' && lit("false")) return Json(false);
    if (c == 'n' && lit("null")) return Json(nullptr);
    if (c == 'N' && lit("NaN")) return Json(std::numeric_limits<double>::quiet_NaN());
    if (c == 'I' && lit("Infinity")) return Json(std::numeric_limits<double>::infinity());
    if (c == '-' && lit("-Infinity")) return Json(-std::numeric_limits<double>::infinity());
    if (c == '-' || (c >= '0' && c <= '9')) return num();
    fail("unexpected character");
  }
};
}  // namespace

Json parse_python_json(std::string_view text) {
  PyJson p{text};
  Json v = p.value(0);
  p.ws();
  if (p.i != text.size()) p.fail("extra data");
  return v;
}

}  // namespace max::gate
