#include "ears/factory.hpp"

#include "audio/kws.hpp"
#include "audio/stt.hpp"
#include "audio/vad.hpp"
#include "core/log.hpp"
#include "core/util.hpp"

namespace max::ears {

namespace fs = std::filesystem;

namespace {
/// MoonshineTranscriber that is built on first use (or by preload()).
class LazyTranscriber final : public ITranscriber {
 public:
  LazyTranscriber(fs::path dir, std::string size, int threads) : dir_(std::move(dir)), size_(std::move(size)), threads_(threads) {}
  void ensure() {
    std::lock_guard lk(mu_);
    if (!stt_) stt_ = std::make_unique<audio::MoonshineTranscriber>(dir_, size_, threads_);
  }
  std::string transcribe(const float* s, size_t n) override {
    ensure();
    std::lock_guard run(run_mu_);  // one decode at a time: the ears and the phone remote share this recognizer
    return stt_->transcribe(s, n);
  }

 private:
  std::mutex mu_, run_mu_;
  fs::path dir_;
  std::string size_;
  int threads_;
  std::unique_ptr<audio::MoonshineTranscriber> stt_;
};
}  // namespace

fs::path models_dir(const Json& cfg) {
  Json stt = section(cfg, "stt");
  std::string root = stt.value("download_root", std::string());
  if (!root.empty()) return resolve_path(cfg, root);
  return config_root(cfg) / L"models";
}

fs::path vad_model_path(const Json& cfg) {
  Json wake = section(cfg, "wake");
  std::string v = wake.value("vad_model", std::string());
  if (!v.empty()) return resolve_path(cfg, v);
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(models_dir(cfg), ec)) {
    const auto n = e.path().filename().wstring();
    if (n.rfind(L"silero_vad", 0) == 0 && e.path().extension() == L".onnx") return e.path();
  }
  throw audio::VadError("no silero_vad*.onnx in " + narrow(models_dir(cfg).wstring()) + " (put it there or set [wake] vad_model)");
}

std::optional<fs::path> kws_model_path(const Json& cfg) {
  Json wake = section(cfg, "wake");
  const std::string m = wake.value("kws_model", std::string());
  return audio::find_kws_dir(models_dir(cfg), m.empty() ? fs::path() : resolve_path(cfg, m));
}

std::shared_ptr<Ears> make_ears(const Json& cfg, std::unique_ptr<IFrameSource> source) {
  Json stt = section(cfg, "stt");
  const std::string engine = stt.value("engine", std::string("moonshine"));
  if (engine != "moonshine") log_warn("ears", "stt.engine '{}' is not available in this build; using moonshine", engine);
  const std::string size = stt.value("moonshine_model", std::string("base"));
  const std::string wake_size = stt.value("moonshine_wake_model", size);
  const int threads = stt.value("cpu_threads", 4);
  const fs::path dir = models_dir(cfg);

  EarsDeps d;
  d.mic = MicStream::from_config(cfg, std::move(source));
  const fs::path vad_path = vad_model_path(cfg);
  auto vad = std::make_shared<audio::SileroVad>(vad_path);
  d.vad = [vad](const float* f) { return (*vad)(f); };
  d.vad_reset = [vad] { vad->reset(); };
  auto command = std::make_shared<LazyTranscriber>(dir, size, threads);
  std::shared_ptr<LazyTranscriber> wake = command;
  if (wake_size != size) wake = std::make_shared<LazyTranscriber>(dir, wake_size, threads);
  d.command_stt = command;
  d.wake_stt = wake;
  d.preload = [command, wake] {
    wake->ensure();
    command->ensure();
  };
  d.make_barge_vad = [vad_path] {
    auto v = std::make_shared<audio::SileroVad>(vad_path);
    return BargeVad{[v](const float* f) { return (*v)(f); }, [v] { v->reset(); }};
  };
  if (wake::kws_enabled(cfg)) {
    if (auto kdir = kws_model_path(cfg)) {
      try {
        d.kws = std::make_shared<audio::KeywordSpotter>(*kdir, audio::KwsConfig::from_config(cfg));
        log_info("ears", "wake: acoustic keyword spotter on ({})", narrow(kdir->filename().wstring()));
      } catch (const std::exception& e) {
        log_warn("ears", "wake: keyword spotter unavailable, using the transcript only: {}", e.what());
      }
    } else {
      log_info("ears", "wake: [wake] kws is on but no sherpa-onnx-kws-* model is installed in {}; using the transcript only", narrow(models_dir(cfg).wstring()));
    }
  }
  return std::make_shared<Ears>(cfg, std::move(d));
}

}  // namespace max::ears
