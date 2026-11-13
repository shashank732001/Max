// maxbrain: Max's system prompt (port of persona.py; the persona text itself is generated from the Python file).
#pragma once
#include <string>

namespace max::brain {

/// e.g. "Thursday 12 November 2026, 3:41 PM (India Standard Time)" for the local time now.
std::string now_text();
/// One short paragraph of facts about the machine.
std::string machine_facts(const std::string& username, const std::string& home);
/// Assemble the full system prompt.  Empty `now` / `username` mean "current local time" / %USERNAME%.
std::string build_system_prompt(const std::string& memory_context, const std::string& home, const std::string& now = {},
                                const std::string& username = {});

}  // namespace max::brain
