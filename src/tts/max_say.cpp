// max_say: speak text with Max's voice.  Offline Windows voice unless an ElevenLabs key is supplied on stdin
// (--key-stdin).  --stop-after-ms N proves stop() works; the time from the call to the first audio is printed.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "core/config.hpp"
#include "core/log.hpp"
#include "core/util.hpp"
#include "tts/voice.hpp"

namespace {
double now_ms() {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
double cpu_ms() {
  FILETIME c, e, k, u;
  GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
  auto v = [](FILETIME f) { return static_cast<double>((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 1e4; };
  return v(k) + v(u);
}
}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> texts;
  int stop_after_ms = -1;
  bool key_stdin = false, verbose = false, stats = false, chime = false;
  std::string config_path, chime_kind;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--stop-after-ms" && i + 1 < argc) stop_after_ms = std::atoi(argv[++i]);
    else if (a == "--key-stdin") key_stdin = true;
    else if (a == "--verbose") verbose = true;
    else if (a == "--stats") stats = true;
    else if (a == "--config" && i + 1 < argc) config_path = argv[++i];
    else if (a == "--chime" && i + 1 < argc) { chime = true; chime_kind = argv[++i]; }
    else texts.push_back(a);
  }
  if (texts.empty() && !chime) {
    std::fprintf(stderr, "usage: max_say [--stop-after-ms N] [--key-stdin] [--config config.toml] [--stats] [--verbose] [--chime kind] \"text\" ...\n");
    return 2;
  }
  if (verbose) {
    max::LogOptions lo;
    lo.console = true;
    lo.level = max::LogLevel::Debug;
    max::log_configure(lo);
  }
  max::Json cfg = max::config_defaults();
  if (!config_path.empty()) cfg = max::load_config(config_path);
  std::optional<std::string> key;
  if (key_stdin) {
    std::string k;
    std::getline(std::cin, k);
    while (!k.empty() && (k.back() == '\r' || k.back() == '\n' || k.back() == ' ')) k.pop_back();
    if (!k.empty()) key = k;
  }
  max::tts::Voice voice(max::tts::TtsSettings::from_config(cfg), key);
  std::atomic<double> first_ms{0};
  std::atomic<double> t_call{0};
  voice.set_on_first_audio([&] { first_ms = now_ms() - t_call.load(); });
  const double cpu0 = cpu_ms();
  const double wall0 = now_ms();
  if (chime) {
    try {
      voice.chime(chime_kind);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "%s\n", e.what());
      return 1;
    }
  }
  for (const std::string& t : texts) {
    first_ms = 0;
    t_call = now_ms();
    std::thread stopper;
    if (stop_after_ms >= 0)
      stopper = std::thread([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(stop_after_ms));
        const double t0 = now_ms();
        voice.stop();
        std::printf("stop() returned after %.1f ms\n", now_ms() - t0);
      });
    voice.say(t);
    const double total = now_ms() - t_call.load();
    if (stopper.joinable()) stopper.join();
    std::printf("first_audio_ms=%.1f total_ms=%.1f\n", first_ms.load(), total);
  }
  if (stats) {
    const auto mem = max::process_memory();
    std::printf("cpu_ms=%.1f wall_ms=%.1f peak_ws_mb=%.1f private_mb=%.1f\n", cpu_ms() - cpu0, now_ms() - wall0,
                mem.peak_working_set_mb, mem.private_mb);
  }
  return 0;
}
