// MaxApp.exe: Max with a Windows window (no console).  Same config and --config / --data-dir options as max.exe.
//   MaxApp.exe [--minimized] [--config PATH] [--data-dir DIR]     --minimized: start in the tray and start Max
// Test options: --demo (scripted states, no AppRunner), --log-file PATH, --startup-dir DIR (never the real Startup folder
// in demo mode).
#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <exception>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "audio/duck.hpp"
#include "core/config.hpp"
#include "core/log.hpp"
#include "core/wake_log.hpp"
#include "core/util.hpp"
#include "gui/autostart.hpp"
#include "gui/gui_logic.hpp"
#include "gui/max_window.hpp"

namespace fs = std::filesystem;

namespace {

void show_message(const std::string& text, UINT icon) { MessageBoxW(nullptr, max::widen(text).c_str(), L"Max", MB_OK | icon); }

fs::path this_exe() {
  wchar_t buf[32768];
  const DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
  return fs::path(std::wstring(buf, n));
}

/// The same lookup as max.exe: --config, else config.toml in the working folder, else next to the exe.
max::Json load_settings(const max::gui::CliOptions& cli, const fs::path& exe_dir, fs::path& used) {
  fs::path path = cli.config ? *cli.config : fs::path();
  if (path.empty()) {
    for (const fs::path& cand : {fs::current_path() / L"config.toml", exe_dir / L"config.toml"}) {
      std::error_code ec;
      if (fs::is_regular_file(cand, ec)) {
        path = cand;
        break;
      }
    }
  }
  if (path.empty()) {
    used = exe_dir / L"config.toml";
    return max::load_config(used, exe_dir);
  }
  used = path;
  return max::load_config(path, path.parent_path());
}

}  // namespace

int APIENTRY wWinMain(HINSTANCE hinst, HINSTANCE /*previous*/, LPWSTR /*cmd_line*/, int /*show*/) {
  struct RestoreMedia {  // however Max ends, never leave the owner's media turned down
    ~RestoreMedia() { max::audio::MediaDucker::restore_all_registered(); }
  } restore_media;
  try {
    SetCurrentProcessExplicitAppUserModelID(L"Max.VoiceAssistant");

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    for (int i = 1; argv && i < argc; ++i) args.emplace_back(argv[i]);
    if (argv) LocalFree(argv);
    const max::gui::CliOptions cli = max::gui::parse_command_line(args);
    if (!cli.error.empty()) {
      show_message(cli.error + "\n\nUsage: MaxApp.exe [--minimized] [--config PATH] [--data-dir DIR]", MB_ICONERROR);
      return 2;
    }
    if (cli.help) {
      show_message("MaxApp.exe [--minimized] [--config PATH] [--data-dir DIR]\n--minimized starts Max in the tray.", MB_ICONINFORMATION);
      return 0;
    }

    // One copy only: a second launch shows the first copy's window and leaves.
    max::gui::SingleInstance guard(max::gui::single_instance_mutex_name());
    if (!guard.first()) {
      if (HWND existing = FindWindowW(max::gui::main_window_class_name().c_str(), nullptr))
        PostMessageW(existing, RegisterWindowMessageW(L"MaxApp.Show.v1"), 0, 0);
      return 0;
    }

    const fs::path exe = this_exe();
    max::Json cfg;
    fs::path cfg_used;
    try {
      cfg = load_settings(cli, exe.parent_path(), cfg_used);
    } catch (const std::exception& e) {
      if (!cli.demo) {
        show_message(std::string("Config problem: ") + e.what(), MB_ICONERROR);
        return 2;
      }
      cfg = max::config_defaults();  // the demo does not need a configuration
    }

    // Log file: the same max.log that the console app writes (demo: a temporary file).
    fs::path log_file;
    if (cli.log_file) {
      log_file = *cli.log_file;
    } else if (cli.demo) {
      log_file = fs::temp_directory_path() / L"MaxAppDemo" / L"demo.log";
    } else {
      try {
        log_file = (cli.data_dir ? *cli.data_dir : max::data_dir(cfg)) / L"max.log";
      } catch (const std::exception&) {
        log_file.clear();
      }
    }
    if (!log_file.empty()) {
      std::error_code ec;
      fs::create_directories(log_file.parent_path(), ec);
      max::LogOptions lo;
      lo.file = log_file;
      lo.console = false;
      max::log_configure(lo);
    }
    max::log_info("gui", "MaxApp starting ({}{})", cli.demo ? "demo" : "normal", cli.minimized ? ", minimized" : "");
    if (!log_file.empty() && !cli.demo) {
      max::WakeLogOptions wo;  // data\wake.log beside max.log: only what the wake path does ([wake] log = false turns it off)
      wo.file = log_file.parent_path() / L"wake.log";
      wo.enabled = max::wake_log_enabled_in(cfg);
      max::wake_log_open(wo);
      max::wake_log("listen", "MaxApp starting");
    }

    max::gui::MaxWindow::Options opt;
    opt.hinst = hinst;
    opt.cli = cli;
    opt.cfg = cfg;
    opt.config_path = cfg_used;
    opt.exe = exe;
    if (cli.startup_dir) {
      opt.startup_dir = *cli.startup_dir;
    } else if (cli.demo) {
      opt.startup_dir = fs::temp_directory_path() / L"MaxAppDemo" / L"Startup";
    } else {
      try {
        opt.startup_dir = max::gui::default_startup_dir();
      } catch (const std::exception&) {
        opt.startup_dir.clear();  // Start with Windows is then unavailable
      }
    }

    max::gui::MaxWindow window(std::move(opt));
    // The window opens only from the tray icon; --demo shows it at once (screenshots) unless --minimized.
    if (!window.create(cli.demo && !cli.minimized)) return 1;
    return window.run();
  } catch (const std::exception& e) {
    max::log_error("gui", "fatal: {}", e.what());
    show_message(std::string("Max could not start: ") + e.what(), MB_ICONERROR);
    return 1;
  } catch (...) {
    show_message("Max could not start.", MB_ICONERROR);
    return 1;
  }
}
