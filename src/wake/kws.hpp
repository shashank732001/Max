// maxwake: the acoustic keyword spotter's interface and the decision that turns its hits into a wake (no sherpa-onnx dependency; the
// spotter itself is audio/kws.hpp).  The spotter only says "something that sounds like <keyword> was spoken"; this file decides whether
// that is enough to wake Max, together with what the transcript said.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace max::wake {

struct KwsHit {
  std::string keyword;        // "MAX", "HEY MAX", "OKAY MAX", "HI MAX"
  int64_t end_sample = 0;     // samples fed to the spotter when the hit came out (a little after the keyword ended)
  double offset_s = 0;        // filled by the caller: that moment relative to the start of the burst (seconds)
  float threshold = 0;        // the trigger threshold of this keyword (the C API reports no score)
};

class IKeywordSpotter {
 public:
  virtual ~IKeywordSpotter() = default;
  /// 16 kHz mono float; never blocks on the decode (a worker thread does that).
  virtual void feed(const float* samples, size_t n) = 0;
  /// Wait up to timeout_s until everything fed so far has been decoded.
  virtual void sync(double timeout_s) = 0;
  /// The hits whose end_sample >= since_sample; every hit (also the older ones) is forgotten.
  virtual std::vector<KwsHit> take_hits(int64_t since_sample) = 0;
  /// Total samples fed since construction / reset.
  virtual int64_t fed_samples() const = 0;
  /// Forget queued audio, hits and the decoder state (the microphone was paused / resumed).
  virtual void reset() = 0;
};

/// [wake] kws: run the acoustic spotter next to the transcript matcher (default in code; the model must be installed, else transcript only).
inline constexpr bool kDefaultKwsEnabled = true;
bool kws_enabled(const nlohmann::json& cfg);

inline constexpr double kDefaultKwsShortMs = 1500.0;
inline constexpr int kDefaultKwsShortWords = 3;
extern const std::vector<std::string> kDefaultKwsConfusion;
extern const std::vector<std::string> kDefaultKwsRealWords;

struct KwsPolicy {
  bool corroborate = true;                  // [wake] kws_mode = "corroborated" (default) | "direct" (a hit alone wakes)
  double short_ms = kDefaultKwsShortMs;     // a bare "MAX" in a burst up to this long ...
  int short_words = kDefaultKwsShortWords;  // ... of at most this many words is the owner calling
  double near_miss_score = 40.0;            // transcript wake score that counts as a near miss
  double bare_max_offset_s = 1.5;           // a bare "MAX" later than this into the burst is left to the transcript matcher
  std::vector<std::string> confusion = kDefaultKwsConfusion;  // what the transcriber writes for a spoken "Max" (and is no real word on its own)
  std::vector<std::string> real_words = kDefaultKwsRealWords;  // words the spotter confuses with "Max" but that are real: no wake on a near miss
  static KwsPolicy from_config(const nlohmann::json& cfg);
};

struct KwsDecision {
  bool wake = false;
  int strip_words = 0;  // words of the transcript that belong to the wake phrase
  std::string why;      // "greeting", "short burst", "near miss", "confusion word", or the reason for no wake
};

/// hit: the best hit of the burst.  transcript: what Moonshine wrote for it; speech_s: seconds of speech in the burst;
/// best_score: the transcript matcher's best wake score (0-100).
KwsDecision kws_decide(const KwsPolicy& p, const KwsHit& hit, const std::string& transcript, double speech_s, double best_score);

/// True if the transcript puts "max" inside a phrase that is not a call ("at max volume", "Max Payne", "a max of 5").
bool kws_rejected_phrase(const std::string& transcript);

/// The best of several hits: a greeting + name beats a bare name.
const KwsHit* kws_best_hit(const std::vector<KwsHit>& hits);

}  // namespace max::wake
