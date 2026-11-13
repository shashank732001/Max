// maxapp: compile-time build flags.
#pragma once

namespace max::app {

// ---------------------------------------------------------------------------------------------------------------------
// kGateApprovedForTools: the SAFETY SWITCH for computer control (shell, files, web, desktop tools).
//
// false = the risk gate port (maxgate) has NOT passed its review.  The app then uses the memory-tools-only AllowList and
//         passes NO built-in tools (Bash, PowerShell, Read, Write, ...) to the Claude CLI, whatever config.toml or the
//         command line says.  There is deliberately no flag, environment variable or config key that overrides this.
// true  = the lead architect flips this constant after the gate review; the app then wires GateAuthorizer + the
//         configured tool list.
// ---------------------------------------------------------------------------------------------------------------------
inline constexpr bool kGateApprovedForTools = false;

}  // namespace max::app
