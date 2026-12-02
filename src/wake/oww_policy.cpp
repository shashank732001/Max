#include "wake/oww_policy.hpp"

#include <fstream>

#include <nlohmann/json.hpp>

namespace max::wake {

OwwVerifier::OwwVerifier(std::vector<float> mean, std::vector<float> scale, std::vector<float> coef, float intercept)
    : mean_(std::move(mean)), w_(std::move(coef)), b_(intercept) {
  if (mean_.size() != kFeatures || scale.size() != kFeatures || w_.size() != kFeatures)
    throw std::runtime_error("verifier: expected 1536 mean/scale/coef values");
  for (size_t i = 0; i < kFeatures; ++i) w_[i] /= scale[i];
}

OwwVerifier OwwVerifier::load_json(const std::filesystem::path& p) {
  std::ifstream f(p, std::ios::binary);
  if (!f) throw std::runtime_error("verifier: cannot open " + p.string());
  try {
    auto j = nlohmann::json::parse(f);
    return OwwVerifier(j.at("mean").get<std::vector<float>>(), j.at("scale").get<std::vector<float>>(),
                       j.at("coef").get<std::vector<float>>(), j.at("intercept").get<float>());
  } catch (const nlohmann::json::exception& e) {
    throw std::runtime_error(std::string("verifier: bad JSON: ") + e.what());
  }
}

float OwwVerifier::score(const float* x) const {
  double z = b_;
  for (size_t i = 0; i < kFeatures; ++i) z += double(x[i] - mean_[i]) * w_[i];
  return float(1.0 / (1.0 + std::exp(-z)));
}

}  // namespace max::wake
