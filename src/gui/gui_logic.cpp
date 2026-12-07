#include "gui/gui_logic.hpp"

#include <windows.h>

#include <cctype>
#include <cstdlib>
#include <ctime>
#include <utility>

#include "core/util.hpp"

namespace max::gui {

namespace {

std::string lower_ascii(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool contains(const std::string& hay, const char* needle) { return hay.find(needle) != std::string::npos; }

}  // namespace

std::string pause_label(std::int64_t until_unix, std::int64_t now_unix) {
  const std::time_t u = static_cast<std::time_t>(until_unix), n = static_cast<std::time_t>(now_unix);
  std::tm ut{}, nt{};
  if (localtime_s(&ut, &u) != 0 || localtime_s(&nt, &n) != 0) return "Resume now";
  auto two = [](int v) { return std::string(v < 10 ? "0" : "") + std::to_string(v); };
  const bool next_day = ut.tm_year != nt.tm_year || ut.tm_yday != nt.tm_yday;
  return "Resume now (paused until " + two(ut.tm_hour) + ":" + two(ut.tm_min) + (next_day ? " tomorrow" : "") + ")";
}

std::optional<Hotkey> parse_hotkey(std::string_view spec) {
  Hotkey hk;
  std::string key;
  size_t i = 0;
  while (i <= spec.size()) {
    size_t j = spec.find('+', i);
    if (j == std::string_view::npos) j = spec.size();
    std::string part;
    for (char c : spec.substr(i, j - i))
      if (c != ' ') part.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    i = j + 1;
    if (part.empty()) return std::nullopt;
    if (part == "ctrl" || part == "control") hk.mods |= MOD_CONTROL;
    else if (part == "alt") hk.mods |= MOD_ALT;
    else if (part == "shift") hk.mods |= MOD_SHIFT;
    else if (part == "win" || part == "windows") hk.mods |= MOD_WIN;
    else if (!key.empty()) return std::nullopt;
    else key = part;
  }
  if (hk.mods == 0 || key.empty()) return std::nullopt;
  if (key.size() == 1 && ((key[0] >= 'a' && key[0] <= 'z') || (key[0] >= '0' && key[0] <= '9'))) {
    hk.vk = static_cast<unsigned>(std::toupper(static_cast<unsigned char>(key[0])));
  } else if (key == "space") {
    hk.vk = VK_SPACE;
  } else if (key[0] == 'f' && key.size() <= 3 && key.find_first_not_of("0123456789", 1) == std::string::npos) {
    const int n = std::atoi(key.c_str() + 1);
    if (n < 1 || n > 24) return std::nullopt;
    hk.vk = static_cast<unsigned>(VK_F1 + n - 1);
  } else {
    return std::nullopt;
  }
  return hk;
}

std::string state_label(const std::string& state) {
  if (state == "starting") return "Starting…";
  if (state == "loading_models") return "Loading speech models…";
  if (state == "locked") return "Locked";
  if (state == "idle") return "Listening for “Max”";
  if (state == "listening") return "Listening";
  if (state == "thinking") return "Thinking";
  if (state == "speaking") return "Speaking";
  if (state == "confirming") return "Waiting for your confirmation";
  if (state == "error") return "Error";
  if (state == "stopped") return "Stopped";
  std::string out;
  for (char c : state) out.push_back(c == '_' ? ' ' : c);
  if (!out.empty()) out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
  return out.empty() ? std::string("Unknown") : out;
}

Presence presence_for(const std::string& state) {
  if (state == "listening") return {Orb::Listen, Tone::Accent};
  if (state == "thinking") return {Orb::Think, Tone::Accent};
  if (state == "speaking") return {Orb::Speak, Tone::Accent};
  if (state == "confirming") return {Orb::Confirm, Tone::Amber};
  if (state == "locked" || state == "stopped") return {Orb::Locked, Tone::Grey};
  if (state == "error") return {Orb::Error, Tone::Red};
  if (state == "starting" || state == "loading_models") return {Orb::Sleep, Tone::Grey};
  return {Orb::Sleep, Tone::Accent};  // idle and anything unknown
}

TrayIcon tray_icon_for(const std::string& state) {
  if (state == "listening") return TrayIcon::Listening;
  if (state == "thinking" || state == "speaking") return TrayIcon::Busy;
  if (state == "confirming") return TrayIcon::Confirm;
  if (state == "error") return TrayIcon::Error;
  if (state == "locked" || state == "stopped" || state == "starting" || state == "loading_models") return TrayIcon::Off;
  return TrayIcon::Idle;
}

std::string tray_tooltip(const std::string& state) { return "Max - " + state_label(state); }

std::vector<Line> conversation_lines(const std::string& state, const std::string& detail) {
  if (detail.empty()) return {};
  if (state == "listening") return {{LineKind::Heard, detail}};
  if (state == "speaking") return {{LineKind::Max, detail}};
  if (state == "confirming") return {{LineKind::Confirm, detail}};
  if (state == "idle" || state == "thinking") return {};
  return {{LineKind::System, detail}};
}

bool is_important(const std::string& line) {
  return contains(line, "Config problem") || contains(line, "could not") || contains(line, "Could not") ||
         contains(line, "not unlocked") || contains(line, "damaged") || contains(line, "Too many") ||
         contains(line, "already running") || contains(line, "did not start");
}

bool is_passphrase_prompt(const std::string& prompt) { return contains(lower_ascii(prompt), "passphrase"); }

bool is_elevenlabs_prompt(const std::string& prompt) {
  const std::string low = lower_ascii(prompt);
  return contains(low, "elevenlabs") && !contains(low, "passphrase");
}

std::string prompt_title(const std::string& prompt) {
  if (is_passphrase_prompt(prompt)) return "Max - passphrase";
  if (is_elevenlabs_prompt(prompt)) return "Max - ElevenLabs key";
  return "Max";
}

std::string prompt_label(const std::string& prompt) {
  std::string s = prompt;
  while (!s.empty() && (s.back() == ' ' || s.back() == ':')) s.pop_back();
  return s;
}

CliOptions parse_command_line(const std::vector<std::wstring>& args) {
  CliOptions o;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::wstring& a = args[i];
    auto value = [&](std::optional<std::filesystem::path>& into) {
      if (i + 1 >= args.size()) {
        o.error = "option " + narrow(a) + " needs a value";
        return;
      }
      into = std::filesystem::path(args[++i]);
    };
    if (a == L"--minimized") o.minimized = true;
    else if (a == L"--demo") o.demo = true;
    else if (a == L"--config") value(o.config);
    else if (a == L"--data-dir") value(o.data_dir);
    else if (a == L"--startup-dir") value(o.startup_dir);
    else if (a == L"--log-file") value(o.log_file);
    else if (a == L"--help" || a == L"-h" || a == L"/?") o.help = true;
    else o.error = "unknown option " + narrow(a);
    if (!o.error.empty()) return o;
  }
  return o;
}

void UiQueue::push(UiEvent e) {
  std::lock_guard lk(mu_);
  q_.push_back(std::move(e));
}

std::deque<UiEvent> UiQueue::take_all() {
  std::lock_guard lk(mu_);
  std::deque<UiEvent> out;
  out.swap(q_);
  return out;
}

std::size_t UiQueue::size() const {
  std::lock_guard lk(mu_);
  return q_.size();
}

void wipe_string(std::string& s) noexcept {
  if (s.capacity() > 0) SecureZeroMemory(s.data(), s.capacity() + 1);
  s.clear();
}

void wipe_wstring(std::wstring& s) noexcept {
  if (s.capacity() > 0) SecureZeroMemory(s.data(), (s.capacity() + 1) * sizeof(wchar_t));
  s.clear();
}

std::wstring single_instance_mutex_name() { return L"Local\\MaxApp.SingleInstance.v1"; }
std::wstring main_window_class_name() { return L"MaxAppWindow"; }

std::string format_countdown(long long s) {
  if (s <= 0) return {};
  return std::to_string(s / 60) + ":" + (s % 60 < 10 ? "0" : "") + std::to_string(s % 60);
}

std::string group_code(const std::string& code) {
  return code.size() == 6 && code.find_first_not_of("0123456789") == std::string::npos ? code.substr(0, 3) + " " + code.substr(3) : code;
}

SingleInstance::SingleInstance(const std::wstring& name) {
  HANDLE h = CreateMutexW(nullptr, FALSE, name.c_str());
  if (!h) return;  // cannot tell: let this copy run
  handle_ = h;
  first_ = GetLastError() != ERROR_ALREADY_EXISTS;
}

SingleInstance::~SingleInstance() {
  if (handle_) CloseHandle(static_cast<HANDLE>(handle_));
}

}  // namespace max::gui
