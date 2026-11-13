// maxgate: assess() -- the pure policy decision for one tool call (riskgate.py `assess`).
#pragma once
#include <initializer_list>
#include <stdexcept>

#include "gate/internal.hpp"

namespace max::gate {

/// Thrown by code paths that are not ported yet (never swallowed by assess(): an unported profile must not "fail closed"
/// into a wrong verdict that would be mistaken for parity).
struct NotPorted : std::runtime_error {
  using std::runtime_error::runtime_error;
};

std::optional<std::string> field(const Json& inp, std::initializer_list<const char*> names);  // _field
std::vector<Hit> file_hits(const std::string& tool, const std::string& raw, const std::string& mode, const PolicyContext& ctx, const Roots& r,
                           const Json* facts, bool edit = false);
std::vector<std::string> mcp_words(const std::string& name);
std::vector<Hit> assess_hits(const std::string& tool, const Json& inp, const PolicyContext& ctx, const Json* facts);  // strict profile
std::vector<Hit> assess_relaxed(const std::string& tool, const Json& inp, const PolicyContext& ctx, const Json* facts, const RelaxState* state);
Verdict make_verdict(const std::vector<Hit>& hits, const std::string& tool, const Json& inp);                         // _verdict
Verdict assess(const std::string& tool, const Json& input, const PolicyContext& ctx, const Json* facts = nullptr, const RelaxState* state = nullptr);
std::vector<std::string> extract_paths(const std::string& tool, const Json& input, const PolicyContext& ctx);

}  // namespace max::gate
