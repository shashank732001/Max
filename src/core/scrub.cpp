#include "core/scrub.hpp"

#include <algorithm>
#include <mutex>
#include <regex>
#include <set>
#include <vector>

namespace max {

namespace {

std::mutex g_mu;
std::set<std::string> g_secrets;

struct Rule {
  std::regex re;
  std::string repl;
};

const std::vector<Rule>& rules() {
  static const std::vector<Rule> r = [] {
    constexpr auto I = std::regex::ECMAScript | std::regex::icase | std::regex::optimize;
    const std::string R = "[REDACTED]";
    std::vector<Rule> v;
    v.push_back({std::regex(R"(\b(?:sk|pk|rk)[-_](?:live[-_]|test[-_]|proj[-_]|ant[-_]api\d\d[-_])?[A-Za-z0-9_-]{16,})", I), R});
    v.push_back({std::regex(R"(\b(?:xi-api-key|x-api-key|api[-_ ]?key|authorization|proxy-authorization)\s*[:=]\s*(?:bearer\s+|basic\s+)?\S+)", I), R});
    v.push_back({std::regex(R"(\bbearer\s+[A-Za-z0-9._~+/=-]{12,})", I), R});
    v.push_back({std::regex(R"(\beyJ[\w-]+\.[\w-]+\.[\w-]+)", I), R});
    v.push_back({std::regex(R"(\b(password|passwd|pwd|passphrase|pass phrase|passcode|pin(?: code| number)?|secret|token|api key|security code|cvv)\b\s*(?:is|was|=|:|to|equals)\s*[^.,;\n]{1,64})", I), "$1 " + R});
    v.push_back({std::regex(R"(-(?:password|credential|token|apikey|secret|accesskey)\s+\S+)", I), R});
    v.push_back({std::regex(R"(convertto-securestring\s+(?:-string\s+)?\S+)", I), R});
    v.push_back({std::regex(R"((\b[a-z][a-z0-9+.-]*://)[^/\s:@]+:[^/\s@]+@)", I), "$1" + R + "@"});
    v.push_back({std::regex(R"(\b(?:\d[ -]?){13,19}\b)", I), R});
    v.push_back({std::regex(R"(\b[0-9a-f]{32,}\b)", I), R});
    v.push_back({std::regex(R"([A-Za-z0-9+/_-]{40,}={0,2})", I), R});
    return v;
  }();
  return r;
}

char fold(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; }

std::string replace_ci(const std::string& text, const std::string& needle) {
  if (needle.empty() || text.size() < needle.size()) return text;
  std::string out;
  size_t i = 0;
  while (i < text.size()) {
    if (i + needle.size() <= text.size() &&
        std::equal(needle.begin(), needle.end(), text.begin() + static_cast<std::ptrdiff_t>(i),
                   [](char a, char b) { return fold(a) == fold(b); })) {
      out += "[REDACTED]";
      i += needle.size();
    } else {
      out.push_back(text[i++]);
    }
  }
  return out;
}

// std::regex recurses per character on some patterns; keep every call on a bounded input.
std::string apply_rules(std::string s) {
  for (const auto& r : rules()) s = std::regex_replace(s, r.re, r.repl);
  return s;
}

}  // namespace

void register_secret(std::string_view value) {
  if (value.size() >= 8) {
    std::lock_guard lk(g_mu);
    g_secrets.emplace(value);
  }
}

void clear_registered_secrets() {
  std::lock_guard lk(g_mu);
  g_secrets.clear();
}

std::string scrub_registered(std::string_view text) {
  std::string out(text);
  std::vector<std::string> values;
  {
    std::lock_guard lk(g_mu);
    values.assign(g_secrets.begin(), g_secrets.end());
  }
  std::sort(values.begin(), values.end(), [](const auto& a, const auto& b) { return a.size() > b.size(); });
  for (const auto& v : values) out = replace_ci(out, v);
  return out;
}

std::string scrub(std::string_view text) {
  std::string out = scrub_registered(text);

  constexpr size_t kChunk = 2048;
  if (out.size() <= kChunk) return apply_rules(std::move(out));
  // Long text: process in chunks cut at whitespace so no ordinary token is split.
  std::string result;
  size_t pos = 0;
  while (pos < out.size()) {
    size_t end = std::min(out.size(), pos + kChunk);
    if (end < out.size()) {
      size_t ws = out.find_last_of(" \n\t", end);
      if (ws != std::string::npos && ws > pos) end = ws + 1;
    }
    result += apply_rules(out.substr(pos, end - pos));
    pos = end;
  }
  return result;
}

}  // namespace max
