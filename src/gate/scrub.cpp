// maxgate: vault.scrub (A9) with the PCRE2 engine: registered secrets (maxcore registry) then the pattern rules of
// vault.py _SCRUB_RULES, in the same order, each with re.I.  maxcore's own scrub uses std::regex and has to chunk long text,
// which changes the output on very long runs; the gate needs the exact Python result.
#include "core/scrub.hpp"
#include "gate/internal.hpp"

namespace max::gate {

using py::Regex;

std::string scrub(const std::string& text) {
  struct Rule {
    const Regex* rx;
    int group;  // 0 = replacement is just [REDACTED]; n = keep group n first
    const char* mid;
    const char* tail;
  };
  static const std::vector<Rule> rules = [] {
    std::vector<Rule> r;
    auto add = [&](const char* pat, int group, const char* mid, const char* tail) {
      r.push_back({&Regex::get(pat, py::RE_I), group, mid, tail});
    };
    add(R"RX(\b(?:sk|pk|rk)[-_](?:live[-_]|test[-_]|proj[-_]|ant[-_]api\d\d[-_])?[A-Za-z0-9_-]{16,})RX", 0, "", "");
    add(R"RX(\b(?:xi-api-key|x-api-key|api[-_ ]?key|authorization|proxy-authorization)\s*[:=]\s*(?:bearer\s+|basic\s+)?\S+)RX", 0, "", "");
    add(R"RX(\bbearer\s+[A-Za-z0-9._~+/=-]{12,})RX", 0, "", "");
    add(R"RX(\beyJ[\w-]+\.[\w-]+\.[\w-]+)RX", 0, "", "");
    add(R"RX(\b(password|passwd|pwd|passphrase|pass phrase|passcode|pin(?: code| number)?|secret|token|api key|security code|cvv)\b\s*(?:is|was|=|:|to|equals)\s*[^.,;\n]{1,64})RX",
        1, " ", "");
    add(R"RX(-(?:password|credential|token|apikey|secret|accesskey)\s+\S+)RX", 0, "", "");
    add(R"RX(convertto-securestring\s+(?:-string\s+)?\S+)RX", 0, "", "");
    add(R"RX((\b[a-z][a-z0-9+.-]*://)[^/\s:@]+:[^/\s@]+@)RX", 1, "", "@");
    add(R"RX(\b(?:\d[ -]?){13,19}\b)RX", 0, "", "");
    add(R"RX(\b[0-9a-f]{32,}\b)RX", 0, "", "");
    add(R"RX([A-Za-z0-9+/_-]{40,}={0,2})RX", 0, "", "");
    return r;
  }();
  std::string out = max::scrub_registered(text);
  for (const Rule& r : rules) {
    out = r.rx->sub(out, [&](const py::ReMatch& m) {
      return (r.group ? m.str(static_cast<size_t>(r.group)) : std::string()) + r.mid + "[REDACTED]" + r.tail;
    });
  }
  return out;
}

}  // namespace max::gate
