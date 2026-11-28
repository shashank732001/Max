#include "brain/authorizer.hpp"

#include "brain/messages.hpp"

namespace max::brain {

AuthDecision DenyAll::authorize(const std::string&, const nlohmann::ordered_json&) {
  return AuthDecision{false, "Tools are switched off in this build: nothing may run yet.", std::nullopt};
}

AuthDecision AllowList::authorize(const std::string& tool_name, const nlohmann::ordered_json&) {
  if (tool_name == "mcp__max__remember" || tool_name == "mcp__max__forget" || tool_name == "mcp__max__recall" ||
      tool_name == "mcp__max__forget_all" || tool_name == "mcp__max__clear_cache")
    return AuthDecision{true, {}, std::nullopt};
  return AuthDecision{false, kMsgGateDenied, std::nullopt};
}

}  // namespace max::brain
