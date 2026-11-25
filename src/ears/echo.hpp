// maxears: speaker echo for the microphone ("[audio] echo_cancel").  The laptop's own speaker output (music, video, Max's
// voice) reaches the microphone and must not be heard as the owner.
//
//  * "system": Windows' communications acoustic echo cancellation on the capture stream (maxaudio CaptureStream, with the
//    default render endpoint as the reference on Windows 11).  Used when the effect is confirmed active.
//  * "gate": the default render endpoint is captured in WASAPI loopback.  A microphone frame is kept only when its energy
//    is clearly above the echo the loopback predicts for it (delay found by envelope cross-correlation, gain adapted
//    slowly).  Other frames are silenced before the VAD sees them, so wake detection, listening and barge-in all get the
//    cleaned signal.
//  * "auto": system when it is active, and the gate always as a safety net.  "off": nothing.
//
// Nothing here blocks an audio thread: the microphone side only try-locks and passes the frame through when busy, and
// every failure falls back to the plain microphone with one log line.
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/config.hpp"
#include "ears/aec.hpp"

namespace max::ears {

enum class EchoMode { Auto, System, Gate, Off };
const char* echo_mode_name(EchoMode m);
/// "auto" | "system" | "gate" | "off" (case-insensitive).  Anything else gives Auto and sets *bad.
EchoMode parse_echo_mode(std::string_view s, bool* bad = nullptr);

struct EchoGateConfig {
  double margin_db = 6.0;        // the owner must be this far above the predicted echo to pass
  double max_delay_ms = 600.0;   // search range for the speaker-to-microphone delay
  double window_ms = 512.0;      // envelope window used for the delay search and the gain
  double min_corr = 0.3;         // below this the echo is not seen; frames pass
  double playing_db = -50.0;     // reference RMS (dBFS) that counts as "the laptop is playing"
  double gain_alpha = 0.1;       // slow adaptation of the echo gain per confident update
  bool aec = true;               // adaptive echo canceller on the loopback, used while Max speaks (barge-in)
  // The gate silences microphone frames that look like the speakers' sound.  By default only for tail_ms after Max last spoke (his own voice and its
  // room tail); with always = true also while music or a video plays (the owner's voice must then beat the music by margin_db, which a
  // quiet voice cannot: this is what made Max deaf while YouTube played).
  double tail_ms = 2000.0;       // [audio] echo_gate_tail_ms
  bool always = false;           // [audio] echo_gate_always
  static EchoGateConfig from_config(const Json& cfg);  // [audio] echo_margin_db, echo_aec
};

/// The gate's DSP, without devices: reference and microphone energy on an 8 ms grid, the delay search, the echo gain and
/// the per-frame decision.  Not thread-safe; EchoGate serialises access.
class EchoGateModel {
 public:
  explicit EchoGateModel(EchoGateConfig cfg = {});
  /// 16 kHz mono reference samples; the last one was heard at `end_ts` (monotonic seconds).
  void push_reference(const float* x, size_t n, double end_ts);
  /// Decides one microphone frame that ends at `ts`.  Returns true to keep the frame, false when it is the speaker's echo
  /// (the caller then silences it).  Frames are always recorded in the microphone history.
  bool decide(const float* frame, size_t n, double ts);

  bool learned() const { return gain_ > 0.0; }
  double gain() const { return gain_; }
  double delay_ms() const { return static_cast<double>(lag_bins_) * kBinS * 1000.0; }
  double correlation() const { return corr_; }
  uint64_t frames() const { return frames_; }
  uint64_t muted() const { return muted_; }

  static constexpr double kBinS = 0.008;  // 8 ms grid (128 samples at 16 kHz)

 private:
  struct Slot {
    int64_t id = -1;
    double sum = 0;
    int count = 0;
  };
  static constexpr size_t kSlots = 1024;  // ~8 s of history
  static void add_samples(std::vector<Slot>& ring, const float* x, size_t n, double end_ts);
  static double energy_at(const std::vector<Slot>& ring, int64_t bin);
  double ref_energy(int64_t bin) const { return energy_at(ref_, bin); }
  double delayed_reference(int64_t b) const;
  bool is_audible_echo(int64_t b) const;
  bool is_owner(double e_mic, int64_t b) const;
  double mic_energy(int64_t bin) const { return energy_at(mic_, bin); }

  EchoGateConfig cfg_;
  std::vector<Slot> ref_, mic_;
  size_t window_bins_, max_lag_bins_;
  double gain_ = 0.0;
  int lag_bins_ = 0;
  double corr_ = 0.0;
  uint64_t frames_ = 0, muted_ = 0;
};

/// The gate as the microphone uses it: a loopback thread on the default render endpoint feeds the model; apply() decides
/// microphone frames in place (silences the echo).
class EchoGate {
 public:
  explicit EchoGate(EchoGateConfig cfg = {});
  ~EchoGate();
  EchoGate(const EchoGate&) = delete;
  EchoGate& operator=(const EchoGate&) = delete;

  /// Starts the loopback capture.  False (with `err`) when it is not available: the caller keeps the plain microphone.
  bool start(std::string& err);
  void stop();
  bool active() const { return active_.load(); }

  /// How loud the speakers are right now: RMS of the loopback over about the last second, dBFS (-120 when nothing was rendered in the
  /// last 1.5 s, or the loopback does not run).  Any thread.  Music or a video playing on the laptop shows here.
  double media_db() const;
  /// Microphone frame (kFrame samples, ends at ts).  Silences it when it is the echo.  Returns true when it was silenced.
  /// Never blocks: when the loopback thread holds the model, the frame passes unchanged.
  bool apply(float* frame, size_t n, double ts);

  /// Adaptive echo cancellation of one microphone frame (kFrame samples ending at ts) with the loopback as reference:
  /// fills `out` and returns true.  False (nothing filled) when the canceller is off or the loopback is not running.
  bool cancel(const float* frame, double ts, EchoCanceller::Out& out);
  const EchoCanceller& canceller() const { return aec_; }
  EchoCanceller& canceller() { return aec_; }

  /// Test seam: reference samples without a device (what the loopback thread does).
  void feed_reference(const float* x, size_t n, double end_ts);
  std::string status() const;

 private:
  void run();
  void session(bool first, std::string& lost);  // one loopback from open to the end of its stream
  EchoGateConfig cfg_;
  mutable std::mutex mu_;
  EchoGateModel model_;
  EchoCanceller aec_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> active_{false};
  void note_level(const float* x, size_t n, double end_ts);
  std::atomic<double> level_ms_{0.0};     // smoothed mean square of the loopback
  std::atomic<double> level_ts_{-1e9};    // when it was last updated (monotonic seconds)
  std::atomic<int> start_state_{0};  // 0 starting, 1 running, 2 failed
  std::string start_error_;
};

}  // namespace max::ears
