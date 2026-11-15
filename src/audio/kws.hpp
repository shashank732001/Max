// maxaudio: acoustic keyword spotter for the wake word, a streaming sherpa-onnx KeywordSpotter (open-vocabulary zipformer, BPE units) that
// listens for "Max" / "Hey Max" / "Okay Max" / "Hi Max" by sound, independent of what the transcriber writes.  Decoding runs on its own
// worker thread; feed() only queues a copy of the frame.  The decision lives in wake/kws.hpp.
#pragma once
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "wake/kws.hpp"

namespace max::audio {

struct KwsError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct KwsConfig {
  double threshold = 0.25;       // [wake] kws_threshold: trigger threshold of "Hey/Okay/Hi Max" (larger = stricter)
  double bare_threshold = 0.10;  // [wake] kws_bare_threshold: of a bare "Max" (lower = more sensitive; measured with max_wake_bench --lone)
  double boost = 2.0;            // [wake] kws_boost: bonus score of the greeting keywords
  double bare_boost = 1.5;       // [wake] kws_bare_boost (a higher boost lowers recall of this model)
  int threads = 1;               // [wake] kws_threads
  static KwsConfig from_config(const nlohmann::json& cfg);
};

/// The keywords file text for the model's BPE vocabulary (token sequences as the model's tokens.txt spells them, "@NAME" labels).
std::string kws_keywords_text(const KwsConfig& c);

/// `[wake] kws_model` (a folder) or the newest `sherpa-onnx-kws-*` folder under models_dir that holds encoder/decoder/joiner onnx files and
/// tokens.txt.  nullopt = not installed.
std::optional<std::filesystem::path> find_kws_dir(const std::filesystem::path& models_dir, const std::filesystem::path& explicit_dir = {});

class KeywordSpotter final : public wake::IKeywordSpotter {
 public:
  KeywordSpotter(const std::filesystem::path& model_dir, const KwsConfig& cfg);
  ~KeywordSpotter() override;
  KeywordSpotter(const KeywordSpotter&) = delete;
  KeywordSpotter& operator=(const KeywordSpotter&) = delete;

  void feed(const float* samples, size_t n) override;
  void sync(double timeout_s) override;
  std::vector<wake::KwsHit> take_hits(int64_t since_sample) override;
  int64_t fed_samples() const override;
  void reset() override;
  const std::filesystem::path& model_dir() const { return dir_; }
  /// CPU seconds the worker thread used (diagnostics / benchmark).
  double worker_cpu_s() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::filesystem::path dir_;
};

}  // namespace max::audio
