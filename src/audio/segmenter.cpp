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
  return c;
}

Segmenter::Segmenter(VadFn vad, SegmenterConfig cfg, ResetFn reset_vad)
    : vad_(std::move(vad)), reset_vad_(std::move(reset_vad)), cfg_(cfg) {
  start_frames_ = static_cast<size_t>(std::max(1, cfg_.start_frames));
  preroll_max_ = frames_for(cfg_.preroll_ms) + start_frames_;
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
  candidate_run_ = silence_run_ = speech_frames_ = 0;
  early_fired_ = false;
  close_override_ = 0;
  snap_speech_end_ = 0;
}

void Segmenter::set_close_ms(double ms) { close_override_ = ms > 0 ? frames_for(ms) : 0; }

void Segmenter::set_early_ms(double ms) { early_frames_ = ms > 0 ? frames_for(ms) : 0; }

bool Segmenter::early_due() {
  if (!speaking_ || early_frames_ == 0 || early_fired_) return false;
  if (silence_run_ < early_frames_ || silence_run_ >= frames_to_close()) return false;
  if (speech_frames_ < min_speech_frames_) return false;
  early_fired_ = true;
  return true;
}

std::vector<float> Segmenter::snapshot() {
  snap_speech_end_ = buffer_.size() >= silence_run_ ? buffer_.size() - silence_run_ : 0;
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
  std::vector<float> copy(frame, frame + kFrameSamples);
  if (!speaking_) {
    candidate_run_ = prob >= cfg_.threshold ? candidate_run_ + 1 : 0;
    preroll_.push_back(std::move(copy));
    while (preroll_.size() > preroll_max_) preroll_.pop_front();
    if (candidate_run_ >= start_frames_) {
      speaking_ = true;
      buffer_.assign(preroll_.begin(), preroll_.end());
      preroll_.clear();
      speech_frames_ = candidate_run_;
      silence_run_ = 0;
    }
    return std::nullopt;
  }
  buffer_.push_back(std::move(copy));
  if (prob >= cfg_.neg_threshold) {
    silence_run_ = 0;
    early_fired_ = false;
    close_override_ = 0;  // the owner went on: the next pause is judged again
    if (prob >= cfg_.threshold) ++speech_frames_;
  } else {
    ++silence_run_;
  }
  if (silence_run_ >= frames_to_close() || buffer_.size() >= max_frames_) return finish();
  return std::nullopt;
}

std::optional<std::vector<float>> Segmenter::finish() {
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
  const bool enough = speech_frames_ >= min_speech_frames_;
  reset_state();
  if (reset_vad_) reset_vad_();
  if (!enough) return std::nullopt;
  return audio;
}

}  // namespace max::audio
