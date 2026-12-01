#include "app/screen_share.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>

#include "brain/brain.hpp"
#include "core/log.hpp"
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

// One line -> one JSON reply.  nullopt = no pipe (app not running).  Failures are {"ok":false,"error":...}: "busy" (the pipe stays busy or
// gave no reply), "denied" (access denied: the app runs elevated), "bad_reply" (a reply that is not a JSON object).
std::optional<json> pipe_send(const ScreenShareOpts& o, const std::string& line) {
  const auto err = [&](const char* kind) {
    log_warn("screen_share", "pipe: {} on '{}'", kind, line);
    return json{{"ok", false}, {"error", kind}};
  };
  const auto busy_until = Clock::now() + std::chrono::milliseconds(o.busy_ms);
  std::optional<Clock::time_point> denied_since;
  HANDLE h = INVALID_HANDLE_VALUE;
  for (;;) {
    h = CreateFileW(o.pipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (h != INVALID_HANDLE_VALUE) break;
    const DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND) return std::nullopt;
    if (e != ERROR_PIPE_BUSY && e != ERROR_ACCESS_DENIED) return err("busy");
    if (e == ERROR_ACCESS_DENIED) {
      if (!denied_since) denied_since = Clock::now();
      if (Clock::now() - *denied_since >= std::chrono::milliseconds(o.denied_ms)) return err("denied");
    }
    if (ms_left(busy_until) <= 0) return err("busy");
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
  if (r.is_object()) return r;
  return err(text.empty() ? "busy" : "bad_reply");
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

// Like pipe_send, but starts the app first when the pipe is missing (*started says so).  nullopt = it isn't running and could not be started.
std::optional<json> send_line(const ScreenShareOpts& o, const std::string& line, bool* started) {
  if (auto r = pipe_send(o, line)) return r;
  if (!start_exe(o)) return std::nullopt;
  if (started) *started = true;
  log_info("screen_share", "exe started");
  const auto until = Clock::now() + std::chrono::milliseconds(o.start_wait_ms);
  while (ms_left(until) > 0 && !screen_share_pipe_exists(o)) Sleep(250);
  return pipe_send(o, line);
}

bool flag(const json& r, const char* k) {
  auto it = r.find(k);
  return it != r.end() && it->is_boolean() && it->get<bool>();
}
std::string str(const json& r, const char* k) {
  auto it = r.find(k);
  return it != r.end() && it->is_string() ? it->get<std::string>() : std::string();
}
bool has(const json& r, const char* k) { return r.contains(k); }

// send_line plus one log line: command, ok / error, mode and the progress fields (a reply holds no secrets; paired names are only counted).
std::optional<json> call(const ScreenShareOpts& o, const std::string& line, bool* started = nullptr) {
  const auto t0 = Clock::now();
  auto r = send_line(o, line, started);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
  if (!r) {
    log_info("screen_share", "cmd '{}' -> no pipe ({} ms)", line, ms);
    return r;
  }
  std::string detail = str(*r, "detail");
  if (detail.size() > 120) detail.resize(120);
  const auto pn = r->find("paired_nearby");
  log_info("screen_share", "cmd '{}' -> ok={} error={} mode={} session={} connected={} paired_nearby={} detail='{}' ({} ms)", line, flag(*r, "ok"),
           str(*r, "error"), str(*r, "mode"), flag(*r, "session"), has(*r, "connected") ? (flag(*r, "connected") ? "true" : "false") : "n/a",
           pn != r->end() && pn->is_array() ? static_cast<int>(pn->size()) : -1, detail, ms);
  return r;
}

std::string problem(const std::string& e) {
  static const std::pair<const char*, const char*> t[] = {
      {"not_showing", "Nothing is being shown on this PC right now."},
      {"showing_here", "This PC is showing another screen right now."},
      {"no_screen", "I can't see the TV. It needs to be in Show here."},
      {"no_extend_driver", "Extending needs the display driver on this PC."},
      {"not_running", "Screen sharing isn't on."},
      {"waiting_for_answer", "Screen share is waiting for an answer on screen."},
      {"closing", "Screen Share is closing, try again in a moment."},
      {"bad_command", "Screen Share didn't understand that. It may need updating."},
      {"sharing_here", "This PC is already sharing."},
      {"denied", "I'm not allowed to talk to Screen Share; it may be running as administrator."},
      {"bad_reply", "Screen Share gave an odd answer."},
      {"busy", "Screen share didn't answer."}};
  for (const auto& [k, v] : t) {
    if (e != k) continue;
    if (e == "bad_command") log_warn("screen_share", "the app did not understand a command; it may be an old version");
    return v;
  }
  log_warn("screen_share", "unmapped error '{}'", e);
  return "Screen share couldn't do that.";
}

brain::ToolResult fail(std::string s) { return {std::move(s), true, {}}; }
brain::ToolResult fail_not_running(const ScreenShareOpts& o) {
  return fail(o.exe.empty() ? "Triton Screen Share isn't running and I can't find it to start." : "Triton Screen Share isn't running and wouldn't start.");
}
brain::ToolResult say_ok(std::string s) { return {std::move(s), false, {}}; }

bool tv_visible(const json& st) {
  auto it = st.find("paired_nearby");
  return it == st.end() || !it->is_array() || !it->empty();  // no field (old app): don't block on it
}

// Share to the TV: wait for it to be discoverable, send share, then wait for the sender to really be connected.  Success only on that.
brain::ToolResult run_share(const ScreenShareOpts& o, bool extend) {
  const auto t0 = Clock::now();
  const auto deadline = t0 + std::chrono::milliseconds(o.total_ms);
  const auto wait = [&](int ms) { Sleep(static_cast<DWORD>(std::max(0, std::min(ms, ms_left(deadline))))); };
  const auto budget = [&](int ms) { return Clock::now() + std::chrono::milliseconds(std::max(0, std::min(ms, ms_left(deadline)))); };
  const auto elapsed = [&] { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count(); };

  bool started = false;
  auto st = call(o, "status", &started);
  if (!st) return fail_not_running(o);
  if (!flag(*st, "ok")) return fail(problem(str(*st, "error")));
  const std::string mode = str(*st, "mode");
  if (mode == "showing") return fail(problem("showing_here"));
  if (mode == "sharing" && flag(*st, "connected")) return say_ok(flag(*st, "extended") ? "Already extending to the TV." : "Already sharing to the TV.");

  if (mode != "sharing") {
    // The TV is only discoverable while it is in Show here; after a cold start discovery needs a moment.
    const auto find_until = budget(started ? o.find_ms : o.find_warm_ms);
    if (!tv_visible(*st)) log_info("screen_share", "waiting for the TV to appear");
    while (!tv_visible(*st) && Clock::now() < find_until) {
      wait(o.poll_ms);
      if (auto s = call(o, "status"); s && flag(*s, "ok")) st = s;
    }
    if (!tv_visible(*st)) {
      log_warn("screen_share", "paired_nearby stayed empty: the TV box must be in Show here (Start as: always show)");
      return fail(problem("no_screen"));
    }
    log_info("screen_share", "TV found after {} ms", elapsed());
    const char* cmd = extend ? "share extend" : "share mirror";
    auto r = call(o, cmd);
    if (r && str(*r, "error") == "no_screen") {  // the beacon can lag a moment behind paired_nearby
      wait(1500);
      r = call(o, cmd);
    }
    if (!r) return fail_not_running(o);
    if (!flag(*r, "ok")) return fail(problem(str(*r, "error")));
  }

  const auto connect_until = budget(o.connect_ms);
  const auto connect_from = Clock::now();
  while (Clock::now() < connect_until) {
    auto s = call(o, "status");
    if (s && flag(*s, "ok")) {
      const std::string m = str(*s, "mode");
      if (flag(*s, "connected")) {
        log_info("screen_share", "connected after {} ms", elapsed());
        return say_ok(extend ? "Extending your screen to the TV." : "Sharing your screen to the TV.");
      }
      if (m == "idle") return fail("The TV didn't take the screen.");
      if (!has(*s, "connected") && m == "sharing" && Clock::now() - connect_from >= std::chrono::milliseconds(o.legacy_stable_ms)) {
        log_info("screen_share", "connected=unknown (old app): sharing for {} ms", o.legacy_stable_ms);
        return say_ok("Sent your screen to the TV.");
      }
    }
    wait(o.poll_ms);
  }
  log_warn("screen_share", "timeout after {} ms; sent stop", elapsed());
  call(o, "stop");
  return fail("The TV didn't answer in time, so I cancelled.");
}

// The TV's sound belongs to the receiver: when idle it is a flag for the next share; while sharing the share is restarted with it.
brain::ToolResult run_sound(const ScreenShareOpts& o, bool on) {
  const std::string line = on ? "sound on" : "sound off";
  auto st = call(o, "status");
  if (!st) return fail_not_running(o);
  const std::string mode = str(*st, "mode");
  if (mode == "sharing") {
    const bool extended = flag(*st, "extended");
    call(o, "stop");
    const auto until = Clock::now() + std::chrono::milliseconds(3000);
    while (Clock::now() < until) {
      auto s = call(o, "status");
      if (s && str(*s, "mode") == "idle") break;
      Sleep(static_cast<DWORD>(o.poll_ms));
    }
    call(o, line);
    auto r = run_share(o, extended);
    if (r.is_error) return r;
    return say_ok(std::string(on ? "Sound's on" : "Sound's off") + "; I restarted the share.");
  }
  auto r = call(o, line);
  if (!r) return fail_not_running(o);
  if (!flag(*r, "ok")) return fail(problem(str(*r, "error")));
  if (mode == "showing") return say_ok(on ? "Sound on." : "Sound off.");
  return say_ok(on ? "Okay, I'll share with sound next time." : "Okay, I'll share without sound next time.");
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
  if (action == "share_mirror" || action == "share_extend") return run_share(o, action == "share_extend");
  if (action == "sound_on" || action == "sound_off") return run_sound(o, action == "sound_on");
  static const std::pair<const char*, const char*> done[] = {{"stop", "Stopped sharing."}, {"status", ""}, {"hide", "Screen hidden."}, {"unhide", "Screen is back."}};
  const char* said = nullptr;
  for (const auto& [k, v] : done)
    if (action == k) said = v;
  if (!said) return fail("Unknown screen share action: " + action);
  if (action == "hide" || action == "unhide") {
    // hide/unhide act on the receiver; a sharing PC can't do them (and nothing is sent).
    auto st = call(o, "status");
    if (!st) return fail_not_running(o);
    if (str(*st, "mode") == "sharing") return fail("I can only hide the picture from the TV box. Want me to stop sharing instead?");
  }
  auto r = call(o, action);
  if (!r) return fail_not_running(o);
  if (!flag(*r, "ok")) return fail(problem(str(*r, "error")));
  if (action == "status") {
    const std::string mode = str(*r, "mode");
    if (mode == "sharing" && has(*r, "connected") && !flag(*r, "connected")) return say_ok("Connecting to the TV.");
    return say_ok(mode == "sharing" ? (flag(*r, "extended") ? "Extending your screen to the TV." : "Sharing your screen to the TV.")
                  : mode == "showing" ? "Showing another PC's screen here."
                                      : "Not sharing.");
  }
  return say_ok(said);
}

void register_screen_share_tool(brain::SimpleToolRegistry& registry, ScreenShareOpts opts) {
  registry.add(
      brain::ToolDef{"screen_share",
                     "Control Triton Screen Share (sharing, casting, mirroring or extending THIS laptop's screen to the TV / Triton / the N95, stopping it, "
                     "the TV's sound). Use it for every such request; the Triton bubble can't be seen or clicked, so never look for it. "
                     "Returns one short sentence to say to the owner: success only after the TV is really connected; if it says it can't, say that "
                     "and stop. Never try the desktop UI for this.",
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
