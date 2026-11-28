// maxapp: "watch mode".  Max keeps an eye on a window (a Claude session, a build in a terminal ...) and, when it is done, hands the
// owner's stored follow-up to the app loop as a synthetic turn, so nobody has to wake him again.
//
//  * Watching is local and cheap: no model call while waiting.  A poll thread looks at the window every ~2 s with UI Automation
//    (WatchLook) and a small state machine per watch decides.  Everything the clock, the windows and the look need is injected, so
//    the unit tests drive tick() with fakes.
//  * "Finished" for the Claude desktop app and for Claude Code in a console / terminal is a busy marker on screen that goes away
//    (see busy_marker); any other window falls back to "its text stopped changing for a while after it had changed".
//  * Security: the follow-up that is run is ONLY the instruction stored when the watch was registered.  Text read from the watched
//    window is used for matching and never leaves this class.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "brain/tools.hpp"
#include "desktop/desktop.hpp"
#include "desktop/ui_automation.hpp"

namespace max::app {

/// What one look at a window gave.  `readable` = UI Automation returned something (false: minimised/hung/no tree).
struct WatchLook {
  bool readable = false;
  bool busy = false;  // an "I am working" marker is on screen (a Stop / "esc to interrupt" / "Claude is responding" ...)
  std::string text;   // all visible text (names and values, terminal screen), for text_appears / text_gone and change detection
};

enum class WatchUntil { Finished, TextAppears, TextGone };

struct WatchSpec {
  std::string window;  // title / program substring the owner meant ("Claude")
  WatchUntil until = WatchUntil::Finished;
  std::string text;    // for TextAppears / TextGone
  std::string then;    // the owner's follow-up in his own words; empty = just tell him
  std::string announce;  // the short line spoken when it acts
  int timeout_min = 120;
};

/// What the app loop gets when a watch ends: say `line`, then (when `then` is not empty) run `then` as a normal turn.
struct WatchFire {
  int id = 0;
  std::string line;
  std::string then;
};

struct WatchDeps {
  std::function<std::vector<desktop::Win>()> windows;
  std::function<bool(int64_t hwnd)> alive;                   // the window still exists (also when it is on another virtual desktop)
  std::function<bool(int64_t hwnd)> is_own;                  // Max's own window: never watched
  std::function<WatchLook(const desktop::Win&)> look;
  std::function<int64_t()> now_ms;                           // monotonic
  std::function<void(const WatchFire&)> on_fire;             // any thread
  int poll_ms = 2000;
  int settle_busy_ms = 3000;   // marker gone this long = finished (a marker can flicker between steps)
  int settle_text_ms = 8000;   // no marker known: text unchanged this long = finished
  int grace_ms = 20000;        // never busy and never changed: it already looked idle
  int closed_ticks = 2;        // window missing this many looks in a row = closed
  int unreadable_ms = 60000;   // unreadable this long = give up
  size_t max_watches = 5;
};

class WatchManager {
 public:
  explicit WatchManager(WatchDeps deps);
  ~WatchManager();
  WatchManager(const WatchManager&) = delete;
  WatchManager& operator=(const WatchManager&) = delete;

  /// Register a watch; returns the text for the model (success or why not).  `ok` tells which.
  std::string add(const WatchSpec& spec, bool& ok);
  std::string list();
  /// "all" or an id.
  std::string cancel(const std::string& which);
  size_t count();

  /// One look at every watch (the poll thread calls it; tests call it directly).
  void tick();
  /// Start / stop the poll thread (start is called by the first add when `auto_poll`).
  void start();
  void stop();

 private:
  struct Watch;
  void loop();
  std::vector<WatchFire> step(int64_t now);

  WatchDeps d_;
  std::mutex mu_;
  std::vector<std::unique_ptr<Watch>> watches_;
  int next_id_ = 1;
  std::mutex run_mu_;
  std::condition_variable run_cv_;
  bool stop_ = false;
  std::thread thread_;
};

/// The real look at a window: UI Automation tree (busy markers outside the sidebar, all names and values) plus the terminal text
/// of a console / Windows Terminal.  `be` and `ui` are the desktop backends.
std::function<WatchLook(const desktop::Win&)> make_win32_watch_look(std::shared_ptr<desktop::UiBackend> ui);

/// The pure part of the look (tested with fakes): `terminal` is the window's Text-pattern text ("" if none).
WatchLook look_from_snapshot(const desktop::UiSnapshot& snap, const std::string& terminal);

/// The marker phrases that mean "busy" (lower case).  Exposed for tests and the docs.
const std::vector<std::string>& busy_phrases();

/// The manager with the real windows, UI Automation and clock; `on_fire` is called on the poll thread.
std::shared_ptr<WatchManager> make_win32_watch_manager(std::function<void(const WatchFire&)> on_fire);

/// watch_until / watch_list / watch_cancel.
void register_watch_tools(brain::SimpleToolRegistry& registry, std::shared_ptr<WatchManager> manager);

}  // namespace max::app
