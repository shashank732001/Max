// maxcore: the wake log, a small separate file (data\wake.log) that holds only what the wake path did, in plain sentences with a
// timestamp: listening started / stopped (and why), the microphone opened / lost / reopened, the level while idle, every utterance
// (length, peak, what the keyword spotter scored, what the speech model heard, the wake decision and its reason) and every watchdog
// recovery.  The owner opens it from the tray ("Wake log") to see why Max did not wake.  Nothing said after the wake is written: a
// command is only "command captured (N s)".  Rolling: wake.log is cut at max_bytes and the previous one is kept as wake.log.1.
#pragma once
#include <cstdint>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace max {

struct WakeLogOptions {
  std::filesystem::path file;      // empty = nowhere to write
  uint64_t max_bytes = 2'000'000;  // wake.log is rolled to wake.log.1 when a line would exceed this
  bool enabled = true;             // [wake] log
};

/// The default state of [wake] log (read in code: it is not in config_defaults()).
inline constexpr bool kDefaultWakeLog = true;
/// [wake] log from a configuration (true when the key is absent or not a boolean).
bool wake_log_enabled_in(const nlohmann::json& cfg);

/// Start writing (thread safe, may be called again: a different file switches to it).  Lines written before the first open (the
/// window app starts before the data folder is known) are kept, up to 64, and written first.
void wake_log_open(const WakeLogOptions& opts);
void wake_log_close();
bool wake_log_on();
/// Where the wake log is (or would be) written; empty before wake_log_open().
std::filesystem::path wake_log_path();
/// One line: "2026-11-25 23:10:44.096  tag      message".  The text is scrubbed like every log line.
void wake_log_write(std::string_view tag, std::string_view message);

template <class... A>
void wake_log(std::string_view tag, std::format_string<A...> fmt, A&&... a) {
  wake_log_write(tag, std::format(fmt, std::forward<A>(a)...));
}

}  // namespace max
