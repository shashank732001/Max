// maxapp: the computer-control wiring that AppRunner (max.exe / MaxApp.exe) uses when kGateApprovedForTools is true:
// GateAuthorizer built from the config + the desktop tools bound to the gate's approved-window lookup.  It lives here (not
// inline in runner.cpp) so the test-only tests\e2e\max_e2e.exe can instantiate exactly the same wiring with the real Brain
// without a window, a microphone or the shipped flag.  The template parameter is the compile-time decision: the shipped
// program passes kGateApprovedForTools; only the e2e test executable passes true by itself.
#pragma once
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "app/gate_authorizer.hpp"
#include "app/wiring.hpp"
#include "brain/brain.hpp"
#include "brain/tools.hpp"
#include "core/config.hpp"

namespace max::app {

/// What the host program provides to the gate (speech and audit); everything else is derived from the config.
struct ComputerControlHost {
  std::function<void(const std::string&)> say;                 // spoken confirmation prompt
  std::function<std::optional<std::string>(double)> listen;    // one utterance (timeout seconds)
  std::function<void(const std::string&)> chime;               // may be empty
  std::function<void(const gate::Json&)> audit;                // the single audit writer
  std::function<bool(const std::string&)> console_confirm;     // REPEAT-tier console Enter (empty = none)
  std::function<void()> unanswered;                            // a confirmation got no answer in time: end the turn (may be empty)
  std::mutex* dialog_lock = nullptr;
  std::filesystem::path root;                                  // Max's folder: config.toml, data\ (vault), models
  std::filesystem::path exe_dir;                               // folder of the running executable (protected like Max's own)
};

/// The GateAuthorizer exactly as the app builds it (policy from the config, real foreground window, UI-Automation pre-check,
/// protected program folders).
std::shared_ptr<GateAuthorizer> make_gate_authorizer(const Json& cfg, const brain::BrainConfig& bc, const ComputerControlHost& host);

/// Register the desktop tools in `registry`, bound to the gate's approved-window lookup.
void attach_desktop_tools(brain::SimpleToolRegistry& registry, const std::shared_ptr<GateAuthorizer>& gate);

/// choose_brain_wiring + the desktop tools: what the app does after the memory tools are registered.  Sets `bc.tools`.
template <bool Approved>
BrainWiring wire_computer_control(const Json& cfg, brain::BrainConfig& bc, brain::SimpleToolRegistry& registry,
                                  const ComputerControlHost& host) {
  const std::vector<std::string> configured_tools = bc.tools;
  BrainWiring wiring = choose_brain_wiring<Approved>(configured_tools, [&] { return make_gate_authorizer(cfg, bc, host); });
  if (wiring.gate) attach_desktop_tools(registry, wiring.gate);
  bc.tools = wiring.tools;
  return wiring;
}

}  // namespace max::app
