#include "app/ui_hook.hpp"

#if __has_include("desktop/ui_automation.hpp")
#include "desktop/ui_automation.hpp"
#define MAX_UI_HOOK 1
#endif

namespace max::app {

#ifdef MAX_UI_HOOK
bool ui_automation_available() { return true; }

UiCheckResult desktop_ui_check(const std::string& tool, const nlohmann::json& input) {
  UiCheckResult r;
  auto info = desktop::resolve_ui_target(tool, input);
  if (!info) {
    r.kind = UiCheckResult::Kind::Unresolved;
    return r;
  }
  r.element = info->name.empty() ? info->automation_id : info->name;
  r.window = info->window_title.empty() ? info->process : info->window_title;
  desktop::Foreground win;
  win.hwnd = info->hwnd;
  win.process = info->process;
  win.title = info->window_title;
  switch (desktop::classify_ui_action(tool, *info, win)) {
    case desktop::UiActionRisk::Send: r.kind = UiCheckResult::Kind::Send; break;
    case desktop::UiActionRisk::Delete: r.kind = UiCheckResult::Kind::Delete; break;
    default: r.kind = UiCheckResult::Kind::Normal; break;
  }
  return r;
}
#else
bool ui_automation_available() { return false; }
UiCheckResult desktop_ui_check(const std::string&, const nlohmann::json&) {
  UiCheckResult r;
  r.kind = UiCheckResult::Kind::Unresolved;
  return r;
}
#endif

}  // namespace max::app
