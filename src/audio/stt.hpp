// maxaudio: Moonshine v2 speech-to-text through the sherpa-onnx C API (same models and settings as stt.py).
#pragma once
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace max::audio {

struct SttError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

/// Newest `sherpa-onnx-moonshine-<size>-en*` folder under `models_dir` that holds encoder_model.ort,
/// decoder_model_merged.ort and tokens.txt.
std::optional<std::filesystem::path> find_moonshine_dir(const std::filesystem::path& models_dir, std::string_view size);

/// Drop bracketed noise tags ("[BLANK_AUDIO]", "*sigh*") and repetition loops; collapse whitespace.
std::string clean_moonshine_text(std::string_view text);

/// Fix the product and site names Moonshine reliably mis-hears ("getthub.com", "spatifi"): measured on the SAPI evaluation set
/// (tools/make_eval_wavs.ps1), whole words only.  Everything else is left alone.
std::string fix_known_mishearings(std::string_view text);

class MoonshineTranscriber {
 public:
  MoonshineTranscriber(const std::filesystem::path& models_dir, std::string_view size = "base", int num_threads = 4);
  ~MoonshineTranscriber();
  MoonshineTranscriber(const MoonshineTranscriber&) = delete;
  MoonshineTranscriber& operator=(const MoonshineTranscriber&) = delete;

  /// 16 kHz mono float.  Clips shorter than 0.1 s return "".  One decode at a time.
  std::string transcribe(const float* samples, size_t n);
  const std::filesystem::path& model_dir() const { return dir_; }

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::filesystem::path dir_;
  std::mutex mu_;
};

}  // namespace max::audio
