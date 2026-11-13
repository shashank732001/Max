// Scripted Memory operations (JSON in, JSON out) used by the parity tests and tools/brain_memory_crosscheck.py.
// The vault is test-only: cheapest Argon2 parameters, no Windows account binding, injected clock.
#pragma once
#include <nlohmann/json.hpp>

namespace max {
/// script: {"dir", "pass", "ops": [{"op": "create|unlock|lock|remember|forget|log|context|set_secret|get_secret|rollover", ...,
/// "at": "YYYY-MM-DD HH:MM"}]}.  Returns one result object per op.
nlohmann::ordered_json run_memory_script(const nlohmann::ordered_json& script);
}  // namespace max
