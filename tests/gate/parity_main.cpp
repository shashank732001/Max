// max_gate_parity: replays a gate corpus against the C++ gate and prints rows / mismatches / the first N mismatches.
// Usage: max_gate_parity [--corpus lib|json|helpers|assess|hits|stateful|regress|regress_traces|fuzz|fuzz_traces|all] [--first N] [--dir corpus-dir]
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "parity.hpp"

int main(int argc, char** argv) {
  std::string corpus = "all", dir = GATE_CORPUS_DIR;
  size_t first = 10;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--corpus" && i + 1 < argc) corpus = argv[++i];
    else if (a == "--first" && i + 1 < argc) first = static_cast<size_t>(std::atoi(argv[++i]));
    else if (a == "--dir" && i + 1 < argc) dir = argv[++i];
    else { std::cerr << "unknown argument: " << a << "\n"; return 2; }
  }
  std::vector<std::string> names = corpus == "all" ? std::vector<std::string>{"lib", "json", "helpers", "hits", "assess", "stateful", "regress", "regress_traces", "fuzz", "fuzz_traces"} : std::vector<std::string>{corpus};
  size_t bad = 0, rows = 0;
  for (const auto& name : names) {
    try {
      auto rep = max::gate::parity::run(name, dir, first);
      std::cout << max::gate::parity::format(rep);
      bad += rep.mismatches + rep.unimplemented;
      rows += rep.rows;
    } catch (const std::exception& e) {
      std::cout << "corpus " << name << ": ERROR " << e.what() << "\n";
      ++bad;
    }
  }
  std::cout << "TOTAL rows=" << rows << " failing=" << bad << "\n";
  return bad == 0 ? 0 : 1;
}
