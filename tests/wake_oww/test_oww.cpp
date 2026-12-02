#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <cmath>
#include <filesystem>
#include <fstream>

#include "wake/oww.hpp"

using namespace max::wake;
namespace fs = std::filesystem;

static bool fires(OwwPolicy& p, std::initializer_list<float> s, int* count = nullptr) {
  bool any = false;
  for (float v : s)
    if (p.update(v)) { any = true; if (count) ++*count; }
  return any;
}

TEST_CASE("policy: normal rule needs 2 consecutive blocks") {
  OwwPolicy p(OwwRule::normal());
  CHECK_FALSE(fires(p, {0.9f, 0.1f, 0.9f, 0.1f}));
  CHECK(fires(p, {0.5f, 0.5f}));  // threshold is inclusive
}

TEST_CASE("policy: media rule is 0.75 x3") {
  OwwPolicy p(OwwRule::media());
  CHECK_FALSE(fires(p, {0.74f, 0.9f, 0.9f}));
  p.reset();
  CHECK_FALSE(fires(p, {0.9f, 0.9f, 0.7f}));
  CHECK(fires(p, {0.8f, 0.8f, 0.8f}));
}

TEST_CASE("policy: cooldown suppresses repeat hits then re-arms") {
  OwwRule r; r.cooldown_blocks = 3;
  OwwPolicy p(r);
  int n = 0;
  fires(p, {0.9f, 0.9f}, &n);                       // hit
  fires(p, {0.9f, 0.9f, 0.9f, 0.9f}, &n);           // 3 cooldown blocks swallow these
  CHECK(n == 1);
  fires(p, {0.9f, 0.9f}, &n);
  CHECK(n == 2);
}

TEST_CASE("policy: speech check vetoes only when the rule would fire") {
  OwwPolicy p;
  int asked = 0;
  auto no = [&] { ++asked; return false; };
  CHECK_FALSE(p.update(0.9f, no));
  CHECK(asked == 0);
  CHECK_FALSE(p.update(0.9f, no));
  CHECK(asked == 1);
  CHECK_FALSE(p.update(0.9f, no));   // run was reset by the veto, no cooldown started
  CHECK(p.update(0.9f, [] { return true; }));
}

TEST_CASE("verifier: sigmoid(dot((x-mean)/scale, coef)+b)") {
  const size_t n = OwwVerifier::kFeatures;
  std::vector<float> mean(n, 1.f), scale(n, 2.f), coef(n, 0.f), x(n, 1.f);
  coef[0] = 4.f; coef[7] = -2.f;
  x[0] = 3.f;   // (3-1)/2*4 = 4
  x[7] = 5.f;   // (5-1)/2*-2 = -4
  OwwVerifier v(mean, scale, coef, 0.5f);
  CHECK(v.score(x.data()) == doctest::Approx(1.f / (1.f + std::exp(-0.5f))));
  x[0] = 1.f;   // z = -4 + 0.5
  CHECK(v.score(x.data()) == doctest::Approx(1.f / (1.f + std::exp(3.5f))));
  CHECK_THROWS(OwwVerifier({1.f}, {1.f}, {1.f}, 0.f));
}

TEST_CASE("verifier: load_json") {
  fs::path p = fs::path(MAXCPP_BUILD_DIR) / "oww_verifier_test.json";
  {
    std::ofstream f(p);
    f << "{\"n\":1536,\"mean\":[";
    for (int i = 0; i < 1536; ++i) f << (i ? "," : "") << "0";
    f << "],\"scale\":[";
    for (int i = 0; i < 1536; ++i) f << (i ? "," : "") << "1";
    f << "],\"coef\":[";
    for (int i = 0; i < 1536; ++i) f << (i ? "," : "") << (i == 0 ? "1" : "0");
    f << "],\"intercept\":-1}";
  }
  auto v = OwwVerifier::load_json(p);
  std::vector<float> x(1536, 0.f);
  x[0] = 1.f;
  CHECK(v.score(x.data()) == doctest::Approx(0.5f));
  CHECK_THROWS(OwwVerifier::load_json(fs::path(MAXCPP_BUILD_DIR) / "nope.json"));
  fs::remove(p);
}

// Model-dependent: Triton's models are read in place (never copied into the repo); skipped when absent.
TEST_CASE("detector: streams silence with the real models") {
  const fs::path tv = "C:/Users/shash/playground/TritonBundle/Voice Assistant";
  const fs::path rm = tv / ".venv/Lib/site-packages/openwakeword/resources/models";
  const fs::path wake = tv / "models/hey_triton.onnx";
  if (!fs::exists(rm / "melspectrogram.onnx") || !fs::exists(wake)) { MESSAGE("models absent, skipped"); return; }
  OwwDetector d(rm / "melspectrogram.onnx", rm / "embedding_model.onnx", wake);
  std::vector<int16_t> z(512, 0);
  size_t blocks = 0;
  for (int i = 0; i < 100; ++i)
    for (auto& b : d.feed(z.data(), z.size())) {
      ++blocks;
      CHECK(b.score >= 0.f);
      CHECK(b.score < 0.5f);
      CHECK_FALSE(b.hit);
    }
  CHECK(blocks == 40);  // 51200 / 1280
}
