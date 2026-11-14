// maxbrain: a hold on tool execution, used while a turn is speculative (the owner may still be talking).
//
// While Held, every tool request the CLI sends (PreToolUse hook, can_use_tool, MCP tools/call) waits before it reaches the
// risk gate or any tool: nothing runs, nothing is asked aloud.  release() lets the waiting requests go on to the normal
// risk gate, unchanged; deny() answers them all "denied" (the turn is being thrown away).
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace max::brain {

class ToolHold {
 public:
  enum class Mode { Open, Held, Denied };

  void hold() { set(Mode::Held); }
  void release() { set(Mode::Open); }
  void deny() { set(Mode::Denied); }
  Mode mode() const {
    std::lock_guard lk(mu_);
    return mode_;
  }
  /// Blocks while Held.  True = the request may go on (Open); false = it must be denied (Denied, or `abort` is set).
  bool wait_allowed(const std::atomic<bool>& abort) {
    std::unique_lock lk(mu_);
    while (mode_ == Mode::Held && !abort.load()) cv_.wait_for(lk, std::chrono::milliseconds(100));
    const bool ok = mode_ == Mode::Open && !abort.load();
    if (ok) passed_.fetch_add(1);
    return ok;
  }
  /// Tool requests that were let through since construction (the app compares it with its own baseline).
  int passed() const { return passed_.load(); }

 private:
  void set(Mode m) {
    {
      std::lock_guard lk(mu_);
      mode_ = m;
    }
    cv_.notify_all();
  }
  mutable std::mutex mu_;
  std::condition_variable cv_;
  Mode mode_ = Mode::Open;
  std::atomic<int> passed_{0};
};

}  // namespace max::brain
