#include "core/wake_log.hpp"

#include <windows.h>

#include <deque>
#include <fstream>
#include <mutex>

#include "core/scrub.hpp"

namespace max {

namespace {
std::mutex g_mu;
WakeLogOptions g_opts;
bool g_open = false, g_ever_opened = false;
std::deque<std::string> g_pending;  // lines written before the first open
constexpr size_t kMaxPending = 64;

std::string timestamp() {
  SYSTEMTIME st;
  GetLocalTime(&st);
  return std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03}", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
}

void roll_locked() {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path old = fs::path(g_opts.file.native() + L".1");
  fs::remove(old, ec);
  fs::rename(g_opts.file, old, ec);
  if (ec) fs::remove(g_opts.file, ec);  // could not keep it: start afresh rather than grow without end
}

void append_locked(const std::string& line) {
  if (g_opts.file.empty()) return;
  std::error_code ec;
  if (g_opts.max_bytes > 0 && std::filesystem::exists(g_opts.file, ec)) {
    const auto size = std::filesystem::file_size(g_opts.file, ec);
    if (!ec && size > 0 && size + line.size() > g_opts.max_bytes) roll_locked();
  }
  std::ofstream out(g_opts.file, std::ios::binary | std::ios::app);
  if (out) out.write(line.data(), static_cast<std::streamsize>(line.size()));
}
}  // namespace

bool wake_log_enabled_in(const nlohmann::json& cfg) {
  if (cfg.is_object() && cfg.contains("wake") && cfg["wake"].is_object() && cfg["wake"].contains("log") && cfg["wake"]["log"].is_boolean())
    return cfg["wake"]["log"].get<bool>();
  return kDefaultWakeLog;
}

void wake_log_open(const WakeLogOptions& opts) {
  std::lock_guard lk(g_mu);
  g_opts = opts;
  g_ever_opened = true;
  g_open = opts.enabled && !opts.file.empty();
  if (!opts.file.empty()) {
    std::error_code ec;
    if (opts.file.has_parent_path()) std::filesystem::create_directories(opts.file.parent_path(), ec);
  }
  if (g_open) {
    for (const std::string& l : g_pending) append_locked(l);
  }
  g_pending.clear();
}

void wake_log_close() {
  std::lock_guard lk(g_mu);
  g_open = false;
  g_opts = WakeLogOptions{};
  g_pending.clear();
}

bool wake_log_on() {
  std::lock_guard lk(g_mu);
  return g_open;
}

std::filesystem::path wake_log_path() {
  std::lock_guard lk(g_mu);
  return g_opts.file;
}

void wake_log_write(std::string_view tag, std::string_view message) {
  std::string clean(message);
  for (char& c : clean)
    if (c == '\n' || c == '\r') c = ' ';
  std::string line = std::format("{}  {:<8} {}\n", timestamp(), tag, scrub(clean));
  std::lock_guard lk(g_mu);
  if (g_open) {
    append_locked(line);
  } else if (!g_ever_opened) {  // not opened yet: kept for the first open (a closed or disabled log drops its lines)
    g_pending.push_back(std::move(line));
    while (g_pending.size() > kMaxPending) g_pending.pop_front();
  }
}

}  // namespace max
