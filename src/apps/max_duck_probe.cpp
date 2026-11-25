// max_duck_probe: look at audio sessions and try media ducking by hand.
//   max_duck_probe list                 every audio session: pid, state, volume, peak
//   max_duck_probe duck SECONDS [PID]   duck for SECONDS (only that process if PID is given), printing volumes every 50 ms, then restore
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "audio/duck.hpp"
#include "audio/wasapi.hpp"

using namespace max::audio;

namespace {
void print_sessions(ISessionBackend& b, uint32_t only_pid, double t0) {
  const double t = duck_now_ms() - t0;
  for (const auto& s : b.list()) {
    if (only_pid && s.pid != only_pid) continue;
    std::printf("%7.0f ms  pid %-6u %-8s vol %.3f  peak %.3f%s%s\n", t, s.pid, s.active ? "active" : "inactive", s.volume, s.peak,
                s.muted ? "  muted" : "", s.system_sounds ? "  system" : "");
  }
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: max_duck_probe list | duck SECONDS [PID]\n");
    return 2;
  }
  ComScope com;
  auto backend = make_core_audio_backend();
  const double t0 = duck_now_ms();
  if (std::strcmp(argv[1], "list") == 0) {
    print_sessions(*backend, 0, t0);
    return 0;
  }
  if (std::strcmp(argv[1], "duck") == 0 && argc >= 3) {
    const double seconds = std::atof(argv[2]);
    const uint32_t pid = argc >= 4 ? static_cast<uint32_t>(std::atoi(argv[3])) : 0;
    MediaDucker d(DuckSettings{});
    print_sessions(*backend, pid, t0);
    d.duck();
    for (double t = 0; t < seconds * 1000; t += 50) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      print_sessions(*backend, pid, t0);
    }
    std::printf("-- restore\n");
    d.restore();
    for (int i = 0; i < 12; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      print_sessions(*backend, pid, t0);
    }
    return 0;
  }
  std::fprintf(stderr, "usage: max_duck_probe list | duck SECONDS [PID]\n");
  return 2;
}
