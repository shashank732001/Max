#include "ears/echo.hpp"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <format>

#include "audio/capture.hpp"
#include "audio/resampler.hpp"
#include "audio/wasapi.hpp"
#include "core/log.hpp"
#include "core/util.hpp"

namespace max::ears {

using audio::ComPtr;
using audio::kSampleRate;

namespace {

constexpr double kRate = static_cast<double>(kSampleRate);
constexpr double kMaxGain = 4.0;
constexpr size_t kMinRatioBins = 8;

int64_t bin_of(double t) { return static_cast<int64_t>(std::floor(t / EchoGateModel::kBinS)); }

}  // namespace

// ------------------------------------------------------------------------------------------ modes and config

const char* echo_mode_name(EchoMode m) {
  switch (m) {
    case EchoMode::Auto: return "auto";
    case EchoMode::System: return "system";
    case EchoMode::Gate: return "gate";
    case EchoMode::Off: return "off";
  }
  return "auto";
}

EchoMode parse_echo_mode(std::string_view s, bool* bad) {
  std::string v(s);
  std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (bad) *bad = false;
  if (v == "auto") return EchoMode::Auto;
  if (v == "system") return EchoMode::System;
  if (v == "gate") return EchoMode::Gate;
  if (v == "off") return EchoMode::Off;
  if (bad) *bad = true;
  return EchoMode::Auto;
}

const char* capture_mode_name(CaptureMode m) {
  switch (m) {
    case CaptureMode::Max: return "max";
    case CaptureMode::Communications: return "communications";
    case CaptureMode::DspAec: return "dsp_aec";
  }
  return "max";
}

CaptureMode parse_capture_mode(std::string_view s, bool* bad) {
  std::string v(s);
  std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (bad) *bad = false;
  if (v == "max") return CaptureMode::Max;
  if (v == "communications") return CaptureMode::Communications;
  if (v == "dsp_aec") return CaptureMode::DspAec;
  if (bad) *bad = true;
  return CaptureMode::Max;
}

CaptureModeConfig CaptureModeConfig::from_config(const Json& cfg) {
  CaptureModeConfig c;
  const Json a = section(cfg, "audio");
  if (a.contains("capture_mode")) {
    if (a["capture_mode"].is_string()) c.mode = parse_capture_mode(a["capture_mode"].get<std::string>(), &c.bad);
    else c.bad = true;
  }
  if (a.contains("dsp_aes") && a["dsp_aes"].is_number_integer()) {
    const int v = a["dsp_aes"].get<int>();
    c.aes = v >= 0 && v <= 2 ? v : 0;
  }
  return c;
}

audio::CaptureOptions capture_options_for(CaptureMode mode, EchoMode echo) {
  audio::CaptureOptions o;
  switch (mode) {
    case CaptureMode::Max:
      o.communications = echo == EchoMode::Auto || echo == EchoMode::System;
      o.system_echo_reference = o.communications;
      o.require_reference = echo == EchoMode::Auto;  // auto only keeps the system canceller when it has a reference
      break;
    case CaptureMode::Communications:
      o.communications = o.system_echo_reference = o.require_reference = true;
      break;
    case CaptureMode::DspAec:
      break;
  }
  return o;
}

EchoGateConfig EchoGateConfig::from_config(const Json& cfg) {
  EchoGateConfig c;
  const Json a = section(cfg, "audio");
  c.margin_db = a.value("echo_margin_db", c.margin_db);
  c.tail_ms = std::max(0.0, a.value("echo_gate_tail_ms", c.tail_ms));
  if (a.contains("echo_gate_always") && a["echo_gate_always"].is_boolean()) c.always = a["echo_gate_always"].get<bool>();
  if (a.contains("echo_aec") && a["echo_aec"].is_boolean()) c.aec = a["echo_aec"].get<bool>();
  return c;
}

// ------------------------------------------------------------------------------------------ EchoGateModel

EchoGateModel::EchoGateModel(EchoGateConfig cfg)
    : cfg_(cfg),
      ref_(kSlots),
      mic_(kSlots),
      window_bins_(std::clamp(static_cast<size_t>(cfg.window_ms / 8.0), size_t{8}, size_t{256})),
      max_lag_bins_(std::clamp(static_cast<size_t>(cfg.max_delay_ms / 8.0), size_t{1}, size_t{200})) {}

void EchoGateModel::add_samples(std::vector<Slot>& ring, const float* x, size_t n, double end_ts) {
  for (size_t i = 0; i < n; ++i) {
    const double t = end_ts - static_cast<double>(n - 1 - i) / kRate;
    const int64_t b = bin_of(t);
    Slot& s = ring[static_cast<size_t>(((b % static_cast<int64_t>(kSlots)) + static_cast<int64_t>(kSlots)) % static_cast<int64_t>(kSlots))];
    if (s.id != b) s = Slot{b, 0.0, 0};
    s.sum += static_cast<double>(x[i]) * static_cast<double>(x[i]);
    ++s.count;
  }
}

double EchoGateModel::energy_at(const std::vector<Slot>& ring, int64_t bin) {
  const auto idx = static_cast<size_t>(((bin % static_cast<int64_t>(kSlots)) + static_cast<int64_t>(kSlots)) % static_cast<int64_t>(kSlots));
  const Slot& s = ring[idx];
  if (s.id != bin || s.count == 0) return 0.0;  // no data for this bin: silence
  return s.sum / s.count;
}

void EchoGateModel::push_reference(const float* x, size_t n, double end_ts) {
  if (n) add_samples(ref_, x, n, end_ts);
}

bool EchoGateModel::decide(const float* frame, size_t n, double ts) {
  ++frames_;
  if (n == 0) return true;
  double e_mic = 0;
  for (size_t i = 0; i < n; ++i) e_mic += static_cast<double>(frame[i]) * frame[i];
  e_mic /= static_cast<double>(n);
  add_samples(mic_, frame, n, ts);

  const int64_t b = bin_of(ts);
  const size_t W = window_bins_;
  const double audible = std::pow(10.0, cfg_.playing_db / 10.0);
  // Microphone envelope over the window (amplitude per 8 ms bin), and whether the laptop was audible in the window.
  std::vector<double> m(W);
  double sm = 0, smm = 0, ref_win = 0;
  for (size_t j = 0; j < W; ++j) {
    m[j] = std::sqrt(mic_energy(b - static_cast<int64_t>(j)));
    sm += m[j];
    smm += m[j] * m[j];
    ref_win += ref_energy(b - static_cast<int64_t>(j));
  }
  const double nW = static_cast<double>(W);
  const double var_m = smm - sm * sm / nW;

  // Delay search: correlation of the microphone envelope with the reference envelope at every lag.
  std::vector<double> corr_at(max_lag_bins_ + 1, -1.0);
  double best = -2.0;
  size_t best_k = 0;
  const bool searched = ref_win / nW > audible;
  if (searched) {
    for (size_t k = 0; k <= max_lag_bins_; ++k) {
      double sr = 0, srr = 0, smr = 0;
      for (size_t j = 0; j < W; ++j) {
        const double rj = std::sqrt(ref_energy(b - static_cast<int64_t>(j + k)));
        sr += rj;
        srr += rj * rj;
        smr += m[j] * rj;
      }
      const double var_r = srr - sr * sr / nW;
      const double cov = smr - sm * sr / nW;
      const double c = (var_m > 1e-12 && var_r > 1e-12) ? cov / std::sqrt(var_m * var_r) : 0.0;
      corr_at[k] = c;
      if (c > best) {
        best = c;
        best_k = k;
      }
    }
  }
  corr_ = searched ? std::max(best, -1.0) : 0.0;

  // Is this frame the owner, judged with the model so far?  Owner speech must neither move the lag nor pull the gain, so
  // both are learned only from frames that look like echo (or before anything has been learned).
  const bool judged_owner = learned() && is_owner(e_mic, b);
  const bool may_learn = !learned() || !judged_owner;
  // The lag is locked once a clear echo is found; it moves again only when the locked lag no longer explains the echo.
  if (searched && best >= cfg_.min_corr && may_learn && (!learned() || corr_at[static_cast<size_t>(lag_bins_)] < cfg_.min_corr))
    lag_bins_ = static_cast<int>(best_k);
  const bool confident = searched && corr_at[static_cast<size_t>(lag_bins_)] >= cfg_.min_corr;
  if (confident && may_learn) {
    // Echo gain: a low quantile of microphone / reference amplitude at the locked lag over the bins where the reference is
    // audible.  A quantile, not the median, so that owner speech in part of the window cannot raise it.
    std::vector<double> ratios;
    ratios.reserve(W);
    for (size_t j = 0; j < W; ++j) {
      const double rj = std::sqrt(ref_energy(b - static_cast<int64_t>(j) - lag_bins_));
      if (rj > 1e-3) ratios.push_back(m[j] / rj);
    }
    if (ratios.size() >= kMinRatioBins) {
      const size_t q = ratios.size() / 4;
      std::nth_element(ratios.begin(), ratios.begin() + static_cast<std::ptrdiff_t>(q), ratios.end());
      const double g_new = std::clamp(ratios[q], 0.0, kMaxGain);
      gain_ = gain_ > 0.0 ? gain_ + cfg_.gain_alpha * (g_new - gain_) : g_new;
    }
  }

  if (!learned()) return true;  // no echo model yet: the microphone is passed as it is
  if (!is_audible_echo(b)) return true;  // the laptop is not playing into this frame: pass
  const bool owner = is_owner(e_mic, b);
  if (!owner) ++muted_;
  return owner;
}

double EchoGateModel::delayed_reference(int64_t b) const {
  // Reference energy the echo of the frame ending at bin b would have: its four bins, delayed by the lag.
  double ref_e = 0;
  for (int j = 0; j < 4; ++j) ref_e += ref_energy(b - j - lag_bins_);
  return ref_e / 4.0;
}

bool EchoGateModel::is_audible_echo(int64_t b) const {
  return delayed_reference(b) > std::pow(10.0, cfg_.playing_db / 10.0);
}

bool EchoGateModel::is_owner(double e_mic, int64_t b) const {
  const double predicted = gain_ * gain_ * delayed_reference(b);
  return e_mic > predicted * std::pow(10.0, cfg_.margin_db / 10.0);
}

// ------------------------------------------------------------------------------------------ EchoGate

EchoGate::EchoGate(EchoGateConfig cfg) : cfg_(cfg), model_(cfg) {}

EchoGate::~EchoGate() { stop(); }

bool EchoGate::start(std::string& err) {
  if (active_.load()) return true;
  if (thread_.joinable()) thread_.join();
  stop_ = false;
  start_state_ = 0;
  start_error_.clear();
  thread_ = std::thread([this] { run(); });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (start_state_.load() == 0 && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  if (start_state_.load() != 1) {
    stop_ = true;
    err = start_state_.load() == 2 ? start_error_ : "the loopback capture did not start in time";
    if (thread_.joinable()) thread_.join();
    return false;
  }
  return true;
}

void EchoGate::stop() {
  stop_ = true;
  if (thread_.joinable()) thread_.join();
  active_ = false;
}

// The loopback follows the default speakers.  When they change (headphones plugged in, a Bluetooth speaker connected) or the device is reset, the
// session ends and the new default is opened, so the gate and the echo canceller keep a true reference.
void EchoGate::run() {
  bool first = true;
  while (!stop_.load()) {
    std::string lost;
    session(first, lost);
    if (first && start_state_.load() != 1) return;  // never started: start() reports why
    first = false;
    active_ = false;
    if (stop_.load()) break;
    log_warn("ears", "echo gate: the speaker loopback ended ({}); opening the default speakers again", lost);
    for (int i = 0; i < 20 && !stop_.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

void EchoGate::session(bool first, std::string& lost) {
  audio::ComScope com;
  ComPtr<IMMDevice> dev;
  ComPtr<IAudioClient> client;
  ComPtr<IAudioCaptureClient> cap;
  WAVEFORMATEX* mix = nullptr;
  HANDLE event = nullptr;
  auto fail = [&](const std::string& why) {
    if (first) {
      start_error_ = why;
      start_state_ = 2;
    }
    lost = why;
    if (mix) CoTaskMemFree(mix);
    if (event) CloseHandle(event);
  };
  if (FAILED(com.hr)) return fail("COM initialisation failed");
  std::string err;
  if (!audio::open_endpoint(false, "", dev, err)) return fail("no render device for the loopback: " + err);
  HRESULT hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void());
  if (FAILED(hr)) return fail("cannot activate the render device: " + audio::hresult_text(hr));
  hr = client->GetMixFormat(&mix);
  if (FAILED(hr)) return fail("cannot read the render format: " + audio::hresult_text(hr));
  const audio::SampleFormat fmt = audio::describe(mix);
  if (!((fmt.is_float && fmt.bits == 32) || (!fmt.is_float && (fmt.bits == 16 || fmt.bits == 24 || fmt.bits == 32))))
    return fail("unsupported render sample format");
  event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 2'000'000, 0, mix,
                          nullptr);
  if (FAILED(hr)) return fail("cannot open the loopback: " + audio::hresult_text(hr));
  hr = client->SetEventHandle(event);
  if (FAILED(hr)) return fail("cannot set the loopback event: " + audio::hresult_text(hr));
  hr = client->GetService(__uuidof(IAudioCaptureClient), cap.put_void());
  if (FAILED(hr)) return fail("cannot get the loopback service: " + audio::hresult_text(hr));
  hr = client->Start();
  if (FAILED(hr)) return fail("cannot start the loopback: " + audio::hresult_text(hr));

  audio::Resampler rs(static_cast<double>(fmt.sample_rate), kRate);
  std::vector<float> mono, resampled;
  active_ = true;
  start_state_ = 1;
  log_info("ears", "echo gate: loopback on the default speakers ({} Hz, {} ch)", fmt.sample_rate, fmt.channels);

  auto id_of = [](IMMDevice* d) {
    std::wstring s;
    LPWSTR id = nullptr;
    if (d && SUCCEEDED(d->GetId(&id)) && id) s = id;
    if (id) CoTaskMemFree(id);
    return s;
  };
  const std::wstring opened_id = id_of(dev.get());
  auto last_check = std::chrono::steady_clock::now();
  while (!stop_.load()) {
    const DWORD w = WaitForSingleObject(event, 50);
    if (w == WAIT_FAILED) {
      lost = "waiting for audio failed";
      break;
    }
    UINT32 packet = 0;
    for (;;) {
      const HRESULT hp = cap->GetNextPacketSize(&packet);
      if (FAILED(hp)) {
        lost = "the device reported an error, " + audio::hresult_text(hp);
        break;
      }
      if (packet == 0) break;
      BYTE* data = nullptr;
      UINT32 frames = 0;
      DWORD flags = 0;
      if (FAILED(cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) {
        lost = "the device reported an error";
        break;
      }
      audio::to_mono(data, frames, fmt, (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0, mono);
      cap->ReleaseBuffer(frames);
      resampled.clear();
      rs.process(mono.data(), mono.size(), resampled);
      if (resampled.empty()) continue;
      const double now = monotonic_seconds();
      note_level(resampled.data(), resampled.size(), now);
      loopback_.push(resampled.data(), resampled.size(), now);
      if (cfg_.aec) aec_.push_reference(resampled.data(), resampled.size(), now);
      if (sink_) sink_(resampled.data(), resampled.size(), now);
      std::lock_guard lk(mu_);
      model_.push_reference(resampled.data(), resampled.size(), now);
    }
    if (!lost.empty()) break;
    const auto tnow = std::chrono::steady_clock::now();
    if (tnow - last_check >= std::chrono::seconds(1)) {
      last_check = tnow;
      ComPtr<IMMDevice> cur;
      std::string derr;
      if (audio::open_endpoint(false, "", cur, derr) && id_of(cur.get()) != opened_id) {
        lost = "the default speakers changed";
        break;
      }
    }
  }
  client->Stop();
  active_ = false;
  if (mix) CoTaskMemFree(mix);
  CloseHandle(event);
  if (stop_.load()) lost.clear();
}

bool EchoGate::apply(float* frame, size_t n, double ts) {
  if (!active_.load()) return false;
  std::unique_lock lk(mu_, std::try_to_lock);
  if (!lk.owns_lock()) return false;  // never wait on the audio path
  if (model_.decide(frame, n, ts)) return false;
  std::fill(frame, frame + n, 0.0f);
  return true;
}

void EchoGate::note_level(const float* x, size_t n, double end_ts) {
  if (n == 0) return;
  double s = 0;
  for (size_t i = 0; i < n; ++i) s += static_cast<double>(x[i]) * x[i];
  s /= static_cast<double>(n);
  const double dur = static_cast<double>(n) / kRate;
  const double last = level_ts_.load();
  const double a = 1.0 - std::exp(-dur / 1.0);  // one second of memory; a gap since the last packet starts again from this one
  const double prev = end_ts - last > 1.5 ? s : level_ms_.load();
  level_ms_ = prev + a * (s - prev);
  level_ts_ = end_ts;
}

double EchoGate::media_db() const {
  if (monotonic_seconds() - level_ts_.load() > 1.5) return -120.0;
  const double ms = level_ms_.load();
  return ms > 1e-12 ? 10.0 * std::log10(ms) : -120.0;
}

void EchoGate::feed_reference(const float* x, size_t n, double end_ts) {
  note_level(x, n, end_ts);
  loopback_.push(x, n, end_ts);
  if (cfg_.aec) aec_.push_reference(x, n, end_ts);
  if (sink_) sink_(x, n, end_ts);
  std::lock_guard lk(mu_);
  model_.push_reference(x, n, end_ts);
}

bool EchoGate::cancel(const float* frame, double ts, EchoCanceller::Out& out) {
  if (!cfg_.aec || !active_.load()) return false;
  aec_.process(frame, ts, out);
  return true;
}

std::string EchoGate::status() const {
  std::lock_guard lk(mu_);
  const std::string aec = cfg_.aec ? std::format("; echo canceller delay {:.0f} ms, ERLE {:.1f} dB", aec_.delay_ms(), aec_.erle_db()) : std::string();
  return std::format("gain {:.2f}, delay {:.0f} ms, correlation {:.2f}, {} of {} frames silenced{}", model_.gain(), model_.delay_ms(),
                     model_.correlation(), model_.muted(), model_.frames(), aec);
}

}  // namespace max::ears
