// maxapp: Max's orchestrator, a port of MaxApp in app.py: the wake -> think -> speak -> follow-up loop around fake-able
// components (ears, voice, brain, memory).  Threads: run() is the app thread; each turn runs the model on a producer thread
// (joined before the turn ends) while the app thread speaks the sentences it queues, preparing the next one's audio while
// the current one plays.  The risk gate's say / listen / chime come in from the brain's worker threads and are serialised
// with the app's own speech by `io_lock`; `dialog_lock` keeps model speech and gate prompts from ever interleaving
// (the gate holds it for its whole dialogue; barge-in is only armed under it).
#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "app/interfaces.hpp"
#include "audio/duck.hpp"
#include "app/local_intents.hpp"
#include "app/timing.hpp"
#include "core/config.hpp"

namespace max::app {

enum class State { Idle, Listening, Thinking, Speaking, Followup };
const char* state_text(State s);  // "idle", "listening", "thinking", "speaking", "follow-up"

/// The owner talked over Max: what they said (nullopt = nothing intelligible) and what Max had already said.
struct Interruption {
  std::optional<std::string> text;
  std::vector<std::string> spoken;
};

/// What a local intent's tool call came to: `allowed` = the risk gate let it through (false = denied, `text` says why), `ok` = the tool
/// succeeded.  The host runs the same authorizer and the same tool registry a model tool call goes through.
struct LocalToolResult {
  bool allowed = false;
  bool ok = false;
  std::string text;
};

/// A request that comes from somewhere other than the microphone (the phone remote).  It runs as a normal turn, as if the owner had said
/// it after the wake word: the same local commands and intents, the same brain, tools and risk gate, logged to memory like any turn.
struct RemoteTurn {
  std::string text;
  bool speak = false;                                // also speak the reply on this PC; false = captured only (and shown in the window)
  std::function<void()> on_start;                    // the turn begins (app thread)
  std::function<void(const std::string&)> on_reply;  // each reply sentence as it is produced (never progress lines)
  std::function<void(bool failed)> on_done;          // exactly once: the turn ended, failed, was cancelled or dropped at shutdown
};

struct AppOptions {
  bool text_mode = false;
  /// Runs a desktop tool for a local intent (tool name without the "mcp__max__" prefix) through the risk gate.  Empty = no computer
  /// control: local action intents are then left to the model (the time and date answers need no tool).
  std::function<LocalToolResult(const std::string& tool, const nlohmann::ordered_json& input)> local_tool;
  std::function<std::filesystem::path()> uploads_dir;  // the phone uploads folder ("open my uploads folder"); default <Pictures>\Max uploads
  std::function<LocalClock()> local_clock;         // default: the system clock
  std::function<void(const std::string&)> status;  // "[idle]" lines; default: stdout; set to a no-op for a GUI
  std::function<void(const std::string&)> notify;  // user-visible notes; default: stdout
  StateFn on_state;                                // observer; never allowed to break the app
  std::function<int()> today_ymd;                  // default: local date as yyyymmdd
  std::function<void()> gate_begin_turn;           // once per owner utterance (clears the gate's taint flag)
  std::function<void()> gate_clear_grants;         // at shutdown
  std::mutex* dialog_lock = nullptr;               // the gate adapter shares this lock; null = the app owns one
  std::shared_ptr<audio::IDucker> duck;            // other programs' audio goes down from the wake until the conversation ends; null = off
};

class MaxApp {
 public:
  MaxApp(Json cfg, std::shared_ptr<IEars> ears, std::shared_ptr<IVoice> voice, std::shared_ptr<IBrain> brain,
         std::shared_ptr<IMemory> memory, AppOptions options = {});
  ~MaxApp();
  MaxApp(const MaxApp&) = delete;
  MaxApp& operator=(const MaxApp&) = delete;

  /// Run until a spoken exit command or request_stop(); always shuts down cleanly.  Returns 0.
  int run();
  /// Any thread: shut down cleanly (unblocks the ears, the voice and the model turn; run() then returns).
  void request_stop();
  /// Any thread (the push-to-talk hotkey): listen now, no wake word.
  void request_listen();
  /// Any thread (the window after a resume from sleep): reopen the microphone.
  void reopen_microphone(const std::string& why);
  /// Any thread: queue `t` to run when Max is idle, like post_announcement (a conversation in progress finishes first).  One at a time:
  /// false and `why` when one is already queued or running, or Max is shutting down.
  bool post_remote_turn(RemoteTurn t, std::string& why);
  /// Any thread: like saying "stop" for the remote turn (queued: dropped; running: the voice and the model are interrupted).
  void cancel_remote_turn();
  /// Any thread: drop the remote turn only if it is still waiting in the queue (on_done(false) is called); false when it already started
  /// or none is queued.  The phone bridge uses it to give up on a request that waited too long behind a voice conversation.
  bool drop_queued_remote();
  bool remote_turn_running() const { return remote_running_.load(); }
  bool exit_requested() const { return exit_requested_.load(); }

  // One conversation: the name (and maybe the request) was heard; talk until the owner is done.
  // `synthetic` = the request is a watch's stored follow-up, not something the owner said: it goes straight to the model (no local
  // intent), the rest of the conversation (follow-up window, interruptions) is the normal one.
  void converse(const std::string& first_text, bool synthetic = false);

  /// Any thread (a watch ended): say `line`, then (when `then` is not empty) run `then` as a normal turn, no wake word needed.  If a
  /// conversation is going on, it runs right after it; otherwise at once (the ears are woken like the push-to-talk hotkey does).
  void post_announcement(const std::string& line, const std::string& then);
  /// Send `text` to the brain and speak the reply sentence by sentence.  An Interruption if the owner talked over Max.
  /// If the owner resumes talking (no wake word) before Max starts to answer or an action runs, the turn is cancelled like a
  /// speculative one and a new turn starts on the first part joined with what they added.
  std::optional<Interruption> turn(const std::string& text, const std::string& note = {});

  // ---- the gate's callbacks (any thread); `gate` = true reports "confirming" instead of "speaking"
  void say(const std::string& text, bool gate = false);
  std::optional<std::string> listen(double timeout_s, bool gate = false);
  /// Chime for the risk gate with the mic off; throws on failure so the gate can fall back.
  void play_chime(const std::string& kind);
  /// Held by the gate for its whole prompt/dialogue and by every model sentence; take it only via the gate adapter.
  std::mutex& dialog_lock() { return *dialog_; }
  bool dialog_locked();
  /// Any thread (the gate, after a confirmation nobody answered): end the model turn now; no more speech from it, and Max goes back to listening.
  void abandon_turn();

  State state() const;
  /// Test access: the timer of the last turn.
  std::shared_ptr<TurnTimer> last_timer() const;

 private:
  void emit(const std::string& state, const std::string& detail = {});
  void set_state(State s, bool announce = true);
  void startup();
  void shutdown();
  void cycle();
  void maybe_rollover(bool force);
  std::optional<std::string> answer_to_name();
  std::optional<std::string> listen_followup();
  /// The owner said only the name inside the follow-up window: wait a moment for the rest (the pause after "Max," may have closed the
  /// utterance); if nothing follows, the same short acknowledgement as for a call from idle.
  std::optional<std::string> after_bare_name();
  void local(const std::string& action);
  /// The line Max answers a local command with (and the effect of "exit").
  std::string local_reply(const std::string& action);
  bool stopping() const { return stop_.load() || remote_cancel_.load(); }
  /// A reply sentence: spoken as always, or (a remote turn) handed to its owner and spoken only when it asked for that.
  std::optional<Interruption> say_out(const std::string& sentence, const Prepared& prepared, bool filler = false);
  std::optional<RemoteTurn> take_remote();
  bool remote_pending();
  void run_remote_turn(RemoteTurn t);
  struct Announcement {
    std::string line, then;
  };
  std::optional<Announcement> take_announcement();
  bool announcement_pending();
  void run_announcement(const Announcement& a);
  /// A request that needs no model (the time, opening a well-known app, the volume ...): handled here, through the risk gate for
  /// actions.  False = not one (or the action failed): the model gets the request.  `outcome` = the owner talked over the reply.
  bool local_intent_turn(const std::string& text, std::optional<Interruption>& outcome);
  /// One attempt of turn(); `continuation` (when not null) receives what the owner added if the attempt was cancelled for it.
  std::optional<Interruption> turn_once(const std::string& text, const std::string& note, std::string* continuation);
  std::optional<Interruption> say_model(const std::string& sentence, const Prepared& prepared);
  std::optional<Interruption> speak_reply(const std::string& sentence, const Prepared& prepared);
  bool arm_barge_in();
  /// The owner talked over Max (speech or the pause between two sentences): stop, listen to them without the wake word.
  std::optional<Interruption> take_interruption();
  /// Between two sentences of a turn: has the owner started talking?  nullopt = no (or only noise, which Max ignores).
  std::optional<Interruption> barge_in_gap();
  void stop_barge_watch();
  void chime_if_enabled(const std::string& kind);
  void on_capture();
  void log_turn(const std::string& request, const std::vector<std::string>& spoken, bool failed);
  std::string ack();
  std::string progress_line();
  void begin_turn_timer();
  // ---- speculative turns (the owner paused briefly: think now, act only once the utterance is confirmed final)
  struct Run;
  std::unique_ptr<Run> start_run(const std::string& prompt, const std::string& key, bool confirmed);
  void set_early(bool on);
  void on_early(const std::string& text);
  void cancel_spec();
  /// Interrupt the producer until it is done; a model that ignores the interrupt for kill_after_s is killed (brain.kill()).  Never waits for ever.
  void stop_producer(Run& run, double kill_after_s);
  /// Every way out of a conversation ends here: the speculative turn is dropped, the state is Idle and the observer was told so
  /// (set_state alone says nothing when the state did not change, e.g. after a silent phone turn that showed "thinking").
  void settle_idle();
  void cancel_run(Run& run);  // deny held tools, interrupt the model, join its producer, release the hold; marks the prompt superseded
  std::string wait_for_wake_early();
  std::optional<std::string> listen_early(double timeout_s);
  std::string take_superseded();
  std::shared_ptr<TurnTimer> timer() const;
  Prepared prepare(const std::string& sentence);
  void discard_prefetch(Run& run);                                    // audio fetched ahead of a sentence that was dropped
  Prepared take_prefetch(Run& run, const std::string& sentence);      // the audio fetched ahead for `sentence`, if any

  Json cfg_, acfg_;
  std::shared_ptr<IEars> ears_;
  std::shared_ptr<IVoice> voice_;
  std::shared_ptr<IBrain> brain_;
  std::shared_ptr<IMemory> memory_;
  AppOptions opt_;

  mutable std::mutex state_mu_;
  State state_ = State::Idle;
  std::string last_emitted_ = "idle";  // the last state the observer was told (state_mu_)
  double kill_grace_s_ = 5;            // [app] turn_kill_grace_s: how long a cancelled model gets to stop before its session is killed
  double watchdog_s_ = 360;            // [app] turn_watchdog_s: a model turn that gives no sign of life for this long is killed (0 = off)
  std::atomic<bool> exit_requested_{false};
  std::atomic<bool> stop_{false};
  std::atomic<bool> shutdown_done_{false};
  std::mutex io_mu_;      // one speaker / listener at a time
  std::mutex dialog_own_;  // model speech vs gate dialogue (used unless AppOptions::dialog_lock is given)
  std::mutex* dialog_ = &dialog_own_;
  std::mutex turn_mu_;
  std::condition_variable turn_cv_;
  mutable std::mutex timer_mu_;
  std::shared_ptr<TurnTimer> timer_;

  int last_ymd_ = 0;
  bool text_mode_;
  double followup_s_;
  bool barge_in_;
  std::vector<std::string> names_;  // [wake] names: the spellings that call him on their own
  std::atomic<bool> barge_flag_{false};  // the monitor heard the owner (set on its thread, taken by the turn)
  bool in_turn_ = false;                 // app thread: inside turn(); the monitor then stays armed between sentences
  bool barge_armed_ = false;             // app thread: arm_barge_in() succeeded and was not stopped since
  bool chimes_;
  bool ack_active_ = false;
  double progress_after_s_;
  bool followup_turn_ = false;  // the request being handled came from the follow-up window
  std::string last_ack_, last_progress_;
  bool speculative_ = false;    // [app] early_think_ms > 0
  bool superseded_ = false;     // a speculative prompt was thrown away: the next prompt says so
  std::unique_ptr<Run> spec_;   // the speculative turn in flight (app thread only)
  double continue_grace_s_ = 0;  // [app] continue_grace_ms: tools stay held this long after the utterance closes; 0 = off
  std::atomic<bool> cont_flag_{false};  // the ears heard the owner start talking again (watch thread)
  std::atomic<bool> waiting_for_wake_{false};  // cycle() is parked in the wake wait (posts only wake it then)
  bool local_intents_ = true;    // [app] local_intents
  std::string local_context_;    // what local intents did since the model last ran (prefixed to its next prompt, then cleared)
  std::mutex ack_mu_;
  std::thread ack_thread_;
  std::mutex remote_mu_;
  std::optional<RemoteTurn> remote_queued_;  // waiting for the idle loop (remote_mu_)
  bool remote_busy_ = false;                 // queued or running (remote_mu_)
  RemoteTurn* remote_ = nullptr;             // app thread: the running one
  std::atomic<bool> remote_running_{false}, remote_cancel_{false};
  std::atomic<bool> silent_turn_{false};     // a remote turn that is not spoken: no audio is fetched for it
  bool last_turn_failed_ = false;            // app thread: how the last turn_once ended
  std::mutex ann_mu_;
  std::deque<Announcement> announcements_;  // watches that ended while Max was busy (guarded by ann_mu_)
};

}  // namespace max::app
