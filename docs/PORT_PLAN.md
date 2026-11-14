# Max: C++ port plan

Historical planning document, written while the C++ port was being made. The port is complete and independent of the
original Python implementation, which has been retired; its security gate and specifications are kept as read-only
references in `docs\reference\`. Mentions of the Python version below describe the original situation.

## 1. What the port buys, and what it does not

Measured on this laptop (i5-1135G7, 16 GB) with the same models, same VAD parameters, same WAV inputs. The Python
side is the Python Max's own components (`SileroVad`, `Segmenter`, `MoonshineTranscriber`, sounddevice capture) in a
script, so it excludes the GUI, the brain and everything else the real app adds on top. Not measured: the full
Python app (starting it needs the owner's passphrase; I did not use it).

| | Python (listen pipeline only) | C++ `max_listen.exe` |
|---|---|---|
| Idle, models loaded, mic open: working set | 267-269 MB | 198-201 MB |
| Idle: private (committed) bytes | 466-469 MB | 183-185 MB |
| Peak working set (model load) | 420-421 MB | 353-354 MB |
| Start-up to "ready" (VAD + Moonshine base loaded and warmed) | 1.2-2.0 s | 1.1-1.7 s (model load is ~1.0 s in both) |
| Speech-to-text per utterance (median of 4 runs, 2.2-6.5 s clips) | 78-522 ms | 89-348 ms |
| Transcripts and utterance boundaries on 7 SAPI clips | reference | identical text, identical audio lengths |
| Executable size | python.exe + 750 MB `.venv` | `max_listen.exe` 0.83 MB + `onnxruntime.dll` 15.1 MB + `sherpa-onnx-c-api.dll` 3.5 MB |
| Models + runtime on disk (Moonshine base + Silero) | 750 MB `.venv` + 782 MB `models` (incl. Whisper fallback 604 MB) | ~19.5 MB code + 136 MB models (135 + 1.2) |

Where the time actually goes in a voice turn: speech-to-text 0.1-0.4 s (already native code in both), Claude round
trip ~1-2 s (network), ElevenLabs first audio (network). **A C++ port does not make replies faster.** It lowers
memory (the models, ~140 MB, are most of what is left), install size (no `.venv`, no Whisper fallback, no Python) and
start-up (modestly, since model loading dominates). The `claude.exe` child process (330 MB on disk, the CLI that does
the thinking) is the same in both versions and probably dominates total memory; the port cannot shrink it.
The `moonshine_model = "tiny"` option (42 MB) would cut memory further in either version.

## 2. Toolchain (verified in round 1)

* Visual Studio 2022 Community 17.14 (`C:\Program Files\Microsoft Visual Studio\2022\Community`), MSVC 14.44.35207,
  Windows SDK 10.0.26100.0 (and 10.0.19041.0), CMake and Ninja bundled with VS. A hello-world with `<format>`,
  `bcrypt.h`, `audioclient.h`, `winhttp.h` compiled and ran with MSVC x64. VS 2019 Build Tools are present but unused.
* `build.bat` (or `build.ps1`) calls `vcvars64.bat`, puts the VS-bundled CMake/Ninja on PATH for that process only,
  fetches dependencies if missing, and builds Release. `build.bat test` also generates the Python-made test inputs
  (throwaway vaults, SAPI speech), runs the unit tests and the two-way vault cross-check.
* C++20, `/W4 /WX /permissive-`, static CRT (`/MT`), LTO. Vendored C libraries (argon2, miniz) build at `/W2` in their
  own targets. No PATH, system or Visual Studio change was made.

## 3. Module map, Python to C++

| Python (`maxbot\`) | Lines | C++ target | Phase | Notes |
|---|---|---|---|---|
| `config.py`, `config.toml` | 124 | `maxcore` `config.*` | **1 done** | toml++ -> nlohmann json; parity-tested against `tomllib` and the real `config.toml` |
| `vault.py` | 773 | `maxvault` | **1 done** | byte-compatible both ways; see section 5 |
| `vault.py` scrub/redaction | (part) | `maxcore` `scrub.*` | **1 done** | 88 corpus cases equal to Python; `std::regex` (bounded chunks) |
| logging in `app.py` | (part) | `maxcore` `log.*` | **1 done** | rotating file, scrubbed |
| `wake.py` matching | ~250 | `maxwake` | **1 done** | 21,528 corpus cases, 0 mismatches |
| `wake.py` Silero + Segmenter | ~230 | `maxaudio` `vad.*`, `segmenter.*` | **1 done** | same model file, same state machine |
| `audio_io.py` | 353 | `maxaudio` `capture.*`, `playback.*`, `ringbuffer.hpp`, `resampler.*` | **1 done** (capture, playback, resampler) | WASAPI shared mode, event driven; PortAudio not needed |
| `stt.py` Moonshine | ~120 | `maxaudio` `stt.*` | **1 done** | sherpa-onnx C API; Whisper fallback is dropped (see section 8) |
| `ears.py` | 392 | `maxaudio` `ears.*` | 4 | wake/listen state machine over the pieces above |
| `bargein.py` | 501 | `maxaudio` `bargein.*` | 4 | needs an FFT (own radix-2) and bit-level care to match numpy; verify on recorded echo fixtures |
| `tts.py` | 680 | `maxtts` | 4 | WinHTTP streaming POST (chunked PCM), SAPI through COM `ISpVoice`, stock-phrase cache |
| `memory.py` | 475 | `maxmemory` | 2 | JSON payload logic on top of `maxvault` (rolling 7 days, compaction through the cheap model) |
| `persona.py`, `phrases.py`, `timing.py` | 214 | `maxapp` | 2 | pure string logic |
| `brain.py` | 1042 | `maxbrain` | 2 | the Claude CLI driver, section 4 |
| `riskgate.py` | 3502 | `maxgate` | 3 | section 6, the riskiest part |
| `desktop.py` | 982 | `maxdesktop` | 5 | window enumeration, SendInput, Core Audio volume, screenshots (GDI + WIC PNG), UI Automation via COM, clipboard |
| `autostart.py` | 184 | `maxapp` | 7 | Run-key / Startup folder, same entries the Python version writes |
| `gui.py`, `gui_widgets.py`, `gui_prompts.py`, `gui_theme.py` | 2,964 | `maxgui` | 6 | tkinter + pystray + Pillow today; section 7 |
| `app.py`, `__main__.py` | 1,630 | `maxapp`, `max.exe` | 7 | conversation modes, self-check ("doctor"), start-up, locking |

## 4. The brain: driving the Claude Code CLI without the Agent SDK

The Agent SDK exists only for Python and TypeScript. It is a thin layer over the bundled CLI
(`max\.venv\Lib\site-packages\claude_agent_sdk\_bundled\claude.exe`, 330 MB, or the npm install). I read
`_internal\query.py`, `_internal\transport\subprocess_cli.py` and `_internal\sdk_mcp_bridge.py`; this is exactly what
the C++ `maxbrain` must speak. Each message is one JSON object per line on stdin/stdout.

**Spawn.** `claude.exe --output-format stream-json --verbose --input-format stream-json` plus the options Max uses:
`--model`, `--system-prompt <text>`, `--tools Bash,Read,...`, `--disallowedTools ...`, `--permission-mode default`,
`--max-turns 30`, `--effort low`, `--thinking disabled`, `--setting-sources=` (empty, so no user/project hooks or
plugins), `--strict-mcp-config`, `--include-partial-messages`, `--resume=<session>` when continuing,
`--mcp-config '{"mcpServers":{"max":{"type":"sdk","name":"max"}}}'` (the SDK strips the in-process instance and tells
the CLI the server is of type `sdk`). Environment: `ANTHROPIC_API_KEY=""`, `ANTHROPIC_AUTH_TOKEN=""` (subscription login
only), `CLAUDE_BASH_MAINTAIN_PROJECT_WORKING_DIR=1`, `CLAUDE_CODE_ENTRYPOINT=sdk-cpp`, filter out `CLAUDECODE`.
Windows: assign the child to a Job Object (kill on close) so `claude.exe` never outlives Max.

**Handshake.** C++ writes
`{"type":"control_request","request_id":"req_1","request":{"subtype":"initialize","hooks":{"PreToolUse":[{"matcher":null,"hookCallbackIds":["hook_0"],"timeout":300,"onFailure":"block"}]}}}`
and waits for the `control_response`. It must check `hook_on_failure_supported` and that `hooks_applied` is not false
(the SDK refuses to continue otherwise, because a fail-closed guard that never runs would fail open).

**Turns.** A user turn is
`{"type":"user","message":{"role":"user","content":"<text>"},"parent_tool_use_id":null,"session_id":"default","client_composed":true}`
(`client_composed` is what `verbatim_prompts=True` sets: spoken text must never trigger slash commands or `@file`
reads). The CLI streams `stream_event` (partial text deltas, used for sentence-by-sentence TTS), `assistant`, `user`
(tool results), `system` and finally `result` messages. `{"subtype":"interrupt"}` as a control request stops a turn
(barge-in).

**Control requests coming from the CLI** (each needs a `control_response` with the same `request_id`, `success` +
payload or `error` + text; a `control_cancel_request` means do not answer):

* `hook_callback` (`callback_id`, `input` = the PreToolUse event: `tool_name`, `tool_input`, ...). The C++ risk gate
  is the callback: the reply is
  `{"hookSpecificOutput":{"hookEventName":"PreToolUse","permissionDecision":"allow"|"deny","permissionDecisionReason":"...","updatedInput":{...}}}`
  (`updatedInput` carries the pinned working-directory command prefix that `pin_command` adds today). It runs for
  every tool call, including ones the CLI would auto-allow (Read/Glob/Grep) and the `mcp__max__*` tools.
* `can_use_tool` (second path to the gate for anything reaching the permission prompt): reply
  `{"behavior":"allow","updatedInput":{...}}` or `{"behavior":"deny","message":"...","interrupt":false}`.
* `mcp_message` (`server_name`, `message` = a JSON-RPC request): this is the in-process MCP server. C++ implements
  `initialize`, `tools/list`, `tools/call` (and acks notifications with `{"jsonrpc":"2.0","result":{}}`) and returns
  `{"mcp_response": <JSON-RPC response>}`. Tools: `remember`, `forget`, `recall` and the `desktop_*` family, which the
  model sees as `mcp__max__*`. Tool errors are `isError` results, not protocol errors.

**Decision: speak the control protocol in-process, do not build a separate MCP executable.** One process, one gate,
no second copy of vault keys or desktop access. A separate stdio MCP server would need its own channel to the gate,
unlocked vault key and foreground-window approvals: more attack surface and more memory, no benefit.
`maxbrain` is therefore: a subprocess + Job Object wrapper, a line reader/writer thread pair, a request-id table with
condition variables, a hook/permission/MCP dispatcher that runs the gate on a worker thread (a spoken confirmation
can take up to `gate_timeout_s` = 300 s, so it must never block the reader), and a turn state machine
(`stream_event` -> sentences; `result` -> done; timeouts; abort via `interrupt`).

**Verification plan.** (1) A fake CLI (small script) that replays recorded protocol transcripts, checked against the
Python SDK's behaviour for the same transcripts. (2) One real session against the bundled `claude.exe` using the
owner's logged-in subscription, with a throwaway working folder and read-only tools. Checking `require_subscription`
(refuse to run if Claude would bill an API key) must be ported too. The CLI's protocol is versioned only by the CLI;
pin the `claude.exe` version in the install and re-run the transcript tests when it changes.

## 5. Vault compatibility (done, verified)

Formats (`vault.py`; also described in the header of `src\vault\vault.hpp`): `vault.key` = `MXK` header with
Argon2id parameters, 16-byte salt, 8-byte key id, DPAPI-wrapped 32-byte pepper, then the AES-256-GCM-wrapped data key
with the header as associated data. KEK = HKDF-SHA256(Argon2id(NFC(passphrase)) || pepper, salt, "maxbot/v1/kek").
Per-file key = HKDF(DEK, salt = key id, info = "maxbot/v1/file/<name>"). `*.mem` = `MXV` 26-byte header (also the AAD)
+ ciphertext + tag, payload = raw deflate (codec 1) or stored (codec 0), at most 1 MiB. DPAPI uses entropy
`maxbot/v1/pepper` with UI forbidden. Same throttle file (`unlock.fail`, exponential wait capped at 30 s, six fails per
process lock out), same `audit.log`, same single-instance byte lock on `.lock` (a Python Max and a C++ Max exclude
each other), same passphrase policy and messages.

Proof (all with throwaway passphrases in temp folders; the owner's `max\data` was never touched):
* 4 vaults created by Python (production KDF 256 MiB / t=4 / p=4 with and without DPAPI; a changed passphrase; edge
  payloads: empty, incompressible, exactly 1 MiB): C++ unlocks each and reads identical plaintext for core, week and
  secrets. A decomposed (NFD) spelling of the passphrase unlocks the composed one.
* C++ creates vaults at production parameters (with and without DPAPI): Python unlocks them and reads identical
  plaintext; Python rewrites a file, changes the passphrase; C++ reads both; C++ changes the passphrase; Python opens
  it with the new one and rejects the old. 18 checks in `tools\vault_crosscheck.py`, all pass.
* Argon2id and HKDF outputs equal argon2-cffi / `cryptography` on exported vectors; SHA-256, HMAC, HKDF and
  AES-256-GCM pass RFC / NIST known-answer tests; the passphrase policy returns the same reasons as Python on 82 inputs.
* Wrong passphrase, throttle, per-process lockout, garbled throttle file, flipped bits at every header byte and at
  sampled positions of the ciphertext, truncation at many lengths, swapped file types, appended garbage, every single
  byte of `vault.key` flipped, missing required file, second process: all refused, nothing overwritten.
* Keys live in `SecureBytes` (wiped on free) and are `SecureZeroMemory`-ed on `lock()`.

Known caveat: `check_passphrase` counts code points the way Python does; a few exotic Unicode digit classes beyond the
BMP are not treated as digits. A Python `casefold()` is approximated by `lower()` for the 10-word blocklist (ASCII).

## 6. The risk gate (`riskgate.py`, 3,502 lines): the part most likely to hurt

It is security-reviewed policy code with 171 functions/classes, 26 compiled regexes (41 look-around groups), and
reliance on Python library behaviour: `re` (Unicode classes, look-behind), `difflib.SequenceMatcher` (used with
thresholds 0.6 and 0.75; this is Ratcliff/Obershelp, not the Indel ratio used for wake words), `fnmatch.fnmatchcase`,
`ipaddress`, `ntpath`, `unicodedata`, `urllib.parse`, `base64`, `hashlib`. A straightforward port can silently differ
in exactly the corner cases the 2,900 tests were written for. Plan:

1. **Corpus first (before writing any gate code).** Instrument the Python gate (test-side, never in `riskgate.py`):
   a pytest plugin records every `(tool, input, profile, context)` -> `(decision, rule ids, message class)` from
   `test_riskgate*.py`, `test_app*.py`, `test_desktop*.py` and the sweep tests (about 2,900 test functions; the
   parametrised tables and sweeps multiply this to well over 10,000 cases), plus property-style mutation corpora
   generated by running the Python gate on perturbed commands (case, quoting, unicode confusables, path forms, env
   expansion, encodings). Expected values are whatever Python returns. Export as JSON in `tests\corpus\gate_*.json`.
2. **Regex engine: PCRE2 (BSD-2-Clause, vendored source, one pinned release), not `std::regex`.** `std::regex`
   has no look-behind, differs on `\w`/`\b`/case folding, and can overflow the stack. PCRE2 with UTF + UCP flags is
   the closest match to Python `re`. Add it to `third_party\README.md` with URL and hash when fetched.
3. **Port each Python library behaviour once, with its own test corpus** (difflib matching blocks, `fnmatchcase`,
   `ipaddress` networks, `ntpath` splitting/normalisation, `urllib.parse`, NFKC via `NormalizeString`), exported from
   Python the same way as the wake corpus.
4. **Acceptance gate: 100% of the corpus must match**, including rule ids, in a test that fails the build otherwise.
   Until that test passes the C++ app must not execute model tool calls on its own gate. The interim options are
   (a) no tool calls at all (the C++ app converses and uses `recall`/`remember` only if those are also gated), or
   (b) delegating each decision to the Python gate as a stdio subprocess. Option (b) is only a bridge for testing; it
   defeats the memory/size goals and must not ship.
5. Keep the Python function structure and rule ids one-to-one (same names, same order of checks) so a reviewer can
   diff the two. Mark every place where behaviour depends on `ctypes` (9 uses: Windows API checks) and test it on this
   machine.

## 7. GUI

Today: tkinter + Pillow + pystray + custom drawing, 2,964 lines (light/dark theme from the registry, tray icon,
passphrase and confirmation dialogs, orb/waveform widgets, settings). No Qt/Electron/Boost allowed, so: plain Win32 +
Direct2D/DirectWrite for the custom-drawn widgets, `Shell_NotifyIcon` for the tray, `DwmSetWindowAttribute` for theme
and caption, a hand-written modal passphrase dialog (secure buffer, no logging). Reference screenshots exist in
`max\docs\ui`. This is a lot of code for no performance gain; consider a deliberately simpler C++ UI (tray icon +
small status window + dialogs) in the first release and keep the orb animations for later.

## 8. Phases and honest estimate

"Round" means one pass of about the size of this one (a focused agent session ending in a tested library set).

| Phase | Content | Rounds | Exit criterion |
|---|---|---|---|
| 0 | Toolchain, layout, plan | done | hello-world, `build.bat` |
| 1 | core, vault, audio in/out, VAD, STT, wake matcher, `max_listen.exe` | done | tests and cross-checks green (section 9) |
| 2 | Claude CLI driver, memory, persona, tools `remember/forget/recall`, fake-CLI + one real-session tests | 1.5-2 | real turn through `claude.exe` with a stub gate that denies everything |
| 3 | Risk gate port against the parity corpus | 3-4 | 100% corpus parity, adversarial review by a second agent |
| 4 | TTS (WinHTTP stream + SAPI), ears state machine, barge-in DSP | 2 | sentence streaming plays; barge-in on recorded echo fixtures |
| 5 | Desktop tools (UIA, SendInput, screenshots, volume, clipboard) | 1.5-2 | the Python desktop tests re-expressed as C++ tests |
| 6 | GUI (minimal first, polished later) | 2-3 | tray, passphrase, confirm dialogs working |
| 7 | App orchestration, doctor/self-check, autostart, packaging, soak test, side-by-side cutover | 2 | a week of daily use with the Python version still installed as fallback |

Remaining: about 12-15 rounds (optimistic 10, pessimistic 18). Phase 3 and phase 6 are where it can grow.

Decisions to confirm with the owner: (1) dropping the faster-whisper fallback (it would need CTranslate2, a large
C++ dependency; Moonshine already is the default and the fallback is only for a broken model); (2) whether a plainer
GUI is acceptable at first; (3) keeping the Python version installed until the soak test passes.

## 9. Phase 1 results (what is built and tested)

Libraries: `maxcore` (log, config, scrub, text, util), `maxvault`, `maxwake`, `maxaudio`. Programs: `max_listen.exe`
(mic or `--wav` files, `--json`, `--mem-after`, `--mic-test`, `--list-devices`, `--wake`), `max_vault_tool.exe`,
`max_wake_check.exe`, `max_tests.exe`.

`max_tests.exe`: 42 test cases, 16,824 assertions, all passing. Corpora exported from the Python Max by
`tools\export_corpus.py`; vault fixtures by `tools\gen_vault_fixtures.py`; speech by `tools\make_test_wavs.ps1`
(Windows SAPI, no human). The two-way vault cross-check and the Python equivalent benchmark are
`tools\vault_crosscheck.py` and `tools\bench_py_listen.py`.

Not covered / unverified in round 1: capture only tested on the built-in array microphone for 1-2 s (RMS only; the
room was quiet), never with real speech through a speaker into the mic; WASAPI playback only checked with inaudible
silence (open, play, stop in under 1 s); behaviour on device unplug/format change is not handled yet; exclusive-mode
or 44.1/96 kHz-only devices untested; `std::regex`-based scrub is correct on 88 corpus cases but untested on very long
log lines beyond the chunking guard; Moonshine "tiny" not benchmarked.
