// --demo: a scripted stand-in for AppRunner (screenshots and the smoke test).  It plays states, chat lines, a confirmation and
// one fake passphrase request through the real prompt dialog.  It never opens a vault, a microphone or Claude.
#pragma once
#include <atomic>
#include <functional>
#include <string>

#include "app/interfaces.hpp"

namespace max::gui {

using StateSink = std::function<void(const std::string& state, const std::string& detail)>;

/// Runs the script until `stop` is set (or the passphrase dialog is cancelled).  Returns the exit code (0, or 130 when
/// the passphrase was cancelled, as the real runner does).
int run_demo(const StateSink& on_state, app::Prompts& prompts, const std::atomic<bool>& stop);

}  // namespace max::gui
