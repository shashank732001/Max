// max_desktop.exe <tool> <json-args> [--i-am-testing]: call one desktop tool and print the result (manual testing only).
// type_text / press_keys are refused unless --i-am-testing is given.  Screenshots print only their size.
#include <windows.h>
#include <psapi.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>

#include "desktop/desktop.hpp"

int main(int argc, char** argv) {
  bool testing = false;
  std::vector<std::string> pos;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--i-am-testing") == 0) testing = true;
    else pos.emplace_back(argv[i]);
  }
  if (pos.empty()) {
    std::cerr << "usage: max_desktop <tool> [json-args] [--i-am-testing]\n"
                 "tools: list_windows focus_window open_app press_keys type_text set_volume screenshot close_window window_state clipboard\n";
    return 2;
  }
  std::string tool = pos[0];
  if (tool.rfind("desktop_", 0) != 0) tool = "desktop_" + tool;
  if ((tool == "desktop_type_text" || tool == "desktop_press_keys") && !testing) {
    std::cerr << "refused: " << tool << " sends input to the window in front; pass --i-am-testing to allow it\n";
    return 3;
  }
  nlohmann::json args = nlohmann::json::object();
  if (pos.size() > 1) {
    args = nlohmann::json::parse(pos[1], nullptr, false);
    if (args.is_discarded() || !args.is_object()) {
      std::cerr << "arguments must be a JSON object\n";
      return 2;
    }
  }
  max::brain::SimpleToolRegistry reg;
  max::desktop::register_desktop_tools(reg);
  const auto r = reg.call(tool, args);
  std::cout << (r.is_error ? "ERROR: " : "") << r.text << "\n";
  for (const auto& im : r.images) std::cout << "[image " << im.mime_type << ", " << im.data_base64.size() * 3 / 4 << " bytes]\n";
  if (const char* m = std::getenv("MAX_DESKTOP_MEM"); m && std::string(m) == "1") {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc))
      std::cerr << "[mem] peak working set " << pmc.PeakWorkingSetSize / 1024 << " KB, working set " << pmc.WorkingSetSize / 1024
                << " KB, private " << pmc.PrivateUsage / 1024 << " KB\n";
  }
  return r.is_error ? 1 : 0;
}
