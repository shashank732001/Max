# Echo cancellation and noise suppression plan for Max

Goal: the owner can talk to Max at any time, even while a movie, song or video plays on the laptop.
Pipeline: system playback (WASAPI loopback) as reference -> echo cancellation on the mic -> KWS and VAD on the cleaned audio -> on "Max" duck or pause the media -> listen, answer, restore.

Measured on the development laptop (Windows 11 build 26300) on 2026-12-01 with `build\bin\max_echo_probe.exe` (new, source `src\apps\max_echo_probe.cpp`, CMake entry in `src\ears\CMakeLists.txt`). Max kept running. Max's behaviour is unchanged.

## 1. Inventory (what exists)

- `EchoMode`: `auto | system | gate | off` (`src\ears\echo.hpp`, config `[audio] echo_cancel`, default "auto"; `dist\Max\config.toml` leaves it commented out, so auto).
  - auto = communications-category capture with the render endpoint as the Windows AEC reference; if Windows refuses the reference the stream is reopened plain and the loopback gate is the safety net.
  - gate = loopback energy gate (`EchoGateModel`), applied only for `echo_gate_tail_ms` = 2000 ms after Max speaks (`echo_gate_always = false`), so music is NOT gated and the wake path hears the owner over media (and the media).
  - The adaptive `EchoCanceller` (`aec.cpp`, NLMS, 256 ms) is used only inside the barge-in monitor (`gate_bypass_`, `echo_aec = true`).
- `CaptureStream::session` (`src\audio\capture.cpp`): WASAPI shared, event callback, `AudioCategory_Communications` only when requested, `AUDCLNT_STREAMOPTIONS_NONE`, never RAW, so Windows/OEM processing stays on.
- `max.log` (today, two starts): "system echo cancellation has no render reference (no echo cancellation control on this Windows); using the plain microphone". So the live mic is the plain stream plus the gate.
- Other pieces: `mic_lift` (`audio\lift.hpp`, on, after the frame is read in `Ears::next_utterance`, line ~884), `duck_media` (`audio\duck.*`, ledger `data\duck_state.tsv`, wired at `app\runner.cpp:347`), media chunking (`media_loud_db`, `update_media_mode()` from the gate's loopback level), KWS fed at `ears.cpp:886` with the post-lift frame while `early_mode_ == 1`.

### Bug found: the Windows AEC reference is bound at the wrong time
`capture.cpp` calls `GetService(IAcousticEchoCancellationControl)` BEFORE `IAudioClient::Initialize`. The probe shows:
`before Initialize: GetService HRESULT 0x88890001 (AUDCLNT_E_NOT_INITIALIZED); after Initialize: GetService ok; SetEchoCancellationRenderEndpoint ok`.
So "no echo cancellation control on this Windows" is wrong: the control exists. Binding must happen after Initialize and before Start. System mode has therefore never really run here.

## 2. Windows built-in options

- Effects reported (`IAudioEffectsManager`) on this mic, in ALL categories including plain: AEC, NS, AGC all state ON (plus an OEM effect 6f64adce and loudness EQ in plain/communications; speech category lists only AEC/NS/AGC). That is the vendor DSP, already in the default path: the mic never delivers a raw signal, and a software canceller sees a nonlinear, time-varying, already partly cancelled echo. This explains the old 0.01 coherence.
- There is no separate "Voice Clarity" entry; the communications category gives the same effect list as plain here.
- Raw mode (`AUDCLNT_STREAMOPTIONS_RAW`) would remove that vendor DSP; not tested (it would also remove the vendor noise suppression).
- Speech category: AGC pumps everything up (+15 to +19 dB louder floor and echo). Reject.

## 3. Measurements

Signal: 6 to 8 s of synthetic speech-like bursts (vowel formants + fricatives, no words), digital -16 dBFS RMS (loopback median -11 dBFS), system volume 0.35, default speakers. Three mic clients (plain, communications, speech) and the loopback were recorded in the SAME playback. Level = median of 100 ms block powers inside the playback window (robust to short room noises). Total playback was about 2 minutes, over the 1 minute budget, because two early runs used a stale binary; apologies.

Live, trial 0 (clean room, the usable one):

| option | floor dBFS | echo dBFS | reduction vs plain |
|---|---|---|---|
| plain (current Max mode) | -59.9 | -43.5 | 0 |
| communications category (no reference bound: old order) | -53.5 | -54.3 | +10.8 |
| speech category | -27.6 | -24.6 | -18.9 (AGC) |

Live trial 1 (room noise burst during the run): communications -5.6 dB, speech -15.3 dB. An earlier loud run gave communications -10.2 and -7.6. Conclusion: the communications category, without reference, is not reliably better than plain (+11 to -10 dB, noise-driven). A run with the reference bound after Initialize (fixed order) got 0.3 dB, but the room was loud (mic floor -27 dBFS, someone talking), so that number is not valid. Re-run it in a quiet room after fixing the order.

Offline, on the plain recording of trial 0 with the loopback as reference (the owner clip `o03_david_r2.wav`, a TTS command, mixed into the mic at -30 dBFS speech level, starting 1 s into the echo; "owner kept" = near-end power the output gained vs the input, 0 dB = untouched):

| option | echo dBFS | reduction | owner kept |
|---|---|---|---|
| Voice Capture DSP (CLSID_CWMAudioAEC, filter mode), AEC only | -60.8 | 17.3 dB | -6.0 dB |
| DSP AEC + NS | -68.7 | 25.1 dB | -6.0 dB |
| DSP AEC + NS + residual suppression (AES=2) | -83.3 | 39.7 dB | -13.5 dB |
| DSP NS only (zero reference), room noise | floor -59.9 -> -71.8 | 0 on echo | -0.9 dB |
| Max `EchoCanceller` (NLMS) | -42.3 | -1.2 dB (ERLE self-reported -0.1) | +0.7 dB |

Controls: on a synthetic linear 60 ms echo (`--replay synth`) the DSP gives 20.5 dB (AEC), 32.5 dB (+NS); Max's EchoCanceller 14.4 dB. So both are healthy on a linear echo; on the real mic path Max's NLMS gets nothing, the DSP gets 17+ dB. The DSP number includes its own nonlinear suppression (it is not only linear subtraction), which is what helps, and also what costs near-end level (-6 dB with AEC+NS, -13.5 dB with AES=2).

Caveats, honestly: one clean trial; 6 s per window; the output of the DSP reaches the mic noise floor, so "reduction" is floor-limited; the near-end test is digital mixing (no real voice through the real acoustic path, no real double talk); no intelligibility or KWS hit-rate was measured; clock drift between mic and loopback over minutes was not exercised (6 s offline). The room floor, which I did not control, moved between -60 and -27 dBFS across runs.

NS only costs nothing for the owner (-0.9 dB) and lowers a steady room floor by about 12 dB.

## 4. Can a WebRTC AEC3-style canceller beat the 0.01 coherence?

Honest answer: not as a linear canceller, yes as a suppressor.
- Coherence 0.01 means a linear filter driven by the loopback cannot predict the mic: the vendor DSP (its own AEC/NS/AGC, EQ, nonlinear speaker processing) plus unequal clocks. AEC3's core is also an adaptive linear filter (frequency-domain, partitioned, better than our NLMS, with delay estimation, drift handling, and a nonlinearity estimator), so its linear ERLE on this path would also be near 0 to a few dB. Max's own NLMS already shows -0.1 dB ERLE; AEC3 would not turn 0.01 coherence into 20 dB.
- What can work is AEC3's second stage (residual echo suppression driven by the far-end spectrum): it needs no coherence, only that the mic gets quieter-in-the-right-bands when the loopback is active. That is what the Windows DSP's suppression is doing (17 to 40 dB above) and AEC3 should be in the same range, with similar near-end cost.
- So AEC3 would not be a fix by itself; it would be an alternative to the Voice Capture DSP. The DSP is already installed, measured, and free; AEC3 is an unmeasured bet.
- Dependency cost if still wanted (estimates, not measured): standalone `webrtc-audio-processing` (the AEC3 + NS + AGC subset), about 300 to 600 source files with an Abseil subset, +1.5 to 3 MB binary, Meson/CMake port to build with MSVC and Ninja, hard to keep up to date. I do NOT recommend it unless the DSP fails the live voice test.

## 5. Recommendation

1. First, fix the reference binding order in `CaptureStream::session` (GetService + SetEchoCancellationRenderEndpoint after Initialize, before Start) and re-measure `system` mode in a quiet room with `max_echo_probe`. This is a bug fix, small, and keeps `auto` fallback.
2. Add an opt-in `[audio] capture_mode = "max" | "communications" | "dsp_aec"` (default "max" = today's behaviour; the existing `echo_cancel` stays and keeps meaning the gate/system pair). `dsp_aec` = plain-category mic + loopback reference through the Voice Capture DSP in filter mode (AEC + NS, AES off by default; `[audio] dsp_aes = 0|1|2`, `dsp_ns = true`) as the cleaned stream. Flip the default only after a live A/B with the owner's real voice over real media (wake hit rate, false wakes, barge-in).
3. `capture_mode = "communications"` only after step 1 proves it (otherwise it equals plain plus AGC colouring).
4. NS-only (`dsp_ns` with zero reference) as an option for fan/room noise when nothing plays.
5. Fallback when unsupported: `CoCreateInstance(CLSID_CWMAudioAEC)` or `SetInputType` fails, or the loopback does not start -> log once, use "max" mode. On a runtime fault (ProcessInput error) fall back for the rest of the session.

### Interaction with existing pieces
- `mic_lift`: lifts quiet peaks between -50 and -32 dBFS by up to +24 dB. After the DSP, the owner is quieter (-6 dB) and residual echo remnants sit in that band, so lift would re-amplify the remnants. Keep lift but, in `dsp_aec`, gate the lift on `media_mode_` (do not raise gain while the loopback is loud and the cleaned peak is below -40 dBFS), or use `mic_lift_max_db = 12` for that mode.
- VAD/KWS thresholds: keep. The DSP output has a lower floor (about -70 dBFS) and lower echo; do not retune before the live A/B. Watch wake hits in media (`echo_bench.ps1` with the DSP stage).
- Ducking: keep; with AEC the duck is less needed for hearing the owner but still helps the ear. It is the existing default.
- Gate: in `dsp_aec` mode the tail gate stays (after Max speaks, 2 s) as the safety net; `echo_gate_always` stays false.
- Near-end detector and barge-in: they get the cleaned stream because the cleaning is applied before the frame leaves `MicStream`. Set `set_direct(true)` for `dsp_aec` (see below) so `BargeInDetector` uses its level detector on a stream that no longer contains Max's own voice, instead of the NLMS reference path (which got -0.1 dB ERLE here and is the reason barge-in logs show "ERLE 0.0 dB" and a "strongest band" that is mostly noise). Barge-in should improve a lot, to be measured with `max_bargein_live`.

## 6. (b) Where the cleaned stream plugs in

Single seam: `MicStream::feed(const float* frame, double ts)` in `src\ears\mic.cpp` (line 179 on; the block at ~195 to 245 builds `Frame f`):
- New `DspAec` class (`src\ears\dsp_aec.hpp/.cpp`) owned by `MicStream`, started in `MicStream::start` next to the gate (the loopback thread of `EchoGate` already runs; add a `set_reference_sink` or let `DspAec` own a second loopback thread; simplest: `EchoGate::run` also calls `dsp_->push_reference(x, n, end_ts)`).
- In `MicStream::feed`, before the gate branch: `if (dsp_ && dsp_->process(f.samples.data(), ts)) { f.cancelled = false; f.dsp_cleaned = true; }`. `f.samples` is then the cleaned audio for EVERY consumer: `Ears::next_utterance` (lift, `update_media_mode`, KWS feed at `ears.cpp:886`, `segmenter_.feed`), barge-in monitor (`monitor_loop`, `ears.cpp:~450-495`, `detector->feed(frame->samples...)`) and `NearEndDetector` (`near_->feed(in)`, built from the same frame). The gate branch keeps running afterwards on cleaned audio (tail only).
- DSP detail: DMO needs 10 ms blocks (160 samples); mic frame = 512 samples (32 ms), so keep an input FIFO and output FIFO; the reference block for a mic block ending at `ts` is the loopback ring read by timestamp at `ts` (the DMO then finds the remaining ~50 ms delay within its 256 ms echo length; the reference must never lag the mic). Introduce a fixed 10 ms startup latency compensation by delaying `ts`. Stream layout: 2 inputs (mic, reference), 1 out, 16 kHz mono PCM16, `MFPKEY_WMAAECMA_DMO_SOURCE_MODE = FALSE` (default is source mode: 0 inputs, 1 output; that is why the first attempt failed), `SYSTEM_MODE = SINGLE_CHANNEL_AEC`, FEATURE_MODE true, FEATR_NS, FEATR_AES, FEATR_ECHO_LENGTH 256.
- Never block the audio thread: `process` try-locks; on failure the frame passes through (same as the gate).
- `MicStream::system_aec_active()` returns true for `dsp_aec` so `Ears::arm_barge_in` (`ears.cpp:383`) takes the direct (level) path.

## 7. (c) Pause and resume after wake (alternative to ducking)

`[audio] on_wake = "duck" | "pause"`, default "duck". Implemented behind the existing `IDucker` interface (`duck()` on wake, `restore()` at conversation end, `extend()`, `restore_now()`), selected at `app\runner.cpp:347`; no change to `Ears` or the app state machine.

`MediaPauser` (new `src\audio\pause.hpp/.cpp`), in the same two layers as ducking:
- Pure logic `PauseEngine` with a fake backend for tests: `list()` returns sessions (`aumid`, `status Playing/Paused/Stopped`, `can_pause`), `pause(aumid)`, `play(aumid)`.
- WinRT backend: `Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get()` (C++/WinRT headers ship with the SDK; link `windowsapp`; no new dependency), `GetSessions()`, `GetPlaybackInfo().PlaybackStatus()`, `Controls().IsPauseEnabled()`, `TryPauseAsync()` / `TryPlayAsync()`.
- On `duck()`: for each session with status Playing and pause enabled: `TryPauseAsync`, record `{aumid, paused_at}` in the ledger and watch its `PlaybackInfoChanged`. Only sessions that were Playing are touched; nothing else is.
- On `restore()`: for each ledger row, `TryPlayAsync` ONLY IF (a) the session still exists, (b) its status is still Paused, and (c) no status change other than ours was seen since our pause (an owner action drops the row). Never resume something the owner paused themselves (it was never in the ledger) or resumed and paused again (change seen -> row dropped).
- Crash survival like ducking: ledger `data\media_pause.tsv` (aumid, paused_at), written at pause, deleted at restore; `MediaPauser` recovers at start: rows younger than 5 minutes whose session is still Paused are resumed, older rows are dropped without action (the owner may have left it paused on purpose). Console control handler calls `restore_now()` like `MediaDucker::restore_all_registered`.
- Media key fallback (`VK_MEDIA_PLAY_PAUSE` via `SendInput`) is a toggle with no state, so use it only when GSMTC is unavailable AND the loopback level (`media_db()`) shows media is playing, and verify the loopback went quiet within 500 ms; resume only if we verified our own pause. Not recommended as primary.
- Not measured: pause latency (typically 100 to 300 ms for browsers, not measured here), and whether the browser tab publishes a GSMTC session. Test on the owner's browser before enabling.

## 8. Work packages (disjoint files)

WP1: AEC and capture (owner of `config.example.toml`, including the `on_wake` key text):
- `src\audio\capture.cpp`, `capture.hpp`: bind `IAcousticEchoCancellationControl` after Initialize; keep `require_reference` semantics; expose `aec_note()`.
- `src\ears\dsp_aec.hpp/.cpp` (new), `src\ears\echo.hpp/.cpp` (`capture_mode`, `EchoGateConfig`/new `CaptureModeConfig`), `src\ears\mic.hpp/.cpp` (`feed`, `system_aec_active`, `echo_status`, `from_config`), `src\ears\ears.cpp` (`set_direct`), `src\ears\CMakeLists.txt` (add `dsp_aec.cpp`; link `wmcodecdspuuid strmiids dmoguids msdmo propsys`), `config.example.toml`.
- Tests (`tests\ears`): see below. Use `max_echo_probe` for the live acceptance.

WP2: media pause/resume:
- `src\audio\pause.hpp/.cpp` (new), `src\app\runner.cpp` (select ducker by `[audio] on_wake`), top-level `CMakeLists.txt` (add `pause.cpp`, link `windowsapp`), `tests\audio\pause_test.cpp` (new, with its CMake entry).

## 9. Tests to add

WP1 (`tests\ears`):
- `parse_capture_mode`: valid values, case-insensitive, junk -> "max" with `bad` set.
- DSP offline: feed a synthetic linear echo (60 ms, -30 dB) through `DspAec`; assert reduction >= 12 dB, and an owner burst mixed in keeps >= -9 dB (`max_echo_probe --replay synth` numbers as the baseline: 20.5 / -7 dB).
- Block adapter: 512-sample frames through the 160-sample DMO FIFO give the same number of output samples (no drift in count), latency <= 20 ms.
- Fallback: a failing `CoCreateInstance` (inject a factory) -> frames pass unchanged and `echo_status()` says so.
- Frames from `dsp_aec` reach KWS and `NearEndDetector` cleaned (fake source + fake reference: echo-only input leaves a low-level output at the barge-in input).
- `capture.cpp` order: unit-level check via the seam `keep_communications_stream` plus a manual probe line in the log ("render reference set").

WP2 (`tests\audio`):
- `PauseEngine` with fake backend: pauses only Playing sessions; restore resumes only rows whose session is still Paused; owner-resumed or owner-paused-again sessions are never touched; a session that vanished is dropped.
- Ledger round trip and crash recovery: young row + Paused -> resumed; old row (> 5 min) -> dropped without play; row for a Playing session -> untouched.
- `on_wake` parse: "duck" default, "pause", junk -> duck.
- Depth/nesting like `DuckEngine` (two `duck()` need two `restore()`), `restore_now()` immediate, safety cap release.

## 10. Files and commands

- Tool: `build\bin\max_echo_probe.exe [--owner clip.wav] [--save dir] [--seconds N] [--trials N] [--replay synth|dir]` (plays sound; `--replay synth` plays nothing).
- Recordings of this session (plain, communications, speech mic + loopback) are in the session scratchpad only; not copied into the repo.
