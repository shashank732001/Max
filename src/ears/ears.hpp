// maxears: Max's ears, a port of maxbot/ears.py on the maxaudio pieces: microphone -> VAD utterances -> Moonshine ->
// wake phrase -> command transcript, plus the barge-in monitor that listens while Max speaks.
// The blocking calls (wait_for_wake, listen, listen_interrupt) are meant for one worker thread; pause / resume / close /
// arm / disarm may be called from others.
#pragma once
#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "audio/clip.hpp"
#include "audio/segmenter.hpp"
#include "bargein/bargein.hpp"
#include "core/config.hpp"
#include "ears/idle_watchdog.hpp"
#include "ears/mic.hpp"
#include "ears/near_end.hpp"
#include "ears/speaker_veto.hpp"
#include "audio/lift.hpp"
#include "wake/kws.hpp"
#include "wake/kws_pending.hpp"
#include "wake/wake.hpp"

namespace max::ears {

/// Raised in a blocked wait_for_wake / listen when close() is called.
struct EarsClosed : std::runtime_error {
  using std::runtime_error::runtime_error;
};
/// The input ended (text mode: stdin closed); the app exits.
struct InputClosed : std::runtime_error {
  using std::runtime_error::runtime_error;
};

/// What the app needs from "ears" (Ears, the keyboard stand-in, and the app tests' fake).
class IEars {
 public:
  virtual ~IEars() = default;
  /// Block until "hey max"; return the rest of that utterance ("" if none).
  virtual std::string wait_for_wake() = 0;
  /// Wait up to timeout_s for speech to start; its transcript, or nullopt.
  virtual std::optional<std::string> listen(double timeout_s) = 0;
  /// The answer to a question Max just asked (a gate confirmation).  Same as listen() for a microphone; the keyboard reader
  /// ignores lines that were typed or piped before the question, so they stay for the next request instead of being eaten.
  virtual std::optional<std::string> listen_reply(double timeout_s) { return listen(timeout_s); }
  /// Monotonic marks (speech_end, closed, wake, command) of the last capture; cleared by the call.
  virtual std::map<std::string, double> pop_timing() = 0;
  /// Stop hearing (Max is speaking, or a gate prompt is on): discard buffered and incoming audio.
  virtual void pause() = 0;
  virtual void resume() = 0;
  virtual void close() = 0;
  /// Called (listening thread) the moment an utterance closes, before it is transcribed.
  virtual void set_on_capture(std::function<void()> fn) = 0;
  /// Speculative thinking: while wait_for_wake / listen run, a pause shorter than the end-of-utterance silence calls `fn`
  /// (listening thread) with the transcript so far (after the wake phrase; never a sentence that ends mid-phrase).  The call
  /// returns normally with the final text later.  Empty `fn` = off; default: never called.
  virtual void set_on_early(std::function<void(const std::string&)> fn) { (void)fn; }
  /// Adaptive end of utterance: after an early pause, a transcript that looks finished closes the utterance sooner
  /// ([wake] complete_silence_ms instead of silence_ms).  `fn(text)` returning true vetoes that for a request that acts at once
  /// (a local action, a stop word): it then waits the normal time.  Default: no veto.
  virtual void set_early_veto(std::function<bool(const std::string&)> fn) { (void)fn; }
  /// Keep the mic open while Max speaks; `on_trigger` runs (monitor thread) when the owner talks over him.
  /// False (mic stays paused) if barge-in is off, unsupported or has disabled itself.
  virtual bool arm_barge_in(bargein::EchoReference* reference, std::function<void()> on_trigger) = 0;
  /// Stop monitoring after Max finished speaking.  True if the owner interrupted (a capture is then pending).
  virtual bool disarm_barge_in() = 0;
  /// After a trigger: finish capturing what the owner is saying (pre-roll included) and transcribe it.
  virtual std::optional<std::string> listen_interrupt(double timeout_s = 6.0) = 0;
  /// True when the owner has talked over Max since arming and the capture has not been taken yet (the monitor stays armed
  /// across a turn, so this can become true while Max is between two sentences).
  virtual bool barge_in_pending() { return false; }
  /// Continuation watch: the utterance that wait_for_wake / listen just returned may not be the whole sentence (a long pause in
  /// the middle closed it).  From now until end_continuation() (or pause / resume / arm_barge_in / the next listen) the microphone
  /// keeps being read; `on_speech` runs (watch thread) when the owner starts talking again, no wake word needed.  False = not
  /// supported (the keyboard reader): the caller then pauses the ears as before.
  virtual bool watch_continuation(std::function<void()> on_speech) { (void)on_speech; return false; }
  /// True while the owner is talking (or the transcript of what they said is not taken yet) since watch_continuation().
  virtual bool continuation_speaking() { return false; }
  /// Wait up to timeout_s for the speech heard since the watch started to close and be transcribed.  The text, or nullopt when
  /// there was none, only a noise, or the transcript was empty (the watch then goes on).  A returned text ends the watch.
  virtual std::optional<std::string> take_continuation(double timeout_s) { (void)timeout_s; return std::nullopt; }
  /// Stop watching (any thread).  Whatever was heard is discarded.
  virtual void end_continuation() {}
  /// Any thread (the push-to-talk hotkey): the owner wants Max to listen now.  If Max is waiting for the wake word, wait_for_wake returns
  /// "" at once (as if he had been called by name alone); otherwise nothing happens.  Default: not supported.
  virtual void request_listen() {}
  /// Any thread: forget a request_listen() nobody has taken yet (it would wake the next wait for nothing).
  virtual void clear_listen_request() {}
  /// Any thread (the window: the PC woke from sleep): close and open the microphone again.  Default: nothing to reopen.
  virtual void reopen_capture(const std::string& why) { (void)why; }
};

class ITranscriber {
 public:
  virtual ~ITranscriber() = default;
  /// 16 kHz mono float.
  virtual std::string transcribe(const float* samples, size_t n) = 0;
};

struct BargeVad {
  std::function<float(const float*)> vad;
  std::function<void()> reset;
};

struct EarsDeps {
  std::shared_ptr<MicStream> mic;
  audio::Segmenter::VadFn vad;           // the listening VAD (stateful)
  audio::Segmenter::ResetFn vad_reset;
  std::shared_ptr<ITranscriber> wake_stt;     // wake check
  std::shared_ptr<ITranscriber> command_stt;  // commands (the same object when one model does both)
  std::function<BargeVad()> make_barge_vad;   // a second VAD instance for the barge-in detector (lazy)
  std::function<void()> preload;              // load the models now (stt.preload); may be empty
  std::optional<bool> single_pass;            // default: wake_stt == command_stt
  std::shared_ptr<wake::IKeywordSpotter> kws;  // acoustic wake-word spotter ([wake] kws); null = transcript matching only
};

/// Defaults of ears.py.
inline constexpr double kShortWakeOnlyS = 2.1;
inline constexpr double kMediaChunkS = 4.0;     // [wake] media_chunk_s: 0 = never cut idle utterances
inline constexpr double kMediaCarryMs = 1000.0; // [wake] media_carry_ms
inline constexpr double kMediaLoudDb = -45.0;   // [audio] media_loud_db: loopback RMS above this = something is playing
inline constexpr double kAckMuteS = 0.15;      // [audio] ack_mute_ms: mic mute after an utterance closed (the tick plays); was 350 ms
inline constexpr double kAckMuteShortS = 0.10;  // [audio] ack_mute_short_ms: after an adaptive early cut; was 200 ms
inline constexpr size_t kWakeBacklogFrames = 40;  // marginal idle bursts are not decoded while more than this much audio (1.3 s) waits
inline constexpr double kDanglingWaitS = 1.5;
inline constexpr int kDanglingMaxExtensions = 2;
inline constexpr double kEarlyThinkMs = 250.0;  // [app] early_think_ms default: pause after which the app may start thinking early
inline constexpr double kReplySilenceMs = 300.0;  // a short answer to a question Max asked closes after this much silence (the normal one is [wake] silence_ms)
inline constexpr size_t kReplyMaxWords = 6;        // "yes", "yeah go ahead Max" ...: longer than this is a sentence, not an answer, and waits the normal time
inline constexpr double kReplyOvertimeS = 6.0;     // listen_reply gives up this long after its timeout even if the microphone never goes quiet

class Ears final : public IEars {
 public:
  Ears(const Json& cfg, EarsDeps deps);
  ~Ears() override;
  Ears(const Ears&) = delete;
  Ears& operator=(const Ears&) = delete;

  std::string wait_for_wake() override;
  void request_listen() override { listen_requested_ = true; }
  void clear_listen_request() override { listen_requested_ = false; }
  void reopen_capture(const std::string& why) override;
  std::optional<std::string> listen(double timeout_s = 8.0) override;
  /// The answer to a question Max just asked: a short answer (a yes, a no, a word or two) closes after kReplySilenceMs of silence instead
  /// of the normal closing silence, reusing the pause decode as its transcript, and no "I heard you" mute follows it (the next thing
  /// Max does is act).  It never waits longer than the timeout plus kReplyOvertimeS, even over continuous noise.
  std::optional<std::string> listen_reply(double timeout_s) override;
  std::map<std::string, double> pop_timing() override;
  void pause() override;
  void resume() override;
  void close() override;
  void set_on_capture(std::function<void()> fn) override;
  void set_on_early(std::function<void(const std::string&)> fn) override;
  void set_early_veto(std::function<bool(const std::string&)> fn) override;
  bool arm_barge_in(bargein::EchoReference* reference, std::function<void()> on_trigger) override;
  bool disarm_barge_in() override;
  std::optional<std::string> listen_interrupt(double timeout_s = 6.0) override;
  bool barge_in_pending() override { return barge_fired_.load(); }
  bool watch_continuation(std::function<void()> on_speech) override;
  bool continuation_speaking() override;
  std::optional<std::string> take_continuation(double timeout_s) override;
  void end_continuation() override;

  bool barge_in_available() const;
  /// 16 kHz mono float -> text with the command model, for the phone remote (the recognizer serialises it with the ears' own decodes).
  std::string transcribe_external(const std::vector<float>& samples) {
    return d_.command_stt && !samples.empty() ? d_.command_stt->transcribe(samples.data(), samples.size()) : std::string();
  }
  /// Test access.
  const bargein::BargeInDetector* detector() const { return barge_.get(); }
  int empty_triggers() const { return barge_empty_; }

 private:
  using Audio = std::vector<float>;
  std::optional<Audio> next_utterance(std::optional<double> timeout_s);
  bool sync_epoch();
  std::optional<std::string> listen_impl(double timeout_s, bool reply);
  void note_capture(bool ack = true);
  void fire_capture();  // the "I heard you" tick and the mic mute that goes with it
  void report_discards();
  void log_wake_heard(const audio::UtteranceStats& st, const audio::WakeClip& clip, const std::string& text, const wake::WakeMatch& m,
                      const char* verdict, const std::string& kws);
  /// Condition the wake-pass audio (short idle clips) and transcribe it; `clip` receives what was decoded.
  std::string transcribe_wake(const Audio& audio, const audio::UtteranceStats& st, audio::WakeClip& clip);
  void maybe_early();
  /// The speaker-voice veto (ears/speaker_veto.hpp): true when the utterance `mic` (ending at `end_ts`, monotonic) is what the speakers played.
  /// Logs every decision made while the speakers were playing.  `where` names the veto point for the log.
  bool speaker_vetoed(const Audio& mic, double end_ts, bool wake_point, const std::string& mic_text, const char* where);
  void update_media_mode();
  /// The idle watchdog (see ears/idle_watchdog.hpp): called for every frame while waiting for the wake word, and at each utterance boundary.
  void idle_tick(bool boundary);
  void idle_account(const Frame& frame);
  void refresh_streams(const char* why);
  void emit_level(double now);
  void track_owner_level();
  std::string command_remainder(const Audio& audio, const std::string& wake_remainder, int wake_words, bool trailing);
  Audio extend_dangling(Audio audio, std::string& text);
  wake::WakeMatch extend_wake(Audio audio, wake::WakeMatch match);
  void note_interrupt_result(bool real);
  void end_barge(bool discard);
  void join_barge_thread();
  void monitor_loop(std::function<void()> on_trigger);
  std::optional<Audio> seed_segmenter(const std::vector<std::vector<float>>& frames);
  std::string transcribe(ITranscriber& t, const Audio& a) { return t.transcribe(a.data(), a.size()); }
  /// The transcript of the utterance that just closed: the early pause's decode when nothing but silence came after it, else a decode.
  std::string transcribe_final(ITranscriber& t, const Audio& a);

  Json cfg_;
  EarsDeps d_;
  audio::SegmenterConfig segcfg_;
  audio::Segmenter segmenter_;
  wake::WakeMatcher matcher_;
  wake::KwsPolicy kws_policy_;
  // Spotter hits that no voice-detector utterance covered (a quiet call the idle detector never opened on): polled while idle, and after ~0.7 s
  // judged on a ~2 s clip around the hit ([wake] kws_standalone).  synth_ holds that clip while wait_for_wake judges it.
  wake::KwsPending kp_;
  bool kws_standalone_ = true;
  std::optional<wake::KwsPending::Clip> synth_;
  void kws_reset();
  audio::UtteranceStats synth_stats(const wake::KwsPending::Clip& c) const;
  bool single_pass_;
  double dangling_wait_s_;
  std::atomic<bool> closed_{false};
  std::mutex guard_;
  int epoch_ = 0, seen_epoch_ = 0;
  std::mutex timing_mu_;
  std::map<std::string, double> timing_;
  std::function<void()> on_capture_;
  std::mutex early_mu_;
  std::function<void(const std::string&)> on_early_;
  std::function<bool(const std::string&)> early_veto_;  // under early_mu_
  audio::ClipConfig clip_cfg_;
  audio::QuietLift lift_;  // a quiet microphone is lifted before the spotter and the voice detector see it ([audio] mic_lift)
  // Loud media (the loopback is above media_on_db_): while waiting for the wake phrase the voice detector would stay open for ever on the
  // video's voice and hand the wake check one 20 s blob (late, and Moonshine returns nothing for it), so an open utterance is cut every
  // media_chunk_s_ seconds with media_carry_ms_ of overlap ([wake] media_chunk_s, media_carry_ms; [audio] media_loud_db).
  double media_chunk_s_ = kMediaChunkS, media_carry_ms_ = kMediaCarryMs, media_on_db_ = kMediaLoudDb, media_quiet_since_ = 0;
  bool media_mode_ = false, chunk_applied_ = false;
  IdleWatchdog watchdog_;
  SpeakerVetoConfig veto_cfg_;
  double frame_ts_ = 0, utt_end_ts_ = 0;  // the end time of the last microphone frame read, and of the utterance next_utterance returned (listening thread only)
  double lvl_start_ = 0, lvl_sq_ = 0, lvl_peak_ = 0;  // the idle level line (listening thread only)
  size_t lvl_frames_ = 0, lvl_voice_ = 0, refreshes_ = 0;
  bool idle_had_utterance_ = false;
  double ack_mute_s_ = kAckMuteS, ack_mute_short_s_ = kAckMuteShortS;
  // diagnostics (listening thread only)
  uint64_t seen_discards_ = 0, suppressed_lines_ = 0;
  double last_discard_log_ = 0, last_unopened_check_ = 0, win_start_ = 0, win_decode_s_ = 0, last_near_miss_ = 0;
  double last_near_miss_score_ = 0, repeat_media_min_score_ = wake::kDefaultRepeatMediaMinScore;  // [wake] repeat_media_min_score
  bool last_near_miss_kws_ = false;
  std::atomic<bool> listen_requested_{false};
  size_t win_decodes_ = 0;
  double complete_silence_ms_ = 300.0;                   // [wake] complete_silence_ms; 0 = off
  ITranscriber* early_stt_ = nullptr;                    // the decode of the early pause (listening thread only)
  std::string early_raw_;
  bool adaptive_cut_ = false;                            // the open utterance was told to close early
  bool reply_mode_ = false;                              // inside listen_reply (listening thread only)
  int early_mode_ = 0;  // 0 off, 1 waiting for the wake phrase, 2 listening for a command (listening thread only)
  // barge-in
  bargein::BargeInConfig barge_cfg_;
  std::unique_ptr<bargein::BargeInDetector> barge_;
  BargeVad barge_vad_;
  std::thread barge_thread_;
  std::mutex join_mu_;  // close() runs from the app thread and from request_stop() at once: only one may join the monitor thread
  std::atomic<bool> barge_stop_{false};
  std::atomic<bool> barge_fired_{false};
  std::atomic<bool> barge_running_{false};  // the monitor thread is watching the microphone
  NearEndConfig near_cfg_;
  std::unique_ptr<NearEndDetector> near_;  // echo-cancelled detector (used when the frames come from the canceller)
  bool fired_cancelled_ = false;
  std::mutex seed_mu_;
  std::vector<std::vector<float>> barge_seed_;
  bool have_seed_ = false;
  std::atomic<bool> barge_off_;
  int barge_empty_ = 0;
  std::optional<double> owner_db_;
  // continuation watch (see IEars::watch_continuation)
  enum class Cont { None, Speaking, Ready };
  void continuation_loop(std::function<void()> on_speech);
  std::thread cont_thread_;
  std::atomic<bool> cont_stop_{false};
  std::mutex cont_mu_;
  std::condition_variable cont_cv_;
  Cont cont_state_ = Cont::None;
  std::string cont_text_;
};

}  // namespace max::ears
