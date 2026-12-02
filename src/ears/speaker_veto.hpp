// maxears: the speaker-voice veto.  Max must act on the owner's live voice only, never on speech that came out of the laptop's own speakers
// (a film saying "Max, open Chrome").  Echo cancellation cannot separate the two on this laptop (the microphone path is vendor-processed and
// nonlinear), so the utterance is compared with the WASAPI loopback (what the speakers were given) over the same time span:
//  * signal: correlation of the log band-energy envelopes (mel-ish bands, 8 ms hop) of the microphone span and the loopback at lags
//    -100..600 ms.  An envelope survives the nonlinear, filtered, delayed path; the owner's own voice (not in the loopback) does not match.
//  * transcript: the loopback span is decoded by the same wake transcriber; a wake match (point A) or a text that fuzzy-matches the
//    microphone's (point B) means the speakers said it.  Only tried when the envelopes already correlate somewhat (decodes are not free).
// Veto = correlation >= `corr` OR (correlation >= `assist` AND transcript match).  Quiet speakers (loopback below `playing_db` over the span)
// never veto: zero cost, zero behaviour change.  Pure logic plus a small time-stamped ring for the loopback; no devices, no logging.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "core/config.hpp"

namespace max::ears {

struct SpeakerVetoConfig {
  bool enabled = true;         // [audio] speaker_veto
  double playing_db = -50.0;   // [audio] speaker_veto_playing_db: loopback RMS over the span below this = nothing played, no check
  double corr = 0.78;          // [audio] speaker_veto_corr: envelope correlation that vetoes on its own (the owner's own utterances reach 0.72 over media)
  double assist = 0.30;        // [audio] speaker_veto_assist: correlation from which the transcript check is tried (and then vetoes on a match)
  double text = 0.85;          // [audio] speaker_veto_text: share of the microphone words the loopback text also holds (point B)
  static SpeakerVetoConfig from_config(const Json& cfg);
};

/// Lag range searched (microphone = loopback delayed by lag): the loopback window starts kVetoLeadS before the microphone span and ends
/// kVetoTailS after it.
inline constexpr double kVetoLeadS = 0.6, kVetoTailS = 0.1;

struct EnvScore {
  double corr = 0;     // best correlation over the lags (0..1; negative values are 0)
  double lag_ms = 0;   // the lag it was found at
};
/// `ref` starts `lead_n` samples before `mic` (both 16 kHz).  corr = 0 when the overlap is too short or either signal is silent.
EnvScore envelope_correlation(const float* mic, size_t nm, const float* ref, size_t nr, size_t lead_n);

/// RMS of x in dBFS (-120 for empty / silent).
double rms_db(const float* x, size_t n);

/// Share of the words of `a` that `b` also holds (case, punctuation ignored; 0 when `a` has fewer than `min_words`).
double word_overlap(const std::string& a, const std::string& b, size_t min_words = 1);

struct VetoQuery {
  const float* mic = nullptr;
  size_t nm = 0;
  const float* ref = nullptr;  // loopback from kVetoLeadS before the microphone span to kVetoTailS after it
  size_t nr = 0;
  bool wake_point = false;     // A: before the wake commits (transcript match = the loopback says the wake phrase); B: a command / answer
  std::string mic_text;        // what the microphone span was transcribed as (A: the wake pass text; may be empty)
};
struct VetoHooks {
  std::function<std::string(const float*, size_t)> transcribe;  // the loopback segment -> text
  std::function<bool(const std::string&)> is_wake;               // A: does the text hold the wake phrase
};
struct VetoResult {
  bool checked = false;     // the loopback played in the span
  bool veto = false;
  double ref_db = -120, corr = 0, lag_ms = 0, overlap = 0;
  bool text_tried = false, text_match = false;
  std::string ref_text;     // the loopback's words (media, not the owner)
  const char* why = "quiet";
};
VetoResult speaker_veto(const SpeakerVetoConfig& cfg, const VetoQuery& q, const VetoHooks& hooks);

/// The last ~10 s of the loopback on a continuous timeline of the monotonic clock (gaps between packets are zeros).  Any thread.
class LoopbackRing {
 public:
  explicit LoopbackRing(double seconds = 10.0);
  void push(const float* x, size_t n, double end_ts);
  /// Samples for [t0, t0 + n/16000); zeros where the ring holds nothing.  False when nothing was ever pushed.
  bool copy(double t0, size_t n, std::vector<float>& out) const;

 private:
  mutable std::mutex mu_;
  std::vector<float> buf_;
  int64_t w_ = 0;       // samples written so far
  double wt_ = 0;       // the time of the next sample
  bool have_ = false;
};

}  // namespace max::ears
