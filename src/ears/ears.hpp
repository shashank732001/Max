// maxears: Max's ears, a port of maxbot/ears.py on the maxaudio pieces: microphone -> VAD utterances -> Moonshine ->
// wake phrase -> command transcript, plus the barge-in monitor that listens while Max speaks.
// The blocking calls (wait_for_wake, listen, listen_interrupt) are meant for one worker thread; pause / resume / close /
// arm / disarm may be called from others.
#pragma once
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "audio/segmenter.hpp"
#include "bargein/bargein.hpp"
#include "core/config.hpp"
#include "ears/mic.hpp"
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
  /// Monotonic marks (speech_end, closed, wake, command) of the last capture; cleared by the call.
  virtual std::map<std::string, double> pop_timing() = 0;
  /// Stop hearing (Max is speaking, or a gate prompt is on): discard buffered and incoming audio.
  virtual void pause() = 0;
  virtual void resume() = 0;
  virtual void close() = 0;
  /// Called (listening thread) the moment an utterance closes, before it is transcribed.
  virtual void set_on_capture(std::function<void()> fn) = 0;
  /// Keep the mic open while Max speaks; `on_trigger` runs (monitor thread) when the owner talks over him.
  /// False (mic stays paused) if barge-in is off, unsupported or has disabled itself.
  virtual bool arm_barge_in(bargein::EchoReference* reference, std::function<void()> on_trigger) = 0;
  /// Stop monitoring after Max finished speaking.  True if the owner interrupted (a capture is then pending).
  virtual bool disarm_barge_in() = 0;
  /// After a trigger: finish capturing what the owner is saying (pre-roll included) and transcribe it.
  virtual std::optional<std::string> listen_interrupt(double timeout_s = 6.0) = 0;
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
};

/// Defaults of ears.py.
inline constexpr double kShortWakeOnlyS = 2.1;
inline constexpr double kAckMuteS = 0.35;
inline constexpr double kDanglingWaitS = 1.5;
inline constexpr int kDanglingMaxExtensions = 2;

class Ears final : public IEars {
 public:
  Ears(const Json& cfg, EarsDeps deps);
  ~Ears() override;
  Ears(const Ears&) = delete;
  Ears& operator=(const Ears&) = delete;

  std::string wait_for_wake() override;
  std::optional<std::string> listen(double timeout_s = 8.0) override;
  std::map<std::string, double> pop_timing() override;
  void pause() override;
  void resume() override;
  void close() override;
  void set_on_capture(std::function<void()> fn) override;
  bool arm_barge_in(bargein::EchoReference* reference, std::function<void()> on_trigger) override;
  bool disarm_barge_in() override;
  std::optional<std::string> listen_interrupt(double timeout_s = 6.0) override;

  bool barge_in_available() const;
  /// Test access.
  const bargein::BargeInDetector* detector() const { return barge_.get(); }
  int empty_triggers() const { return barge_empty_; }

 private:
  using Audio = std::vector<float>;
  std::optional<Audio> next_utterance(std::optional<double> timeout_s);
  bool sync_epoch();
  void note_capture();
  void track_owner_level();
  std::string command_remainder(const Audio& audio, const std::string& wake_remainder, int wake_words, bool trailing);
  Audio extend_dangling(Audio audio, std::string& text);
  wake::WakeMatch extend_wake(Audio audio, wake::WakeMatch match);
  void note_interrupt_result(bool real);
  void end_barge(bool discard);
  void monitor_loop(std::function<void()> on_trigger);
  std::optional<Audio> seed_segmenter(const std::vector<std::vector<float>>& frames);
  std::string transcribe(ITranscriber& t, const Audio& a) { return t.transcribe(a.data(), a.size()); }

  Json cfg_;
  EarsDeps d_;
  audio::Segmenter segmenter_;
  wake::WakeMatcher matcher_;
  bool single_pass_;
  double dangling_wait_s_;
  std::atomic<bool> closed_{false};
  std::mutex guard_;
  int epoch_ = 0, seen_epoch_ = 0;
  std::mutex timing_mu_;
  std::map<std::string, double> timing_;
  std::function<void()> on_capture_;
  // barge-in
  bargein::BargeInConfig barge_cfg_;
  std::unique_ptr<bargein::BargeInDetector> barge_;
  BargeVad barge_vad_;
  std::thread barge_thread_;
  std::atomic<bool> barge_stop_{false};
  std::atomic<bool> barge_fired_{false};
  std::mutex seed_mu_;
  std::vector<std::vector<float>> barge_seed_;
  bool have_seed_ = false;
  std::atomic<bool> barge_off_;
  int barge_empty_ = 0;
  std::optional<double> owner_db_;
};

}  // namespace max::ears
