#include "gui/demo.hpp"

#include <chrono>
#include <thread>

#include "app/setup.hpp"
#include "gui/gui_logic.hpp"

namespace max::gui {

namespace {

using Clock = std::chrono::steady_clock;

struct Step {
  double at;  // seconds after the script starts
  const char* state;
  const char* detail;
};

// Timeline used for the screenshots (see scripts\gui_capture.ps1, which captures at these times).
constexpr Step kScript[] = {
    {4.5, "idle", ""},
    {5.0, "listening", "what's the weather like today"},
    {6.5, "thinking", ""},
    {8.0, "speaking", "It's sunny, around twenty-two degrees, with a light breeze this afternoon."},
    {11.0, "idle", ""},
    {15.0, "listening", "remind me to call mum at six"},
    {17.0, "thinking", ""},
    {18.5, "speaking", "Done. I'll remind you at six."},
    {21.0, "idle", ""},
    {22.0, "listening", "open my notes"},
    {23.0, "thinking", ""},
    {24.0, "speaking", "Your notes are open. There are three new items since Tuesday."},
    {28.0, "confirming", "Open Notepad and type the draft?"},
};

}  // namespace

int run_demo(const StateSink& on_state, app::Prompts& prompts, const std::atomic<bool>& stop) {
  const auto start = Clock::now();
  // Sleeps until `at` seconds after the start; false when the stop was requested first.
  auto wait_until = [&](double at) {
    for (;;) {
      if (stop.load()) return false;
      const double now = std::chrono::duration<double>(Clock::now() - start).count();
      if (now >= at) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  };

  try {
    if (!wait_until(0.3)) return 0;
    on_state("locked", "Waiting for your passphrase");
    if (!wait_until(1.5)) return 0;
    // One fake secret request through the real dialog.  The value is only a demo value; it is wiped at once.
    std::string fake = prompts.ask_secret("Passphrase: ");
    wipe_string(fake);
    if (!wait_until(3.5)) return 0;
    on_state("loading_models", "Loading speech models");
    for (const Step& s : kScript) {
      if (!wait_until(s.at)) return 0;
      if (s.at == 4.5) prompts.tell("Memory unlocked.");
      on_state(s.state, s.detail);
    }
    for (;;) {
      if (stop.load()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  } catch (const app::StartupAbort& e) {
    on_state("locked", "Could not unlock Max's memory");
    return e.code;
  }
  on_state("stopped", "Max stopped. Memory is locked.");
  return 0;
}

}  // namespace max::gui
