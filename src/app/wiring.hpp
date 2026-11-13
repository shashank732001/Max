// maxapp: which authorizer and which built-in tools the brain gets.  The selection is a compile-time decision on
// kGateApprovedForTools; nothing at run time (config, command line, environment) can change it.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "app/build_flags.hpp"
#include "app/gate_authorizer.hpp"
#include "brain/authorizer.hpp"

namespace max::app {

struct BrainWiring {
  std::shared_ptr<brain::Authorizer> authorizer;
  std::shared_ptr<GateAuthorizer> gate;   // set only when the gate is approved for tools
  std::vector<std::string> tools;         // built-in tools passed to the CLI (--tools)
  bool computer_control = false;
};

/// `Approved` is kGateApprovedForTools in the shipped program.  The template parameter exists so the unit tests can show
/// what the approved path would select; there is no run-time way to pick it.
template <bool Approved>
BrainWiring choose_brain_wiring(const std::vector<std::string>& configured_tools,
                                const std::function<std::shared_ptr<GateAuthorizer>()>& make_gate) {
  BrainWiring w;
  if constexpr (Approved) {
    w.gate = make_gate();
    w.authorizer = w.gate;
    w.tools = configured_tools;
    w.computer_control = true;
  } else {
    (void)configured_tools;
    (void)make_gate;
    w.authorizer = std::make_shared<brain::AllowList>();  // exactly remember / forget / recall
    w.tools.clear();                                      // no Bash, PowerShell, Read, Write, ... at all
    w.computer_control = false;
  }
  return w;
}

inline constexpr const char* kComputerControlDisabledLine =
    "Computer control is disabled in this build pending the gate review: Max can talk and use his memory, "
    "but cannot run commands or touch files or windows.";

}  // namespace max::app
