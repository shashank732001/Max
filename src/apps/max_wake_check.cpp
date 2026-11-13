// max_wake_check "<transcript>": prints the wake-matcher decision as JSON (default aliases, names and threshold).
#include <windows.h>

#include <cstdio>
#include <iostream>

#include <nlohmann/json.hpp>

#include "core/util.hpp"
#include "wake/wake.hpp"

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  if (argc < 2) {
    std::fprintf(stderr, "usage: max_wake_check \"transcript\"\n");
    return 2;
  }
  auto m = max::wake::match_wake_detail(max::narrow(argv[1]));
  std::cout << nlohmann::json{{"matched", m.matched}, {"remainder", m.remainder}, {"words", m.words}, {"trailing", m.trailing}}.dump()
            << std::endl;
  return m.matched ? 0 : 1;
}
