// desktop_system_status: a read-only snapshot of the PC.  format_status() is pure (tests need no hardware); collect() is Win32.
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace max::desktop {

struct DriveFact {
  std::string name;  // e.g. "C:\\"
  uint64_t free_bytes = 0, total_bytes = 0;
};

/// Every probe that failed is left empty and prints as "unavailable".
struct StatusFacts {
  std::string local_time;  // "Mon 2026-12-07 14:30"
  std::optional<int> battery_pct;
  std::optional<bool> on_ac;
  std::optional<double> cpu_pct;
  std::optional<uint64_t> ram_used, ram_total;
  std::optional<std::vector<DriveFact>> drives;
  std::optional<bool> online;
  std::optional<uint64_t> uptime_s;
  std::optional<std::pair<std::string, std::string>> foreground;      // process, title (other-process text)
  std::optional<std::vector<std::pair<std::string, uint64_t>>> top;  // process, working set bytes
};

inline constexpr size_t kStatusMaxChars = 2000;
inline constexpr size_t kStatusTextMax = 80;

/// Control characters become spaces and the text is cut to kStatusTextMax bytes (on a UTF-8 boundary).
std::string sanitize_foreign(const std::string& s);

/// The text block (first line labels it as data); at most kStatusMaxChars.
std::string format_status(const StatusFacts& f);

/// Probes this machine (takes about 200 ms for the CPU sample); never throws.
StatusFacts collect_status();

}  // namespace max::desktop
