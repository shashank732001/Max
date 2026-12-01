// maxears: the Windows Voice Capture DSP (CLSID_CWMAudioAEC) as Max's echo canceller ([audio] capture_mode = "dsp_aec").
//
// The microphone (16 kHz mono frames of 512) is cut into 10 ms chunks, held back 10 ms so the speaker reference always leads it, and run
// through the DSP in AEC + noise suppression mode with the loopback as reference; the cleaned chunks are cut back into frames of the same size
// (fixed latency kPrefill).  The DSP sits behind IDspBackend so the adapter (FIFOs, reference timeline, faults) is testable without Windows.
// Never blocks the audio path beyond a tiny reference-ring copy; on a backend fault the frame passes through unchanged for the rest of the run.
#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace max::ears {

class IDspBackend {
 public:
  virtual ~IDspBackend() = default;
  /// One 10 ms chunk (DspAec::kChunk samples each, 16 kHz mono PCM16): microphone and reference in, cleaned samples appended to `out`
  /// (any count, the adapter buffers).  False = fatal fault (`err` says why).
  virtual bool process(const int16_t* mic, const int16_t* ref, std::vector<int16_t>& out, std::string& err) = 0;
};

/// The real DSP: AEC + NS (never the nonlinear residual suppression unless `aes` 1 or 2).  Null with `err` when it cannot be created.
std::unique_ptr<IDspBackend> make_voice_capture_backend(int aes, std::string& err);

class DspAec {
 public:
  static constexpr size_t kChunk = 160;    // 10 ms
  static constexpr size_t kHold = 160;     // microphone held back so the reference leads
  static constexpr size_t kPrefill = 320;  // output latency in samples (20 ms)
  explicit DspAec(std::unique_ptr<IDspBackend> backend);

  /// Loopback thread: reference samples, the last one heard at `end_ts` (monotonic seconds, same clock as the microphone's ts).
  void push_reference(const float* x, size_t n, double end_ts);
  /// Reader thread: one microphone frame ending at `ts`, replaced in place by the cleaned one.  False = left unchanged (not running / fault).
  bool process(float* frame, size_t n, double ts);

  bool active() const { return backend_ && !failed_.load(); }
  uint64_t underruns() const { return underruns_.load(); }
  std::string status() const;

 private:
  void read_reference(int64_t end_idx, int16_t* out) const;
  static constexpr size_t kRing = 1 << 15;      // 2 s of reference
  static constexpr int64_t kResync = 640;       // 40 ms: a timestamp jump beyond this re-anchors a timeline
  std::unique_ptr<IDspBackend> backend_;
  std::atomic<bool> failed_{false};
  std::atomic<uint64_t> underruns_{0};
  std::string fault_;
  mutable std::mutex mu_;
  std::vector<float> ring_;
  int64_t ref_end_ = 0;
  bool ref_valid_ = false;
  std::deque<float> mic_, out_;
  int64_t ref_pos_ = 0;
  bool pos_valid_ = false;
  std::vector<int16_t> mic16_, ref16_, out16_;
};

}  // namespace max::ears
