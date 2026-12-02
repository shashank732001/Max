// OwwDetector: openWakeWord streaming pipeline (mel -> embedding -> wake model [+ verifier] -> rule). Standalone.
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

#include "wake/oww_policy.hpp"

namespace max::wake {

struct OwwError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct OwwBlock {
  float model_score = 0;  // raw wake model output
  float score = 0;        // after the verifier replaced it (== model_score when not verified)
  bool verified = false;
  bool hit = false;       // rule fired on this block
  int64_t end_sample = 0; // stream position (samples fed so far) at the end of this block
};

class OwwDetector {
 public:
  /// verifier_json may be empty. Throws OwwError when a model does not load.
  OwwDetector(const std::filesystem::path& mel, const std::filesystem::path& embedding,
              const std::filesystem::path& wake_model, const std::filesystem::path& verifier_json = {});
  ~OwwDetector();
  /// Any frame size; one OwwBlock per completed 1280-sample block. Samples are int16-scale values.
  std::vector<OwwBlock> feed(const int16_t* s, size_t n);
  std::vector<OwwBlock> feed(const float* s, size_t n);  // -1..1 floats
  void set_rule(const OwwRule& r);
  void set_speech_check(std::function<bool()> f);  // asked only when the rule would fire
  void reset();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace max::wake
