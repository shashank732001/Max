// maxapp: `max.exe --check`: an environment checklist (config, security config, models, mic, speakers, voice, Claude login,
// vault, gate self-test, build flags), one row per check.
#pragma once
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

#include "core/config.hpp"

namespace max::app {

struct CheckRow {
  std::string name;
  bool ok = false;
  std::string detail;
};

std::vector<CheckRow> run_checks(const Json& cfg, const std::optional<std::filesystem::path>& data_dir_override);
/// "[ok] name: detail" / "[!!] ..." lines; true when every row passed.
bool print_checklist(const std::vector<CheckRow>& rows, std::ostream& out);

}  // namespace max::app
