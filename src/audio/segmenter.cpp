#include "audio/segmenter.hpp"

#include <algorithm>
#include <cmath>

#include <nlohmann/json.hpp>

namespace max::audio {

namespace {
size_t frames_for(double ms) {
  double f = std::nearbyint(ms / 1000.0 * kSampleRate / static_cast<double>(kFrameSamples));  // Python round(): half to even
  return static_cast<size_t>(std::max(1.0, f));
}
}  // namespace

SegmenterConfig SegmenterConfig::from_config(const nlohmann::json& cfg) {
  nlohmann::json wake = nlohmann::json::object();
  if (cfg.is_object() && cfg.contains("wake") && cfg["wake"].is_object()) wake = cfg["wake"];
  SegmenterConfig d;
  SegmenterConfig c;
  c.threshold = wake.value("vad_threshold", d.threshold);
  c.neg_threshold = wake.value("vad_neg_threshold", std::max(0.01, c.threshold - 0.15));
  c.start_frames = wake.value("start_frames", d.start_frames);
  c.silence_ms = wake.value("silence_ms", d.silence_ms);
  c.short_silence_ms = wake.value("short_silence_ms", d.short_silence_ms);
  c.short_utterance_ms = wake.value("short_utterance_ms", d.short_utterance_ms);
  c.preroll_ms = wake.value("preroll_ms", d.preroll_ms);
  c.max_utterance_s = wake.value("max_utterance_s", d.max_utterance_s);
  c.min_speech_ms = wake.value("min_speech_ms", d.min_speech_ms);
  c.idle_threshold = wake.value("idle_vad_threshold", d.idle_threshold);
  c.idle_neg_threshold = wake.value("idle_vad_neg_threshold", std::max(0.01, c.idle_threshold - 0.15));
  c.idle_start_frames = wake.value("idle_start_frames", d.idle_start_frames);
  c.idle_min_speech_ms = wake.value("idle_min_speech_ms", d.idle_min_speech_ms);
  c.idle_quiet_threshold = wake.value("idle_vad_threshold_quiet", d.idle_quiet_threshold);
  c.idle_quiet_neg_threshold = wake.value("idle_vad_neg_threshold_quiet", d.idle_quiet_neg_threshold);
  c.idle_count_neg = wake.value("idle_count_neg", d.idle_count_neg);
  return c;
}

Segmenter::Segmenter(VadFn vad, SegmenterConfig cfg, ResetFn reset_vad)
    : vad_(std::move(vad)), reset_vad_(std::move(reset_vad)), cfg_(cfg) {
  start_frames_ = static_cast<size_t>(std::max(1, cfg_.start_frames));
  idle_start_frames_ = static_cast<size_t>(std::max(1, cfg_.idle_start_frames));
  idle_neg_ = cfg_.idle_neg_threshold > 0 ? cfg_.idle_neg_threshold : std::max(0.01, cfg_.idle_threshold - 0.15);
  idle_min_speech_frames_ = frames_for(cfg_.idle_min_speech_ms);
  idle_quiet_thr_ = cfg_.idle_quiet_threshold > 0 ? cfg_.idle_quiet_threshold : cfg_.idle_threshold;
  idle_quiet_neg_ = cfg_.idle_quiet_neg_threshold > 0 ? cfg_.idle_quiet_neg_threshold
                    : cfg_.idle_quiet_threshold > 0   ? std::max(0.01, cfg_.idle_quiet_threshold - 0.12)
                                                      : idle_neg_;
  preroll_max_ = frames_for(cfg_.preroll_ms) + std::max(start_frames_, idle_start_frames_);
  silence_frames_ = frames_for(cfg_.silence_ms);
  short_silence_frames_ = std::max(silence_frames_, frames_for(cfg_.short_silence_ms));
  short_speech_frames_ = frames_for(cfg_.short_utterance_ms);
  max_frames_ = frames_for(cfg_.max_utterance_s * 1000.0);
  min_speech_frames_ = frames_for(cfg_.min_speech_ms);
  reset_state();
}

void Segmenter::reset_state() {
  preroll_.clear();
  buffer_.clear();
  speaking_ = false;
  candidate_run_ = silence_run_ = speech_frames_ = counted_ = 0;
  early_fired_ = false;
  close_override_ = 0;
  snap_speech_end_ = 0;
  probs_.clear();
  run_max_prob_ = 0;
}

UnopenedStats Segmenter::take_unopened() {
  UnopenedStats u = unopened_;
  unopened_ = {};
  return u;
}

UtteranceStats Segmenter::stats_now(bool kept) const {
  UtteranceStats st;
  st.kept = kept;
  st.duration_ms = static_cast<double>(buffer_.size() * kFrameSamples) * 1000.0 / kSampleRate;
  st.speech_ms = static_cast<double>(speech_frames_ * kFrameSamples) * 1000.0 / kSampleRate;
  st.max_prob = run_max_prob_;
  double sq = 0, pk = 0;
  size_t n = 0;
  for (const auto& f : buffer_)
    for (float v : f) {
      sq += static_cast<double>(v) * v;
      pk = std::max(pk, static_cast<double>(std::fabs(v)));
      ++n;
    }
  st.peak_db = 20.0 * std::log10(pk + 1e-9);
  st.rms_db = 10.0 * std::log10((n ? sq / static_cast<double>(n) : 0.0) + 1e-12);
  size_t first = probs_.size(), last = 0;
  for (size_t i = 0; i < probs_.size(); ++i)
    if (probs_[i] >= thr()) {
      first = std::min(first, i);
      last = i + 1;
    }
  if (first < last) {
    st.span_begin = first * kFrameSamples;
    st.span_end = last * kFrameSamples;
  }
  return st;
}

void Segmenter::set_chunking(double max_s, double carry_ms) {
  chunk_frames_ = max_s > 0 ? frames_for(max_s * 1000.0) : 0;
  carry_frames_ = chunk_frames_ > 0 && carry_ms > 0 ? std::min(frames_for(carry_ms), chunk_frames_ / 2) : 0;
}

void Segmenter::set_close_ms(double ms) { close_override_ = ms > 0 ? frames_for(ms) : 0; }

void Segmenter::set_early_ms(double ms) { early_frames_ = ms > 0 ? frames_for(ms) : 0; }

bool Segmenter::early_due() {
  if (!speaking_ || early_frames_ == 0 || early_fired_) return false;
  if (silence_run_ < early_frames_ || silence_run_ >= frames_to_close()) return false;
  if (speech_count() < min_speech_n()) return false;
  early_fired_ = true;
  return true;
}

std::vector<float> Segmenter::snapshot() {
  snap_speech_end_ = buffer_.size() >= silence_run_ ? buffer_.size() - silence_run_ : 0;
  last_stats = stats_now(true);
  std::vector<float> audio;
  audio.reserve(buffer_.size() * kFrameSamples);
  for (const auto& f : buffer_) audio.insert(audio.end(), f.begin(), f.end());
  return audio;
}

void Segmenter::reset() {
  reset_state();
  if (reset_vad_) reset_vad_();
}

size_t Segmenter::frames_to_close() const {
  if (close_override_ > 0) return close_override_;
  if (hold_short && speech_frames_ < short_speech_frames_) return short_silence_frames_;
  return silence_frames_;
}

std::optional<std::vector<float>> Segmenter::feed(const float* frame) {
  const float prob = vad_(frame);
  last_prob_ = prob;
  quiet_run_ = !speaking_ && prob < 0.2f ? quiet_run_ + 1 : 0;
  std::vector<float> copy(frame, frame + kFrameSamples);
  if (!speaking_) {
    const bool was_run = candidate_run_ > 0;
    candidate_run_ = prob >= thr() ? candidate_run_ + 1 : 0;
    run_max_prob_ = candidate_run_ == 0 ? 0.0f : (was_run ? std::max(run_max_prob_, prob) : prob);
    if (prob >= 0.2f) {
      float pk = 0;
      for (float v : copy) pk = std::max(pk, std::fabs(v));
      ++unopened_.frames;
      unopened_.max_prob = std::max(unopened_.max_prob, prob);
      unopened_.peak_db = unopened_.frames == 1 ? 20.0 * std::log10(static_cast<double>(pk) + 1e-9)
                                                : std::max(unopened_.peak_db, 20.0 * std::log10(static_cast<double>(pk) + 1e-9));
    }
    preroll_.push_back(std::move(copy));
    probs_.push_back(prob);
    while (preroll_.size() > preroll_max_) {
      preroll_.pop_front();
      probs_.erase(probs_.begin());
    }
    if (candidate_run_ >= start_n()) {
      speaking_ = true;
      buffer_.assign(preroll_.begin(), preroll_.end());
      preroll_.clear();
      speech_frames_ = counted_ = candidate_run_;
      silence_run_ = 0;
      unopened_ = {};  // this one opened
    }
    return std::nullopt;
  }
  buffer_.push_back(std::move(copy));
  probs_.push_back(prob);
  run_max_prob_ = std::max(run_max_prob_, prob);
  if (prob >= neg()) {
    silence_run_ = 0;
    ++counted_;
    early_fired_ = false;
    close_override_ = 0;  // the owner went on: the next pause is judged again
    if (prob >= thr()) ++speech_frames_;
  } else {
    ++silence_run_;
  }
  if (silence_run_ >= frames_to_close()) return finish();
  const size_t cap = chunk_frames_ > 0 ? std::min(chunk_frames_, max_frames_) : max_frames_;
  if (buffer_.size() >= cap) return finish(chunk_frames_ > 0 && carry_frames_ > 0);
  return std::nullopt;
}

std::optional<std::vector<float>> Segmenter::finish(bool carry) {
  std::vector<float> audio;
  audio.reserve(buffer_.size() * kFrameSamples);
  for (const auto& f : buffer_) audio.insert(audio.end(), f.begin(), f.end());
  last_silence_s = static_cast<double>(silence_run_) * static_cast<double>(kFrameSamples) / kSampleRate;
  // Level of the loudest half of the frames (mean square per frame, sorted, top half).
  if (buffer_.empty()) {
    last_speech_db.reset();
  } else {
    std::vector<double> energy;
    for (const auto& f : buffer_) {
      double s = 0;
      for (float v : f) s += static_cast<double>(v) * v;
      energy.push_back(s / static_cast<double>(f.size()));
    }
    std::sort(energy.begin(), energy.end());
    double acc = 0;
    size_t from = energy.size() / 2;
    for (size_t i = from; i < energy.size(); ++i) acc += energy[i];
    last_speech_db = 10.0 * std::log10(acc / static_cast<double>(energy.size() - from) + 1e-12);
  }
  last_unchanged_since_snapshot = snap_speech_end_ > 0 && buffer_.size() >= silence_run_ && buffer_.size() - silence_run_ == snap_speech_end_;
  const bool enough = speech_count() >= min_speech_n();
  last_stats = stats_now(enough);
  if (!enough) ++discarded_;
  if (carry && buffer_.size() > carry_frames_) {
    // Cut by length while the voice goes on: the next utterance starts with the tail of this one (the voice detector keeps its state).
    std::vector<std::vector<float>> tail(buffer_.end() - static_cast<std::ptrdiff_t>(carry_frames_), buffer_.end());
    std::vector<float> tail_probs(probs_.end() - static_cast<std::ptrdiff_t>(carry_frames_), probs_.end());
    reset_state();
    buffer_ = std::move(tail);
    probs_ = std::move(tail_probs);
    speaking_ = true;
    for (float p : probs_) {
      if (p >= thr()) ++speech_frames_;
      if (p >= neg()) ++counted_;
    }
    run_max_prob_ = probs_.empty() ? 0.0f : *std::max_element(probs_.begin(), probs_.end());
  } else {
    reset_state();
    if (reset_vad_) reset_vad_();
  }
  if (!enough) return std::nullopt;
  return audio;
}

}  // namespace max::audio
