#include "wake/oww.hpp"

#include <algorithm>
#include <array>
#include <deque>

#include <windows.h>

#include <onnxruntime_cxx_api.h>

namespace max::wake {

namespace {
constexpr size_t kBlock = 1280, kOverlap = 160 * 3, kMelBins = 32, kMelWin = 76, kEmbDim = 96, kEmbWin = 16;
constexpr size_t kMelMax = 970, kRawMax = kBlock + kOverlap;
constexpr int kWarmup = 5;  // openWakeWord reports 0 for the first 5 blocks

struct Net {
  Ort::Session s{nullptr};
  std::string in, out;
};
}  // namespace

struct OwwDetector::Impl {
  Ort::Env env{ORT_LOGGING_LEVEL_FATAL, "max_oww"};
  Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
  Net mel, emb, wake;
  std::optional<OwwVerifier> verifier;
  OwwPolicy policy;
  std::function<bool()> speech;
  std::vector<float> pending, raw, melbuf, feat;  // melbuf: frames x 32, feat: embeddings x 96
  int64_t pos = 0;
  int blocks = 0;

  void load(Net& n, const std::filesystem::path& p) {
    Ort::SessionOptions so;
    so.SetIntraOpNumThreads(1);
    so.SetInterOpNumThreads(1);
    so.SetLogSeverityLevel(4);
    try {
      n.s = Ort::Session(env, p.c_str(), so);
      Ort::AllocatorWithDefaultOptions a;
      n.in = n.s.GetInputNameAllocated(0, a).get();
      n.out = n.s.GetOutputNameAllocated(0, a).get();
    } catch (const Ort::Exception& e) {
      throw OwwError("cannot load " + p.string() + ": " + e.what());
    }
  }

  std::vector<float> run(Net& n, std::vector<float>& x, std::vector<int64_t> shape) {
    auto t = Ort::Value::CreateTensor<float>(mem, x.data(), x.size(), shape.data(), shape.size());
    const char* in = n.in.c_str();
    const char* out = n.out.c_str();
    auto r = n.s.Run(Ort::RunOptions{nullptr}, &in, &t, 1, &out, 1);
    const size_t cnt = r[0].GetTensorTypeAndShapeInfo().GetElementCount();
    const float* d = r[0].GetTensorData<float>();
    return {d, d + cnt};
  }

  void reset() {
    pending.clear();
    raw.clear();
    melbuf.assign(kMelWin * kMelBins, 1.0f);
    feat.assign(kEmbWin * kEmbDim, 0.0f);
    pos = 0;
    blocks = 0;
    policy.reset();
  }

  OwwBlock block(const float* b) {
    raw.insert(raw.end(), b, b + kBlock);
    if (raw.size() > kRawMax) raw.erase(raw.begin(), raw.end() - kRawMax);
    std::vector<float> in(raw);
    auto m = run(mel, in, {1, int64_t(in.size())});
    for (auto& v : m) v = v / 10.0f + 2.0f;
    melbuf.insert(melbuf.end(), m.begin(), m.end());
    const size_t maxv = kMelMax * kMelBins;
    if (melbuf.size() > maxv) melbuf.erase(melbuf.begin(), melbuf.end() - maxv);
    std::vector<float> win(melbuf.end() - kMelWin * kMelBins, melbuf.end());
    auto e = run(emb, win, {1, int64_t(kMelWin), int64_t(kMelBins), 1});
    if (e.size() != kEmbDim) throw OwwError("embedding model: unexpected output size");
    feat.erase(feat.begin(), feat.begin() + kEmbDim);
    feat.insert(feat.end(), e.begin(), e.end());  // feat always holds the last 16 embeddings
    std::vector<float> w(feat);
    OwwBlock o;
    o.model_score = o.score = run(wake, w, {1, int64_t(kEmbWin), int64_t(kEmbDim)})[0];
    if (verifier && o.model_score >= policy.rule().verifier_gate) {
      o.score = verifier->score(feat.data());
      o.verified = true;
    }
    pos += kBlock;
    o.end_sample = pos;
    if (++blocks <= kWarmup) {
      o.model_score = o.score = 0;
      return o;
    }
    o.hit = policy.update(o.score, [this] { return !speech || speech(); });
    return o;
  }

  std::vector<OwwBlock> feed(const float* s, size_t n) {
    pending.insert(pending.end(), s, s + n);
    std::vector<OwwBlock> out;
    size_t off = 0;
    for (; pending.size() - off >= kBlock; off += kBlock) out.push_back(block(pending.data() + off));
    pending.erase(pending.begin(), pending.begin() + off);
    return out;
  }
};

OwwDetector::OwwDetector(const std::filesystem::path& mel, const std::filesystem::path& embedding,
                         const std::filesystem::path& wake_model, const std::filesystem::path& verifier_json)
    : impl_(std::make_unique<Impl>()) {
  impl_->load(impl_->mel, mel);
  impl_->load(impl_->emb, embedding);
  impl_->load(impl_->wake, wake_model);
  if (!verifier_json.empty()) {
    try {
      impl_->verifier.emplace(OwwVerifier::load_json(verifier_json));
    } catch (const std::runtime_error& e) {
      throw OwwError(e.what());
    }
  }
  impl_->reset();
}

OwwDetector::~OwwDetector() = default;

std::vector<OwwBlock> OwwDetector::feed(const int16_t* s, size_t n) {
  std::vector<float> f(s, s + n);
  return impl_->feed(f.data(), n);
}

std::vector<OwwBlock> OwwDetector::feed(const float* s, size_t n) {
  std::vector<float> f(n);
  for (size_t i = 0; i < n; ++i) f[i] = std::clamp(s[i], -1.0f, 1.0f) * 32767.0f;
  return impl_->feed(f.data(), n);
}

void OwwDetector::set_rule(const OwwRule& r) { impl_->policy.set_rule(r); }
void OwwDetector::set_speech_check(std::function<bool()> f) { impl_->speech = std::move(f); }
void OwwDetector::reset() { impl_->reset(); }

}  // namespace max::wake
