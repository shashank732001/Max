// maxapp: build the real graph (vault -> voice/ears -> brain -> MaxApp) from a config and run it.  max.exe and a future
// window both drive Max through AppRunner: Prompts for every question, on_state for status, request_stop() to end it.
#pragma once
#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "app/app.hpp"
#include "app/interfaces.hpp"
#include "app/phone_info.hpp"
#include "ask/phone_remote_ctl.hpp"
#include "core/config.hpp"

namespace max::app {

class PhoneRemote;

struct RunOptions {
  bool text_mode = false;
  Prompts* prompts = nullptr;                             // null = the console
  StateFn on_state;                                       // observer (any thread)
  std::optional<std::filesystem::path> data_dir;          // overrides [memory] data_dir (must be a folder named "data")
  /// Voice mode without a human: "delay_s=file.wav" entries are played into the ears as a microphone, in real time.
  std::vector<std::pair<double, std::string>> input_wavs;
  bool print_status = true;                               // "[idle]" lines on stdout (console); a window sets false
  /// Voice mode only: stop by itself this many seconds after the ears start (0 = never); for scripted verification.
  double auto_stop_after_s = 0;
  /// Print start-up stage timings and, this many seconds after idle, the memory of max.exe and its claude.exe child.
  bool timing_report = false;
  double report_memory_after_s = 0;
};

class AppRunner {
 public:
  AppRunner(Json cfg, RunOptions opts) : cfg_(std::move(cfg)), opts_(std::move(opts)) {}
  /// Blocking.  Returns the process exit code (0 ok, 1 vault/setup failure, 2 config problem, 130 cancelled).
  int run();
  /// Any thread: ask Max to shut down cleanly.
  void request_stop();
  /// Any thread (the push-to-talk hotkey): make Max listen now, no wake word.  Ignored while he is not running.
  void request_listen();
  /// Any thread (the window after a resume from sleep): reopen the microphone.
  void reopen_microphone(const std::string& why);
  /// Any thread (the window): a fresh pairing code and the addresses to type it at.  `available` is false (with a message) when the phone
  /// remote is off or Max is not running.
  PhonePairInfo phone_pair();
  /// Any thread: forget every paired phone while Max runs (returns -1 when the remote is not running: the window then edits the file).
  int phone_forget();
  /// Any thread (the window): the phone Remote screen.  Safe defaults when the phone remote is not running.
  ask::RemoteStatus phone_remote_status();
  void phone_remote_stop_on_pc();
  void phone_remote_allow_again();
  bool phone_set_control_pin(const std::string& pin);

 private:
  Json cfg_;
  RunOptions opts_;
  std::mutex mu_;
  bool stop_ = false;
  MaxApp* app_ = nullptr;
  std::shared_ptr<PhoneRemote> phone_;  // guarded by mu_
};

/// The security rules of check_data_dir / resolve_cwd / safe_tools; throws brain::ConfigRefused / max::ConfigError.
/// Returns the folder the gate treats as Max's own (its "data" child holds the vault).
std::filesystem::path check_security_config(const Json& cfg, const std::optional<std::filesystem::path>& data_dir_override);
/// The data folder: the override, else [memory] data_dir.
std::filesystem::path effective_data_dir(const Json& cfg, const std::optional<std::filesystem::path>& data_dir_override);

}  // namespace max::app
