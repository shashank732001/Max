// maxapp: the seams of the orchestrator.  MaxApp works against these so that the state machine can be tested with fakes
// (no audio, no models, no Claude).  The real implementations are thin adapters in adapters.hpp.
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "bargein/bargein.hpp"
#include "brain/brain.hpp"
#include "ears/ears.hpp"
#include "memory/memory.hpp"

namespace max::app {

using ears::IEars;

/// Opaque handle returned by IVoice::prepare (audio being fetched while an earlier sentence plays).
using Prepared = std::shared_ptr<void>;

class IVoice {
 public:
  virtual ~IVoice() = default;
  /// Speak (blocks until done, stopped or failed).
  virtual void say(const std::string& text, Prepared prepared = nullptr) = 0;
  /// Start fetching `text` while another sentence plays (null = nothing to prefetch).
  virtual Prepared prepare(const std::string&) { return nullptr; }
  /// Abandon a prepared fetch that will not be played (cancels the network request).
  virtual void discard(const Prepared&) {}
  /// Cut playback at once (any thread).
  virtual void stop() = 0;
  /// Short tone; throws std::invalid_argument for an unknown kind.
  virtual void chime(const std::string& kind) = 0;
  /// Everything sent to the speakers, for barge-in (null = none).
  virtual bargein::EchoReference* reference() { return nullptr; }
  virtual void set_on_first_audio(std::function<void()>) {}
  virtual void warm_up() {}
  virtual void close() {}
};

class IBrain {
 public:
  virtual ~IBrain() = default;
  virtual void start() = 0;
  /// Sentences are delivered to `on_sentence` on the calling thread as they stream in.
  virtual brain::TurnResult ask(const std::string& text, const brain::SentenceCallback& on_sentence) = 0;
  virtual void interrupt() = 0;
  virtual void close() = 0;
  /// A turn that does not answer to interrupt(): end it for good (the CLI is killed; ask() returns with a failure and is not retried).
  /// The next ask() starts a fresh session.  Any thread.
  virtual void kill() { close(); }
  /// Speculative turns: while held, tool requests wait before the risk gate (nothing runs, nothing is asked aloud);
  /// release lets them go on to the normal gate; deny answers them "denied" (the turn is being thrown away).
  virtual void hold_tools() {}
  virtual void release_tools() {}
  virtual void deny_held_tools() {}
  /// Counter of tool requests that went on to the risk gate (compare two readings: did anything run since?).
  virtual int tool_requests() { return 0; }
  /// Sentences that are complete in the stream but not yet known to be part of the final answer (a tool call may still follow
  /// in their message): `sentence` for each, `cancel` when they are dropped.  Only for fetching audio early; never speak from it.
  /// Both empty = off.
  virtual void set_provisional(std::function<void(const std::string&)>, std::function<void()>) {}
};

/// The slice of Memory the app uses.
class IMemory {
 public:
  virtual ~IMemory() = default;
  virtual void log(const std::string& line) = 0;
  virtual void rollover() = 0;
  virtual void lock() = 0;
  /// Called after every turn with what the owner said: keep personal facts the model did not save itself.
  virtual void learn(const std::string&) {}
};

/// How the app talks to whoever starts it (console by default, a window for a GUI).
class Prompts {
 public:
  virtual ~Prompts() = default;
  virtual std::string ask_secret(const std::string& prompt) = 0;   // hidden input
  virtual std::string ask_visible(const std::string& prompt) = 0;
  virtual void tell(const std::string& line) = 0;
};

/// State names exactly as the Python app emits them to on_state(state, detail):
/// starting, locked, loading_models, idle, listening, thinking, speaking, confirming, error, stopped.
using StateFn = std::function<void(const std::string& state, const std::string& detail)>;

}  // namespace max::app
