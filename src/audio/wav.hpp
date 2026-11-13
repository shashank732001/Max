// maxaudio: minimal WAV reader/writer (PCM 8/16/24/32-bit and IEEE float; any channel count, mixed down to mono).
#pragma once
#include <filesystem>
#include <stdexcept>
#include <vector>

namespace max::audio {

struct WavData {
  std::vector<float> mono;  // channel average, range -1..1
  int sample_rate = 0;
};

struct WavError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

WavData read_wav(const std::filesystem::path& path);
/// 16-bit PCM mono.
void write_wav16(const std::filesystem::path& path, const std::vector<float>& mono, int sample_rate);

}  // namespace max::audio
