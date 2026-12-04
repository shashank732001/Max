// maxears: the microphone layer of Max's ears (port of audio_io.MicStream).
//
// A frame source (WASAPI capture, or a WAV-fed fake for tests) is cut into 512-sample frames (32 ms at 16 kHz) by a
// reader thread, stamped with a monotonic time (the END of the frame, like the Python MicStream) and put in a bounded
// queue (oldest dropped on overflow).  While paused, frames are discarded.  After resume() the mic ignores audio for
// `resume_guard_ms` so the tail of Max's own voice is not picked up.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "audio/capture.hpp"
#include "core/config.hpp"
#include "ears/dsp_aec.hpp"
#include "ears/echo.hpp"

namespace max::ears {

inline constexpr size_t kFrame = audio::kFrameSamples;  // 512
inline constexpr int kRate = audio::kSampleRate;        // 16000

struct MicError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

/// A source of 16 kHz mono float samples that never blocks.
class IFrameSource {
 public:
  virtual ~IFrameSource() = default;
  virtual bool start(std::string& err) = 0;
  virtual void stop() = 0;
  /// Copy up to n samples that are ready now; returns how many (0 = none yet).
  virtual size_t read(float* out, size_t n) = 0;
  /// Samples captured but not yet read (the frame's end time is "now" minus this much audio).
  virtual size_t backlog() const { return 0; }
  virtual std::string description() const { return {}; }
  /// True when Windows' own echo cancellation is confirmed active on this source (WASAPI capture only).
  virtual bool system_aec_active() const { return false; }
  /// Ask the device layer to close and open the capture device again (stall, wake from sleep, default device changed).  False = not supported.
  virtual bool reopen(const std::string& why) { (void)why; return false; }
  /// Change how the device is opened (only before start(); used to fall back from dsp_aec to the max mode's options).
  virtual void use_options(const audio::CaptureOptions&) {}
  /// One line on what the system echo cancellation did (empty when not requested).
  virtual std::string aec_note() const { return {}; }
};

/// The real microphone (WASAPI shared mode through maxaudio).
class WasapiSource final : public IFrameSource {
 public:
  explicit WasapiSource(std::string device, audio::CaptureOptions opts = {}) : device_(std::move(device)) { cap_.set_options(opts); }
  bool start(std::string& err) override { return cap_.start(device_, err); }
  void stop() override { cap_.stop(); }
  size_t read(float* out, size_t n) override { return cap_.read(out, n); }
  size_t backlog() const override { return cap_.available(); }
  std::string description() const override { return cap_.description(); }
  bool system_aec_active() const override { return cap_.system_aec_active(); }
  bool reopen(const std::string& why) override {
    cap_.request_restart(why);
    return true;
  }
  std::string aec_note() const override { return cap_.aec_note(); }
  void use_options(const audio::CaptureOptions& o) override { cap_.set_options(o); }

 private:
  std::string device_;
  audio::CaptureStream cap_;
};

/// One scripted piece of audio: `samples` (16 kHz mono) start `at_s` seconds after the source was started.
struct FileSegment {
  double at_s = 0;
  std::vector<float> samples;
};

/// A "microphone" fed from WAV files, paced in real time like a device: silence until a segment starts, silence again
/// after the last one.  Used by the tests and by the live verification (no human, no sound card input).
class FileSource final : public IFrameSource {
 public:
  explicit FileSource(std::vector<FileSegment> segments, double tail_s = 0.0);
  bool start(std::string& err) override;
  void stop() override {}
  size_t read(float* out, size_t n) override;
  size_t backlog() const override;
  std::string description() const override { return "file input"; }
  /// Monotonic time at which the source was started (0 before start()).
  double started_at() const { return t0_.load(); }

 private:
  std::vector<float> timeline_;
  std::atomic<double> t0_{0.0};
  std::atomic<size_t> produced_{0};
};

/// Read 16 kHz mono WAV files (any rate is resampled) into a FileSource script: "delay_s=path" entries.
std::unique_ptr<FileSource> make_file_source(const std::vector<std::pair<double, std::string>>& script);

struct Frame {
  std::vector<float> samples;  // kFrame samples (while barge-in monitors: the microphone with the speakers' echo cancelled)
  double ts = 0;               // monotonic seconds at the END of the frame
  // Set only when the echo canceller produced `samples` (barge-in monitoring with the loopback running):
  bool cancelled = false;
  std::vector<float> ref;      // the reference as heard now (kFrame samples)
  double ref_ms = 0;           // its mean-square
  double ref_recent_ms = 0;    // loudest mean-square of the reference over the last 0.7 s
  double ref_tail_ms = 0;
  double echo_corr = 0;
  bool aec_delay_known = false;
  uint32_t aec_epoch = 0;      // the canceller's epoch (changes when it was reset or the delay moved)
};

class MicStream {
 public:
  using Clock = std::function<double()>;
  /// `source` may be null (frames are then only pushed with push(), as in tests).
  explicit MicStream(std::unique_ptr<IFrameSource> source, size_t max_frames = 400, double guard_ms = 120.0, Clock clock = {});
  ~MicStream();
  MicStream(const MicStream&) = delete;
  MicStream& operator=(const MicStream&) = delete;

  /// [audio] input_device, queue_frames, resume_guard_ms, echo_cancel, echo_margin_db.  With a source override (tests,
  /// WAV-fed verification) no echo handling is set up.
  static std::unique_ptr<MicStream> from_config(const Json& cfg, std::unique_ptr<IFrameSource> source_override = {});
  /// Echo handling for this microphone (call before start()).  Auto / System: Windows' AEC is requested on the capture
  /// stream (from_config); the gate runs when Gate or Auto, or when System is not confirmed active.
  void configure_echo(EchoMode mode, EchoGateConfig cfg = {});
  /// [audio] capture_mode / dsp_aes (call before start()).  `fallback`: the capture options of the max mode, used when dsp_aec cannot start.
  void configure_capture(CaptureModeConfig cfg, audio::CaptureOptions fallback);
  /// Test seam: how the DSP is created (default: the Voice Capture DSP).  Returns null with `err` on failure.
  using DspFactory = std::function<std::unique_ptr<IDspBackend>(int aes, std::string& err)>;
  void set_dsp_factory(DspFactory f) { dsp_factory_ = std::move(f); }
  /// The capture mode in effect after start(): "max", "communications" or "dsp_aec" (what actually runs, after any fallback).
  const char* capture_mode_active() const { return capture_name_; }
  /// "capture_mode dsp_aec" or "capture_mode dsp_aec -> max (why)".
  std::string capture_status() const;
  /// One line on the echo state: which layers run.
  std::string echo_status() const;

  /// Open the device and start the reader thread (idempotent).  Throws MicError.
  void start();
  void stop();
  bool started() const { return started_.load(); }

  /// Next frame, or nullopt if none arrived within `timeout_s`.
  std::optional<Frame> read(double timeout_s = 0.5);
  void flush();
  bool paused() const { return paused_.load(); }
  uint64_t dropped_frames() const { return dropped_.load(); }
  /// Frames waiting to be read.
  size_t queued_frames() const {
    std::lock_guard lk(mu_);
    return queue_.size();
  }
  void pause();
  void resume();
  /// Open the mic while Max speaks (barge-in): flush, no resume guard, frames queue as usual.  The loopback gate is
  /// bypassed meanwhile (see set_gate_bypass): the barge-in monitor must hear the owner, not the gate's cleaned signal.
  void monitor();
  /// While on, the loopback gate does not silence frames; instead (when the loopback runs) the echo canceller cleans them and
  /// the frames carry the canceller's reference (Frame::cancelled).  monitor() turns it on; pause()/resume() turn it off.
  void set_gate_bypass(bool on) {
    if (!on) gate_until_ = clock_() + echo_cfg_.tail_ms / 1000.0;  // Max's voice was just playing: the gate covers its tail
    gate_bypass_ = on;
  }
  bool gate_bypass() const { return gate_bypass_.load(); }
  /// True when Windows' echo cancellation is confirmed active on the capture stream.
  bool system_aec_active() const { return (dsp_ && dsp_->active()) || (source_ && source_->system_aec_active()); }
  /// Drop mic frames for the next `seconds` (never longer than kMaxMuteS: a mute is for an acknowledgement tick, not for ever).
  void mute_for(double seconds);

  // ---- watchdog (the reader thread calls watchdog_tick() on every pass; tests call it with a fake clock)
  /// Start watching the source: from now on, no data for kStallS reopens the capture device.  start() does this.
  void begin_watch();
  /// The source delivered samples (the reader thread calls it; tests simulate it).
  void note_source_data();
  /// Look for the silent failures of a microphone: no samples for kStallS (the device stopped delivering without an error), only digital
  /// silence for kZeroS (a muted or sleeping device that still reports packets), a mute window longer than it can be.  Each one is logged
  /// (max.log and the wake log) and recovered; repeats back off.
  void watchdog_tick();
  /// Reopen the capture device now (the window calls it after a resume from sleep).  False when the source cannot.
  bool request_reopen(const std::string& why);
  uint64_t reopens() const { return reopens_.load(); }
  /// "live", "paused", "muted", "echo gate" ...: the state of the microphone for the wake log.
  std::string state_text() const;
  static constexpr double kStallS = 2.0;      // no samples from the device for this long
  static constexpr double kZeroS = 10.0;      // nothing but exact zeros for this long
  static constexpr double kMaxMuteS = 5.0;    // the longest mute window there can be
  static constexpr double kMaxBackoffS = 60.0;
  /// Enqueue one frame as if captured (drops the oldest if full), honouring pause and the guard.
  void feed(const float* frame, double ts);
  void push(Frame f);
  std::string description() const { return source_ ? source_->description() : std::string(); }
  bool echo_gate_active() const { return gate_ && gate_->active(); }
  /// Loudness of what the speakers play (loopback RMS, dBFS); -120 without a loopback or when nothing plays.  See EchoGate::media_db.
  double media_db() const {
    if (media_override_on_.load()) return media_override_db_.load();
    return gate_ ? gate_->media_db() : -120.0;
  }
  /// What the speakers played during [t0, t0 + n/16000) (monotonic seconds, 16 kHz); false without a running loopback.  The test seam replaces it.
  bool loopback_span(double t0, size_t n, std::vector<float>& out) const {
    if (loopback_test_) return loopback_test_(t0, n, out);
    return gate_ && gate_->active() && gate_->loopback().copy(t0, n, out);
  }
  void set_loopback_for_test(std::function<bool(double, size_t, std::vector<float>&)> f) { loopback_test_ = std::move(f); }
  /// Test seam: report this loopback level instead of the real one.
  void set_media_db_for_test(double db) {
    media_override_db_ = db;
    media_override_on_ = true;
  }
  /// Diagnostics: the echo gate (null when there is none).
  EchoGate* echo_gate() { return gate_.get(); }
  /// The echo canceller's state, for the log (empty when there is none).
  std::string aec_status() const;

 private:
  void run();
  Clock clock_;
  std::unique_ptr<IFrameSource> source_;
  size_t max_frames_;
  double guard_s_;
  std::atomic<bool> media_override_on_{false};
  std::atomic<double> media_override_db_{-120.0};
  std::atomic<bool> paused_{false};
  std::atomic<bool> gate_bypass_{false};
  std::atomic<double> ignore_until_{0.0};
  std::atomic<uint64_t> dropped_{0};
  std::atomic<bool> started_{false};
  std::atomic<bool> stop_{false};
  mutable std::mutex mu_;
  size_t muted_loud_ = 0;      // loud frames dropped inside a mute window since the last accepted frame (reader thread only)
  double muted_peak_ = 0;
  std::atomic<double> gate_until_{0.0};  // the loopback gate is applied until this time (Max's own voice and its tail); see EchoGateConfig::tail_ms
  size_t gated_loud_ = 0;                // loud frames the gate silenced since the last report (reader thread only)
  double gated_peak_ = 0, gated_report_ = 0;
  std::mutex stop_mu_;  // stop() runs from the app thread (shutdown) and from request_stop() at the same time: one joins, the other waits
  std::condition_variable cv_;
  std::deque<Frame> queue_;
  std::thread thread_;
  std::thread watchdog_thread_;  // ticks watchdog_tick() apart from run(): a read / feed that blocks must still be noticed (a 38 s stall once went unseen)
  EchoMode echo_mode_ = EchoMode::Off;
  EchoGateConfig echo_cfg_;
  std::unique_ptr<EchoGate> gate_;
  std::function<bool(double, size_t, std::vector<float>&)> loopback_test_;
  std::string echo_note_;
  CaptureModeConfig cap_cfg_;
  audio::CaptureOptions fallback_opts_;
  DspFactory dsp_factory_;
  std::unique_ptr<DspAec> dsp_;
  std::vector<float> dsp_buf_;
  const char* capture_name_ = "max";
  std::string capture_note_;
  bool start_dsp();
  // watchdog
  std::atomic<bool> watching_{false};
  std::atomic<double> last_data_{0.0};     // when the source last delivered samples
  std::atomic<double> zero_since_{0.0};    // since when every frame was exact zeros (0 = not now)
  std::atomic<uint64_t> reopens_{0};
  double stall_next_ = 0, stall_backoff_ = kStallS, zero_next_ = 0, zero_backoff_ = 60.0;  // watchdog_tick() thread only
};

}  // namespace max::ears
