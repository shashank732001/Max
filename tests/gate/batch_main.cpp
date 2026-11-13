// max_gate_batch: differential-testing worker.  Reads one JSON object per stdin line, writes one JSON line per input.
//   {"k":"assess","t":tool,"i":input,"cx":{ctx},"f":facts,"st":state}  ->  {"v":[decision,rules,reason,summary,challenge],"us":N}
//                                                                          or {"v":{"exc":"..."},"us":N}
//   {"k":"trace", ... a stateful trace as in stateful.jsonl ...}         ->  {"v":[act,...],"us":N}
// Used by tools/gate_diff.py (Python gate = oracle).  Output is ASCII-only JSON so Python reads lone surrogates back.
// Every exception that escapes is reported as {"v":{"exc":...}} (it is a finding, never swallowed silently).
#include <chrono>
#include <cstdio>
#include <iostream>
#include <string>

#include "gate/internal.hpp"
#include "parity.hpp"

int main() {
  std::ios::sync_with_stdio(false);
  std::string line;
  while (std::getline(std::cin, line)) {
    if (line.empty()) continue;
    max::gate::Json out = max::gate::Json::object();
    auto t0 = std::chrono::steady_clock::now();
    try {
      max::gate::Json row = max::gate::parse_python_json(line);
      const std::string k = row.value("k", std::string("assess"));
      if (k == "trace") out["v"] = max::gate::parity::trace_acts(row);
      else out["v"] = max::gate::parity::assess_row(row);
    } catch (const std::exception& e) {
      out["v"] = max::gate::Json::object({{"exc", std::string("batch: ") + e.what()}});
    } catch (...) {
      out["v"] = max::gate::Json::object({{"exc", "batch: non-std exception"}});
    }
    out["us"] = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    std::string s;
    try {
      s = max::gate::json_dumps(out);
    } catch (...) {
      s = "{\"v\":{\"exc\":\"batch: dump failed\"},\"us\":0}";
    }
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
  }
  return 0;
}
