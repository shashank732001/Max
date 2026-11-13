#include "core/log.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <mutex>

#include "core/scrub.hpp"
#include "core/util.hpp"

namespace max {

namespace {
std::mutex g_mu;
LogOptions g_opts;
bool g_configured = false;

const char* level_name(LogLevel l) {
  switch (l) {
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Info: return "INFO";
    case LogLevel::Warning: return "WARNING";
    default: return "ERROR";
  }
}

std::string timestamp() {
  SYSTEMTIME st;
  GetLocalTime(&st);
  return std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02},{:03}", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                     st.wSecond, st.wMilliseconds);
}

void rotate_locked() {
  namespace fs = std::filesystem;
  std::error_code ec;
  const auto& base = g_opts.file;
  if (g_opts.backups <= 0) {
    fs::remove(base, ec);
    return;
  }
  auto numbered = [&](int n) { return fs::path(base.native() + L"." + std::to_wstring(n)); };
  fs::remove(numbered(g_opts.backups), ec);
  for (int i = g_opts.backups - 1; i >= 1; --i) {
    if (fs::exists(numbered(i), ec)) fs::rename(numbered(i), numbered(i + 1), ec);
  }
  fs::rename(base, numbered(1), ec);
}
}  // namespace

LogLevel parse_log_level(std::string_view name, LogLevel fallback) {
  std::string n(name);
  std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  if (n == "DEBUG") return LogLevel::Debug;
  if (n == "INFO") return LogLevel::Info;
  if (n == "WARNING" || n == "WARN") return LogLevel::Warning;
  if (n == "ERROR") return LogLevel::Error;
  return fallback;
}

void log_configure(const LogOptions& opts) {
  std::lock_guard lk(g_mu);
  g_opts = opts;
  g_configured = true;
  if (!opts.file.empty()) {
    std::error_code ec;
    if (opts.file.has_parent_path()) std::filesystem::create_directories(opts.file.parent_path(), ec);
  }
}

void log_close() {
  std::lock_guard lk(g_mu);
  g_configured = false;
}

void log_write(LogLevel level, std::string_view component, std::string_view message) {
  std::lock_guard lk(g_mu);
  if (!g_configured || level < g_opts.level) return;
  std::string line = std::format("{} {} {}: {}\n", timestamp(), level_name(level), component, scrub(message));
  if (g_opts.console) std::fwrite(line.data(), 1, line.size(), stderr);
  if (g_opts.file.empty()) return;
  std::error_code ec;
  if (g_opts.max_bytes > 0) {
    auto size = std::filesystem::exists(g_opts.file, ec) ? std::filesystem::file_size(g_opts.file, ec) : 0;
    if (!ec && size > 0 && size + line.size() > g_opts.max_bytes) rotate_locked();
  }
  std::ofstream out(g_opts.file, std::ios::binary | std::ios::app);
  if (out) out.write(line.data(), static_cast<std::streamsize>(line.size()));
}

}  // namespace max
