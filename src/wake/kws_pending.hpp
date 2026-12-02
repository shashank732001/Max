// maxwake: spotter hits that no voice-detector utterance covered.  A quiet "Max" can ring the keyword spotter without the (gentler) idle voice
// detector ever opening; the spotter's hits used to be read only when an utterance closed, so such a call was lost.  This keeps the hits the
// caller polls and the last few seconds of the audio the spotter heard; a hit that is older than wait_s and was not claimed by an utterance
// becomes a short confirmation clip (about 2 s around the hit) for the wake transcriber.  Header only; positions are the spotter's sample
// counter (IKeywordSpotter::fed_samples), so clear() whenever the spotter is reset.
#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

#include "wake/kws.hpp"

namespace max::wake {

class KwsPending {
 public:
  static constexpr int64_t kRate = 16000;
  struct Clip {
    KwsHit hit;                 // offset_s = where the hit ended inside the clip
    std::vector<float> samples;
    size_t span_begin = 0, span_end = 0;  // the samples that hold the keyword (what the voice detector would have called speech)
  };

  /// One frame the spotter was just fed; fed_after = IKeywordSpotter::fed_samples() after that feed.
  void frame(const float* x, size_t n, int64_t fed_after) {
    buf_.insert(buf_.end(), x, x + n);
    end_ = fed_after;
    while (buf_.size() > static_cast<size_t>(ring_s * kRate)) buf_.pop_front();
  }
  void add(std::vector<KwsHit> hits) {
    for (auto& h : hits) hits_.push_back(std::move(h));
  }
  bool has_hits() const { return !hits_.empty(); }
  void clear() {
    buf_.clear();
    hits_.clear();
    end_ = 0;
  }
  /// The hits that ended at or after `since` (an utterance claims them); every pending hit is forgotten.
  std::vector<KwsHit> take_since(int64_t since) {
    std::vector<KwsHit> out;
    for (auto& h : hits_)
      if (h.end_sample >= since) out.push_back(std::move(h));
    hits_.clear();
    return out;
  }
  /// The oldest hit that is at least wait_s old: its clip, and every hit that falls into the clip is forgotten with it.
  std::optional<Clip> mature(int64_t fed, bool speaking) {
    if (speaking || hits_.empty()) return std::nullopt;
    const auto it = std::min_element(hits_.begin(), hits_.end(), [](const KwsHit& a, const KwsHit& b) { return a.end_sample < b.end_sample; });
    if (fed - it->end_sample < static_cast<int64_t>(wait_s * kRate)) return std::nullopt;
    const KwsHit h = *it;
    auto c = clip_at(h);
    const int64_t b = h.end_sample + static_cast<int64_t>(wait_s * kRate);
    hits_.erase(std::remove_if(hits_.begin(), hits_.end(), [&](const KwsHit& x) { return x.end_sample <= b; }), hits_.end());
    return c;
  }
  /// ~2 s of audio around a hit (pre_s before its end, wait_s after), nothing is forgotten.  nullopt = the ring no longer holds that audio.
  std::optional<Clip> clip_at(const KwsHit& h) const {
    Clip c;
    c.hit = h;
    const int64_t he = h.end_sample;
    const int64_t have_begin = end_ - static_cast<int64_t>(buf_.size());
    const int64_t a = std::max(have_begin, he - static_cast<int64_t>(pre_s * kRate));
    const int64_t b = std::min(end_, he + static_cast<int64_t>(wait_s * kRate));
    if (b - a < kRate / 4) return std::nullopt;
    c.samples.assign(buf_.begin() + (a - have_begin), buf_.begin() + (b - have_begin));
    c.hit.offset_s = static_cast<double>(he - a) / kRate;
    const int64_t s0 = std::max<int64_t>(a, he - static_cast<int64_t>(0.8 * kRate));
    c.span_begin = static_cast<size_t>(s0 - a);
    c.span_end = static_cast<size_t>(std::max<int64_t>(s0, std::min(b, he)) - a);
    return c;
  }

  double wait_s = 0.7;   // audio after the hit that goes into the clip (and the age a hit needs before it is judged)
  double pre_s = 1.3;    // audio before it
  double ring_s = 6.0;

 private:
  std::deque<float> buf_;
  int64_t end_ = 0;
  std::vector<KwsHit> hits_;
};

}  // namespace max::wake
