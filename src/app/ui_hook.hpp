// maxapp: glue between GateAuthorizer's UI-Automation pre-check and maxdesktop (resolve_ui_target / classify_ui_action).
#pragma once
#include "app/gate_authorizer.hpp"

namespace max::app {

/// True when this build has the desktop UI-Automation symbols (src/desktop/ui_automation.hpp exists).  When false,
/// desktop_ui_check() denies every acting UI call as Unresolved (fail closed) instead of letting it through unchecked.
bool ui_automation_available();

/// GateDeps::ui_check for the real desktop tools: resolve the element (read-only), then classify it.
UiCheckResult desktop_ui_check(const std::string& tool, const nlohmann::json& input);

}  // namespace max::app
