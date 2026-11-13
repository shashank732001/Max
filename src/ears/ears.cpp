#include "ears/ears.hpp"

#include <algorithm>
#include <chrono>
#include <deque>

#include "core/log.hpp"
#include "core/util.hpp"

namespace max::ears {

namespace {
double now_s() { return monotonic_seconds(); }
void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
}  // namespace

Ears::Ears(const Json& cfg, EarsDeps deps)
    : cfg_(cfg),
      d_(std::move(deps)),
      segmenter_(d_.vad, audio::SegmenterConfig::from_config(cfg), d_.vad_reset),
      matcher_(wake::WakeMatcher::from_config(cfg)),
      barge_cfg_(bargein::BargeInConfig::from_config(cfg)),
      barge_off_(!barge_cfg_.enabled) {
  const Json wake = section(cfg, "wake");
  const Json stt = section(cfg, "stt");
  single_pass_ = stt.contains("single_pass") && stt["single_pass"].is_boolean()
                     ? stt["single_pass"].get<bool>()
                     : (d_.single_pass ? *d_.single_pass : d_.wake_stt == d_.command_stt);
  dangling_wait_s_ = wake.value("dangling_wait_ms", kDanglingWaitS * 1000.0) / 1000.0;
  if (!d_.mic) throw std::invalid_argument("Ears needs a microphone");
  if (!d_.command_stt) d_.command_stt = d_.wake_stt;
  if (!d_.wake_stt) d_.wake_stt = d_.command_stt;
  if (!d_.wake_stt) throw std::invalid_argument("Ears needs a transcriber");
  if (stt.value("preload", true) && d_.preload) {
    try {
      d_.preload();
    } catch (const std::exception& e) {
      log_warn("ears", "could not preload the speech models: {}", e.what());
    }
  }
}

Ears::~Ears() {
  closed_ = true;
  end_barge(true);
}

// ------------------------------------------------------------------------------------------ public API

std::string Ears::wait_for_wake() {
  d_.mic->start();
  {
    std::lock_guard lk(seed_mu_);
    have_seed_ = false;
    barge_seed_.clear();
  }
  segmenter_.hold_short = true;
  struct Reset {
    audio::Segmenter& s;
    ~Reset() { s.hold_short = false; }
  } reset{segmenter_};
  for (;;) {
    auto audio = next_utterance(std::nullopt);
    if (!audio) continue;
    note_capture();
    const std::string text = transcribe(*d_.wake_stt, *audio);
    log_debug("ears", "wake pass heard {} characters", text.size());
    wake::WakeMatch match = matcher_.match(text);
    if (!match.matched) continue;
    {
      std::lock_guard lk(timing_mu_);
      timing_["wake"] = now_s();
    }
    log_info("ears", "wake phrase detected");
    std::string result;
    if (single_pass_ && !match.remainder.empty()) {
      match = extend_wake(*audio, match);
      result = match.remainder;
    } else {
      result = command_remainder(*audio, match.remainder, match.words, match.trailing);
    }
    std::lock_guard lk(timing_mu_);
    timing_["command"] = now_s();
    return result;
  }
}

std::optional<std::string> Ears::listen(double timeout_s) {
  d_.mic->start();
  {
    std::lock_guard lk(seed_mu_);
    have_seed_ = false;
    barge_seed_.clear();
  }
  segmenter_.hold_short = false;
  auto audio = next_utterance(timeout_s);
  if (!audio) return std::nullopt;
  note_capture();
  std::string text = transcribe(*d_.command_stt, *audio);
  extend_dangling(*audio, text);
  {
    std::lock_guard lk(timing_mu_);
    timing_["command"] = now_s();
  }
  if (text.empty()) return std::nullopt;
  return text;
}

std::map<std::string, double> Ears::pop_timing() {
  std::lock_guard lk(timing_mu_);
  std::map<std::string, double> m;
  m.swap(timing_);
  return m;
}

void Ears::pause() {
  end_barge(true);
  {
    std::lock_guard lk(guard_);
    ++epoch_;
  }
  d_.mic->pause();
}

void Ears::resume() {
  end_barge(true);
  {
    std::lock_guard lk(guard_);
    ++epoch_;
  }
  d_.mic->resume();
}

void Ears::close() {
  closed_ = true;
  end_barge(true);
  d_.mic->stop();
}

void Ears::set_on_capture(std::function<void()> fn) { on_capture_ = std::move(fn); }

// ------------------------------------------------------------------------------------------ barge-in

bool Ears::barge_in_available() const {
  return !barge_off_.load() && (!barge_ || barge_->state() != bargein::BargeState::Disabled);
}

bool Ears::arm_barge_in(bargein::EchoReference* reference, std::function<void()> on_trigger) {
  if (reference == nullptr || !barge_in_available()) return false;
  try {
    d_.mic->start();
    if (!barge_) {
      if (!d_.make_barge_vad) return false;
      barge_vad_ = d_.make_barge_vad();
      barge_ = std::make_unique<bargein::BargeInDetector>(barge_cfg_, barge_vad_.vad, *reference, barge_vad_.reset);
      barge_->owner_level_db = owner_db_;
      // With Windows' echo cancellation on the microphone, the level detector runs from the first frame of playback.
      barge_->set_direct(d_.mic->system_aec_active());
    }
    barge_->set_reference(*reference);
    barge_->begin();
  } catch (const std::exception& e) {
    log_warn("ears", "barge-in unavailable: {}", e.what());
    barge_off_ = true;
    return false;
  }
  end_barge(true);
  {
    std::lock_guard lk(guard_);
    ++epoch_;
  }
  barge_stop_ = false;
  barge_fired_ = false;
  d_.mic->monitor();
  barge_thread_ = std::thread([this, cb = std::move(on_trigger)]() mutable { monitor_loop(std::move(cb)); });
  return true;
}

bool Ears::disarm_barge_in() {
  barge_stop_ = true;
  if (barge_thread_.joinable() && barge_thread_.get_id() != std::this_thread::get_id()) barge_thread_.join();
  if (barge_fired_.load()) return true;
  d_.mic->pause();  // back to half-duplex; flushes what the monitor did not read
  return false;
}

void Ears::end_barge(bool discard) {
  barge_stop_ = true;
  if (barge_thread_.joinable() && barge_thread_.get_id() != std::this_thread::get_id()) barge_thread_.join();
  if (discard) {
    std::lock_guard lk(seed_mu_);
    barge_seed_.clear();
    have_seed_ = false;
    barge_fired_ = false;
  }
}

void Ears::monitor_loop(std::function<void()> on_trigger) {
  bargein::BargeInDetector* detector = barge_.get();
  std::deque<std::pair<double, std::vector<float>>> ring;  // last 48 frames
  const double preroll_s = barge_cfg_.preroll_ms / 1000.0;
  while (!barge_stop_.load() && !closed_.load()) {
    auto frame = d_.mic->read(0.05);
    if (!frame) continue;
    ring.emplace_back(frame->ts, frame->samples);
    if (ring.size() > 48) ring.pop_front();
    std::optional<bargein::BargeEvent> event;
    try {
      event = detector->feed(frame->samples.data(), frame->ts);
    } catch (const std::exception& e) {
      log_warn("ears", "barge-in detector failed: {}", e.what());
      barge_off_ = true;
      return;
    }
    if (!event) continue;
    d_.mic->set_gate_bypass(false);  // the owner's speech is captured through the gate again (wake/command path)
    {
      std::lock_guard lk(seed_mu_);
      barge_seed_.clear();
      for (auto& [t, f] : ring)
        if (t >= event->onset_ts - preroll_s) barge_seed_.push_back(f);
      have_seed_ = true;
    }
    barge_fired_ = true;
    try {
      if (on_trigger) on_trigger();
    } catch (const std::exception& e) {
      log_warn("ears", "barge-in trigger callback failed: {}", e.what());
    }
    log_info("ears", "barge-in: the owner started talking over Max");
    return;
  }
}

std::optional<std::vector<float>> Ears::seed_segmenter(const std::vector<std::vector<float>>& frames) {
  for (const auto& f : frames) {
    if (f.size() != kFrame) continue;
    if (auto u = segmenter_.feed(f.data())) return u;
  }
  return std::nullopt;
}

std::optional<std::string> Ears::listen_interrupt(double timeout_s) {
  std::vector<std::vector<float>> seed;
  bool have;
  {
    std::lock_guard lk(seed_mu_);
    seed.swap(barge_seed_);
    have = have_seed_ && !seed.empty();
    have_seed_ = false;
  }
  barge_fired_ = false;
  if (!have) return std::nullopt;
  segmenter_.hold_short = false;
  sync_epoch();  // consume the epoch bump from arming, then start from a clean segmenter
  segmenter_.reset();
  auto audio = seed_segmenter(seed);
  if (!audio) audio = next_utterance(timeout_s);
  std::string text = audio ? transcribe(*d_.command_stt, *audio) : std::string();
  note_interrupt_result(!text.empty());
  if (text.empty()) return std::nullopt;
  return text;
}

void Ears::note_interrupt_result(bool real) {
  if (real) {
    barge_empty_ = 0;
    return;
  }
  ++barge_empty_;
  if (barge_empty_ >= barge_cfg_.max_empty_triggers && barge_)
    barge_->disable(std::to_string(barge_empty_) + " triggers in a row heard nothing intelligible");
}

// ------------------------------------------------------------------------------------------ internals

void Ears::note_capture() {
  const double closed = now_s();
  {
    std::lock_guard lk(timing_mu_);
    timing_["closed"] = closed;
    timing_["speech_end"] = closed - segmenter_.last_silence_s;
  }
  track_owner_level();
  if (on_capture_) {
    d_.mic->mute_for(kAckMuteS);
    try {
      on_capture_();
    } catch (const std::exception& e) {
      log_debug("ears", "capture callback failed: {}", e.what());
    }
  }
}

void Ears::track_owner_level() {
  if (!segmenter_.last_speech_db) return;
  const double level = *segmenter_.last_speech_db;
  owner_db_ = owner_db_ ? 0.7 * *owner_db_ + 0.3 * level : level;
  if (barge_) barge_->owner_level_db = owner_db_;
}

std::string Ears::command_remainder(const Audio& audio, const std::string& wake_remainder, int wake_words, bool trailing) {
  if (wake_remainder.empty() && static_cast<double>(audio.size()) / kRate < kShortWakeOnlyS) return {};  // just "Hey Max"
  const std::string full = transcribe(*d_.command_stt, audio);
  if (full.empty()) return {};
  wake::WakeMatch m = matcher_.match(full);
  if (m.matched) return m.remainder;
  if (trailing) return wake_remainder;
  return wake::strip_leading_words(full, wake_words);
}

std::vector<float> Ears::extend_dangling(Audio audio, std::string& text) {
  for (int i = 0; i < kDanglingMaxExtensions; ++i) {
    if (dangling_wait_s_ <= 0 || !wake::ends_with_dangling_word(text)) break;
    auto more = next_utterance(dangling_wait_s_);
    if (!more) break;
    audio.insert(audio.end(), more->begin(), more->end());
    text = transcribe(*d_.command_stt, audio);
    log_debug("ears", "kept listening: the sentence was not finished");
  }
  return audio;
}

wake::WakeMatch Ears::extend_wake(Audio audio, wake::WakeMatch match) {
  for (int i = 0; i < kDanglingMaxExtensions; ++i) {
    if (dangling_wait_s_ <= 0 || !wake::ends_with_dangling_word(match.remainder)) break;
    auto more = next_utterance(dangling_wait_s_);
    if (!more) break;
    audio.insert(audio.end(), more->begin(), more->end());
    wake::WakeMatch again = matcher_.match(transcribe(*d_.wake_stt, audio));
    if (!again.matched) break;
    log_debug("ears", "kept listening: the sentence was not finished");
    match = again;
  }
  return match;
}

std::optional<std::vector<float>> Ears::next_utterance(std::optional<double> timeout_s) {
  const auto deadline = timeout_s ? std::optional<double>(now_s() + *timeout_s) : std::nullopt;
  for (;;) {
    if (closed_.load()) throw EarsClosed("ears closed");
    if (sync_epoch() || d_.mic->paused()) {
      sleep_ms(50);
      if (deadline && now_s() > *deadline) return std::nullopt;
      continue;
    }
    auto frame = d_.mic->read(0.2);
    if (!frame) {
      if (deadline && !segmenter_.speaking() && now_s() > *deadline) return std::nullopt;
      continue;
    }
    if (auto u = segmenter_.feed(frame->samples.data())) return u;
    if (deadline && !segmenter_.speaking() && now_s() > *deadline) return std::nullopt;
  }
}

bool Ears::sync_epoch() {
  {
    std::lock_guard lk(guard_);
    if (seen_epoch_ == epoch_) return false;
    seen_epoch_ = epoch_;
  }
  segmenter_.reset();
  return true;
}

}  // namespace max::ears
