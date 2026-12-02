// openWakeWord detector rules: pure logic, no onnxruntime. See docs/WAKE_MODEL_PLAN.md section 4/5.
#pragma once
#include <cmath>
#include <filesystem>
#include <stdexcept>
#include <vector>

namespace max::wake {

struct OwwRule {
  float threshold = 0.5f;      // block score needed
  int patience = 2;            // consecutive 80 ms blocks at/above threshold
  float verifier_gate = 0.3f;  // model score >= gate: the verifier probability replaces the score
  int cooldown_blocks = 25;    // ignored after a hit (2 s)

  static OwwRule normal() { return {}; }
  static OwwRule media() { return {0.75f, 3, 0.3f, 25}; }
};

/// sigmoid(dot((x-mean)/scale, coef)+intercept) over the 16x96 embedding window (1536 floats, time-major).
class OwwVerifier {
 public:
  static constexpr size_t kFeatures = 16 * 96;
  OwwVerifier(std::vector<float> mean, std::vector<float> scale, std::vector<float> coef, float intercept);
  static OwwVerifier load_json(const std::filesystem::path& p);  // {"mean","scale","coef","intercept"}; throws std::runtime_error
  float score(const float* x) const;

 private:
  std::vector<float> mean_, w_;  // w_ = coef / scale
  float b_;
};

/// Consecutive-block rule + cooldown + optional speech check. One call per 80 ms block.
class OwwPolicy {
 public:
  explicit OwwPolicy(OwwRule r = {}) : r_(r) {}
  void set_rule(const OwwRule& r) { r_ = r; }
  const OwwRule& rule() const { return r_; }
  void reset() { run_ = 0; cool_ = 0; }
  /// score: final (verifier-replaced) score. speech_ok is only evaluated when the rule would fire.
  template <class SpeechFn>
  bool update(float score, SpeechFn&& speech_ok) {
    if (cool_ > 0) { --cool_; run_ = 0; return false; }
    run_ = score >= r_.threshold ? run_ + 1 : 0;
    if (run_ < r_.patience) return false;
    run_ = 0;
    if (!speech_ok()) return false;
    cool_ = r_.cooldown_blocks;
    return true;
  }
  bool update(float score) { return update(score, [] { return true; }); }

 private:
  OwwRule r_;
  int run_ = 0, cool_ = 0;
};

}  // namespace max::wake
