// maxapp: local spoken commands (port of local_command in app.py) and the model-visible interruption note.
#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace max::app {

/// "exit", "sleep", "cancel", "done" or "" (none) for a transcript.
std::string local_command(std::string_view text);
/// Model-visible prefix for a turn that interrupted the previous answer.
std::string interrupt_note(const std::vector<std::string>& spoken);
/// A random phrase from `options` that differs from `last` whenever there is more than one.
std::string pick_varied(const std::vector<std::string>& options, const std::string& last);

}  // namespace max::app
