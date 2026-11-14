#include "audio/vad.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#include <windows.h>

#include <onnxruntime_cxx_api.h>

#include "audio/capture.hpp"

namespace max::audio {

namespace {
constexpr size_t kContext = 64;
constexpr size_t kHidden = 128;
}  // namespace

struct SileroVad::Impl {
  Ort::Env env{ORT_LOGGING_LEVEL_FATAL, "max"};
  Ort::Session session{nullptr};
  Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
  std::array<float, kHidden> h{}, c{};
  std::array<float, kContext> context{};
  std::string in_name, h_name, c_name;
  std::vector<std::string> out_names;
};

SileroVad::SileroVad(const std::filesystem::path& model) : impl_(std::make_unique<Impl>()) {
  try {
    Ort::SessionOptions so;
    so.SetIntraOpNumThreads(1);
    so.SetInterOpNumThreads(1);
    so.SetLogSeverityLevel(4);
    so.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    impl_->session = Ort::Session(impl_->env, model.c_str(), so);
    Ort::AllocatorWithDefaultOptions alloc;
    const size_t nin = impl_->session.GetInputCount();
    if (nin != 3) throw VadError("unexpected Silero model: expected 3 inputs (input, h, c)");
    impl_->in_name = impl_->session.GetInputNameAllocated(0, alloc).get();
    impl_->h_name = impl_->session.GetInputNameAllocated(1, alloc).get();
    impl_->c_name = impl_->session.GetInputNameAllocated(2, alloc).get();
    const size_t nout = impl_->session.GetOutputCount();
    if (nout < 3) throw VadError("unexpected Silero model: expected 3 outputs");
    for (size_t i = 0; i < nout; ++i) impl_->out_names.emplace_back(impl_->session.GetOutputNameAllocated(i, alloc).get());
  } catch (const Ort::Exception& e) {
    throw VadError(std::string("cannot load the Silero VAD model: ") + e.what());
  }
  reset();
}

SileroVad::~SileroVad() = default;

void SileroVad::reset() {
  impl_->h.fill(0.0f);
  impl_->c.fill(0.0f);
  impl_->context.fill(0.0f);
}

float SileroVad::operator()(const float* frame) {
  std::array<float, kContext + kFrameSamples> x;
  std::memcpy(x.data(), impl_->context.data(), kContext * sizeof(float));
  std::memcpy(x.data() + kContext, frame, kFrameSamples * sizeof(float));
  const std::array<int64_t, 2> xs{1, static_cast<int64_t>(x.size())};
  const std::array<int64_t, 3> hs{1, 1, static_cast<int64_t>(kHidden)};
  std::array<Ort::Value, 3> inputs{
      Ort::Value::CreateTensor<float>(impl_->mem, x.data(), x.size(), xs.data(), xs.size()),
      Ort::Value::CreateTensor<float>(impl_->mem, impl_->h.data(), impl_->h.size(), hs.data(), hs.size()),
      Ort::Value::CreateTensor<float>(impl_->mem, impl_->c.data(), impl_->c.size(), hs.data(), hs.size())};
  const char* in_names[3] = {impl_->in_name.c_str(), impl_->h_name.c_str(), impl_->c_name.c_str()};
  std::vector<const char*> out_names;
  for (const auto& n : impl_->out_names) out_names.push_back(n.c_str());
  try {
    auto out = impl_->session.Run(Ort::RunOptions{nullptr}, in_names, inputs.data(), 3, out_names.data(), out_names.size());
    const float prob = out[0].GetTensorData<float>()[0];
    std::memcpy(impl_->h.data(), out[1].GetTensorData<float>(), kHidden * sizeof(float));
    std::memcpy(impl_->c.data(), out[2].GetTensorData<float>(), kHidden * sizeof(float));
    std::memcpy(impl_->context.data(), x.data() + x.size() - kContext, kContext * sizeof(float));
    return prob;
  } catch (const Ort::Exception& e) {
    throw VadError(std::string("Silero VAD inference failed: ") + e.what());
  }
}

std::filesystem::path find_silero_model(const std::filesystem::path& models_dir) {
  namespace fs = std::filesystem;
  std::vector<fs::path> found;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(models_dir, ec)) {
    auto n = e.path().filename().wstring();
    if (n.rfind(L"silero_vad", 0) == 0 && e.path().extension() == L".onnx") found.push_back(e.path());
  }
  if (found.empty()) throw VadError("no silero_vad*.onnx found in " + models_dir.string());
  std::sort(found.begin(), found.end());
  return found.back();
}

std::filesystem::path default_models_dir(const std::filesystem::path& fallback) {
  namespace fs = std::filesystem;
  wchar_t env[MAX_PATH * 2];
  const DWORD n = GetEnvironmentVariableW(L"MAX_MODELS_DIR", env, MAX_PATH * 2);
  if (n > 0 && n < MAX_PATH * 2) return fs::path(env);
  wchar_t exe[MAX_PATH * 2];
  const DWORD m = GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
  std::error_code ec;
  if (m > 0 && m < MAX_PATH * 2) {
    fs::path p = fs::path(exe).parent_path() / L"models";
    if (fs::is_directory(p, ec)) return p;
  }
  return fallback;
}

}  // namespace max::audio
