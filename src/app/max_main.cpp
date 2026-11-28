// max.exe: Max, a local voice assistant (native port).  Console entry point.
//
//   max.exe [--text] [--config PATH] [--data-dir DIR]     run (voice by default; --text types instead of speaks)
//   max.exe --check                                       verify config, models, mic, speakers, Claude login, vault, gate
//   max.exe --set-voice-key | --change-passphrase | --set-pin   vault maintenance, then exit
//   max.exe --clear-cache                                 delete the cached voice phrases (never the memory), then exit
// Verification helpers (no human needed): --input-wav [DELAY_S=]FILE (repeatable) feeds WAV files in as the microphone,
// --auto-stop SECONDS, --timing, --report-memory SECONDS.  There is no option that changes what tools Max may use.
#include <windows.h>

#include <atomic>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "app/adapters.hpp"
#include "app/build_flags.hpp"
#include "app/checks.hpp"
#include "app/runner.hpp"
#include "app/setup.hpp"
#include "audio/duck.hpp"
#include "brain/brain.hpp"
#include "core/log.hpp"
#include "core/util.hpp"
#include "tts/voice.hpp"

using namespace max;
namespace fs = std::filesystem;

namespace {
app::AppRunner* g_runner = nullptr;
std::atomic<int> g_ctrl_c{0};

BOOL WINAPI on_ctrl(DWORD type) {
  if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT && type != CTRL_CLOSE_EVENT) return FALSE;
  audio::MediaDucker::restore_all_registered();  // however Max ends (a closed console is killed soon after this returns), never leave the owner's media turned down
  if (g_ctrl_c.fetch_add(1) >= 1) ExitProcess(130);  // a second Ctrl+C: leave at once
  if (g_runner) g_runner->request_stop();
  else ExitProcess(130);
  return TRUE;
}

void usage() {
  std::cerr << "usage: max.exe [--text] [--check] [--set-voice-key] [--change-passphrase] [--set-pin] [--clear-cache] [--config PATH] [--data-dir DIR]\n";
}

fs::path exe_dir() {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
  return fs::path(std::wstring(buf, n)).parent_path();
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  bool text = false, check = false, set_key = false, change_pass = false, timing = false, set_pin = false, clear_cache = false;
  std::string config_arg, data_arg;
  double auto_stop = 0, report_memory = 0;
  std::vector<std::pair<double, std::string>> wavs;
  for (int i = 1; i < argc; ++i) {
    const std::wstring a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? narrow(argv[++i]) : std::string(); };
    if (a == L"--text") text = true;
    else if (a == L"--check") check = true;
    else if (a == L"--set-voice-key") set_key = true;
    else if (a == L"--change-passphrase") change_pass = true;
    else if (a == L"--set-pin") set_pin = true;
    else if (a == L"--clear-cache") clear_cache = true;
    else if (a == L"--config") config_arg = next();
    else if (a == L"--data-dir") data_arg = next();
    else if (a == L"--timing") timing = true;
    else if (a == L"--auto-stop") auto_stop = std::atof(next().c_str());
    else if (a == L"--report-memory") report_memory = std::atof(next().c_str());
    else if (a == L"--input-wav") {
      std::string spec = next();
      double at = 0;
      const auto eq = spec.find('=');
      if (eq != std::string::npos && eq > 0 && eq < 8) {
        at = std::atof(spec.substr(0, eq).c_str());
        spec = spec.substr(eq + 1);
      }
      wavs.emplace_back(at, spec);
    } else {
      usage();
      return 2;
    }
  }
  change_pass = change_pass || set_pin;
  if ((check ? 1 : 0) + (set_key ? 1 : 0) + (change_pass ? 1 : 0) + (clear_cache ? 1 : 0) > 1 ||
      ((check || set_key || change_pass || clear_cache) && text)) {
    std::cerr << "--check, --set-voice-key, --change-passphrase, --set-pin and --clear-cache are separate modes\n";
    return 2;
  }

  Json cfg;
  try {
    fs::path cfg_path = config_arg.empty() ? fs::path() : fs::path(widen(config_arg));
    if (cfg_path.empty()) {
      for (const fs::path& cand : {fs::current_path() / L"config.toml", exe_dir() / L"config.toml"}) {
        std::error_code ec;
        if (fs::is_regular_file(cand, ec)) {
          cfg_path = cand;
          break;
        }
      }
    }
    cfg = cfg_path.empty() ? load_config(exe_dir() / L"config.toml", exe_dir()) : load_config(cfg_path, cfg_path.parent_path());
  } catch (const std::exception& e) {
    std::cerr << "Config problem: " << e.what() << "\n";
    return 2;
  }
  std::optional<fs::path> data_dir;
  if (!data_arg.empty()) data_dir = fs::path(widen(data_arg));

  if (clear_cache) {
    const int n = tts::clear_stock_cache(tts::TtsSettings::from_config(cfg).cache_dir);
    std::cout << "Cleared " << n << " cached voice phrases. Memory is untouched.\n";
    return 0;
  }

  if (check) {
    const bool ok = app::print_checklist(app::run_checks(cfg, data_dir), std::cout);
    return ok ? 0 : 1;
  }

  if (set_key || change_pass) {
    try {
      fs::path root = app::check_security_config(cfg, data_dir);
      (void)root;
      const fs::path ddir = app::effective_data_dir(cfg, data_dir);
      std::error_code ec;
      fs::create_directories(ddir, ec);
      LogOptions lo;
      lo.file = ddir / L"max.log";
      log_configure(lo);
      app::ConsolePrompts io;
      app::AuditLog audit(ddir);
      MemoryOptions mo;
      mo.audit = [&audit](const nlohmann::ordered_json& r) { audit(r); };
      Memory memory(ddir, std::move(mo));
      return (set_key ? app::set_voice_key(memory, io) : app::change_passphrase(memory, io, 3, app::remember_options(cfg, ddir), set_pin)) ? 0 : 1;
    } catch (const app::StartupAbort& e) {
      return e.code;
    } catch (const brain::ConfigRefused& e) {
      std::cerr << "Config problem: " << e.what() << "\n";
      return 2;
    } catch (const std::exception& e) {
      std::cerr << "Config problem: " << e.what() << "\n";
      return 2;
    }
  }

  app::RunOptions ro;
  ro.text_mode = text;
  ro.data_dir = data_dir;
  ro.input_wavs = wavs;
  ro.auto_stop_after_s = auto_stop;
  ro.timing_report = timing;
  ro.report_memory_after_s = report_memory;
  app::AppRunner runner(std::move(cfg), std::move(ro));
  g_runner = &runner;
  SetConsoleCtrlHandler(on_ctrl, TRUE);
  const int rc = runner.run();
  g_runner = nullptr;
  SetConsoleCtrlHandler(on_ctrl, FALSE);
  return g_ctrl_c.load() > 0 && rc == 0 ? 0 : rc;
}
