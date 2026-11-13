#include "gui/gui_logic.hpp"

#include <windows.h>

#include <cctype>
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

std::string state_label(const std::string& state) {
  if (state == "starting") return "Starting…";
  if (state == "loading_models") return "Loading speech models…";
  if (state == "locked") return "Locked";
  if (state == "idle") return "Sleeping — say “Max”";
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
