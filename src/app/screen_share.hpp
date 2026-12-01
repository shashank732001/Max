// maxapp: the screen_share tool.  The Triton Screen Share bubble is hidden from screenshots and UI Automation, so Max talks to the app
// over its control pipe (\\.\pipe\TritonScreenShare, this user only): one text line in, one JSON line back.  If the pipe is not there the
// app is started with --background.  Everything (pipe name, waits, exe) is in ScreenShareOpts so the tests can use a fake pipe server.
#pragma once
#include <string>

#include "brain/tools.hpp"
#include "core/config.hpp"

namespace max::app {

struct ScreenShareOpts {
  std::wstring pipe = L"\\\\.\\pipe\\TritonScreenShare";
  std::wstring exe;           // TritonScreenShare.exe, started with --background when the pipe is missing (empty = never start it)
  int busy_ms = 6000;         // retry a busy pipe this long
  int denied_ms = 2000;       // an access-denied pipe (the app runs elevated) is retried this long, then reported as such
  int read_ms = 6000;         // wait this long for the reply line
  int total_ms = 20000;       // hard budget for one share (every wait below is cut to what is left)
  int start_wait_ms = 8000;   // after starting the exe, wait this long for the pipe
  int find_ms = 6000;         // wait for the paired TV to be discoverable (paired_nearby) after a cold start
  int find_warm_ms = 2500;    // the same when the app was already running
  int connect_ms = 8000;      // after share_*, wait this long for status connected:true
  int legacy_stable_ms = 4000;  // an app without the `connected` field: sharing this long without falling back to idle counts as "sent"
  int poll_ms = 400;
};

/// `[triton] screen_share_exe` (defaults here, not in config_defaults()); default: the dist build under %USERPROFILE%\playground\TritonBundle when it exists.
ScreenShareOpts screen_share_opts(const Json& cfg);
/// True when the control pipe exists (the app is running).  Does not consume the pipe's single instance.
bool screen_share_pipe_exists(const ScreenShareOpts& o);
/// One action (share_mirror, share_extend, stop, status, sound_on, sound_off, hide, unhide; "" = share_mirror) -> a short sentence for the owner.
brain::ToolResult run_screen_share(const ScreenShareOpts& o, const std::string& action);
void register_screen_share_tool(brain::SimpleToolRegistry& registry, ScreenShareOpts opts);

}  // namespace max::app
