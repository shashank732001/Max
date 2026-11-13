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
  /// Loads the model (same file the Python version uses: faster_whisper/assets/silero_vad_v6.onnx).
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

/// Find silero_vad*.onnx under `<max_py_dir>\.venv\Lib\site-packages\faster_whisper\assets` (newest name wins).
std::filesystem::path find_silero_model(const std::filesystem::path& max_py_dir);

}  // namespace max::audio
