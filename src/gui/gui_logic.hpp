// MaxApp (GUI): the logic that needs no window.  State names and colours, the conversation lines a state report adds,
// the command line, the thread-safe queue that carries worker events to the UI thread, the single-instance guard and
// secret-wiping helpers.  Everything here is unit tested without a display (tests/gui).
#pragma once
#include <cstddef>
#include <deque>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace max::gui {

// ---------------------------------------------------------------- states -> words, orb, tray
/// The orb animation for a state (see view.cpp for the motion of each).
enum class Orb { Sleep, Listen, Think, Speak, Confirm, Locked, Error };
enum class Tone { Accent, Amber, Grey, Red };
struct Presence {
  Orb orb;
  Tone tone;
};
enum class TrayIcon { Idle, Listening, Busy, Confirm, Off, Error };

/// Plain words for a state (UTF-8), exactly the Python app's labels ("Sleeping — say “Max”", ...).
std::string state_label(const std::string& state);
Presence presence_for(const std::string& state);
TrayIcon tray_icon_for(const std::string& state);
/// "Max - <state label>" (the notification-area tooltip).
std::string tray_tooltip(const std::string& state);

enum class LineKind { Heard, Max, Confirm, System };
struct Line {
  LineKind kind;
  std::string text;
};
/// The conversation lines a state report adds (same mapping as the Python conversation_lines).
std::vector<Line> conversation_lines(const std::string& state, const std::string& detail);
/// Lines that are also shown in a message box (problems the owner has to read).
bool is_important(const std::string& line);

bool is_passphrase_prompt(const std::string& prompt);
/// The ElevenLabs key prompt: the only secret prompt that may offer "show while typing".
bool is_elevenlabs_prompt(const std::string& prompt);
std::string prompt_title(const std::string& prompt);  // "Max - passphrase", "Max - ElevenLabs key", else "Max"
std::string prompt_label(const std::string& prompt);  // the prompt without its trailing ": " and spaces

// ---------------------------------------------------------------- command line
struct CliOptions {
  std::optional<std::filesystem::path> config;
  std::optional<std::filesystem::path> data_dir;
  /// Where the Start-with-Windows shortcut goes.  Tests and --demo only; never set otherwise.
  std::optional<std::filesystem::path> startup_dir;
  std::optional<std::filesystem::path> log_file;
  bool minimized = false;  // --minimized: start in the tray and start Max (shows the passphrase dialog)
  bool demo = false;       // --demo: scripted states, chat lines and a fake secret request; no AppRunner
  bool help = false;
  std::string error;  // non-empty: the command line was refused
};
CliOptions parse_command_line(const std::vector<std::wstring>& args);

// ---------------------------------------------------------------- worker -> UI events
/// The answer to a prompt: the text, or cancelled (dialog closed, Quit pressed).
struct PromptAnswer {
  bool cancelled = false;
  std::string text;
};
struct PromptRequest {
  std::string prompt;
  bool secret = true;
  std::promise<PromptAnswer> answer;
};

enum class EventKind { State, Line, Prompt, Finished, Fatal };
struct UiEvent {
  EventKind kind = EventKind::Line;
  std::string text;    // state name, conversation text, fatal message
  std::string detail;  // state detail
  LineKind line_kind = LineKind::System;
  int code = 0;        // Finished: the runner's exit code
  std::shared_ptr<PromptRequest> prompt;
};

/// Thread-safe FIFO: any thread pushes, the UI thread takes everything at once.
class UiQueue {
 public:
  void push(UiEvent e);
  std::deque<UiEvent> take_all();
  std::size_t size() const;

 private:
  mutable std::mutex mu_;
  std::deque<UiEvent> q_;
};

// ---------------------------------------------------------------- secrets and single instance
/// Overwrite the whole buffer (including spare capacity) with zeros, then empty the string.
void wipe_string(std::string& s) noexcept;
void wipe_wstring(std::wstring& s) noexcept;

std::wstring single_instance_mutex_name();  // Local\MaxApp.SingleInstance.v1
std::wstring main_window_class_name();      // MaxAppWindow

/// A named mutex held by this process.  first() is false when another instance already holds it.
class SingleInstance {
 public:
  explicit SingleInstance(const std::wstring& name);
  ~SingleInstance();
  SingleInstance(const SingleInstance&) = delete;
  SingleInstance& operator=(const SingleInstance&) = delete;
  bool first() const noexcept { return first_; }

 private:
  void* handle_ = nullptr;
  bool first_ = true;
};

}  // namespace max::gui
