#include "audio/kws.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <thread>
#include <vector>

#include <sherpa-onnx/c-api/c-api.h>

#include "core/log.hpp"
#include "core/util.hpp"

namespace max::audio {

namespace fs = std::filesystem;

KwsConfig KwsConfig::from_config(const nlohmann::json& cfg) {
  KwsConfig c;
  nlohmann::json w = nlohmann::json::object();
  if (cfg.is_object() && cfg.contains("wake") && cfg["wake"].is_object()) w = cfg["wake"];
  auto num = [&](const char* k, double d) { return w.contains(k) && w[k].is_number() ? w[k].get<double>() : d; };
  c.threshold = std::clamp(num("kws_threshold", c.threshold), 0.01, 0.99);
  c.bare_threshold = std::clamp(num("kws_bare_threshold", c.bare_threshold), 0.01, 0.99);
  c.boost = std::clamp(num("kws_boost", c.boost), 0.0, 10.0);
  c.bare_boost = std::clamp(num("kws_bare_boost", c.bare_boost), 0.0, 10.0);
  c.threads = std::clamp(static_cast<int>(num("kws_threads", c.threads)), 1, 4);
  return c;
}

// Token sequences for the gigaspeech BPE vocabulary (tokens.txt has "▁MA", "X", "▁HE", "Y", "▁HI", "▁OKAY"; there is no "▁MAX" piece, so
// "MAX" is "▁MA X" and "HEY" is "▁HE Y"; verified by a decode test in tests/ears/test_kws.cpp).  U+2581 is the BPE word-start mark.
std::string kws_keywords_text(const KwsConfig& c) {
  const std::string u = "\xE2\x96\x81";
  auto line = [&](const std::string& toks, double boost, double thr, const char* name) {
    return std::format("{} :{:.2f} #{:.2f} @{}\n", toks, boost, thr, name);
  };
  std::string s;
  s += line(u + "MA X", c.bare_boost, c.bare_threshold, "MAX");
  s += line(u + "HE Y " + u + "MA X", c.boost, c.threshold, "HEY_MAX");
  s += line(u + "OKAY " + u + "MA X", c.boost, c.threshold, "OKAY_MAX");
  s += line(u + "HI " + u + "MA X", c.boost, c.threshold, "HI_MAX");
  return s;
}

std::optional<fs::path> find_kws_dir(const fs::path& models_dir, const fs::path& explicit_dir) {
  std::error_code ec;
  auto complete = [&](const fs::path& d) {
    if (!fs::is_regular_file(d / L"tokens.txt", ec)) return false;
    bool e = false, dd = false, j = false;
    for (const auto& f : fs::directory_iterator(d, ec)) {
      const std::wstring n = f.path().filename().wstring();
      if (f.path().extension() != L".onnx") continue;
      e = e || n.rfind(L"encoder", 0) == 0;
      dd = dd || n.rfind(L"decoder", 0) == 0;
      j = j || n.rfind(L"joiner", 0) == 0;
    }
    return e && dd && j;
  };
  if (!explicit_dir.empty()) return complete(explicit_dir) ? std::optional<fs::path>(explicit_dir) : std::nullopt;
  if (!fs::is_directory(models_dir, ec)) return std::nullopt;
  std::vector<fs::path> cands;
  for (const auto& e : fs::directory_iterator(models_dir, ec))
    if (e.is_directory(ec) && e.path().filename().wstring().rfind(L"sherpa-onnx-kws-", 0) == 0 && complete(e.path())) cands.push_back(e.path());
  if (cands.empty()) return std::nullopt;
  std::sort(cands.begin(), cands.end(), std::greater<>());
  return cands.front();
}

namespace {
// encoder / joiner: the int8 file when there is one; decoder: the float one.
std::string pick(const fs::path& dir, const std::wstring& prefix, bool prefer_int8) {
  std::error_code ec;
  std::string best;
  int best_rank = -1;
  for (const auto& f : fs::directory_iterator(dir, ec)) {
    const std::wstring n = f.path().filename().wstring();
    if (n.rfind(prefix, 0) != 0 || f.path().extension() != L".onnx") continue;
    const bool is8 = n.find(L".int8.") != std::wstring::npos;
    const int rank = (is8 == prefer_int8) ? 2 : 1;
    if (rank > best_rank) {
      best_rank = rank;
      best = narrow(f.path().wstring());
    }
  }
  return best;
}
}  // namespace

struct KeywordSpotter::Impl {
  const SherpaOnnxKeywordSpotter* sp = nullptr;
  const SherpaOnnxOnlineStream* stream = nullptr;
  KwsConfig cfg;
  std::mutex mu;
  std::condition_variable cv, done_cv;
  std::deque<std::vector<float>> q;
  std::vector<wake::KwsHit> hits;
  int64_t fed = 0, processed = 0;
  uint64_t gen = 0;
  bool stop = false, busy = false;
  std::thread worker;
  HANDLE thread_handle = nullptr;

  void run() {
    for (;;) {
      std::vector<float> chunk;
      uint64_t g;
      {
        std::unique_lock lk(mu);
        cv.wait(lk, [&] { return stop || !q.empty(); });
        if (stop) return;
        chunk = std::move(q.front());
        q.pop_front();
        g = gen;
        busy = true;
      }
      SherpaOnnxOnlineStreamAcceptWaveform(stream, 16000, chunk.data(), static_cast<int32_t>(chunk.size()));
      std::vector<std::string> found;
      while (SherpaOnnxIsKeywordStreamReady(sp, stream)) {
        SherpaOnnxDecodeKeywordStream(sp, stream);
        const SherpaOnnxKeywordResult* r = SherpaOnnxGetKeywordResult(sp, stream);
        if (r && r->keyword && r->keyword[0]) {
          found.emplace_back(r->keyword);
          SherpaOnnxDestroyKeywordResult(r);
          SherpaOnnxResetKeywordStream(sp, stream);
        } else if (r) {
          SherpaOnnxDestroyKeywordResult(r);
        }
      }
      std::lock_guard lk(mu);
      busy = false;
      if (g != gen) {  // reset() ran while this chunk was in the decoder: its state belongs to the old audio
        SherpaOnnxResetKeywordStream(sp, stream);
        done_cv.notify_all();
        continue;
      }
      processed += static_cast<int64_t>(chunk.size());
      for (auto& k : found) {
        wake::KwsHit h;
        h.keyword = k;
        std::replace(h.keyword.begin(), h.keyword.end(), '_', ' ');
        h.end_sample = processed;
        h.threshold = static_cast<float>(h.keyword == "MAX" ? cfg.bare_threshold : cfg.threshold);
        hits.push_back(std::move(h));
      }
      done_cv.notify_all();
    }
  }
};

KeywordSpotter::KeywordSpotter(const fs::path& model_dir, const KwsConfig& cfg) : impl_(std::make_unique<Impl>()), dir_(model_dir) {
  impl_->cfg = cfg;
  const std::string enc = pick(dir_, L"encoder", true), dec = pick(dir_, L"decoder", false), joi = pick(dir_, L"joiner", true);
  const std::string tokens = narrow((dir_ / L"tokens.txt").wstring());
  if (enc.empty() || dec.empty() || joi.empty()) throw KwsError("keyword spotter model files not found in " + narrow(dir_.wstring()));
  const std::string kw = kws_keywords_text(cfg);
  SherpaOnnxKeywordSpotterConfig c;
  std::memset(&c, 0, sizeof(c));
  c.feat_config.sample_rate = 16000;
  c.feat_config.feature_dim = 80;
  c.model_config.transducer.encoder = enc.c_str();
  c.model_config.transducer.decoder = dec.c_str();
  c.model_config.transducer.joiner = joi.c_str();
  c.model_config.tokens = tokens.c_str();
  c.model_config.num_threads = cfg.threads;
  c.model_config.provider = "cpu";
  c.model_config.debug = 0;
  c.max_active_paths = 4;
  c.num_trailing_blanks = 1;
  c.keywords_score = 1.0f;
  c.keywords_threshold = 0.25f;
  c.keywords_buf = kw.c_str();
  c.keywords_buf_size = static_cast<int32_t>(kw.size());
  impl_->sp = SherpaOnnxCreateKeywordSpotter(&c);
  if (!impl_->sp) throw KwsError("keyword spotter would not load from " + narrow(dir_.wstring()));
  impl_->stream = SherpaOnnxCreateKeywordStream(impl_->sp);
  if (!impl_->stream) {
    SherpaOnnxDestroyKeywordSpotter(impl_->sp);
    throw KwsError("cannot create a keyword stream");
  }
  impl_->worker = std::thread([p = impl_.get()] { p->run(); });
  impl_->thread_handle = static_cast<HANDLE>(impl_->worker.native_handle());
  SetThreadPriority(impl_->thread_handle, THREAD_PRIORITY_BELOW_NORMAL);
}

KeywordSpotter::~KeywordSpotter() {
  {
    std::lock_guard lk(impl_->mu);
    impl_->stop = true;
  }
  impl_->cv.notify_all();
  if (impl_->worker.joinable()) impl_->worker.join();
  if (impl_->stream) SherpaOnnxDestroyOnlineStream(impl_->stream);
  if (impl_->sp) SherpaOnnxDestroyKeywordSpotter(impl_->sp);
}

void KeywordSpotter::feed(const float* samples, size_t n) {
  if (n == 0) return;
  {
    std::lock_guard lk(impl_->mu);
    impl_->q.emplace_back(samples, samples + n);
    impl_->fed += static_cast<int64_t>(n);
  }
  impl_->cv.notify_one();
}

void KeywordSpotter::sync(double timeout_s) {
  std::unique_lock lk(impl_->mu);
  impl_->done_cv.wait_for(lk, std::chrono::duration<double>(timeout_s), [&] { return impl_->processed >= impl_->fed && !impl_->busy; });
}

std::vector<wake::KwsHit> KeywordSpotter::take_hits(int64_t since_sample) {
  std::lock_guard lk(impl_->mu);
  std::vector<wake::KwsHit> out;
  for (auto& h : impl_->hits)
    if (h.end_sample >= since_sample) out.push_back(std::move(h));
  impl_->hits.clear();
  return out;
}

int64_t KeywordSpotter::fed_samples() const {
  std::lock_guard lk(impl_->mu);
  return impl_->fed;
}

void KeywordSpotter::reset() {
  std::unique_lock lk(impl_->mu);
  ++impl_->gen;
  impl_->q.clear();
  impl_->hits.clear();
  impl_->fed = impl_->processed = 0;
  // Wait for a chunk that is in the decoder to finish (the worker then resets the stream itself); otherwise reset it here under the lock.
  impl_->done_cv.wait_for(lk, std::chrono::milliseconds(500), [&] { return !impl_->busy; });
  if (!impl_->busy) SherpaOnnxResetKeywordStream(impl_->sp, impl_->stream);
}

double KeywordSpotter::worker_cpu_s() const {
  FILETIME c, e, k, u;
  if (!GetThreadTimes(impl_->thread_handle, &c, &e, &k, &u)) return 0;
  auto t = [](const FILETIME& f) { return static_cast<double>((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 1e7; };
  return t(k) + t(u);
}

}  // namespace max::audio
