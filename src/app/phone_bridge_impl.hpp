// maxapp: the app's side of the phone remote (docs/PHONE_PLAN.md): implements ask::PhoneBridge on top of MaxApp.
//
// An instruction from the phone is queued into MaxApp (post_remote_turn) and runs there as a normal turn once Max is idle, exactly as if
// the owner had said it after the wake word.  Its reply sentences are captured into PhoneTurnView::answer as they are produced.  While a
// phone turn runs, the risk gate's say / listen go to the phone instead of the speakers (gate_say / gate_listen): the decision logic is the
// gate's own, only the channel changes, and only an explicit Yes from the phone counts as the owner's yes.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "app/app.hpp"
#include "ask/phone_bridge.hpp"
#include "core/config.hpp"

namespace max::app {

class PhoneBridgeImpl final : public ask::PhoneBridge, public std::enable_shared_from_this<PhoneBridgeImpl> {
 public:
  struct Options {
    bool speak_on_pc = false;
    bool voice_on_phone = true;
    /// How long a risk-gate question waits for the phone's Yes / No (picking up a phone takes longer than answering aloud, which is why the
    /// gate's own 8 s per attempt is not used here).  No answer in this time is a No.  [phone] confirm_timeout_s.
    double confirm_timeout_s = 60.0;
    /// A phone request waits behind the conversation in progress (a voice turn, a watch announcement); after this long it is given up with
    /// a "Max is busy" answer instead of leaving the phone on "Thinking".  0 = wait for ever.  [phone] queue_timeout_s.
    double queue_timeout_s = 90.0;
    /// A phone turn that runs longer than this is cancelled (the app's own watchdog normally ends a hung model turn long before).  0 = off.
    double run_timeout_s = 600.0;
    /// Max's TTS into a RIFF/PCM16 WAV in memory (never played here); empty = no audio for the phone.
    std::function<std::optional<std::vector<uint8_t>>(const std::string& text)> synthesize;
    /// The command speech model on 16 kHz mono samples; must serialise itself with the ears' own decodes.  Empty = nothing heard.
    std::function<std::string(const std::vector<float>&)> transcribe;
  };
  static std::shared_ptr<PhoneBridgeImpl> create(MaxApp& app, Options opt);
  ~PhoneBridgeImpl() override { close(); }

  std::optional<std::string> submit(const std::string& text, const std::string& device_name, std::string& why) override;
  ask::PhoneTurnView poll(const std::string& id, uint64_t since_version, int wait_ms, uint64_t& version) override;
  bool confirm(const std::string& id, const std::string& confirm_id, bool yes) override;
  void cancel(const std::string& id) override;
  std::optional<std::vector<uint8_t>> answer_audio(const std::string& id) override;
  std::optional<std::vector<uint8_t>> speak(const std::string& text) override;
  std::string transcribe(const std::vector<float>& samples16k) override;

  /// Wake every waiter and refuse new work (shutdown); the running turn is cancelled.
  void close();

  // ---- the risk gate's channel (called on the gate's thread; use only while gate_active())
  /// A phone turn is running: the gate's questions go to the phone, not the speakers.
  bool gate_active() const { return gate_on_.load(); }
  /// What the gate would speak: the question becomes the confirm card; other lines (a refusal, "I left it") join the answer.
  void gate_say(const std::string& text);
  /// Waits up to `timeout_s` for the phone's Yes / No and returns "yes" / "no"; nullopt = no answer (the gate then asks once more, and
  /// after that treats it as No).  A stale or missing answer is never taken as a yes.
  std::optional<std::string> gate_listen(double timeout_s);

 private:
  struct Turn {
    ask::PhoneTurnView v;
    uint64_t version = 1;
    bool cancelled = false, done = false;
    bool answered = false, yes = false;  // the phone's answer to v.confirm_id, not yet taken by the gate
    std::string question;                // the gate's current question
    std::string timed_out_id;            // the confirm_id whose wait ran out: the gate's second attempt must not wait again
    bool audio_tried = false;
    std::optional<std::vector<uint8_t>> audio;
    std::chrono::steady_clock::time_point queued_at = std::chrono::steady_clock::now(), started_at{};
    std::string expired;  // set when the bridge gave the turn up (waited too long in the queue, ran too long): the error the phone shows
    bool cap_cancelled = false;
  };
  PhoneBridgeImpl(MaxApp& app, Options opt) : app_(app), opt_(std::move(opt)) {}
  std::shared_ptr<Turn> find_locked(const std::string& id) const;
  void bump_locked(Turn& t);
  void append_locked(Turn& t, const std::string& s);
  void clear_confirm_locked(Turn& t);
  /// Gives up on a turn that waited in the queue or ran for too long (see Options); no lock held while the app is told.
  void expire_if_due(const std::shared_ptr<Turn>& t);
  void started(const std::shared_ptr<Turn>& t);
  void replied(const std::shared_ptr<Turn>& t, const std::string& s);
  void finished(const std::shared_ptr<Turn>& t, bool failed);
  std::shared_ptr<Turn> running_locked() const { return active_ && !active_->done ? active_ : nullptr; }

  MaxApp& app_;
  Options opt_;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::shared_ptr<Turn>> turns_;  // the last few, newest last
  std::shared_ptr<Turn> active_;             // queued or running
  std::atomic<bool> gate_on_{false};
  bool closing_ = false;
  std::mutex synth_mu_;  // one synthesis at a time
};

}  // namespace max::app
