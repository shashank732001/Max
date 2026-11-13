// maxgate: the relaxed profile (docs/SECURITY_POLICY_V2.md): re-tiering of the strict hits, taint, desktop tools.
#pragma once
#include "gate/assess.hpp"
#include "gate/shell.hpp"

namespace max::gate {

std::vector<std::pair<std::set<std::string>, std::string>> key_combos(const std::string& keys);   // _key_combos
std::vector<std::string> encoded_commands(const std::string& command);                             // _encoded_commands
std::string profile_from_config(const Json& value, bool missing = false);                          // profile_from_config
std::string taint_source(const std::string& tool, const Json& inp, const PolicyContext& ctx, const Json* facts = nullptr);
std::set<std::string> download_targets(const std::string& cmd, const PolicyContext& ctx);          // _download_targets
std::string py_repr(const Json& v);                                                                // repr() of a JSON value

}  // namespace max::gate
