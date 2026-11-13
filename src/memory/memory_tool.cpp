// max_memory_tool: runs a JSON script of Memory operations against a (throwaway) vault folder and writes one result
// per operation.  Used by tools/brain_memory_crosscheck.py to compare the C++ Memory with the Python one.
//   max_memory_tool.exe script.json out.json
#include <fstream>
#include <iostream>

#include "memory/memory_script.hpp"

int main(int argc, char** argv) {
  if (argc < 3) {
    std::cerr << "usage: max_memory_tool script.json out.json" << std::endl;
    return 2;
  }
  std::ifstream in(argv[1], std::ios::binary);
  auto script = nlohmann::ordered_json::parse(in);
  auto results = max::run_memory_script(script);
  std::ofstream out(argv[2], std::ios::binary | std::ios::trunc);
  out << results.dump(-1, ' ', false);
  return 0;
}
