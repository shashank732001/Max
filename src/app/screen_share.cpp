#include "app/screen_share.hpp"

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <optional>

#include "brain/brain.hpp"
#include "core/util.hpp"

namespace max::app {

using nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {

int ms_left(Clock::time_point deadline) {
  return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count());
}

// Finish an overlapped call within `ms`; false on error or timeout (the call is cancelled).
bool finish(HANDLE h, OVERLAPPED& ov, BOOL started, int ms, DWORD& n) {
  if (!started && GetLastError() != ERROR_IO_PENDING) return false;
  if (WaitForSingleObject(ov.hEvent, static_cast<DWORD>(ms > 0 ? ms : 0)) != WAIT_OBJECT_0) {
    CancelIoEx(h, &ov);
    GetOverlappedResult(h, &ov, &n, TRUE);
    return false;
  }
  return GetOverlappedResult(h, &ov, &n, FALSE) || GetLastError() == ERROR_MORE_DATA;
}

// One line -> one JSON reply.  nullopt = no pipe (app not running).  A busy pipe that stays busy, or no usable reply, is {"ok":false,"error":"busy"}.
std::optional<json> pipe_send(const ScreenShareOpts& o, const std::string& line) {
  const json busy = {{"ok", false}, {"error", "busy"}};
  const auto busy_until = Clock::now() + std::chrono::milliseconds(o.busy_ms);
  HANDLE h = INVALID_HANDLE_VALUE;
  for (;;) {
    h = CreateFileW(o.pipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (h != INVALID_HANDLE_VALUE) break;
    const DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND) return std::nullopt;
    if (e != ERROR_PIPE_BUSY && e != ERROR_ACCESS_DENIED) return busy;
    if (ms_left(busy_until) <= 0) return busy;
    WaitNamedPipeW(o.pipe.c_str(), 100);
    Sleep(50);
  }
  OVERLAPPED ov{};
  ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  std::string text;
  const std::string out = line + "\n";
  DWORD n = 0;
  bool ok = ov.hEvent && finish(h, ov, WriteFile(h, out.data(), static_cast<DWORD>(out.size()), nullptr, &ov), o.read_ms, n);
  const auto read_until = Clock::now() + std::chrono::milliseconds(o.read_ms);
  while (ok && text.find('\n') == std::string::npos) {
    char buf[1024];
    ResetEvent(ov.hEvent);
    n = 0;
    if (!finish(h, ov, ReadFile(h, buf, sizeof buf, nullptr, &ov), ms_left(read_until), n) || n == 0) break;
    text.append(buf, n);
  }
  if (ov.hEvent) CloseHandle(ov.hEvent);
  CloseHandle(h);
  json r = json::parse(text, nullptr, false);
  return r.is_object() ? r : busy;
}

bool start_exe(const ScreenShareOpts& o) {
  std::error_code ec;
  if (o.exe.empty() || !std::filesystem::exists(o.exe, ec)) return false;
  std::wstring cmd = L"\"" + o.exe + L"\" --background";
  const std::wstring dir = std::filesystem::path(o.exe).parent_path().wstring();
  STARTUPINFOW si{};
  si.cb = sizeof si;
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, dir.c_str(), &si, &pi)) return false;
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}

// Like pipe_send, but starts the app first when the pipe is missing.  nullopt = it isn't running and could not be started.
std::optional<json> send_line(const ScreenShareOpts& o, const std::string& line) {
  if (auto r = pipe_send(o, line)) return r;
  if (!start_exe(o)) return std::nullopt;
  const auto until = Clock::now() + std::chrono::milliseconds(o.start_wait_ms);
  while (ms_left(until) > 0 && !screen_share_pipe_exists(o)) Sleep(250);
  return pipe_send(o, line);
}

std::string problem(const std::string& e) {
  static const std::pair<const char*, const char*> t[] = {
      {"not_showing", "Nothing is being shown on this PC right now."},
      {"showing_here", "This PC is showing another screen right now."},
      {"no_screen", "I can't find the TV. Open Show here on it first."},
      {"no_extend_driver", "Extending needs the display driver on this PC."},
      {"not_running", "Screen sharing isn't on."},
      {"waiting_for_answer", "Screen share is waiting for an answer on screen."},
      {"busy", "Screen share didn't answer."}};
  for (const auto& [k, v] : t)
    if (e == k) return v;
  return "Screen share couldn't do that.";
}

brain::ToolResult fail(std::string s) { return {std::move(s), true, {}}; }
bool flag(const json& r, const char* k) {
  auto it = r.find(k);
  return it != r.end() && it->is_boolean() && it->get<bool>();
}
std::string str(const json& r, const char* k) {
  auto it = r.find(k);
  return it != r.end() && it->is_string() ? it->get<std::string>() : std::string();
}

}  // namespace

ScreenShareOpts screen_share_opts(const Json& cfg) {
  ScreenShareOpts o;
  const Json t = section(cfg, "triton");
  if (t.contains("screen_share_exe") && t["screen_share_exe"].is_string()) {
    o.exe = widen(t["screen_share_exe"].get<std::string>());
  } else {
    std::error_code ec;
    const auto p = brain::user_home() / L"playground\\TritonBundle\\Triton Screen Share\\dist\\TritonScreenShare\\TritonScreenShare.exe";
    if (std::filesystem::exists(p, ec)) o.exe = p.wstring();
  }
  return o;
}

bool screen_share_pipe_exists(const ScreenShareOpts& o) { return WaitNamedPipeW(o.pipe.c_str(), 0) || GetLastError() != ERROR_FILE_NOT_FOUND; }

brain::ToolResult run_screen_share(const ScreenShareOpts& o, const std::string& action_in) {
  const std::string action = action_in.empty() ? "share_mirror" : action_in;
  static const std::pair<const char*, const char*> lines[] = {
      {"share_mirror", "share mirror"}, {"share_extend", "share extend"}, {"stop", "stop"}, {"status", "status"},
      {"sound_on", "sound on"}, {"sound_off", "sound off"}, {"hide", "hide"}, {"unhide", "unhide"}};
  const char* line = nullptr;
  for (const auto& [k, v] : lines)
    if (action == k) line = v;
  if (!line) return fail("Unknown screen share action: " + action);
  auto r = send_line(o, line);
  if (!r) return fail(o.exe.empty() ? "Triton Screen Share isn't running and I can't find it to start." : "Triton Screen Share isn't running and wouldn't start.");
  if (!flag(*r, "ok")) return fail(problem(str(*r, "error")));
  if (action.starts_with("share_")) {
    // The sharing side never reports "session"; a share that fell back to idle within a few seconds did not take.
    const auto until = Clock::now() + std::chrono::milliseconds(o.share_wait_ms);
    while (ms_left(until) > 0 && !flag(*r, "session")) {
      Sleep(static_cast<DWORD>(o.poll_ms));
      if (auto s = pipe_send(o, "status")) r = s;
      if (str(*r, "mode") == "idle") return fail("The TV didn't take the screen.");
    }
    return {action == "share_extend" ? "Extending your screen to the TV." : "Sharing your screen to the TV.", false, {}};
  }
  if (action == "status") {
    const std::string mode = str(*r, "mode");
    return {mode == "sharing" ? (flag(*r, "extended") ? "Extending your screen to the TV." : "Sharing your screen to the TV.")
            : mode == "showing" ? "Showing another PC's screen here."
                                : "Not sharing.",
            false, {}};
  }
  static const std::pair<const char*, const char*> done[] = {{"stop", "Stopped sharing."}, {"sound_on", "Sound on."}, {"sound_off", "Sound off."},
                                                             {"hide", "Screen hidden."}, {"unhide", "Screen is back."}};
  for (const auto& [k, v] : done)
    if (action == k) return {v, false, {}};
  return {"Done.", false, {}};
}

void register_screen_share_tool(brain::SimpleToolRegistry& registry, ScreenShareOpts opts) {
  registry.add(
      brain::ToolDef{"screen_share",
                     "Control Triton Screen Share (sharing, casting, mirroring or extending THIS laptop's screen to the TV / Triton / the N95, stopping it, "
                     "the TV's sound). Use it for every such request; the Triton bubble can't be seen or clicked, so never look for it. "
                     "Returns one short sentence to say to the owner.",
                     {{"type", "object"},
                      {"properties",
                       {{"action",
                         {{"type", "string"},
                          {"enum", json::array({"share_mirror", "share_extend", "stop", "status", "sound_on", "sound_off", "hide", "unhide"})},
                          {"description", "share_mirror (default, \"share my screen\"), share_extend (\"extend my screen\"), stop, status, sound_on / sound_off (the TV's sound), hide / unhide."}}}}}}},
      [opts = std::move(opts)](const json& a) -> brain::ToolResult {
        std::string act;
        if (a.is_object() && a.contains("action") && a["action"].is_string()) act = a["action"].get<std::string>();
        return run_screen_share(opts, act);
      });
}

}  // namespace max::app
