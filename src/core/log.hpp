// maxcore: rotating file logger.  Every message passes through scrub() first, so no secret reaches the file.
#pragma once
#include <cstdint>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>

namespace max {

enum class LogLevel { Debug = 10, Info = 20, Warning = 30, Error = 40 };

LogLevel parse_log_level(std::string_view name, LogLevel fallback = LogLevel::Info);

struct LogOptions {
  std::filesystem::path file;       // empty = no file
  uint64_t max_bytes = 1'000'000;   // rotate when the file would exceed this (0 = never)
  int backups = 3;                  // max.log.1 .. max.log.N
  LogLevel level = LogLevel::Info;
  bool console = false;             // also write to stderr
};

/// Configure the process-wide logger (thread safe).  Called once at start-up; may be called again.
void log_configure(const LogOptions& opts);
void log_close();
void log_write(LogLevel level, std::string_view component, std::string_view message);

template <class... A>
void log_info(std::string_view component, std::format_string<A...> fmt, A&&... a) {
  log_write(LogLevel::Info, component, std::format(fmt, std::forward<A>(a)...));
}
template <class... A>
void log_warn(std::string_view component, std::format_string<A...> fmt, A&&... a) {
  log_write(LogLevel::Warning, component, std::format(fmt, std::forward<A>(a)...));
}
template <class... A>
void log_error(std::string_view component, std::format_string<A...> fmt, A&&... a) {
  log_write(LogLevel::Error, component, std::format(fmt, std::forward<A>(a)...));
}
template <class... A>
void log_debug(std::string_view component, std::format_string<A...> fmt, A&&... a) {
  log_write(LogLevel::Debug, component, std::format(fmt, std::forward<A>(a)...));
}

}  // namespace max
