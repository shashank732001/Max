# Screen share fix plan ("Max, share my screen to the TV")

Status: plan only, no source edited. Evidence = file:line in `Triton Screen Share\src\launcher.cpp` (TSS), `max-cpp\src\...` (Max), `Voice Assistant\...` (VA). Only `status` was ever to be sent to the real pipe; nothing was sent.

## A. How can the laptop make the TV show? Decision

**Facts (TSS launcher.cpp):**
- Only a PC in `Mode::Showing` broadcasts the receiver beacon and answers `LFRQ1` with a receiver beacon (`L.answerShow`, 1136, 433). An Idle PC advertises itself as a *sender* (`LFRS1`, 430/434). The laptop's `L.found` (receivers) is therefore empty unless the TV box is already in "Show here" (2026-2033; `share` returns `no_screen`, 1601-1602).
- The protocol is one-directional for starting: `MSG_PULL` goes receiver -> sender only (1435-1458, listener 1357). There is **no** sender -> receiver "please show" message, so Max cannot make an Idle TV box start Show. `share` also needs the TV paired (`PickPaired`, 1514-1521).
- A paired PC that pulls needs no click (1419-1428), and a paired receiver auto-accepts; once connected the receiver stays in `Showing` after the sender stops ("Session ended" only resets the status text, 401-403) and its video window is `SW_HIDE` until a session (receiver.cpp 447/1032), so leaving the TV box permanently in Show mode does not cover the TV.
- `Role::AlwaysShow` ("Start as: always show", registry `HKCU\Software\TritonScreenShare\StartAs` = 2, loaded 1215-1220) runs `OnShow()` at startup (2287-2288). The panel's Start-as button cycles Ask -> AlwaysShare -> AlwaysShow (1799-1800).
- No LAN endpoint on the N95 can run `show mirror`: Triton's only inbound socket is the test-console inbox bound to 127.0.0.1 (VA events.py:44-48); `brain_server.py` (8765) and Max's ask server (8778) are laptop-side and are the direction N95 -> laptop only. A reverse endpoint would be new code in the N95 voice assistant plus a token/cert exchange: not minimal.
- Cold-start discovery is not a launcher bug: `status.paired_nearby` (idle = `L.found`, 1493) is exactly "paired TV is currently discoverable", so Max can poll `status` until it is non-empty before sending `share`. No launcher change needed for the cold-start problem.

**Decision A (no code on the N95):** the TV box's bubble must be in Show mode before Max shares. Make that the permanent state with a one-time **configuration** on the N95 (WP-N95): set "Start as" = *Always show* (panel button, or `reg add HKCU\Software\TritonScreenShare /v StartAs /t REG_DWORD /d 2 /f`) and keep Autostart on, then restart the bubble once. Pair laptop and TV once (6-digit code). Triton's own "show my laptop" still works unchanged (`show` while already Showing only waits for a session, 1585-1596).
Known gap: if someone says "stop" on the N95 (`OnControl stop` -> `StopMode` -> Idle), the TV leaves Show until the bubble restarts. Optional WP-Triton-2 (tiny): in `WM_APP_DONE` (2088) call `OnShow()` when `L.role == Role::AlwaysShow && !L.closing`. Until then Max must give an honest "TV isn't ready" message with the fix (below), never a success.

Max's message when `paired_nearby` stays empty after the discovery wait: "I can't see the TV. It needs to be in Show here; tell Triton to show my laptop, or set the TV box to always show." (Only one sentence is spoken; the second half goes to the log/owner doc.)

## B. Success detection

Today `ControlStatus` (1487-1511) reports `session` only for a *receiver* (`showing && ReceiverInSession()`), so for the sharing laptop `session` is always false; `mode` is "sharing" from the instant `OnShare` starts the worker, before TCP connects. The sender prints `Connecting to ...` (sender.cpp:339), `Receiver did not get ready.` (377), and **`Sharing <monitor> ... -> <ip>`** (443) only after the receiver is ready and the pipeline runs; `Receiver disconnected.` (485) / `Receiver closed the session.` (639) on loss. These go through `OnOutputLine` (382) into `L.detail`, which `ControlStatus` does not expose.

**Minimal launcher addition (WP-Triton, separate project, own build.bat, TritonBundle is not in git -> back up `src\launcher.cpp` and `dist\TritonScreenShare` first):**
1. `Launcher` struct: `std::atomic<bool> senderLive{false};`
2. `OnOutputLine`: add a branch for `L.mode == Mode::Sharing`: line starts with `"Sharing "` and contains `" -> "` => `senderLive = true`; starts with `"Receiver disconnected"`, `"Receiver closed the session"`, `"Stopped sharing"` => `false`. `SetMode()` sets it false.
3. `ControlStatus`: `j += ",\"connected\":" + (L.mode==Mode::Sharing && L.senderLive ? "true":"false");` and `j += ",\"detail\":" + JsonText(Narrow(L.detail.c_str()));` (detail is a UI log line: IPs/monitor names only, no secrets; Max logs it truncated to 120 chars).
4. README.md line in the control table: `status` also returns `connected`, `detail`.
Backward compatible (extra keys). Rebuild with `build.bat`, copy the new exe over the dist copy while the bubble is not running (do not kill it from Max).

**Max fallback when `connected` is absent (old exe):** keep today's heuristic but weaker wording: after `share`, require `mode=="sharing"` continuously for `legacy_stable_ms` (4000) and `detail` unavailable -> say "Sent your screen to the TV." (not "Sharing"), and log `connected=unknown`. Never "Sharing your screen" without `connected:true` when the key exists.

## C. WP-Max: `src/app/screen_share.{hpp,cpp}`

Files: `src/app/screen_share.hpp/.cpp`, `src/app/local_intents.hpp/.cpp`, `src/app/app.cpp` (local_intent_turn only), `src/brain/persona_text.hpp` (line 21-22 block), `config.example.toml` (document new keys), `tests/app/test_screen_share.cpp`, `tests/app/test_local_intents.cpp`, `tests/app/test_app.cpp` (one case). **Must not touch `src/ears`, `src/wake`, `src/gui`.**

### C1 ScreenShareOpts (hpp)
```
int total_ms      = 20000; // hard budget for one tool call
int start_wait_ms = 8000;  // (was 10000) wait for the pipe after starting the exe
int find_ms       = 6000;  // wait for paired_nearby to become non-empty (cold start); 2500 when the exe was already running
int connect_ms    = 8000;  // wait for connected:true (was share_wait_ms 3000 + legacy)
int legacy_stable_ms = 4000;
int poll_ms       = 400;
// keep share_wait_ms as alias used by tests -> remove, update tests to connect_ms.
```
Every phase waits `min(phase, remaining total)`. Worst case 20 s, typical warm path under 3 s.

### C2 pipe_send: distinct failure kinds
Return `Reply{ optional<json> j; Fail kind }` or encode as json `{"ok":false,"error":"busy"|"denied"|"bad_reply"}`:
- `ERROR_ACCESS_DENIED` -> after 2 s of retries return `denied` ("I'm not allowed to talk to Screen Share; it may be running as administrator."). Today it is retried for `busy_ms` and reported as busy (44).
- Reply that is not a JSON object -> `bad_reply` ("Screen Share gave an odd answer.") not `busy`.
- `log_warn("screen_share","pipe: {} on '{}'", kind, line)` on each.

### C3 Logging (`core/log.hpp` log_info/log_warn)
In one place (`send_line` wrapper `call(o, line)`): `log_info("screen_share","cmd '{}' -> ok={} error={} mode={} session={} connected={} paired={} ({} ms)")`; no secrets exist in the reply (names of paired PCs only). Also log phase changes: "exe started", "waiting for TV to appear", "TV found", "connected after N ms", "timeout; sent stop".

### C4 Full error map `problem()`
Add: `closing` "Screen Share is closing, try again in a moment."; `bad_command` "Screen Share didn't understand that. It may need updating." (+log_warn); `sharing_here` (not sent by Max, but map it) "This PC is already sharing."; `no_screen` (reworded per A); `denied`, `bad_reply`; `mic_unavailable/no_mic/camera_*` -> generic is fine. Default text keeps the code in the log, not speech.

### C5 Share flow (replaces 142-153)
```
run_share(o, extend):
  t0 = now; deadline = t0 + total_ms
  st = send_line(status)            // starts exe; nullopt => existing "isn't running" message
  if mode=="showing":  fail "This PC is showing another screen right now."   (state: stop first)
  if mode=="sharing" && connected:     return already ("Already sharing to the TV." / extended?)  // idempotent
  if mode=="sharing" && !connected && (key present): fall to connect wait (do not re-send share)
  else:
    find: poll status every poll_ms until paired_nearby non-empty or find window ends
          if empty -> fail(no_tv message)  // log paired list empty
    r = send("share mirror|extend")
    if error=="no_screen": sleep 1500; retry once (beacon race)
    if !ok: fail(problem(error))        // no_extend_driver, waiting_for_answer, ...
  connect: poll status until
     connected==true            -> success text "Sharing your screen to the TV." / "Extending ..." (+log ms)
     mode=="idle"               -> fail "The TV didn't take the screen." (log detail)
     connected key absent       -> legacy rule (C?: stable 4 s => "Sent your screen to the TV.")
     window ends                -> send "stop" (cancel the half-open sender), fail "The TV didn't answer in time, so I cancelled."
```
Success text is returned only on `connected:true`. `status` action: `mode==sharing && !connected` -> "Connecting to the TV."

### C6 Sound / hide semantics (launcher 1616-1625, 1647-1652)
`sound`/`hide`/`unhide` act on the *receiver* (`ReceiverCommand`), and return `not_showing` when this PC is the sharer. Max (sharer) can only set the flag for the **next** share when Idle (1617-1621).
- Idle: `sound_off` -> send, speak "Okay, I'll share without sound next time." (`sound_on` mirror).
- Sharing + connected, `sound_off|on`: honest and working: restart the share with the flag: `stop` -> wait idle (poll, max 3 s) -> `sound off|on` -> run_share (same extend/mirror from `status.extended`). Spoken at the end: "Sound's off; I restarted the share." Costs ~4-6 s glitch; log it. (Alternative, not recommended: laptop master mute, which the loopback capture would also silence.)
- Sharing, `hide`/`unhide`: not possible from the sender. Return error text "I can only hide the picture from the TV box. Want me to stop sharing instead?" (no side effects).
- Showing (TV box mode on the *laptop*, unusual): pass through as today.
- Replace the generic mapping of `not_showing` for these actions with the messages above; keep "Nothing is being shown on this PC right now." only for status-like contexts.

### C7 Registration/description
Tool description: add "Returns only what really happened: success only after the TV is connected; if it says it can't, say that and stop. Never try the desktop UI for this."

## D. Routing: local fast path + persona

### D1 `local_intents.hpp/.cpp`
- Add `IntentKind::ScreenShare`; add fields `bool speak_tool_text = false; std::string ack;` (and `bool speak_failure = false`) to `LocalIntent`.
- `match_screen_share(const std::vector<std::string>& w)` called in `match_local_intent` **before** the open/launch block and after the exact-phrase sets, with the existing 8-word cap relaxed to 10 for this matcher (phrases like "share my screen to the tv please" already shorten via strip_padding). Tokens: Whisper spellings normalised (`screenshare`, `screen-share` -> "screen share"; "mike" n/a).
  - stop: first word in {stop, end, quit, cancel, disconnect} and (contains one of {sharing, mirroring, casting, extending, share, mirror, cast} or (word "disconnect" with tv/triton/laptop)) -> `{"action":"stop"}`.
  - sound: ("mute"|"unmute"|"turn the tv sound on/off"|"sound off/on on the tv") and a word in {tv, television, triton, n95} -> sound_off / sound_on. Bare "mute"/"unmute" keep existing system-mute intents (they are exact sets, matched earlier).
  - extend: word extend/extending/extended (or "second screen|monitor|display") and a noun in {screen, display, desktop, laptop} (+ optional dest tv/triton) -> share_extend. "use the tv as a second screen" -> share_extend.
  - share/mirror: verb in {share, mirror, cast, show, put, send, display, project, throw} and noun in {screen, laptop, desktop, display} and dest in {tv, television, triton, n95, "big screen"}; OR exact bare forms {"share my screen", "share the screen", "share my screen please", "screen share", "screen sharing", "mirror my screen", "mirror my laptop", "cast my screen", "cast my laptop"} -> share_mirror. Ambiguity note: bare "share my screen" could mean a video call; the owner's only use is the TV, so it is included; drop those bare forms if it misfires (one-line change).
  - status: {"am i sharing", "am i sharing my screen", "is my screen shared", "is my screen on the tv", "is the tv showing my screen"} -> status.
  - hide/unhide: not routed locally (not supported while sharing; the model/tool message explains).
  - Must NOT match: "share this link with the team", "share my screen on zoom", "mirror image of a cat", "show me the tv guide", "cast of the movie", "stop the music", "stop" alone, "mute" alone (system mute), "extend the deadline".
  Match is conjunctive (verb + noun + dest, whole utterance <= 10 words after padding strip), so near misses go to the model.
- Intent built: `i.tool="screen_share"; i.input={{"action",...}}; i.speak_tool_text=true; i.speak_failure=true; i.ack="Connecting to the TV."` only for share_mirror/share_extend and sound-while-sharing is decided in the tool, so `ack` is set for share actions only; `i.summary="shared the screen to the TV"` etc.

### D2 `app.cpp` `local_intent_turn` (590-660)
Minimal edits:
1. Before the tool call: `if (!in.ack.empty()) say(in.ack);` (the existing `say(text,bool gate)` at app.hpp:92; if it blocks until spoken, fine, it is ~1 s; verify it does not mark the turn finished).
2. After the call: `else if (!r.ok) { if (in.speak_failure && !strip(r.text).empty()) { reply = strip(r.text); did = "tried it: " + reply; } else { log_info(...); return false; } }` so a failed share is **spoken locally and never falls to the Haiku brain** (item 6: the model retried 4x and drifted to desktop clicks).
3. Success: `reply = in.speak_tool_text ? strip(r.text) : in.spoken;`.
4. `local_tool` (runner.cpp:323) already routes via the risk gate; `screen_share` is `allow_screen_share` (gate_authorizer.cpp:84). Confirm `register_screen_share_tool` (runner.cpp:297) is registered whenever `wiring.computer_control` is true; if it is registered outside that condition, `local_tool` is null and the intent falls to the model: either register it under the same condition or accept (check, one line).
5. `local_intents_` config switch `[app] local_intents=false` still disables it (existing test pattern).

### D3 Persona (`src/brain/persona_text.hpp:21-22`) replace with
```
Screen sharing (screen_share):
- Any request to share, cast, mirror or extend this laptop's screen to Triton / the TV / the N95, to stop it, or to change the TV's sound is ONLY done with the screen_share tool (share_mirror by default, share_extend, stop, status, sound_on, sound_off). Call it once, say its result in one short sentence, and stop. If it reports a problem, say that problem plainly. Do NOT retry it more than once, and NEVER fall back to the desktop: no screenshots, clicking, typing, opening apps or windows, searching for the Triton bubble, or the Windows Cast/Connect panel. Never say it is sharing unless the tool says so.
```

## WP list (who touches what)

| WP | Repo / files | Needs |
|---|---|---|
| **WP-Max** | max-cpp: `src/app/screen_share.{hpp,cpp}`, `src/app/local_intents.{hpp,cpp}`, `src/app/app.cpp` (local_intent_turn), `src/brain/persona_text.hpp`, `config.example.toml`, tests (below). Not `src/ears`, `src/wake`, `src/gui`. | none of the others (legacy fallback works with old exe) |
| **WP-N95** | N95 box, no code: StartAs=Always show, autostart on, pair once. | needed for the TV to be discoverable; backup `reg export HKCU\Software\TritonScreenShare` first |
| **WP-Triton** | TritonBundle (not git; copy `Triton Screen Share\src\launcher.cpp`, README.md, and `dist\` to `*.bak-max-YYYYMMDD` first): `launcher.cpp` struct + `OnOutputLine` + `SetMode` + `ControlStatus`, README table. Build with its `build.bat` (VS2022 + GStreamer 1.26). Deploy to laptop only first. | WP-Max works without it but can only say "Sent", not "Sharing" |
| WP-Triton-2 (optional) | `launcher.cpp` `WM_APP_DONE`: re-`OnShow()` when role AlwaysShow. Deploy to N95. | removes the "stop on N95 leaves TV idle" gap |

Order: WP-N95 (config) -> WP-Max -> WP-Triton -> (optional WP-Triton-2). Note the laptop also runs the Triton voice assistant (`settings.json` here has `max.url 127.0.0.1:8777`) which talks to the same single-instance pipe via `screenshare.py`; Max's busy-retry already copes, but do not run both at once while testing.

## Tests

`tests/app/test_screen_share.cpp` uses `FakePipe` (one-instance named pipe `\\.\pipe\MaxTestScreenShare-<pid>`, a FIFO of scripted replies, `got[]` records lines). Replies are by order, not by command, so add a command-aware mode: `FakePipe(std::function<std::string(const std::string&)> handler)` (test-only, ~6 lines; keep the deque ctor). `fast()` sets `total_ms=4000, find_ms=1200, connect_ms=1500, poll_ms=50, legacy_stable_ms=400`.

Existing cases to update: #1 (ok reply -> now needs status ... connected), #2 error map text for no_screen (new wording), #3 idle fallback (keep text), #5 busy text unchanged. New cases:
1. cold start: status replies `paired_nearby:[]` x3 then `["TV"]`, then share ok, then `connected:true` -> success; `got` order = status..., `share mirror`, status. Asserts no `share` sent before paired_nearby non-empty.
2. TV never appears -> error mentions "Show here"; no `share` sent.
3. `no_screen` once then ok -> retried exactly once.
4. connected:true absent, mode stays sharing 400 ms -> text "Sent your screen..." (legacy), not "Sharing".
5. `connected:false` forever -> `stop` sent, error "didn't answer in time"; total elapsed < `total_ms`+slack.
6. mode idle after share -> "The TV didn't take the screen."
7. already sharing+connected -> no second `share` sent, text "Already sharing".
8. sound_off idle -> `sound off` sent, "next time" text; sound_off while sharing -> sequence `stop`, `sound off`, `share mirror`; hide while sharing -> no commands sent beyond status, explanatory error.
9. error map: closing, bad_command, not-JSON reply -> "odd answer" (not "didn't answer"); ERROR_ACCESS_DENIED simulated is hard with the fake pipe (needs a pipe with a restrictive DACL): skip, cover by unit test of the classifier function exposed as `std::string describe_open_error(DWORD)` or leave untested and say so.
10. total budget: handler that always replies `connected:false` with slow replies; assert returns within `total_ms + 500`.
11. log lines: no assertion (log goes to the app logger); or assert `connected` appears via a test log sink if one exists (check `core/log.hpp`).
Keep: gate test and `condense_reply` test (add a failure sentence to the condense test).

`tests/app/test_local_intents.cpp` new table test, each expected `kind==ScreenShare` with action:
- share_mirror: "share my screen", "Max, share my screen to the TV", "share my screen to Triton", "mirror my laptop on the TV", "cast my screen to the tv please", "put my laptop on the tv", "show my screen on the television", "can you share my screen to the N95", "screen share", "screenshare" (normalised).
- share_extend: "extend my screen to the TV", "extend my display", "use the TV as a second screen", "make the tv a second monitor".
- stop: "stop sharing", "stop sharing my screen", "stop mirroring", "stop casting to the tv", "disconnect the tv", "end the screen share".
- sound_off/on: "mute the TV", "mute the tv sound", "unmute the tv", "turn the tv sound off".
- status: "am I sharing my screen", "is my screen on the tv".
- must be None (go to model or other intents): "share this link with Anna", "share my screen on zoom" (dest missing + extra words -> only matches if dest in set; verify the bare-form set excludes it), "cast of the movie", "mirror image", "show me the tv guide", "extend the deadline", "stop the music" (-> must NOT be ScreenShare; no existing intent either), "stop", "mute" (stays system Mute intent), "unmute" (stays Unmute), "put the tv on", "what is screen sharing".
`tests/app/test_app.cpp`: one local-intent turn with a fake `local_tool` returning `ok=false, text="I can't see the TV..."`: asserts that text is spoken and the model is **not** called; and one success returning "Sharing your screen to the TV." is spoken verbatim after the ack.

## Latency budget (after change)
Warm, TV in Show: status 5 ms -> share ~20 ms -> `connected` typically 1-2 s (TCP + pipeline start) = ~2 s. Cold start: exe start ~1-2 s + discovery ~1.5-3 s + connect ~2 s = ~6-7 s. Hard cap 20 s (was ~25 s with a false success).

## Risks / not verified
- `connected` timing and line text ("Sharing ... -> ...") were read from source (sender.cpp:443), not observed live; verify on a real run after WP-Triton and adjust the match string.
- Whether the N95 bubble is currently in Always-show mode is unknown (not readable from here; only `status` on the real pipe was allowed and none was sent).
- Whisper spellings for "Triton" / "N95" (e.g. "triton", "tritan", "n 95") should be added to `ears::normalise_heard` only if it does not already map them; that file is outside WP-Max scope, so use the dest word list instead (add "tritan", "n95", "n 95", "tv box").
