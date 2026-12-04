#include "ears/ears.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <format>

#include "core/log.hpp"
#include "core/util.hpp"
#include "core/wake_log.hpp"

namespace max::ears {

namespace {
double now_s() { return monotonic_seconds(); }
// After the DSP the owner is ~6 dB quieter and echo remnants sit in the lift's band: cap the lift at 12 dB in dsp_aec mode (unless set explicitly).
audio::LiftConfig lift_config(const Json& cfg) {
  audio::LiftConfig c = audio::LiftConfig::from_config(cfg);
  if (CaptureModeConfig::from_config(cfg).mode == CaptureMode::DspAec && !section(cfg, "audio").contains("mic_lift_max_db")) c.max_gain_db = std::min(c.max_gain_db, 12.0);
  return c;
}
void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
}  // namespace

Ears::Ears(const Json& cfg, EarsDeps deps)
    : cfg_(cfg),
      d_(std::move(deps)),
      segcfg_(audio::SegmenterConfig::from_config(cfg)),
      segmenter_(d_.vad, segcfg_, d_.vad_reset),
      matcher_(wake::WakeMatcher::from_config(cfg)),
      kws_policy_(wake::KwsPolicy::from_config(cfg)),
      lift_(lift_config(cfg)),
      barge_cfg_(bargein::BargeInConfig::from_config(cfg)),
      near_cfg_(NearEndConfig::from_config(cfg)),
      barge_off_(!barge_cfg_.enabled) {
  const Json wake = section(cfg, "wake");
  const Json stt = section(cfg, "stt");
  single_pass_ = stt.contains("single_pass") && stt["single_pass"].is_boolean()
                     ? stt["single_pass"].get<bool>()
                     : (d_.single_pass ? *d_.single_pass : d_.wake_stt == d_.command_stt);
  dangling_wait_s_ = wake.value("dangling_wait_ms", kDanglingWaitS * 1000.0) / 1000.0;
  complete_silence_ms_ = wake.value("complete_silence_ms", complete_silence_ms_);
  clip_cfg_ = audio::ClipConfig::from_config(cfg);
  {
    const Json a = section(cfg, "audio");
    ack_mute_s_ = std::max(0.0, a.value("ack_mute_ms", kAckMuteS * 1000.0)) / 1000.0;
    ack_mute_short_s_ = std::max(0.0, a.value("ack_mute_short_ms", kAckMuteShortS * 1000.0)) / 1000.0;
    media_on_db_ = a.value("media_loud_db", media_on_db_);
  }
  veto_cfg_ = SpeakerVetoConfig::from_config(cfg);
  kws_standalone_ = wake.value("kws_standalone", kws_standalone_);
  media_chunk_s_ = wake.value("media_chunk_s", media_chunk_s_);
  media_carry_ms_ = wake.value("media_carry_ms", media_carry_ms_);
  repeat_media_min_score_ = wake.value("repeat_media_min_score", repeat_media_min_score_);
  {
    IdleWatchdogConfig wc;
    wc.enabled = wake.value("watchdog", wc.enabled);
    wc.refresh_quiet_s = std::max(0.0, wake.value("stream_refresh_s", wc.refresh_quiet_s));
    wc.refresh_max_s = std::max(wc.refresh_quiet_s, wake.value("stream_refresh_max_s", wc.refresh_max_s));
    wc.dead_window_s = std::max(1.0, wake.value("watchdog_dead_s", wc.dead_window_s));
    wc.speaking_cap_s = segcfg_.max_utterance_s + 2.0;
    watchdog_ = IdleWatchdog(wc);
  }
  {
    const Json app = section(cfg, "app");
    if (app.contains("early_think_ms") && app["early_think_ms"].is_number()) segmenter_.set_early_ms(app["early_think_ms"].get<double>());
    else segmenter_.set_early_ms(kEarlyThinkMs);
  }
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
  end_continuation();
  end_barge(true);
}

// ------------------------------------------------------------------------------------------ public API

std::string Ears::wait_for_wake() {
  end_continuation();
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
  watchdog_.on_utterance(now_s());  // a new wait: the dead-window and the open-too-long clock count from here (a stale one fired right after a 36 s turn)
  lvl_start_ = 0;
  idle_had_utterance_ = false;
  wake_log("listen", "waiting for the wake word (mic {})", d_.mic->state_text());
  for (;;) {
    // A utterance boundary: the keyword spotter starts the next stretch with a clean decoder (the voice detector was reset when the
    // utterance closed), unless a cut by length is still going on (loud media: its carry is the start of the next chunk).
    if (idle_had_utterance_ && d_.kws && !segmenter_.speaking()) {
      d_.kws->sync(0.3);
      kp_.add(d_.kws->take_hits(0));  // a hit that came in while the last burst was decoded is not thrown away with the decoder state
      if (!kp_.has_hits()) {
        kws_reset();
        watchdog_.streams_reset(now_s());
      }
    }
    idle_tick(true);
    early_mode_ = 1;
    std::optional<Audio> audio;
    try {
      audio = next_utterance(std::nullopt);
    } catch (...) {
      early_mode_ = 0;
      throw;
    }
    early_mode_ = 0;
    if (listen_requested_.exchange(false)) {
      log_info("ears", "wake: push-to-talk hotkey, listening now without the wake word");
      wake_log("wake", "WOKE: push-to-talk hotkey, listening now without the wake word");
      std::lock_guard lk(timing_mu_);
      timing_["wake"] = now_s();
      timing_["command"] = now_s();
      return {};
    }
    if (!audio) continue;
    idle_had_utterance_ = true;
    watchdog_.on_utterance(now_s());
    const std::optional<wake::KwsPending::Clip> synth_clip = std::exchange(synth_, std::nullopt);  // the clip around a hit, if that is what came back
    const bool synth = synth_clip.has_value();
    const audio::UtteranceStats st = synth ? synth_stats(*synth_clip) : segmenter_.last_stats;
    // A burst that only the idle profile lets through (under min_speech_ms) gets no tick and no mute unless it turns out to be the wake word.
    const bool marginal = synth || st.speech_ms < segcfg_.min_speech_ms;
    note_capture(!marginal);
    if (!synth && marginal && d_.mic->queued_frames() > kWakeBacklogFrames) {
      log_info("ears", "wake pass skipped a marginal {:.0f} ms burst: {} frames of audio are waiting", st.speech_ms, d_.mic->queued_frames());
      wake_log("heard", "ignored: a marginal {:.0f} ms burst was skipped ({} frames of audio were waiting to be heard)", st.speech_ms, d_.mic->queued_frames());
      continue;
    }
    audio::WakeClip clip;
    const std::string text = transcribe_wake(*audio, st, clip);
    log_debug("ears", "wake pass heard {} characters", text.size());
    wake::WakeMatch match = matcher_.match(text, clip.speech_ms / 1000.0);
    std::string kws_tag = "none";
    bool kws_now = false;
    if (d_.kws) {
      // The spotter runs behind the microphone on its own thread: let it catch up, then take the hits that fall inside this burst.
      std::vector<wake::KwsHit> hits;
      if (synth) {
        hits.push_back(synth_clip->hit);  // judged on the clip around it: offsets are relative to the clip
      } else {
        d_.kws->sync(0.3);
        kp_.add(d_.kws->take_hits(0));
        const int64_t fed = d_.kws->fed_samples();
        const int64_t burst = static_cast<int64_t>(st.duration_ms * 16.0);
        hits = kp_.take_since(std::max<int64_t>(0, fed - burst - 8000));
        for (auto& h : hits) h.offset_s = static_cast<double>(h.end_sample - (fed - burst)) / 16000.0;
      }
      if (const wake::KwsHit* hit = wake::kws_best_hit(hits)) {
        kws_tag = hit->keyword;
        kws_now = true;
        if (!match.matched) {
          const wake::KwsDecision dec = wake::kws_decide(kws_policy_, *hit, text, clip.speech_ms / 1000.0, match.best_score, media_mode_);
          kws_tag += dec.wake ? " (" + dec.why + ")" : " (rejected: " + dec.why + ")";
          if (dec.wake) {
            match.matched = true;
            match.remainder = wake::strip_leading_words(text, dec.strip_words);
            match.words = dec.strip_words;
            match.trailing = false;
            match.via = std::format("keyword spotter: {}, threshold {:.2f}, at +{:.2f} s, {}", hit->keyword, static_cast<double>(hit->threshold),
                                    hit->offset_s, dec.why);
            last_near_miss_ = 0;
          } else if (media_mode_ && kws_standalone_ && !synth) {
            // Second look: a chunk of film voice buries a real "Max" in its own transcript.  The clip around the hit (what the spotter heard, with
            // little else) gets its own wake check; the chunk's transcript alone stays too far from the name to wake.
            if (const auto c = kp_.clip_at(*hit)) {
              audio::WakeClip cc;
              const std::string t2 = transcribe_wake(c->samples, synth_stats(*c), cc);
              wake::WakeMatch m2 = matcher_.match(t2, cc.speech_ms / 1000.0);
              const wake::KwsDecision d2 = wake::kws_decide(kws_policy_, c->hit, t2, cc.speech_ms / 1000.0, m2.best_score, true);
              kws_tag += std::format(" [second look: {}]", m2.matched ? "transcript" : d2.wake ? d2.why : "rejected: " + d2.why);
              if (m2.matched || d2.wake) {
                if (!m2.matched) {
                  m2.matched = true;
                  m2.remainder = wake::strip_leading_words(t2, d2.strip_words);
                  m2.words = d2.strip_words;
                  m2.trailing = false;
                }
                match = m2;
                match.via = std::format("keyword spotter: {}, at +{:.2f} s, second look on the clip around it", hit->keyword, hit->offset_s);
                last_near_miss_ = 0;
              }
            }
          }
        }
      }
    }
    // "Max, Max, Max": a short clip the transcriber could not read as the name ("Match", "Months") but that sounds close to it, followed within
    // a few seconds by another one, is a repeated call: the owner is shouting at Max.  A single near-miss never wakes him.  While speakers play
    // it also needs the spotter to have heard the name on one of the clips (wake::repeat_call_allowed).
    if (!match.matched && matcher_.is_short_near_miss(match, text, clip.speech_ms / 1000.0)) {
      const double t = now_s();
      if (last_near_miss_ > 0 && t - last_near_miss_ <= matcher_.repeat_window_s &&
          wake::repeat_call_allowed({media_mode_, kws_now, last_near_miss_kws_, match.best_score, last_near_miss_score_}, repeat_media_min_score_)) {
        match.matched = true;
        match.remainder.clear();
        match.words = 1;
        match.via = media_mode_ ? "repeated call, spotter-grounded" : "repeated call";
        last_near_miss_ = 0;
      } else {
        last_near_miss_ = t;
        last_near_miss_kws_ = kws_now;
        last_near_miss_score_ = match.best_score;
      }
    }
    log_wake_heard(st, clip, text, match, match.matched ? "WAKE" : "no wake", kws_tag);
    if (!match.matched) continue;
    last_near_miss_ = 0;
    if (speaker_vetoed(*audio, utt_end_ts_, true, text, "wake")) continue;
    if (marginal) fire_capture();
    {
      std::lock_guard lk(timing_mu_);
      timing_["wake"] = now_s();
    }
    log_info("ears", "wake phrase detected ({})", match.via);
    wake_log("wake", "WOKE via {}; command captured ({:.1f} s)", match.via, st.duration_ms / 1000.0);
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

std::optional<std::string> Ears::listen(double timeout_s) { return listen_impl(timeout_s, false); }

std::optional<std::string> Ears::listen_reply(double timeout_s) { return listen_impl(timeout_s, true); }

std::optional<std::string> Ears::listen_impl(double timeout_s, bool reply) {
  end_continuation();
  d_.mic->start();
  {
    std::lock_guard lk(seed_mu_);
    have_seed_ = false;
    barge_seed_.clear();
  }
  segmenter_.hold_short = false;
  early_mode_ = 2;
  reply_mode_ = reply;
  std::optional<Audio> audio;
  try {
    audio = next_utterance(timeout_s);
  } catch (...) {
    early_mode_ = 0;
    reply_mode_ = false;
    throw;
  }
  early_mode_ = 0;
  reply_mode_ = false;
  if (!audio) return std::nullopt;
  note_capture(!reply);  // an answer to a question: no tick and no mute, the action follows at once
  wake_log("command", "{} captured ({:.1f} s)", reply ? "answer" : "command", static_cast<double>(audio->size()) / kRate);
  std::string text = transcribe_final(*d_.command_stt, *audio);
  if (!text.empty() && speaker_vetoed(*audio, utt_end_ts_, false, text, reply ? "answer" : "command")) return std::nullopt;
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
  end_continuation();
  end_barge(true);
  {
    std::lock_guard lk(guard_);
    ++epoch_;
  }
  d_.mic->pause();
}

void Ears::resume() {
  end_continuation();
  end_barge(true);
  {
    std::lock_guard lk(guard_);
    ++epoch_;
  }
  d_.mic->resume();
}

void Ears::close() {
  closed_ = true;
  end_continuation();
  end_barge(true);
  d_.mic->stop();
}

void Ears::set_on_capture(std::function<void()> fn) { on_capture_ = std::move(fn); }

void Ears::set_on_early(std::function<void(const std::string&)> fn) {
  std::lock_guard lk(early_mu_);
  on_early_ = std::move(fn);
}

void Ears::set_early_veto(std::function<bool(const std::string&)> fn) {
  std::lock_guard lk(early_mu_);
  early_veto_ = std::move(fn);
}

std::string Ears::transcribe_final(ITranscriber& t, const Audio& a) {
  if (early_stt_ == &t && segmenter_.last_unchanged_since_snapshot) {
    log_debug("ears", "final transcript taken from the pause decode (no speech since)");
    early_stt_ = nullptr;
    return std::move(early_raw_);
  }
  early_stt_ = nullptr;
  return transcribe(t, a);
}

// A pause of early_think_ms inside an utterance that is not closed yet: transcribe what was said so far and hand it to the
// app, which may start thinking about it.  Nothing here decides anything: the utterance is still open, and the final
// transcript (later) is what counts.
void Ears::maybe_early() {
  if (early_mode_ == 0 || !segmenter_.early_due()) return;
  std::function<void(const std::string&)> cb;
  std::function<bool(const std::string&)> veto;
  {
    std::lock_guard lk(early_mu_);
    cb = on_early_;
    veto = early_veto_;
  }
  if (!cb && !reply_mode_) return;  // an answer to Max's question decodes at the pause too: it is how a yes ends sooner
  try {
    const Audio audio = segmenter_.snapshot();
    ITranscriber& stt = early_mode_ == 1 ? *d_.wake_stt : *d_.command_stt;
    // Kept: if only silence follows, this is also the transcript of the closed utterance (no second decode).
    audio::WakeClip eclip;
    if (early_mode_ == 1) eclip = audio::prepare_wake_clip(audio, segmenter_.last_stats.span_begin, segmenter_.last_stats.span_end, clip_cfg_);
    early_raw_ = early_mode_ == 1 && eclip.conditioned ? transcribe(stt, eclip.samples) : transcribe(stt, audio);
    early_stt_ = &stt;
    std::string text;
    if (early_mode_ == 1) {
      wake::WakeMatch m = matcher_.match(early_raw_, eclip.speech_ms / 1000.0);
      if (!m.matched) return;
      text = m.remainder;
    } else {
      text = early_raw_;
    }
    const auto a = text.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return;
    text = text.substr(a, text.find_last_not_of(" \t\r\n") - a + 1);
    if (wake::ends_with_dangling_word(text)) return;  // mid-phrase: wait for the rest
    if (reply_mode_) {
      // A short answer ("yes", "yeah go ahead Max") is over: close after kReplySilenceMs, and the text decoded here is the final one.
      size_t words = 0;
      for (size_t i = 0; i < text.size(); ++i)
        if (text[i] != ' ' && (i == 0 || text[i - 1] == ' ')) ++words;
      if (words <= kReplyMaxWords && wake::utterance_completeness(text) != wake::Completeness::Unfinished) {
        segmenter_.set_close_ms(kReplySilenceMs);
        adaptive_cut_ = true;
      }
      return;
    }
    // A request that looks finished need not wait out the whole closing silence.  A wrong cut is recoverable: the continuation watch
    // restarts the turn if the owner goes on, and no tool runs / nothing is said until its grace has passed.  Requests that act at once
    // (local actions) keep the normal time.
    if (complete_silence_ms_ > 0 && wake::utterance_completeness(text) == wake::Completeness::Complete && !(veto && veto(text))) {
      segmenter_.set_close_ms(complete_silence_ms_);
      adaptive_cut_ = true;
    }
    cb(text);
  } catch (const std::exception& e) {
    log_debug("ears", "early transcript failed: {}", e.what());
  }
}

// ------------------------------------------------------------------------------------------ barge-in

bool Ears::barge_in_available() const {
  // The level detector may give up on its own (it cannot tell the echo from a voice); the echo-cancelled detector never does,
  // so barge-in stays available whenever the speaker loopback is running.
  const bool level_ok = !barge_ || barge_->state() != bargein::BargeState::Disabled;
  return !barge_off_.load() && (level_ok || d_.mic->echo_gate_active());
}

bool Ears::arm_barge_in(bargein::EchoReference* reference, std::function<void()> on_trigger) {
  if (reference == nullptr || !barge_in_available()) return false;
  end_continuation();  // one reader of the microphone at a time
  // Already watching (the monitor stays armed across all the sentences of a turn, and through the pauses between them).
  if (barge_running_.load() && !barge_fired_.load()) return true;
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
    if (!near_) near_ = std::make_unique<NearEndDetector>(near_cfg_, barge_vad_.vad, barge_vad_.reset);
    near_->begin();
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
  fired_cancelled_ = false;
  barge_running_ = true;
  d_.mic->monitor();
  barge_thread_ = std::thread([this, cb = std::move(on_trigger)]() mutable { monitor_loop(std::move(cb)); });
  return true;
}

bool Ears::disarm_barge_in() {
  barge_stop_ = true;
  join_barge_thread();
  if (barge_fired_.load()) return true;
  d_.mic->pause();  // back to half-duplex; flushes what the monitor did not read
  return false;
}

void Ears::join_barge_thread() {
  if (barge_thread_.get_id() == std::this_thread::get_id()) return;
  std::lock_guard lk(join_mu_);
  if (barge_thread_.joinable()) barge_thread_.join();
}

void Ears::end_barge(bool discard) {
  barge_stop_ = true;
  join_barge_thread();
  if (barge_thread_.get_id() != std::this_thread::get_id()) barge_running_ = false;
  if (discard) {
    std::lock_guard lk(seed_mu_);
    barge_seed_.clear();
    have_seed_ = false;
    barge_fired_ = false;
  }
}

void Ears::monitor_loop(std::function<void()> on_trigger) {
  struct Running {
    std::atomic<bool>& f;
    ~Running() { f = false; }
  } running{barge_running_};
  bargein::BargeInDetector* detector = barge_.get();
  std::deque<std::pair<double, std::vector<float>>> ring;  // last 64 frames (2 s)
  const double preroll_s = barge_cfg_.preroll_ms / 1000.0;
  size_t frames = 0, ref_frames = 0, settling_frames = 0;
  bool level_fired = false;
  double best_excess = -100.0;
  auto summary = [&](const char* how) {
    if (ref_frames >= 20)
      log_info("ears", "barge-in monitor {}: {} frames ({} with Max speaking), {}, echo thresholds learned from {} frames, strongest band {:+.1f} dB vs threshold",
               how, frames, ref_frames, d_.mic->aec_status(), near_ ? near_->learned_frames() : size_t{0}, best_excess);
  };
  while (!barge_stop_.load() && !closed_.load()) {
    auto frame = d_.mic->read(0.05);
    if (!frame) continue;
    ring.emplace_back(frame->ts, frame->samples);
    if (ring.size() > 64) ring.pop_front();
    ++frames;
    std::optional<bargein::BargeEvent> event;
    try {
      // The canceller has not found the echo's delay after 4 s of playing: the older level detector takes over rather than none.
      if (frame->cancelled && !frame->aec_delay_known && frame->ref_recent_ms > 3e-7) ++settling_frames;
      else if (frame->aec_delay_known) settling_frames = 0;
      if (frame->cancelled && near_ && settling_frames < 125) {
        NearEndDetector::Input in;
        in.residual = frame->samples.data();
        in.ref = frame->ref.data();
        in.ref_ms = frame->ref_ms;
        in.ref_recent_ms = frame->ref_recent_ms;
        in.ref_tail_ms = frame->ref_tail_ms;
        in.echo_corr = frame->echo_corr;
        in.delay_known = frame->aec_delay_known;
        in.epoch = frame->aec_epoch;
        in.ts = frame->ts;
        event = near_->feed(in);
        if (near_->last_ref_on()) {
          ++ref_frames;
          best_excess = std::max(best_excess, near_->last_excess_db());
        }
        // The level detector keeps listening beside it (it reacts fastest to a clearly louder voice); either one is enough.
        detector->set_min_speech_ms(barge_cfg_.min_speech_ms);
        const auto level_event = detector->feed(frame->samples.data(), frame->ts);
        // ... but only in its level states (Direct, Clean).  While it is Learning its baseline is just the residual of the first 300 ms
        // of this playback, which the unconverged canceller leaves louder later on, and once Ready its echo model (a delay of its own,
        // often not the canceller's) predicts an echo that is already subtracted: both fired on Max's own voice (the first sentences,
        // and now and then later).  There the echo-cancelled detector alone judges.
        const auto st = detector->state();
        if (!event && level_event && (st == bargein::BargeState::Direct || st == bargein::BargeState::Clean)) {
          event = level_event;
          level_fired = true;
        }
      } else {
        detector->set_min_speech_ms(barge_cfg_.plain_min_speech_ms);  // no echo canceller: a short "Stop." counts
        event = detector->feed(frame->samples.data(), frame->ts);
      }
    } catch (const std::exception& e) {
      log_warn("ears", "barge-in detector failed: {}", e.what());
      barge_off_ = true;
      return;
    }
    if (!event) continue;
    const bool cancelled = frame->cancelled;
    // With the echo canceller the owner's speech keeps coming through it (Max's last echo is still in the room); without it
    // the loopback gate takes over again.
    if (!cancelled) d_.mic->set_gate_bypass(false);
    {
      std::lock_guard lk(seed_mu_);
      barge_seed_.clear();
      const double pre = preroll_s + (cancelled ? 0.2 : 0.0);
      for (auto& [t, f] : ring)
        if (t >= event->onset_ts - pre) barge_seed_.push_back(f);
      have_seed_ = true;
    }
    fired_cancelled_ = cancelled && !level_fired;  // an empty trigger of the level detector still counts against it
    const double fired_at = now_s();
    barge_fired_ = true;
    try {
      if (on_trigger) on_trigger();
    } catch (const std::exception& e) {
      log_warn("ears", "barge-in trigger callback failed: {}", e.what());
    }
    log_info("ears", "barge-in: the owner started talking over Max ({}; {}); heard {:.0f} ms after the first frame of the speech, the stop callback took {:.0f} ms",
             cancelled ? (level_fired ? "level detector" : "echo-cancelled detector") : "plain microphone",
             cancelled ? d_.mic->aec_status() : std::string("no echo canceller"), (fired_at - event->onset_ts) * 1000.0, (now_s() - fired_at) * 1000.0);
    summary("fired");
    return;
  }
  summary("ended");
}

std::optional<std::vector<float>> Ears::seed_segmenter(const std::vector<std::vector<float>>& frames) {
  for (const auto& f : frames) {
    if (f.size() != kFrame) continue;
    if (auto u = segmenter_.feed(f.data())) return u;
  }
  return std::nullopt;
}

std::optional<std::string> Ears::listen_interrupt(double timeout_s) {
  end_continuation();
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
  if (audio) wake_log("command", "command captured while Max was talking ({:.1f} s)", static_cast<double>(audio->size()) / kRate);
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
  // Never switch barge-in off for a session because of the echo canceller's triggers: it only follows the echo.
  if (barge_empty_ >= barge_cfg_.max_empty_triggers && barge_ && !fired_cancelled_)
    barge_->disable(std::to_string(barge_empty_) + " triggers in a row heard nothing intelligible");
}

// ------------------------------------------------------------------------------------------ continuation

// The owner may pause in the middle of a sentence for longer than the closing silence.  The utterance that closed then is
// only the first part; this keeps the microphone (and the segmenter) running while Max thinks, so the rest is not lost.
bool Ears::watch_continuation(std::function<void()> on_speech) {
  end_continuation();
  if (closed_.load()) return false;
  try {
    d_.mic->start();
    if (d_.mic->paused()) d_.mic->resume();  // after an interruption the microphone was left paused
  } catch (const std::exception& e) {
    log_debug("ears", "continuation watch unavailable: {}", e.what());
    return false;
  }
  {
    std::lock_guard lk(cont_mu_);
    cont_state_ = Cont::None;
    cont_text_.clear();
  }
  {
    std::lock_guard lk(seed_mu_);
    have_seed_ = false;
    barge_seed_.clear();
  }
  segmenter_.hold_short = false;
  sync_epoch();
  segmenter_.reset();
  cont_stop_ = false;
  cont_thread_ = std::thread([this, cb = std::move(on_speech)]() mutable { continuation_loop(std::move(cb)); });
  return true;
}

void Ears::continuation_loop(std::function<void()> on_speech) {
  bool announced = false;
  auto set_state = [&](Cont c) {
    {
      std::lock_guard lk(cont_mu_);
      cont_state_ = c;
    }
    cont_cv_.notify_all();
  };
  try {
    while (!cont_stop_.load() && !closed_.load()) {
      auto frame = d_.mic->read(0.05);
      if (!frame) continue;
      auto utterance = segmenter_.feed(frame->samples.data());
      const bool talking = segmenter_.speaking();
      if (talking && !announced) {
        announced = true;
        set_state(Cont::Speaking);
        if (on_speech) on_speech();
      }
      if (utterance) {
        const std::string text = transcribe(*d_.command_stt, *utterance);
        log_debug("ears", "continuation heard {} characters", text.size());
        announced = false;
        if (!text.empty() && speaker_vetoed(*utterance, frame->ts, false, text, "continuation")) {
          set_state(Cont::None);  // the speakers, not the owner
          continue;
        }
        if (text.empty()) {
          set_state(Cont::None);  // a noise: nothing to add
          continue;
        }
        {
          std::lock_guard lk(cont_mu_);
          cont_text_ = text;
          cont_state_ = Cont::Ready;
        }
        cont_cv_.notify_all();
        return;
      }
      if (!talking && announced) {  // a short burst (click, cough) that never became an utterance
        announced = false;
        set_state(Cont::None);
      }
    }
  } catch (const std::exception& e) {
    log_debug("ears", "continuation watch stopped: {}", e.what());
    set_state(Cont::None);
  }
}

bool Ears::continuation_speaking() {
  std::lock_guard lk(cont_mu_);
  return cont_state_ != Cont::None;
}

std::optional<std::string> Ears::take_continuation(double timeout_s) {
  std::unique_lock lk(cont_mu_);
  cont_cv_.wait_for(lk, std::chrono::duration<double>(std::max(0.0, timeout_s)), [&] { return cont_state_ != Cont::Speaking || closed_.load(); });
  if (cont_state_ == Cont::Ready) {
    std::string t = std::move(cont_text_);
    cont_text_.clear();
    cont_state_ = Cont::None;
    return t;
  }
  return std::nullopt;
}

void Ears::end_continuation() {
  cont_stop_ = true;
  if (cont_thread_.get_id() != std::this_thread::get_id()) {
    std::lock_guard lk(join_mu_);  // close() may run from two threads at once
    if (cont_thread_.joinable()) cont_thread_.join();
  }
  {
    std::lock_guard lk(cont_mu_);
    cont_state_ = Cont::None;
    cont_text_.clear();
  }
  cont_cv_.notify_all();  // take_continuation() waits on it: without this a quit during a continuation waited out its 25 s timeout
}

// ------------------------------------------------------------------------------------------ internals

void Ears::fire_capture() {
  if (!on_capture_) return;
  d_.mic->mute_for(adaptive_cut_ ? ack_mute_short_s_ : ack_mute_s_);  // an early cut: the owner may well go on, keep their first word
  try {
    on_capture_();
  } catch (const std::exception& e) {
    log_debug("ears", "capture callback failed: {}", e.what());
  }
}

void Ears::note_capture(bool ack) {
  const double closed = now_s();
  {
    std::lock_guard lk(timing_mu_);
    timing_["closed"] = closed;
    timing_["speech_end"] = closed - segmenter_.last_silence_s;
  }
  track_owner_level();
  if (ack) fire_capture();
}

// ------------------------------------------------------------------------------------------ wake pass and its log line

std::string Ears::transcribe_wake(const Audio& audio, const audio::UtteranceStats& st, audio::WakeClip& clip) {
  clip = audio::prepare_wake_clip(audio, st.span_begin, st.span_end, clip_cfg_);
  const double t0 = now_s();
  std::string text = transcribe_final(*d_.wake_stt, clip.conditioned ? clip.samples : audio);
  ++win_decodes_;
  win_decode_s_ += now_s() - t0;
  return text;
}

namespace {
std::string clip_text(const std::string& t, size_t n = 60) {
  std::string o;
  for (unsigned char c : t) o += c < 32 ? ' ' : static_cast<char>(c);
  if (o.size() > n) {
    size_t cut = n;
    while (cut > 0 && (static_cast<unsigned char>(o[cut]) & 0xC0) == 0x80) --cut;  // not inside a UTF-8 sequence
    o = o.substr(0, cut) + "...";
  }
  return o;
}
size_t word_count(const std::string& t) {
  size_t n = 0;
  bool in = false;
  for (unsigned char c : t) {
    const bool sp = c == ' ' || c == '\t' || c == '\n' || c == '\r';
    if (!sp && !in) ++n;
    in = !sp;
  }
  return n;
}
}  // namespace

// One line per utterance heard while waiting for the wake word.  The transcript of ordinary speech is not written (privacy): only a
// short one (4 words or fewer) or one that came near the threshold; otherwise just the word count.
void Ears::log_wake_heard(const audio::UtteranceStats& st, const audio::WakeClip& clip, const std::string& text, const wake::WakeMatch& m,
                          const char* verdict, const std::string& kws) {
  const size_t words = word_count(text);
  const bool show = words <= 4 || m.best_score >= matcher_.threshold - 25.0 || m.matched;
  const std::string heard = show ? "\"" + clip_text(text) + "\"" : std::format("{} words (text not logged)", words);
  std::string cond = clip.conditioned ? std::format(", conditioned {:+.0f} dB", clip.gain_db) : std::string();
  if (lift_.gain_db() >= 0.5) cond += std::format(", mic lifted {:+.0f} dB", lift_.gain_db());
  if (media_mode_) cond += ", speakers playing";
  const std::string alias = m.best_alias.empty() ? std::string("no alias") : "\"" + m.best_alias + "\"";
  const std::string via = m.matched ? " via " + m.via : std::string();
  log_info("ears", "wake: heard {:.0f} ms (speech {:.0f} ms{}), peak {:.1f} dBFS, rms {:.1f} dBFS, vad max {:.2f}; {}; best wake score {:.0f} ({}); kws={}; {}{}",
           st.duration_ms, clip.speech_ms > 0 ? clip.speech_ms : st.speech_ms, cond, st.peak_db, st.rms_db, static_cast<double>(st.max_prob), heard,
           m.best_score, alias, kws, verdict, via);
  {
    // The wake log: the same facts in a line a person reads, with the reason for the decision.
    std::string decision;
    if (m.matched) {
      decision = "WOKE via " + m.via;
    } else if (kws.find("rejected") != std::string::npos) {
      decision = "ignored: keyword spotter heard it but " + kws.substr(kws.find("rejected") + 10, kws.size() - kws.find("rejected") - 11);
    } else if (text.empty()) {
      decision = "ignored: the speech model heard nothing intelligible";
    } else {
      decision = std::format("ignored: no wake name in it (best score {:.0f} of {:.0f} needed)", m.best_score, matcher_.threshold);
    }
    wake_log("heard", "utterance {:.1f} s (speech {:.1f} s), peak {:.1f} dBFS{} | keyword spotter: {} | speech model: {} (wake score {:.0f} {}) | {}",
             st.duration_ms / 1000.0, (clip.speech_ms > 0 ? clip.speech_ms : st.speech_ms) / 1000.0, st.peak_db, media_mode_ ? ", speakers playing" : "", kws,
             m.matched ? std::format("{} words (the words after the wake are never logged)", words) : heard, m.best_score, alias, decision);
  }
  const double now = now_s();
  if (win_start_ <= 0) win_start_ = now;
  if (now - win_start_ >= 60.0) {
    log_info("ears", "wake: {} decodes in the last {:.0f} s ({:.2f} s of decode time)", win_decodes_, now - win_start_, win_decode_s_);
    win_start_ = now;
    win_decodes_ = 0;
    win_decode_s_ = 0;
  }
}

// Bursts that never reached the speech decoder (too short, or sound the VAD never opened on).  At most one line a second; the others are counted.
void Ears::report_discards() {
  if (!segmenter_.hold_short) {
    seen_discards_ = segmenter_.discarded();
    return;
  }
  const uint64_t d = segmenter_.discarded();
  const bool discarded = d != seen_discards_;
  const double now = now_s();
  if (!discarded) {
    if (now - last_unopened_check_ < 0.25) return;
    last_unopened_check_ = now;
  }
  audio::UnopenedStats u;
  if (discarded) {
    seen_discards_ = d;
  } else {
    u = segmenter_.take_unopened();
    if (u.frames < 2 || u.peak_db < -55.0) return;  // nothing worth a line
  }
  if (now - last_discard_log_ < 1.0) {
    ++suppressed_lines_;
    return;
  }
  last_discard_log_ = now;
  const auto& st = segmenter_.last_stats;
  const std::string more = suppressed_lines_ ? std::format(" (+{} more in the last second)", suppressed_lines_) : std::string();
  suppressed_lines_ = 0;
  if (discarded) {
    log_info("ears", "wake: burst dropped before decoding: {:.0f} ms, only {:.0f} ms of speech (needs {:.0f}), peak {:.1f} dBFS, vad max {:.2f}{}", st.duration_ms,
             st.speech_ms, segcfg_.idle_min_speech_ms, st.peak_db, static_cast<double>(st.max_prob), more);
    wake_log("heard", "ignored: a {:.0f} ms burst had only {:.0f} ms of speech (needs {:.0f}), peak {:.1f} dBFS, voice detector max {:.2f}{}", st.duration_ms,
             st.speech_ms, segcfg_.idle_min_speech_ms, st.peak_db, static_cast<double>(st.max_prob), more);
  } else {
    log_info("ears", "wake: sound under the VAD threshold, never opened: {} frames with vad >= 0.2, vad max {:.2f} (idle threshold {:.2f}), peak {:.1f} dBFS{}", u.frames,
             static_cast<double>(u.max_prob), segcfg_.idle_threshold, u.peak_db, more);
    wake_log("heard", "ignored: sound the voice detector would not open on ({} frames at 0.2 or more, max {:.2f} of {:.2f} needed), peak {:.1f} dBFS{}", u.frames,
             static_cast<double>(u.max_prob), segcfg_.idle_threshold, u.peak_db, more);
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
    if (!more || speaker_vetoed(*more, utt_end_ts_, false, {}, "continuation")) break;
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
    if (!more || speaker_vetoed(*more, utt_end_ts_, false, {}, "continuation")) break;
    audio.insert(audio.end(), more->begin(), more->end());
    wake::WakeMatch again = matcher_.match(transcribe(*d_.wake_stt, audio));
    if (!again.matched) break;
    log_debug("ears", "kept listening: the sentence was not finished");
    match = again;
  }
  return match;
}

std::optional<std::vector<float>> Ears::next_utterance(std::optional<double> timeout_s) {
  adaptive_cut_ = false;
  early_stt_ = nullptr;
  const auto deadline = timeout_s ? std::optional<double>(now_s() + *timeout_s) : std::nullopt;
  for (;;) {
    if (closed_.load()) throw EarsClosed("ears closed");
    if (early_mode_ == 1 && !segmenter_.speaking() && listen_requested_.load()) return std::nullopt;  // the hotkey: wait_for_wake takes it
    if (reply_mode_ && deadline && now_s() > *deadline + kReplyOvertimeS) {  // continuous noise must not hold a confirmation open for ever
      log_info("ears", "listen_reply: the microphone never went quiet; giving up {:.0f} s after the timeout", kReplyOvertimeS);
      return std::nullopt;
    }
    if (sync_epoch() || d_.mic->paused()) {
      sleep_ms(50);
      if (early_mode_ == 1) idle_tick(false);  // a pause nobody releases is the watchdog's to end
      if (deadline && now_s() > *deadline) return std::nullopt;
      continue;
    }
    auto frame = d_.mic->read(0.2);
    if (!frame) {
      if (early_mode_ == 1) idle_tick(false);
      if (deadline && !segmenter_.speaking() && now_s() > *deadline) return std::nullopt;
      continue;
    }
    frame_ts_ = frame->ts;
    if (early_mode_ == 1) idle_account(*frame);  // the level before the lift
    if (frame->samples.size() == audio::kFrameSamples) lift_.process(frame->samples.data(), frame->samples.size());
    update_media_mode();
    if (early_mode_ == 1 && d_.kws) {  // idle only: not while Max speaks, not during a command
      d_.kws->feed(frame->samples.data(), frame->samples.size());
      kp_.frame(frame->samples.data(), frame->samples.size(), d_.kws->fed_samples());
    }
    if (auto u = segmenter_.feed(frame->samples.data())) {
      utt_end_ts_ = frame_ts_;
      return u;
    }
    if (early_mode_ == 1 && d_.kws && kws_standalone_) {
      kp_.add(d_.kws->take_hits(0));  // hits are read as they come, not only when an utterance closes
      if (auto c = kp_.mature(d_.kws->fed_samples(), segmenter_.speaking() || media_mode_)) {
        synth_ = std::move(c);
        // the clip ends wait_s after the hit (or now, if that is later than now)
        utt_end_ts_ = frame_ts_ - static_cast<double>(std::max<int64_t>(0, d_.kws->fed_samples() - (synth_->hit.end_sample + static_cast<int64_t>(kp_.wait_s * 16000.0)))) / 16000.0;
        return synth_->samples;
      }
    }
    if (early_mode_ == 1) {
      if (segmenter_.last_prob() >= 0.2f) {
        ++lvl_voice_;
        watchdog_.on_activity(now_s());
      }
      idle_tick(false);
    }
    report_discards();
    maybe_early();
    if (deadline && !segmenter_.speaking() && now_s() > *deadline) return std::nullopt;
  }
}

bool Ears::speaker_vetoed(const Audio& mic, double end_ts, bool wake_point, const std::string& mic_text, const char* where) {
  if (!veto_cfg_.enabled || end_ts <= 0 || mic.empty()) return false;
  const double dur = static_cast<double>(mic.size()) / kRate;
  std::vector<float> ref;
  const size_t nr = static_cast<size_t>((kVetoLeadS + dur + kVetoTailS) * kRate);
  if (!d_.mic->loopback_span(end_ts - dur - kVetoLeadS, nr, ref)) return false;
  VetoQuery q;
  q.mic = mic.data();
  q.nm = mic.size();
  q.ref = ref.data();
  q.nr = ref.size();
  q.wake_point = wake_point;
  q.mic_text = mic_text;
  VetoHooks h;
  h.transcribe = [&](const float* p, size_t n) {
    std::vector<float> seg(p, p + n);  // a quiet loopback is lifted to a normal level first (the wake transcriber returns nothing for very quiet speech)
    float pk = 1e-6f;
    for (float v : seg) pk = std::max(pk, std::fabs(v));
    for (float& v : seg) v *= 0.3f / pk;
    return d_.wake_stt->transcribe(seg.data(), seg.size());
  };
  h.is_wake = [&](const std::string& t) { return matcher_.match(t, dur).matched; };
  const VetoResult r = speaker_veto(veto_cfg_, q, h);
  if (r.checked) {
    log_info("ears", "speaker veto ({}): {} - speakers {:.0f} dBFS, envelope correlation {:.2f} at {:.0f} ms{}", where, r.veto ? "VETOED, the speakers said it" : "passed", r.ref_db, r.corr,
             r.lag_ms, r.text_tried ? std::format(", loopback transcript {}", r.text_match ? "matches" : "does not match") : std::string());
    wake_log("veto", "{} ({}): speakers {:.0f} dBFS, envelope correlation {:.2f} at {:.0f} ms (veto at {:.2f}), loopback text {}{}{}", r.veto ? "VETOED" : "passed", where, r.ref_db, r.corr, r.lag_ms,
             veto_cfg_.corr, r.text_tried ? (r.text_match ? "matches" : "does not match") : "not tried",
             r.text_tried ? std::format(" (word overlap {:.2f})", r.overlap) : std::string(), r.veto ? std::format(", reason: {}", r.why) : std::string());
  }
  return r.veto;
}

// While the speakers play loudly (the loopback level) and Max waits for his name, utterances are cut every media_chunk_s_ seconds.
void Ears::update_media_mode() {
  if (media_chunk_s_ <= 0) return;
  const double db = d_.mic->media_db();
  const double t = now_s();
  bool want = media_mode_;
  if (db > media_on_db_) {
    want = true;
    media_quiet_since_ = 0;
  } else if (db < media_on_db_ - 8.0) {
    if (media_quiet_since_ <= 0) media_quiet_since_ = t;
    if (t - media_quiet_since_ > 3.0) want = false;
  }
  if (want != media_mode_) {
    media_mode_ = want;
    log_info("ears", "wake: the speakers {} (loopback {:.0f} dBFS); {}", want ? "are playing" : "went quiet", db,
             want ? std::format("idle utterances are cut every {:.0f} s", media_chunk_s_) : std::string("idle utterances are cut only at silence"));
    wake_log("speakers", "{} (loopback {:.0f} dBFS)", want ? "playing: idle utterances are cut every few seconds" : "quiet", db);
  }
  segmenter_.set_media(media_mode_);
  const bool apply = media_mode_ && segmenter_.hold_short;
  if (apply != chunk_applied_) {
    segmenter_.set_chunking(apply ? media_chunk_s_ : 0.0, media_carry_ms_);
    chunk_applied_ = apply;
  }
}

// ------------------------------------------------------------------------------------------ idle watchdog

void Ears::reopen_capture(const std::string& why) {
  if (closed_.load()) return;
  d_.mic->request_reopen(why);
}

// One frame heard while waiting for the wake word: the level for the wake log, and the sound the watchdog counts.
void Ears::idle_account(const Frame& frame) {
  const double now = now_s();
  double sq = 0, pk = 0;
  for (float v : frame.samples) {
    sq += static_cast<double>(v) * v;
    pk = std::max(pk, static_cast<double>(std::fabs(v)));
  }
  if (lvl_start_ <= 0) lvl_start_ = now;
  lvl_sq_ += sq / static_cast<double>(std::max<size_t>(1, frame.samples.size()));
  lvl_peak_ = std::max(lvl_peak_, pk);
  ++lvl_frames_;
  watchdog_.on_frame(now, 20.0 * std::log10(pk + 1e-9), false);
  emit_level(now);
}

// "idle ..." line of the wake log: every 5 s while there is something to hear, every 30 s in a quiet room (a heartbeat: Max is listening).
void Ears::emit_level(double now) {
  const double span = now - lvl_start_;
  if (lvl_frames_ == 0 || span < 5.0) return;
  const double peak_db = 20.0 * std::log10(lvl_peak_ + 1e-9);
  const bool active = peak_db > -50.0 || lvl_voice_ > 0;
  if (!active && span < 30.0) return;
  const double avg_db = 10.0 * std::log10(lvl_sq_ / static_cast<double>(lvl_frames_) + 1e-12);
  wake_log("idle", "{:.0f} s: avg {:.1f} dBFS, peak {:.1f} dBFS, voice detector on {:.0f}% of {} frames, mic {}, speakers {}{}, streams refreshed {}x so far", span, avg_db,
           peak_db, 100.0 * static_cast<double>(lvl_voice_) / static_cast<double>(lvl_frames_), lvl_frames_, d_.mic->state_text(),
           media_mode_ ? "playing" : "quiet", lift_.gain_db() >= 0.5 ? std::format(", mic lifted {:+.0f} dB", lift_.gain_db()) : std::string(), refreshes_);
  lvl_start_ = now;
  lvl_sq_ = lvl_peak_ = 0;
  lvl_frames_ = lvl_voice_ = 0;
}

void Ears::kws_reset() {
  kp_.clear();
  if (d_.kws) d_.kws->reset();
}

audio::UtteranceStats Ears::synth_stats(const wake::KwsPending::Clip& c) const {
  audio::UtteranceStats st;
  st.kept = true;
  st.duration_ms = static_cast<double>(c.samples.size()) / 16.0;
  st.speech_ms = static_cast<double>(c.span_end - c.span_begin) / 16.0;
  st.span_begin = c.span_begin;
  st.span_end = c.span_end;
  double sq = 0, pk = 0;
  for (float v : c.samples) {
    sq += static_cast<double>(v) * v;
    pk = std::max(pk, static_cast<double>(std::fabs(v)));
  }
  st.peak_db = 20.0 * std::log10(pk + 1e-9);
  st.rms_db = 10.0 * std::log10(sq / static_cast<double>(std::max<size_t>(1, c.samples.size())) + 1e-12);
  return st;
}

// The voice detector (a recurrent network) and the keyword spotter (a streaming decoder) keep state for as long as audio flows; only an utterance
// ending (voice detector) or a pause / resume (both) used to clear it, so after hours of idle - or an evening of music - they could drift into not
// hearing "Max" until a Stop / Start rebuilt them.  Clearing them while nothing is being said costs nothing.
void Ears::refresh_streams(const char* why) {
  segmenter_.reset();  // also resets the voice detector
  kws_reset();
  watchdog_.streams_reset(now_s());
  ++refreshes_;
  log_debug("ears", "wake: voice detector and keyword spotter refreshed ({})", why);
}

void Ears::idle_tick(bool boundary) {
  IdleWatchdog::Tick t;
  t.now = now_s();
  t.speaking = segmenter_.speaking();
  t.paused = d_.mic->paused();
  t.quiet_frames = segmenter_.quiet_frames();
  t.boundary = boundary;
  switch (watchdog_.tick(t)) {
    case IdleWatchdog::Action::None:
      break;
    case IdleWatchdog::Action::RefreshStreams:
      refresh_streams(boundary ? "utterance boundary, streams are old" : "quiet");
      break;
    case IdleWatchdog::Action::EndSpeech:
      log_warn("ears", "watchdog: an utterance has been open for over {:.0f} s; ending it and resetting the voice detector", watchdog_.config().speaking_cap_s);
      wake_log("watchdog", "RECOVERED: an utterance was open for over {:.0f} s; ended it and reset the voice detector and keyword spotter", watchdog_.config().speaking_cap_s);
      refresh_streams("utterance open too long");
      break;
    case IdleWatchdog::Action::ResumeMic:
      log_warn("ears", "watchdog: the microphone was paused for over {:.0f} s while waiting for the wake word; resuming it", watchdog_.config().paused_max_s);
      wake_log("watchdog", "RECOVERED: the microphone was paused for over {:.0f} s while waiting for the wake word; resumed it", watchdog_.config().paused_max_s);
      d_.mic->resume();
      break;
    case IdleWatchdog::Action::FullReset:
      log_warn("ears", "watchdog: the microphone hears sound but nothing reached the voice detector for {:.0f} s; resetting everything as Stop/Start does",
               watchdog_.config().dead_window_s);
      wake_log("watchdog", "RECOVERED: sound on the microphone but nothing reached the voice detector for {:.0f} s; reset the detector, keyword spotter, mic lift and reopened the microphone",
               watchdog_.config().dead_window_s);
      refresh_streams("full reset");
      lift_.reset();
      d_.mic->request_reopen("the watchdog saw sound but no voice detection for a long time");
      break;
  }
}

bool Ears::sync_epoch() {
  {
    std::lock_guard lk(guard_);
    if (seen_epoch_ == epoch_) return false;
    seen_epoch_ = epoch_;
  }
  segmenter_.reset();
  kws_reset();  // the microphone was paused / resumed: whatever the spotter holds is from before
  return true;
}

}  // namespace max::ears
