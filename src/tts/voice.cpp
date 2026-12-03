#include "tts/voice.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>

#include "core/log.hpp"
#include "core/util.hpp"
#include "tts/audio_out.hpp"
#include "tts/sapi_voice.hpp"
#include "tts/winhttp_transport.hpp"

namespace max::tts {

namespace fs = std::filesystem;

constexpr size_t kMaxOfflineChars = 6000;
constexpr size_t kMaxOutstanding = 2;  // ElevenLabs limits concurrent requests

class Voice::Prefetch {
 public:
  Prefetch(std::string t, int e) : text(std::move(t)), epoch(e), token(std::make_shared<CancelToken>()) {}
  void cancel() { token->cancel(); wake(); }
  void wake() {
    std::lock_guard lk(mu);
    cv.notify_all();
  }
  void push(std::vector<uint8_t> chunk) {
    std::lock_guard lk(mu);
    q.push_back(std::move(chunk));
    cv.notify_all();
  }
  void finish(std::optional<std::string> err) {
    std::lock_guard lk(mu);
    error = std::move(err);
    done = true;
    cv.notify_all();
  }
  enum class Next { Chunk, End, Stopped };
  /// Wait for the next chunk; returns Stopped as soon as `stop` is set or the fetch was cancelled.
  Next next(std::vector<uint8_t>& out, const std::atomic<bool>& stop) {
    std::unique_lock lk(mu);
    for (;;) {
      if (stop.load() || token->cancelled()) return Next::Stopped;
      if (!q.empty()) {
        out = std::move(q.front());
        q.pop_front();
        return Next::Chunk;
      }
      if (done) return Next::End;
      cv.wait_for(lk, std::chrono::milliseconds(50));
    }
  }

  const std::string text;
  const int epoch;
  std::shared_ptr<CancelToken> token;
  std::mutex mu;
  std::condition_variable cv;
  std::deque<std::vector<uint8_t>> q;
  bool done = false;
  std::optional<std::string> error;
};

namespace {

std::string percent_encode(std::string_view s) {
  std::string o;
  char b[4];
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      o += static_cast<char>(c);
    } else {
      std::snprintf(b, sizeof b, "%%%02X", c);
      o += b;
    }
  }
  return o;
}

std::string trim(std::string_view s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return std::string(s.substr(a, b - a));
}

double steady_now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

HttpRequest make_tts_request(const TtsSettings& s, const std::string& api_key, std::string_view text) {
  HttpRequest r;
  r.method = "POST";
  r.target = "/v1/text-to-speech/" + percent_encode(s.voice_id) + "/stream?output_format=" + percent_encode(s.output_format);
  if (s.optimize_streaming_latency) r.target += "&optimize_streaming_latency=" + std::to_string(*s.optimize_streaming_latency);
  r.headers = {{"xi-api-key", api_key}, {"Content-Type", "application/json"}, {"Accept", "audio/*"}};
  Json body = {{"text", std::string(text)},
               {"model_id", s.model_id},
               {"voice_settings", {{"stability", s.stability}, {"similarity_boost", s.similarity_boost}, {"style", s.style},
                                   {"speed", s.speed}, {"use_speaker_boost", s.use_speaker_boost}}}};
  r.body = body.dump(-1, ' ', false, Json::error_handler_t::replace);
  return r;
}

// ---------------------------------------------------------------- construction

Voice::Voice(TtsSettings settings, std::optional<std::string> api_key, VoiceDeps deps)
    : s_(std::move(settings)), api_key_(api_key.value_or("")), deps_(std::move(deps)), rate_(s_.sample_rate()) {
  if (!deps_.clock) deps_.clock = steady_now;
  if (!deps_.transport) {
    deps_.transport = std::make_shared<WinHttpTransport>(s_.base_url, s_.connect_timeout_s, s_.read_timeout_s);
  }
  if (!deps_.offline) deps_.offline = std::make_shared<SapiVoice>(s_.offline_voice, s_.offline_rate, s_.offline_volume);
  if (!deps_.make_out) {
    auto dev = std::make_shared<SharedPlayback>(s_.output_device);
    bargein::EchoReference* ref = &reference_;
    deps_.make_out = [dev, ref](int rate) { return make_playback_out(dev, rate, ref); };
  }
}

Voice::~Voice() { close(); }

void Voice::set_on_first_audio(std::function<void()> fn) {
  std::lock_guard lk(cb_mu_);
  on_first_audio_ = std::move(fn);
}

void Voice::first_audio() {
  std::function<void()> cb;
  {
    std::lock_guard lk(cb_mu_);
    cb = on_first_audio_;
  }
  if (!cb) return;
  try {
    cb();
  } catch (...) {
    log_debug("tts", "first-audio callback failed");
  }
}

bool Voice::elevenlabs_paused() const { return deps_.clock() < eleven_off_until_.load(); }

void Voice::set_current(std::shared_ptr<IAudioOut> out, std::shared_ptr<Prefetch> pf) {
  std::lock_guard lk(state_mu_);
  cur_out_ = std::move(out);
  cur_prefetch_ = std::move(pf);
}

// ---------------------------------------------------------------- public API

std::shared_ptr<Voice::Prefetch> Voice::prepare(std::string_view text_in) {
  const std::string text = trim(text_in);
  if (text.empty() || api_key_.empty() || elevenlabs_paused()) return nullptr;
  {
    // A stock phrase ("Done.") plays from the local cache: no request, no network latency.  say() looks it up when not prepared.
    std::lock_guard lk(stock_mu_);
    if (stock_.find(text) != stock_.end()) return nullptr;
  }
  {
    std::lock_guard lk(fetch_mu_);
    if (closed_ || outstanding_ >= static_cast<int>(kMaxOutstanding)) return nullptr;
    ++outstanding_;
  }
  return start_prefetch(text);
}

void Voice::discard(const std::shared_ptr<Prefetch>& pf) {
  if (pf) pf->cancel();
}

std::shared_ptr<Voice::Prefetch> Voice::start_prefetch(std::string text) {
  auto pf = std::make_shared<Prefetch>(std::move(text), epoch_.load());
  {
    std::lock_guard lk(fetch_mu_);
    live_.erase(std::remove_if(live_.begin(), live_.end(), [](const std::weak_ptr<Prefetch>& w) { return w.expired(); }), live_.end());
    live_.push_back(pf);
    ++running_threads_;
  }
  try {
    std::thread([this, pf] { fetch(pf); }).detach();
  } catch (...) {
    pf->finish("could not start the fetch thread");
    std::lock_guard lk(fetch_mu_);
    --running_threads_;
    outstanding_ = std::max(0, outstanding_ - 1);
  }
  return pf;
}

void Voice::fetch(const std::shared_ptr<Prefetch>& pf) {
  std::optional<std::string> err;
  HttpRequest req = make_tts_request(s_, api_key_, pf->text);
  req.cancel = pf->token;
  HttpResult res = deps_.transport->request(req, [&](const uint8_t* p, size_t n) {
    if (pf->token->cancelled()) return false;
    pf->push(std::vector<uint8_t>(p, p + n));
    return true;
  });
  if (!pf->token->cancelled()) {
    if (res.error == NetError::Timeout) err = "timeout";
    else if (res.error == NetError::Network) err = "network error (" + res.detail + ")";
    else if (res.status != 200) err = classify_http_error(res.status, res.body.substr(0, 500));
  }
  pf->finish(std::move(err));
  std::lock_guard lk(fetch_mu_);
  outstanding_ = std::max(0, outstanding_ - 1);
  --running_threads_;
  fetch_cv_.notify_all();
}

void Voice::say(std::string_view text_in, std::shared_ptr<Prefetch> prepared) {
  const std::string text = trim(text_in);
  if (text.empty()) return;
  stop_ = false;
  if (prepared && prepared->epoch != epoch_.load()) {  // stop() happened since it was requested
    prepared->cancel();
    prepared = nullptr;
  }
  if (!prepared) {
    std::vector<uint8_t> cached;
    {
      std::lock_guard lk(stock_mu_);
      if (auto it = stock_.find(text); it != stock_.end()) cached = it->second;
    }
    if (!cached.empty()) {
      std::vector<int16_t> pcm(cached.size() / 2);
      std::memcpy(pcm.data(), cached.data(), pcm.size() * 2);
      play_samples(pcm.data(), pcm.size(), rate_);
      return;
    }
  }
  if (!api_key_.empty() && !elevenlabs_paused()) {
    SayResult r = say_elevenlabs(text, prepared);
    switch (r.outcome) {
      case Outcome::Done:
      case Outcome::Interrupted:  // already logged; falling back would repeat the sentence
        return;
      case Outcome::DeviceError:
        return;
      case Outcome::Failed:
        if (stop_.load()) return;
        note_eleven_failure(r.reason);
        break;
    }
  } else if (prepared) {
    prepared->cancel();
  }
  if (!stop_.load()) say_offline(text);
}

std::optional<std::vector<uint8_t>> Voice::synthesize_wav(std::string_view text_in) {
  const std::string text = trim(text_in);
  if (text.empty()) return std::nullopt;
  std::vector<uint8_t> pcm;
  int rate = rate_;
  if (!api_key_.empty() && !elevenlabs_paused()) {
    std::vector<uint8_t> data;
    HttpResult r = deps_.transport->request(make_tts_request(s_, api_key_, text), [&](const uint8_t* p, size_t n) {
      data.insert(data.end(), p, p + n);
      return true;
    });
    if (r.error == NetError::None && r.status == 200 && data.size() >= 2) {
      data.resize(data.size() & ~static_cast<size_t>(1));
      pcm = std::move(data);
    } else {
      note_eleven_failure(r.error == NetError::Timeout   ? "timeout"
                          : r.error == NetError::Network ? "network error (" + r.detail + ")"
                                                         : classify_http_error(r.status, r.body.substr(0, 500)));
    }
  }
  if (pcm.empty()) {
    std::string t = text;
    std::wstring w = widen(t);
    if (w.size() > kMaxOfflineChars) {
      w.resize(kMaxOfflineChars);
      t = narrow(w);
    }
    try {
      const std::atomic<bool> never{false};
      if (auto r = deps_.offline->render(t, never); r && !r->pcm.empty() && r->rate > 0) {
        pcm.resize(r->pcm.size() * 2);
        std::memcpy(pcm.data(), r->pcm.data(), pcm.size());
        rate = r->rate;
      }
    } catch (const std::exception& e) {
      log_warn("tts", "offline voice failed for the phone: {}", e.what());
    }
  }
  if (pcm.empty()) return std::nullopt;
  auto le32 = [](std::vector<uint8_t>& v, uint32_t x) { for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>(x >> (8 * i))); };
  auto le16 = [](std::vector<uint8_t>& v, uint16_t x) { v.push_back(static_cast<uint8_t>(x)); v.push_back(static_cast<uint8_t>(x >> 8)); };
  std::vector<uint8_t> wav;
  wav.reserve(44 + pcm.size());
  for (char c : std::string_view("RIFF")) wav.push_back(static_cast<uint8_t>(c));
  le32(wav, static_cast<uint32_t>(36 + pcm.size()));
  for (char c : std::string_view("WAVEfmt ")) wav.push_back(static_cast<uint8_t>(c));
  le32(wav, 16);
  le16(wav, 1);  // PCM
  le16(wav, 1);  // mono
  le32(wav, static_cast<uint32_t>(rate));
  le32(wav, static_cast<uint32_t>(rate) * 2);
  le16(wav, 2);
  le16(wav, 16);
  for (char c : std::string_view("data")) wav.push_back(static_cast<uint8_t>(c));
  le32(wav, static_cast<uint32_t>(pcm.size()));
  wav.insert(wav.end(), pcm.begin(), pcm.end());
  return wav;
}

void Voice::stop() {
  stop_ = true;
  ++epoch_;  // invalidates prefetches made before this call
  std::shared_ptr<IAudioOut> out;
  std::shared_ptr<Prefetch> pf;
  {
    std::lock_guard lk(state_mu_);
    out = cur_out_;
    pf = cur_prefetch_;
  }
  if (out) out->abort();
  if (pf) pf->cancel();
}

void Voice::close() {
  {
    std::lock_guard lk(fetch_mu_);
    if (closed_) return;
    closed_ = true;
  }
  stop();
  if (warm_cancel_) warm_cancel_->cancel();
  if (warm_thread_.joinable()) warm_thread_.join();
  {
    std::unique_lock lk(fetch_mu_);
    for (auto& w : live_)
      if (auto p = w.lock()) p->cancel();
    fetch_cv_.wait_for(lk, std::chrono::seconds(5), [&] { return running_threads_ == 0; });
  }
  if (deps_.transport) deps_.transport->close();
}

// ---------------------------------------------------------------- ElevenLabs

Voice::SayResult Voice::say_elevenlabs(const std::string& text, std::shared_ptr<Prefetch> pf) {
  std::shared_ptr<IAudioOut> out;
  try {
    out = deps_.make_out(rate_);
  } catch (const std::exception& e) {
    log_error("tts", "cannot play audio: {}", e.what());
    return {Outcome::DeviceError, e.what()};
  }
  if (!pf) {
    {
      std::lock_guard lk(fetch_mu_);
      ++outstanding_;
    }
    pf = start_prefetch(text);
  }
  set_current(out, pf);
  SayResult result;
  std::optional<std::string> error;
  try {
    // Feed HTTP chunks to the player with a small jitter buffer (prebuffer), carrying a split sample over.
    const size_t threshold = static_cast<size_t>(rate_ * 2 * s_.prebuffer_ms / 1000.0);
    std::vector<uint8_t> pending, carry;
    bool started = false;
    auto write_bytes = [&](const uint8_t* p, size_t n) {
      carry.insert(carry.end(), p, p + n);
      const size_t usable = carry.size() - (carry.size() % 2);
      if (usable == 0) return;
      std::vector<int16_t> samples(usable / 2);
      std::memcpy(samples.data(), carry.data(), usable);
      carry.erase(carry.begin(), carry.begin() + static_cast<std::ptrdiff_t>(usable));
      out->write(samples.data(), samples.size());
    };
    bool stopped = false;
    std::vector<uint8_t> chunk;
    for (;;) {
      const auto n = pf->next(chunk, stop_);
      if (n == Prefetch::Next::Stopped) {
        stopped = true;
        out->abort();
        break;
      }
      if (n == Prefetch::Next::End) break;
      if (chunk.empty()) continue;
      if (started) {
        write_bytes(chunk.data(), chunk.size());
        continue;
      }
      pending.insert(pending.end(), chunk.begin(), chunk.end());
      if (pending.size() >= threshold) {
        first_audio();
        write_bytes(pending.data(), pending.size());
        pending.clear();
        started = true;
      }
    }
    if (!stopped) {
      std::lock_guard lk(pf->mu);
      error = pf->error;
    }
    if (!stopped && !error) {
      if (!pending.empty() && !stop_.load()) {
        first_audio();
        write_bytes(pending.data(), pending.size());
      }
      if (!stop_.load()) out->finish();
    } else if (error) {
      // Audio that already started cannot be replayed from the top without repeating the sentence.
      out->abort();
      if (out->samples_written() > 0) {
        log_warn("tts", "ElevenLabs stream interrupted mid-utterance ({}); utterance cut short", *error);
        result.outcome = Outcome::Interrupted;
      } else {
        result.outcome = Outcome::Failed;
      }
      result.reason = *error;
    }
  } catch (const AudioDeviceError& e) {
    log_error("tts", "cannot play audio: {}", e.what());
    result.outcome = Outcome::DeviceError;
  }
  pf->cancel();
  out->abort();  // no-op after a clean finish(); frees the device on any error
  set_current(nullptr, nullptr);
  return result;
}

void Voice::note_eleven_failure(const std::string& reason) {
  // A rejected request would be rejected again: stop paying a failed round trip per sentence.
  const bool hard = reason.starts_with("401") || reason.starts_with("402") || reason.find("quota") != std::string::npos;
  const bool permanent = hard || reason.starts_with("400") || reason.starts_with("404") || reason.starts_with("422");
  if (permanent) {
    const int minutes = hard ? 60 : 10;
    eleven_off_until_ = deps_.clock() + minutes * 60.0;
    log_warn("tts", "ElevenLabs TTS failed ({}); using the offline voice for the next {} minutes", reason, minutes);
  } else {
    log_warn("tts", "ElevenLabs TTS failed ({}); using offline voice for this utterance", reason);
  }
}

// ---------------------------------------------------------------- offline voice

void Voice::play_samples(const int16_t* pcm, size_t n, int rate) {
  std::shared_ptr<IAudioOut> out;
  try {
    out = deps_.make_out(rate);
  } catch (const std::exception& e) {
    log_error("tts", "cannot play audio: {}", e.what());
    return;
  }
  set_current(out, nullptr);
  try {
    const size_t step = static_cast<size_t>(std::max(1, rate / 20));
    bool first = true;
    for (size_t start = 0; start < n; start += step) {
      if (stop_.load()) {
        out->abort();
        break;
      }
      if (first) {
        first_audio();
        first = false;
      }
      out->write(pcm + start, std::min(step, n - start));
    }
    if (!stop_.load()) out->finish();
  } catch (const AudioDeviceError& e) {
    log_error("tts", "cannot play audio: {}", e.what());
  }
  out->abort();
  set_current(nullptr, nullptr);
}

void Voice::say_offline(const std::string& text) {
  std::string t = text;
  {
    std::wstring w = widen(t);
    if (w.size() > kMaxOfflineChars) {
      w.resize(kMaxOfflineChars);
      t = narrow(w);
    }
  }
  try {
    if (auto r = deps_.offline->render(t, stop_)) {
      if (!r->pcm.empty()) {
        play_samples(r->pcm.data(), r->pcm.size(), r->rate);
        return;
      }
    }
    if (stop_.load()) return;
    if (!deps_.offline->speak_direct(t, stop_)) log_error("tts", "offline voice unavailable");
  } catch (const std::exception& e) {
    log_error("tts", "offline voice failed: {}", e.what());
  }
}

// ---------------------------------------------------------------- chime

void Voice::chime(std::string_view kind) {
  const std::vector<int16_t> pcm = synth_chime(kind, s_.chime_volume);  // unknown kind throws (the risk gate relies on it)
  stop_ = false;
  play_samples(pcm.data(), pcm.size(), kChimeRate);
}

// ---------------------------------------------------------------- stock phrase cache

std::optional<std::vector<uint8_t>> Voice::synthesize_stock(const std::string& text) {
  HttpRequest req = make_tts_request(s_, api_key_, text);
  req.cancel = warm_cancel_;
  std::vector<uint8_t> data;
  HttpResult r = deps_.transport->request(req, [&](const uint8_t* p, size_t n) {
    data.insert(data.end(), p, p + n);
    return true;
  });
  if (r.error != NetError::None) {
    log_warn("tts", "could not pre-synthesise a stock phrase ({})", r.error == NetError::Timeout ? "timeout" : "network error");
    return std::nullopt;
  }
  if (r.status != 200 || data.empty() || data.size() % 2) {
    log_warn("tts", "could not pre-synthesise a stock phrase (HTTP {})", r.status);
    return std::nullopt;
  }
  return data;
}

void Voice::drop_stale_cache() const {
  const std::string keep = stock_prefix(s_) + "_";
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(s_.cache_dir, ec)) {
    const std::string name = narrow(e.path().filename().wstring());
    if (e.path().extension() == ".pcm" && !name.starts_with(keep)) fs::remove(e.path(), ec);
  }
}

int Voice::prepare_stock() {
  if (api_key_.empty() || s_.stock_texts.empty()) return 0;
  std::error_code ec;
  fs::create_directories(s_.cache_dir, ec);
  drop_stale_cache();
  for (const std::string& text : s_.stock_texts) {
    if (closed_) break;
    const fs::path path = s_.cache_dir / fs::path(widen(stock_file_name(s_, text)));
    std::vector<uint8_t> pcm;
    {
      std::ifstream in(path, std::ios::binary);
      if (in) pcm.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    if (pcm.empty() || pcm.size() % 2) {
      auto fresh = synthesize_stock(text);
      if (!fresh) continue;
      pcm = std::move(*fresh);
      fs::path tmp = path;
      tmp.replace_extension(L".tmp");
      bool wrote = false;
      {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char*>(pcm.data()), static_cast<std::streamsize>(pcm.size()));
        wrote = static_cast<bool>(o);
      }
      if (wrote) fs::rename(tmp, path, ec);  // replaces an existing file on Windows
      if (!wrote || ec) {
        log_warn("tts", "could not write the stock phrase cache");
        std::error_code e2;
        fs::remove(tmp, e2);
      }
    }
    std::lock_guard lk(stock_mu_);
    stock_[text] = std::move(pcm);
  }
  std::lock_guard lk(stock_mu_);
  return static_cast<int>(stock_.size());
}

void Voice::warm_up() {
  if (api_key_.empty() || warm_thread_.joinable()) return;
  warm_cancel_ = std::make_shared<CancelToken>();
  warm_thread_ = std::thread([this] {
    HttpRequest req;
    req.method = "GET";
    req.target = "/";
    req.cancel = warm_cancel_;
    deps_.transport->request(req, [](const uint8_t*, size_t) { return false; });  // purely an optimisation
    try {
      prepare_stock();
    } catch (const std::exception& e) {
      log_warn("tts", "stock phrase cache unavailable: {}", e.what());
    }
  });
}

}  // namespace max::tts
