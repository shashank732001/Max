#include "ears/mic.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>

#include "audio/resampler.hpp"
#include "audio/wasapi.hpp"
#include "audio/wav.hpp"
#include "core/log.hpp"
#include "core/util.hpp"
#include "core/wake_log.hpp"

namespace max::ears {

// ------------------------------------------------------------------------------------------ FileSource

FileSource::FileSource(std::vector<FileSegment> segments, double tail_s) {
  size_t total = 0;
  for (const auto& s : segments)
    total = std::max(total, static_cast<size_t>(std::max(0.0, s.at_s) * kRate) + s.samples.size());
  total += static_cast<size_t>(std::max(0.0, tail_s) * kRate);
  timeline_.assign(total, 0.0f);
  for (const auto& s : segments) {
    const size_t at = static_cast<size_t>(std::max(0.0, s.at_s) * kRate);
    std::copy(s.samples.begin(), s.samples.end(), timeline_.begin() + static_cast<std::ptrdiff_t>(at));
  }
}

bool FileSource::start(std::string&) {
  produced_ = 0;
  t0_ = monotonic_seconds();
  return true;
}

size_t FileSource::read(float* out, size_t n) {
  const double t0 = t0_.load();
  if (t0 <= 0) return 0;
  const size_t due = static_cast<size_t>(std::max(0.0, (monotonic_seconds() - t0) * kRate));
  const size_t have = produced_.load();
  if (due <= have) return 0;
  const size_t take = std::min(n, due - have);
  for (size_t i = 0; i < take; ++i) {
    const size_t pos = have + i;
    out[i] = pos < timeline_.size() ? timeline_[pos] : 0.0f;
  }
  produced_ = have + take;
  return take;
}

size_t FileSource::backlog() const {
  const double t0 = t0_.load();
  if (t0 <= 0) return 0;
  const size_t due = static_cast<size_t>(std::max(0.0, (monotonic_seconds() - t0) * kRate));
  const size_t have = produced_.load();
  return due > have ? due - have : 0;
}

std::unique_ptr<FileSource> make_file_source(const std::vector<std::pair<double, std::string>>& script) {
  std::vector<FileSegment> segs;
  for (const auto& [at, path] : script) {
    audio::WavData w = audio::read_wav(std::filesystem::path(widen(path)));
    FileSegment s;
    s.at_s = at;
    s.samples = w.sample_rate == kRate ? std::move(w.mono) : audio::resample(w.mono, w.sample_rate, kRate);
    segs.push_back(std::move(s));
  }
  return std::make_unique<FileSource>(std::move(segs), 2.0);
}

// ------------------------------------------------------------------------------------------ MicStream

MicStream::MicStream(std::unique_ptr<IFrameSource> source, size_t max_frames, double guard_ms, Clock clock)
    : clock_(clock ? std::move(clock) : Clock(monotonic_seconds)),
      source_(std::move(source)),
      max_frames_(std::max<size_t>(1, max_frames)),
      guard_s_(std::max(0.0, guard_ms) / 1000.0) {}

MicStream::~MicStream() { stop(); }

std::unique_ptr<MicStream> MicStream::from_config(const Json& cfg, std::unique_ptr<IFrameSource> source_override) {
  Json a = section(cfg, "audio");
  std::string device = a.value("input_device", std::string());
  size_t frames = static_cast<size_t>(a.value("queue_frames", 400));
  double guard = a.value("resume_guard_ms", 120.0);
  bool bad = false;
  const EchoMode mode = parse_echo_mode(a.value("echo_cancel", std::string("auto")), &bad);
  if (bad) log_warn("ears", "[audio] echo_cancel is not auto, system, gate or off; using auto");
  if (source_override) return std::make_unique<MicStream>(std::move(source_override), frames, guard);
  const CaptureModeConfig cap = CaptureModeConfig::from_config(cfg);
  if (cap.bad) log_warn("ears", "[audio] capture_mode is not max, communications or dsp_aec; using max");
  const audio::CaptureOptions opts = capture_options_for(cap.mode, mode);
  auto mic = std::make_unique<MicStream>(std::make_unique<WasapiSource>(device, opts), frames, guard);
  mic->configure_echo(mode, EchoGateConfig::from_config(cfg));
  mic->configure_capture(cap, capture_options_for(CaptureMode::Max, mode));
  return mic;
}

void MicStream::configure_capture(CaptureModeConfig cfg, audio::CaptureOptions fallback) {
  cap_cfg_ = cfg;
  fallback_opts_ = fallback;
  capture_name_ = capture_mode_name(cfg.mode);
}

std::string MicStream::capture_status() const {
  std::string s = std::string("capture_mode ") + capture_mode_name(cap_cfg_.mode);
  if (cap_cfg_.mode == CaptureMode::DspAec && dsp_ && dsp_->active()) s += std::format(" (AES {}; {})", cap_cfg_.aes, dsp_->status());
  if (cap_cfg_.mode != CaptureMode::Max && std::string(capture_name_) != capture_mode_name(cap_cfg_.mode)) s += std::string(" -> ") + capture_name_;
  if (!capture_note_.empty()) s += " (" + capture_note_ + ")";
  return s;
}

// Creates the DSP and the loopback that feeds it its reference.  False (with the reason in capture_note_) = use the max mode instead.
bool MicStream::start_dsp() {
  std::string err;
  auto backend = dsp_factory_ ? dsp_factory_(cap_cfg_.aes, err) : make_voice_capture_backend(cap_cfg_.aes, err);
  if (!backend) {
    capture_note_ = err.empty() ? "the Voice Capture DSP is unavailable" : err;
    return false;
  }
  gate_.reset();
  dsp_ = std::make_unique<DspAec>(std::move(backend));
  gate_ = std::make_unique<EchoGate>(echo_cfg_.relaxed_for_cleaned_stream(echo_mode_));
  gate_->set_reference_sink([d = dsp_.get()](const float* x, size_t n, double t) { d->push_reference(x, n, t); });
  std::string gerr;
  if (!gate_->start(gerr)) {
    gate_.reset();
    dsp_.reset();
    capture_note_ = "no speaker loopback for the reference: " + gerr;
    return false;
  }
  return true;
}

void MicStream::configure_echo(EchoMode mode, EchoGateConfig cfg) {
  echo_mode_ = mode;
  echo_cfg_ = cfg;
}

std::string MicStream::echo_status() const {
  std::string s = capture_status() + "; echo_cancel " + echo_mode_name(echo_mode_);
  if (source_ && (echo_mode_ == EchoMode::Auto || echo_mode_ == EchoMode::System))
    s += source_->system_aec_active() ? "; system AEC active" : "; system AEC not active";
  if (gate_) s += std::string(gate_->active() ? "; gate on (" : "; gate stopped (") + gate_->status() + ")";  // stays readable after stop()
  else s += "; gate off";
  if (!echo_note_.empty()) s += "; " + echo_note_;
  return s;
}

std::string MicStream::aec_status() const {
  if (!gate_ || !gate_->active()) return {};
  const EchoCanceller& a = gate_->canceller();
  return std::format("echo canceller: delay {:.0f} ms (peak {:.1f}), ERLE {:.1f} dB, {} delay changes, {} reference runs, {} microphone resyncs", a.delay_ms(),
                     a.delay_prominence(), a.erle_db(), a.delay_changes(), a.reference_runs(), a.mic_resyncs());
}

void MicStream::start() {
  if (started_.load()) return;
  if (source_) {
    // dsp_aec first (its loopback is the reference): when it cannot start the microphone opens the way the max mode would.
    capture_name_ = capture_mode_name(cap_cfg_.mode);
    capture_note_.clear();
    dsp_.reset();
    gate_.reset();
    bool dsp_ok = false;
    if (cap_cfg_.mode == CaptureMode::DspAec) {
      dsp_ok = start_dsp();
      if (!dsp_ok) {
        log_warn("ears", "capture_mode dsp_aec unavailable ({}); falling back to max", capture_note_);
        wake_log("mic", "capture_mode dsp_aec unavailable ({}); falling back to max", capture_note_);
        source_->use_options(fallback_opts_);
        capture_name_ = "max";
      }
    }
    std::string err;
    if (!source_->start(err)) throw MicError("cannot open microphone: " + err);
    // Layer 2: the loopback gate.  Plain microphone when it is off, or when it cannot start (one line, never an error).
    const bool system_ok = source_->system_aec_active();
    if (cap_cfg_.mode == CaptureMode::Communications) {
      if (system_ok) {
        capture_name_ = "communications";
      } else {
        capture_name_ = "max";
        capture_note_ = "Windows' echo cancellation is not active: " + (source_->aec_note().empty() ? std::string("plain microphone") : source_->aec_note());
        log_warn("ears", "capture_mode communications not active ({}); falling back to max", capture_note_);
      }
    }
    // A real canceller cleans the stream: the old gate must not also mute it (never "always", short tail).
    if (dsp_ok || system_ok) echo_cfg_ = echo_cfg_.relaxed_for_cleaned_stream(echo_mode_);
    const bool want_gate = !gate_ && want_echo_gate(echo_mode_, system_ok, false);
    if (echo_mode_ == EchoMode::System && !system_ok) echo_note_ = "system AEC not active, gate used instead";
    log_info("ears", "capture mode {}", capture_status());
    wake_log("mic", "capture mode {}", capture_status());
    if (want_gate) {
      gate_ = std::make_unique<EchoGate>(echo_cfg_);
      std::string gerr;
      if (!gate_->start(gerr)) {
        log_warn("ears", "echo gate unavailable ({}); using the plain microphone", gerr);
        gate_.reset();
        echo_note_ = echo_note_.empty() ? "gate unavailable" : echo_note_ + "; gate unavailable";
      } else {
        log_info("ears", "echo gate on (margin {:.0f} dB; {})", echo_cfg_.margin_db,
                 echo_cfg_.always ? std::string("applied all the time") : std::format("applied only for {:.0f} ms after Max speaks", echo_cfg_.tail_ms));
      }
    }
    stop_ = false;
    begin_watch();
    thread_ = std::thread([this] { run(); });
    watchdog_thread_ = std::thread([this] {
      while (!stop_.load()) {
        watchdog_tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
      }
    });
    log_info("ears", "microphone opened ({})", source_->description());
    wake_log("mic", "microphone opened ({})", source_->description());
  }
  started_ = true;
}

void MicStream::stop() {
  std::lock_guard serial(stop_mu_);
  stop_ = true;
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
  if (watchdog_thread_.joinable()) watchdog_thread_.join();
  if (source_ && started_.load()) source_->stop();
  if (gate_) gate_->stop();
  started_ = false;
}

void MicStream::run() {
  audio::ComScope com;  // the DSP is a COM object used from this thread
  std::vector<float> buf(kFrame);
  size_t filled = 0;
  while (!stop_.load()) {
    size_t got = source_->read(buf.data() + filled, kFrame - filled);
    filled += got;
    if (got > 0) note_source_data();
    if (filled < kFrame) {
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
      continue;
    }
    filled = 0;
    const double ts = clock_() - static_cast<double>(source_->backlog()) / kRate;
    feed(buf.data(), ts);
  }
}

void MicStream::feed(const float* frame, double ts) {
  const double now = clock_();
  {
    // Exact zeros for a long time = a device that reports packets but delivers nothing (muted, asleep): watchdog_tick() reopens it.
    float any = 0;
    for (size_t i = 0; i < kFrame && any == 0.0f; ++i) any = std::fabs(frame[i]);
    if (any == 0.0f) {
      if (zero_since_.load() <= 0.0) zero_since_ = now;
    } else {
      zero_since_ = 0.0;
    }
  }
  // dsp_aec: the canceller sees every frame, also while paused or muted (Max speaking: the echo is strongest then and it keeps adapting).
  const float* src = frame;
  bool dsp_cleaned = false;
  if (dsp_ && dsp_->active()) {
    dsp_buf_.assign(frame, frame + kFrame);
    if (dsp_->process(dsp_buf_.data(), kFrame, ts)) {
      src = dsp_buf_.data();
      dsp_cleaned = true;
    }
  }
  if (paused_.load()) return;
  if (now < ignore_until_.load()) {
    // A word spoken inside a mute window is lost: say so once the window is over (loud = above -30 dBFS).
    float pk = 0;
    for (size_t i = 0; i < kFrame; ++i) pk = std::max(pk, std::fabs(frame[i]));
    if (pk > 0.03f) {
      ++muted_loud_;
      muted_peak_ = std::max(muted_peak_, static_cast<double>(pk));
    }
    return;
  }
  if (muted_loud_ > 0) {
    log_info("ears", "mic: {} loud frames (peak {:.1f} dBFS) arrived inside a mute window and were ignored", muted_loud_, 20.0 * std::log10(muted_peak_ + 1e-9));
    wake_log("mic", "ignored: {} loud frames (peak {:.1f} dBFS) arrived inside a mute window (the 'I heard you' tick or Max's own voice)", muted_loud_,
             20.0 * std::log10(muted_peak_ + 1e-9));
    muted_loud_ = 0;
    muted_peak_ = 0;
  }
  Frame f;
  f.samples.assign(src, src + kFrame);
  // The speaker's own sound is silenced here, except while the barge-in monitor listens (gate_bypass_): then the adaptive echo
  // canceller subtracts it (the owner's voice, however quiet next to the echo, stays), or the raw microphone passes.
  if (gate_ && !gate_bypass_.load()) {
    // Only Max's own voice (and its tail) is gated: other sound from the speakers (music, a video) must not hide the owner's voice.
    if (echo_cfg_.always || now < gate_until_.load()) {
      float pk = 0;
      for (size_t i = 0; i < kFrame; ++i) pk = std::max(pk, std::fabs(f.samples[i]));
      if (gate_->apply(f.samples.data(), kFrame, ts) && pk > 0.03f) {
        ++gated_loud_;
        gated_peak_ = std::max(gated_peak_, static_cast<double>(pk));
        if (now - gated_report_ >= 5.0 && gated_loud_ >= 3) {
          log_info("ears", "mic: the echo gate silenced {} loud frames (peak {:.1f} dBFS) as the speakers' sound", gated_loud_, 20.0 * std::log10(gated_peak_ + 1e-9));
          wake_log("mic", "ignored: the echo gate silenced {} loud frames (peak {:.1f} dBFS) as the speakers' sound", gated_loud_, 20.0 * std::log10(gated_peak_ + 1e-9));
          gated_report_ = now;
          gated_loud_ = 0;
          gated_peak_ = 0;
        }
      }
    }
  } else if (gate_ && !dsp_cleaned) {  // (the NLMS canceller would only re-process what the DSP already cleaned)
    auto out = std::make_unique<EchoCanceller::Out>();
    if (gate_->cancel(f.samples.data(), ts, *out)) {
      f.samples.assign(out->residual, out->residual + kFrame);
      f.ref.assign(out->ref, out->ref + kFrame);
      f.ref_ms = out->ref_ms;
      f.ref_recent_ms = out->ref_recent_ms;
      f.ref_tail_ms = out->ref_tail_ms;
      f.echo_corr = out->echo_corr;
      f.aec_delay_known = out->delay_known;
      f.aec_epoch = out->epoch;
      f.cancelled = true;
    }
  }
  f.ts = ts;
  push(std::move(f));
}

void MicStream::push(Frame f) {
  {
    std::lock_guard lk(mu_);
    while (queue_.size() >= max_frames_) {
      queue_.pop_front();
      dropped_.fetch_add(1);
    }
    queue_.push_back(std::move(f));
  }
  cv_.notify_one();
}

std::optional<Frame> MicStream::read(double timeout_s) {
  std::unique_lock lk(mu_);
  if (!cv_.wait_for(lk, std::chrono::duration<double>(std::max(0.0, timeout_s)),
                    [&] { return !queue_.empty() || stop_.load(); }))
    return std::nullopt;
  if (queue_.empty()) return std::nullopt;
  Frame f = std::move(queue_.front());
  queue_.pop_front();
  return f;
}

void MicStream::flush() {
  std::lock_guard lk(mu_);
  queue_.clear();
}

void MicStream::pause() {
  paused_ = true;
  gate_bypass_ = false;
  flush();
}

void MicStream::resume() {
  flush();
  ignore_until_ = clock_() + guard_s_;
  gate_until_ = clock_() + guard_s_ + echo_cfg_.tail_ms / 1000.0;
  gate_bypass_ = false;
  paused_ = false;
}

void MicStream::monitor() {
  flush();
  ignore_until_ = 0.0;
  gate_bypass_ = true;
  paused_ = false;
}

void MicStream::begin_watch() {
  last_data_ = clock_();
  zero_since_ = 0.0;
  stall_next_ = 0;
  stall_backoff_ = kStallS;
  watching_ = true;
}

void MicStream::note_source_data() { last_data_ = clock_(); }

bool MicStream::request_reopen(const std::string& why) {
  if (!source_ || !started_.load()) return false;
  const bool ok = source_->reopen(why);
  if (ok) {
    ++reopens_;
    last_data_ = clock_();  // give the new session time before the stall check looks again
    zero_since_ = 0.0;
    log_info("ears", "microphone: reopening the capture device ({})", why);
    wake_log("mic", "reopening the capture device ({})", why);
  }
  return ok;
}

void MicStream::watchdog_tick() {
  if (!watching_.load()) return;
  const double now = clock_();
  const double silent_for = now - last_data_.load();
  if (silent_for > kStallS) {
    if (now >= stall_next_) {
      log_warn("ears", "microphone stalled: no audio from the device for {:.1f} s; opening it again", silent_for);
      wake_log("mic", "STALLED: no audio from the device for {:.1f} s; reopening the capture device", silent_for);
      if (source_ && source_->reopen("no audio for 2 s")) ++reopens_;
      stall_next_ = now + stall_backoff_;
      stall_backoff_ = std::min(kMaxBackoffS, stall_backoff_ * 2.0);
    }
  } else {
    stall_next_ = 0;
    stall_backoff_ = kStallS;
  }
  const double z = zero_since_.load();
  if (z > 0.0) {
    if (now - z > kZeroS && now >= zero_next_) {
      log_warn("ears", "microphone: only digital silence for {:.0f} s; opening the capture device again", now - z);
      wake_log("mic", "STALLED: only digital silence (exact zeros) for {:.0f} s; reopening the capture device", now - z);
      if (source_ && source_->reopen("only digital silence for 10 s")) ++reopens_;
      zero_next_ = now + zero_backoff_;
      zero_backoff_ = std::min(600.0, zero_backoff_ * 2.0);
    }
  } else {
    zero_backoff_ = 60.0;
  }
  // A mute window can never be longer than kMaxMuteS; a longer one (a clock jump, a bad caller) is released.
  const double until = ignore_until_.load();
  if (until > now + kMaxMuteS + 1.0) {
    ignore_until_ = 0.0;
    log_info("ears", "microphone: a mute window of {:.0f} s was released (the longest is {:.0f} s)", until - now, kMaxMuteS);
    wake_log("mic", "RELEASED: a mute window of {:.0f} s (the longest there can be is {:.0f} s)", until - now, kMaxMuteS);
  }
}

std::string MicStream::state_text() const {
  const double now = clock_();
  std::string s = paused_.load() ? "paused" : (now < ignore_until_.load() ? "muted" : "live");
  if (gate_bypass_.load()) s += ", barge-in monitor";
  else if (gate_ && now < gate_until_.load()) s += ", echo gate on";
  return s;
}

void MicStream::mute_for(double seconds) {
  const double until = clock_() + std::min(kMaxMuteS, std::max(0.0, seconds));
  double cur = ignore_until_.load();
  while (cur < until && !ignore_until_.compare_exchange_weak(cur, until)) {
  }
}

}  // namespace max::ears
