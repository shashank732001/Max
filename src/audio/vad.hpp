// maxaudio: Silero VAD (v5/v6 signature input[1,576], h, c -> prob, hn, cn) via ONNX Runtime, streaming.
#pragma once
#include <filesystem>
#include <memory>
#include <stdexcept>

namespace max::audio {

struct VadError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

class SileroVad {
 public:
  /// Loads the Silero VAD model (silero_vad_v6.onnx).
  explicit SileroVad(const std::filesystem::path& model);
  ~SileroVad();
  SileroVad(const SileroVad&) = delete;
  SileroVad& operator=(const SileroVad&) = delete;

  /// Speech probability of one 512-sample 16 kHz frame; keeps LSTM state and the 64-sample context.
  float operator()(const float* frame512);
  void reset();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/// Find silero_vad*.onnx directly inside `models_dir` (newest name wins).  Throws VadError when there is none.
std::filesystem::path find_silero_model(const std::filesystem::path& models_dir);

/// Where the speech models live for tools and tests that have no config: the MAX_MODELS_DIR environment variable, else
/// `<folder of the running exe>models`, else `fallback` (a build-time default of a development checkout; may be empty).
std::filesystem::path default_models_dir(const std::filesystem::path& fallback = {});

}  // namespace max::audio
