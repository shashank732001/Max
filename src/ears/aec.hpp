// maxears: an acoustic echo canceller on the WASAPI render loopback.  The microphone hears Max's own voice (and whatever else
// the laptop plays) a little later and a little distorted; the loopback is a clean copy of what the speakers were given.  The
// canceller learns the path from one to the other and subtracts the prediction, so what is left is the room and the owner.
//
//  * Delay: GCC-PHAT cross-correlation of the microphone with the reference over ~1.3 s finds the bulk delay (up to 600 ms)
//    and follows it when it changes.
//  * Filter: a partitioned-block frequency-domain NLMS (16 partitions of 16 ms = 256 ms of echo path, starting 32 ms before
//    the estimated delay), per-bin normalised, with the gradient constraint.
//  * Double talk: adaptation is frozen while the microphone is clearly louder than the echo it usually is (tracked
//    microphone / reference energy ratio) or while the filter cannot explain the microphone; the filter never learns the
//    owner's voice.  A diverging filter is reset.
//
// Pure DSP: no devices, no logging.  push_reference() comes from the loopback thread, process() from the microphone thread.
#pragma once
#include <atomic>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace max::ears {

/// Radix-2 complex FFT of a fixed power-of-two size.
class Fft {
 public:
  explicit Fft(size_t n);
  size_t size() const { return n_; }
  void forward(std::complex<double>* a) const { run(a, false); }
  void inverse(std::complex<double>* a) const { run(a, true); }  // scaled by 1/n

 private:
  void run(std::complex<double>* a, bool inv) const;
  size_t n_;
  std::vector<size_t> rev_;
  std::vector<std::complex<double>> tw_;
};

struct AecConfig {
  size_t partitions = 16;       // x 16 ms
  double max_delay_ms = 600.0;  // delay search range
  double lead_ms = 32.0;        // the filter starts this long before the estimated delay
  double mu = 0.5;              // NLMS step (single talk)
  double active_db = -60.0;     // reference mean-square (dBFS) that counts as "playing" (delay search)
  double adapt_db = -50.0;      // ... and the level below which the filter does not adapt (it would only learn the noise)
};

class EchoCanceller {
 public:
  static constexpr size_t kFrame = 512;  // microphone frame (32 ms at 16 kHz)
  static constexpr size_t kBlock = 256;
  static constexpr double kRate = 16000.0;

  struct Out {
    float residual[kFrame];  // the microphone with the predicted echo removed
    float ref[kFrame];       // the reference as it should be heard now (delayed by the estimate); zeros when unknown
    double ref_ms = 0;       // mean-square of `ref`
    double ref_recent_ms = 0;  // loudest mean-square of the reference over the last 0.7 s (an echo may still be on its way)
    double echo_corr = 0;      // |correlation| of the residual with the predicted echo: high = what is left is mismatched echo, not the owner
    double ref_tail_ms = 0;    // loudest mean-square of the reference over the 256 ms before `ref` (its echo is still arriving)
    bool delay_known = false;
    uint32_t epoch = 0;      // changes whenever the delay estimate or the filter was reset
  };

  explicit EchoCanceller(AecConfig cfg = {});

  /// 16 kHz mono reference samples; the last one was heard at `end_ts` (monotonic seconds).  Any thread.
  void push_reference(const float* x, size_t n, double end_ts);
  /// One microphone frame (kFrame samples) that ends at `ts`.  Microphone thread only.
  void process(const float* mic, double ts, Out& out);

  double delay_ms() const { return delay_ >= 0 ? 1000.0 * static_cast<double>(delay_) / kRate : -1.0; }
  /// Echo return loss enhancement over recent single-talk blocks (dB); 0 until measured.
  double erle_db() const { return erle_db_; }
  /// Peak-to-mean ratio of the last delay search (a clean echo gives 7 and more); 0 before the first search.
  double delay_prominence() const { return last_prominence_; }
  bool converged() const { return erle_db_ >= 6.0; }
  uint64_t frames() const { return frames_; }
  uint64_t reference_runs() const { return ref_runs_; }
  uint64_t mic_resyncs() const { return mic_resyncs_; }
  uint64_t delay_changes() const { return delay_changes_; }
  /// Blocks with the reference playing, and how many of them adaptation was frozen for (double talk / mismatch guard).
  uint64_t active_blocks() const { return active_blocks_; }
  uint64_t frozen_blocks() const { return frozen_blocks_; }
  /// Diagnostics: keep every reference packet and microphone frame (with their times) in memory; save_dump writes them as
  /// records [u8 type 1=reference 2=microphone][f64 end time][u32 n][n x f32], for offline replay.
  void set_dump(bool on);
  bool save_dump(const std::string& path) const;

 private:
  using Cx = std::complex<double>;
  void block(const float* d, int64_t m0, float* e_out);
  void estimate_delay(int64_t m_end);
  void copy_ref(int64_t start, size_t n, float* out) const;
  void reset_filter();

  AecConfig cfg_;
  size_t P_;
  size_t N_;
  Fft fft_, big_;
  // reference ring on the absolute 16 kHz sample timeline (index = round(t * 16000))
  static constexpr size_t kRing = size_t{1} << 17;
  mutable std::mutex ref_mu_;
  std::vector<float> ref_ring_;
  int64_t ref_w_ = 0;
  bool ref_have_ = false;
  size_t run_n_ = 0;       // samples written in the current run
  double run_base_ = 0;    // start time of the current run (the least late estimate)
  uint64_t ref_runs_ = 0, mic_resyncs_ = 0, active_blocks_ = 0, frozen_blocks_ = 0;
  struct DumpRec {
    bool ref;
    double ts;
    std::vector<float> x;
  };
  bool dump_on_ = false;
  std::vector<DumpRec> dump_;
  // microphone history (microphone thread only)
  std::vector<float> mic_ring_;
  int64_t mic_pos_ = 0;  // absolute index of the next microphone sample
  bool mic_have_ = false;
  // filter
  std::vector<std::vector<Cx>> W_, X_;  // [partition][bin]; X_ is a ring indexed from x_head_
  size_t x_head_ = 0;
  std::vector<float> x_prev_;
  std::vector<double> px_;
  int64_t delay_ = -1;  // samples, the estimate; -1 unknown
  int64_t lag0_ = 0;    // filter start lag (samples)
  uint32_t epoch_ = 0;
  // adaptation control
  double ed_s_ = 0, ex_s_ = 0, ee_s_ = 0, rho_ = 0, ex_peak_ = 0;
  bool rho_init_ = false;
  int hang_ = 0, diverge_ = 0, blocks_ = 0, since_est_ = 0, rho_warm_ = 0, dt_run_ = 0;
  double rho_max_ = 0;
  double last_prominence_ = 0;
  int attempts_ = 0, cand_hits_ = 0;
  int64_t cand_ = -1;
  uint64_t delay_changes_ = 0;
  int64_t mic_valid_from_ = 0;
  double erle_db_ = 0;
  double acc_ey_ = 0, acc_ee_ = 0, acc_yy_ = 0;  // this frame's sums for the residual / prediction correlation
  double corr_s_ = 0;                            // smoothed block correlation
  uint64_t frames_ = 0;
  std::vector<Cx> ta_, tb_;
};

}  // namespace max::ears
