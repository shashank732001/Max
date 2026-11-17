#include "app/computer_control.hpp"

#include "app/ui_hook.hpp"
#include "core/util.hpp"
#include "desktop/desktop.hpp"

namespace max::app {

std::shared_ptr<GateAuthorizer> make_gate_authorizer(const Json& cfg, const brain::BrainConfig& bc, const ComputerControlHost& host) {
  GateDeps gd;
  gd.say = host.say;
  gd.listen = host.listen;
  gd.chime = host.chime;
  gd.audit = host.audit;
  gd.dialog_lock = host.dialog_lock;
  gd.unanswered = host.unanswered;
  gd.foreground = []() -> std::optional<gate::Fg> {
    auto f = desktop::foreground_info();
    if (!f) return std::nullopt;
    gate::Fg g;
    g.hwnd = f->hwnd;
    g.process = f->process;
    g.title = f->title;
    g.cls = f->cls;
    g.pid = f->pid;
    return g;
  };
  gd.ui_check = desktop_ui_check;
  if (section(cfg, "gate").value("require_console_for_repeat", false) && host.console_confirm) gd.console_confirm = host.console_confirm;
  const std::string home = narrow(brain::user_home().wstring());
  // Protected as Max's own: the config root (config.toml, data vault, models) plus the folder of the running executable
  // (max.exe / MaxApp.exe, DLLs, models) and the config root itself.
  std::vector<std::string> self = protected_program_roots(host.exe_dir, host.root, home);
  return std::make_shared<GateAuthorizer>(
      make_policy_context(cfg, narrow(host.root.wstring()), narrow(brain::resolve_cwd(bc).wstring()), self), gd);
}

void attach_desktop_tools(brain::SimpleToolRegistry& registry, const std::shared_ptr<GateAuthorizer>& gate) {
  desktop::DesktopDeps dd;
  dd.foreground = [] { return desktop::foreground_info(); };
  dd.approved = [w = std::weak_ptr<GateAuthorizer>(gate)](const std::string& tool, const nlohmann::json& in) -> std::optional<intptr_t> {
    auto g = w.lock();
    if (!g) return std::nullopt;
    auto h = g->approved_hwnd(tool, nlohmann::ordered_json::parse(in.dump()));
    return h ? std::optional<intptr_t>(static_cast<intptr_t>(*h)) : std::nullopt;
  };
  desktop::register_desktop_tools(registry, dd);
}

}  // namespace max::app
