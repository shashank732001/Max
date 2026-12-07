# Max

Max is a voice assistant for Windows 11, written in C++20. You call it by name ("Hey Max", or just "Max, ..."), it
listens on your microphone, understands you with an on-device speech model, thinks with Claude (through the Claude Code
CLI and your Claude subscription), can act on your computer under a strict risk gate, and answers aloud. It keeps an
encrypted memory of what it learns about you. It is a single native program: no Python, no runtime to install, and a small
memory footprint.

## Features

- **Wake by name.** Fuzzy wake-phrase matching ("Hey Max", "Max, open Chrome", "what time is it, Max?"), conversation
  mode (it keeps listening for a short window after answering), and a Silero voice-activity detector.
- **On-device speech recognition.** Moonshine (base or tiny) through sherpa-onnx and ONNX Runtime. Audio never leaves the
  machine for recognition.
- **Thinks with Claude.** It drives the Claude Code CLI (`claude.exe`) with your subscription login; it refuses to run if
  Claude would bill an API key instead.
- **Speaks.** ElevenLabs voice when a key is stored in the vault, with a cache of stock phrases; otherwise the offline
  Windows (SAPI) voice. Streaming playback, chimes, and "talk over Max" (barge-in) with echo-aware detection.
- **Acts on your computer.** Built-in Claude tools (shell, files, web) plus desktop tools (windows, UI automation,
  screenshots, keyboard and mouse), every call passing through the risk gate.
- **Watches for you.** "Once Claude finishes, open the preview", "let me know when the build is done": Max (the model decides
  from the wording, not a keyword) starts a background watch on that window with `watch_until`, says one short line, keeps
  listening for his name, and when the session ends he says so and does your follow-up by himself, through the normal risk gate.
  Details below.
- **Encrypted memory.** Facts, a rolling week of activity and secrets are stored in an encrypted vault.
- **A window.** `MaxApp.exe` shows the state (idle, listening, thinking, speaking, confirming), a tray icon, settings,
  the passphrase prompt and start-with-Windows. `max.exe` is the same assistant in a console.

## Build

Requirements: Windows 11 x64, Visual Studio 2022 with the C++ toolset (MSVC) and a Windows SDK. CMake and Ninja that ship
with Visual Studio are used automatically.

```bat
build.bat            rem Release build into build\bin (fetches third-party code on first run)
build.bat test       rem also runs the unit tests
```

`build.ps1` is an equivalent PowerShell wrapper. Third-party libraries (ONNX Runtime, sherpa-onnx, nlohmann/json,
toml++, miniz, Argon2, doctest, PCRE2) are listed in `third_party\README.md`; `third_party\fetch.ps1` downloads each from
its official release and checks a pinned SHA-256 before unpacking.

### Speech models

Models are large and are not committed. Download them once:

```bat
powershell -NoProfile -ExecutionPolicy Bypass -File tools\fetch_models.ps1
```

This puts the Moonshine `base` and `tiny` folders and `silero_vad_v6.onnx` into `models\`, from the official
sherpa-onnx `asr-models` release and the Silero repository, and verifies every file by SHA-256. It also installs the optional
wake-word spotter model `sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01` (Apache 2.0, from the official `kws-models` release; see `[wake] kws`).

### Install folder

```bat
tools\make_dist.bat
```

builds Release and assembles a self-contained folder `dist\Max\`:

```
dist\Max\
  MaxApp.exe            window application
  max.exe               console application
  onnxruntime.dll, sherpa-onnx-c-api.dll
  config.toml           settings (see config.example.toml)
  models\               Moonshine folders + silero_vad_v6.onnx
  claude\claude.exe     Claude Code CLI (pass -ClaudeSrc <path>, or set MAX_CLAUDE_CLI, when assembling)
  cache\                cached stock voice phrases (regenerated when missing)
  data\                 encrypted memory, vault, logs  (yours: never overwritten by make_dist)
```

`make_dist` never overwrites an existing `dist\Max\data` or `dist\Max\config.toml`. `dist\` is git-ignored: binaries,
models and personal data are never committed.

## Run

```bat
dist\Max\MaxApp.exe            rem window; add --minimized to start in the tray
dist\Max\max.exe               rem console assistant (add --text to type instead of speaking)
dist\Max\max.exe --check       rem self-test: models, devices, voice, Claude login, risk gate, tools, vault (never unlocks it)
dist\Max\MaxApp.exe --demo     rem the window with scripted states, no microphone, no vault
```

On first start Max asks you to choose a passphrase (or a 4-8 digit PIN, see below) and creates the vault in `data\`.

## Configuration

Settings live in `config.toml`. The app looks for it in the working folder, then next to the executable; the folder that
holds it is the config root, and `data\` and `models\` are resolved under it (relative paths in the file are relative to
that folder). Every key is optional; `config.example.toml` lists them with their defaults. Notable keys:

- `[brain] cli_path`: the Claude Code CLI. Resolution order: this key (relative to the config root), `claude\claude.exe`
  next to the executable, the `MAX_CLAUDE_CLI` environment variable, `PATH`. `cwd` is the agent's working folder
  (default: your home folder, never Max's own folder).
- `[brain] auto_model`, `light_model`, `standard_model`, `deep_model`, `effort`: automatic model switching (default on). Every
  request starts on a tier picked by a fast local router (`src\brain\router.cpp`, no model call): light = Haiku (short commands,
  chat, quick facts), standard = Sonnet (multi-step work, writing, coding), deep = Opus (research, "analyse thoroughly",
  long multi-part questions); a follow-up keeps the tier of the topic only when it plausibly continues it ("and what about...", "why?", "tell me more", a
  pronoun pointing back); anything else is routed from scratch. Single-step file, folder and app commands (create a file, list a
  folder, open or close Calculator) are light; writing, coding and multi-clause tasks are standard. Saying
  "use Opus for this" or "think harder" is honoured, and a brevity cue ("quick answer", "briefly", "in one sentence") wins over every depth cue:
  light tier, a note to the model, a two-sentence cap on the reply, and `think_harder` is refused for that turn. The model can also call the in-process `think_harder`
  tool (it changes nothing on the PC) to move itself up, at most twice per request; Max says "One moment." and the same
  request carries on on the stronger model. Switching uses the CLI's `set_model` control request, so one conversation (context,
  memory) continues across models; effort is one value for the whole session (the CLI has no per-turn effort), default
  medium. The tier and model of each turn are logged, shown by `max.exe --timing`, and `max.exe --check` lists the models.
  `auto_model = false` uses `model` and `effort` exactly as before. `[ask]` (Triton) keeps its fixed `model`, no switching.
- One copy per data folder: a second `max.exe` / `MaxApp.exe` on a data folder whose `.lock` is held by a live Max exits at once with a message and never asks for the passphrase (the lock is an OS file lock, so a `.lock` left by a crashed process does not block, and a normal exit removes the file). The remembered passphrase (`unlock.dpapi`) is deleted only when the vault says the remembered passphrase itself is wrong, never because of mistyped manual entries, a busy vault or a throttle.
- `[wake] names`, `aliases`, `threshold`, `silence_ms`: how you call Max. The default aliases include Moonshine's common mis-hearings of "Hey Max" in noise ("A Max", "Amax", "Hey mask"); "Max Payne" spelled "Max pain/pane/paint" does not wake him.
- Acoustic wake word, `[wake] kws` (\KWS_DEFAULT\): a keyword spotter (sherpa-onnx `KeywordSpotter`, the streaming zipformer 3.3M model `sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01`, open vocabulary, BPE units; folder `sherpa-onnx-kws-*` in `models\`, from `tools\fetch_models.ps1`) listens by sound for "Max", "Hey Max", "Okay Max" and "Hi Max" on the idle microphone stream, on its own worker thread, only while Max waits for his name (never while he speaks, never during a command). It runs next to the transcript matcher and either path wakes him. "Hey / Okay / Hi Max" from the spotter wakes by itself. A bare "Max" (one syllable: it fires on "Mac", "Marks", "Maximum" too) needs the transcript to agree (`kws_mode = "corroborated"`): the burst is short (`kws_short_ms` 1500, at most `kws_short_words` 3 words) and its words are only mishearings of the name (`kws_confusion`: "Months", "Match", "mats", ...), or the transcript is empty, or it is a short unrecognised word that is not in `kws_real_words` ("Mac", "Marks", "Maximum", "Mix", and the TV words "Thanks", "Okay", "You", "Oh", "Yeah" never wake on a near miss) and scores at least `kws_near_miss_score` 55 against "Max" (separate from `repeat_min_score`); while the speakers play (`kws_media_relax`, default `true`) a 3-4 s chunk with an empty transcript or only confusion words wakes on the hit alone, even late in the chunk, but a transcript that is a real sentence stays rejected; the repeated call ("Max, Max") under speakers also needs the spotter to have heard "Max" on one of the two clips and a score of at least `repeat_media_min_score` 55 on one of them (outside media it is unchanged), or the first word is a `kws_confusion` word of a longer sentence ("Months what time is it"; the first words are then dropped like the name). A transcript that names Max inside a sentence ("at max volume", "Max Payne", "Max is a good dog", "a max of five") is the matcher's call and the spotter never overrides it. `kws_mode = "direct"` lets a bare hit wake without that. The command in the same breath still comes from the normal segmenter and Moonshine pass: the spotter only decides the wake. The log shows the path: `wake phrase detected (keyword spotter: MAX, threshold 0.10, at +0.35 s, short burst, confusion word)` and every `wake: heard ...` line ends its diagnostics with `kws=MAX (...)` or `kws=none`. Keys: `kws_model`, `kws_threshold` / `kws_boost` (greetings), `kws_bare_threshold` / `kws_bare_boost` (bare name; a higher boost lowers this model's recall), `kws_threads`. If the model folder is missing the spotter is off and wake uses the transcript only; `max.exe --check` has a "wake-word spotter (kws)" row. Measure with `max_wake_bench.exe --wavs DIR [--kws 0|1] --lone` (108 lone "Max" / "Max!" / "Max?" clips: every SAPI voice x 3 rates x normal, -12, -24 dB x clean / pink noise 15 dB SNR), `--set neg`, `--stream DIR MINUTES` (continuous SAPI speech from `tools\make_wake_stream.ps1`) and `--noise MINUTES`; each cell shows hits of the transcript alone and of transcript + spotter.
- Waking on a single, normally spoken "Max": while Max waits for his name (only then) a gentler voice detector applies (`[wake] idle_vad_threshold` 0.38, `idle_start_frames` 2, `idle_min_speech_ms` 140; commands keep `vad_threshold` 0.5 / 3 frames / 250 ms), a quiet short clip is lifted to a normal level before the wake decode (`condition_short_clips`, at most `condition_max_gain_db` 20, never for noise-level audio), "Max, Max" / "Hey Max Max" is one call, and when the whole utterance is a short clip (speech under `short_max_ms` 1200, at most `short_max_words` 2 words) made only of `short_aliases` ("amex", "amx", "mats", "mets": what Moonshine says for a lone "Max", measured on synthetic voices) it counts as "Max". Longer sentences keep the strict rules ("at max volume", "Max Payne", "set a max of 5" do not wake him). After Max speaks the microphone is ignored for `[audio] resume_guard_ms` 120 (was 250) and after each captured sentence for `ack_mute_ms` 150 / `ack_mute_short_ms` 100 (was 350 / 200); when a word lands inside such a window the log says so. Measure with `build\bin\max_wake_bench.exe --wavs DIR` (clips from `tools\make_wake_wavs.ps1`; bare "Max", "Hey Max" at normal, -12, -24, -30 dB and in pink noise at 15 and 5 dB SNR, 420 negative clips; `--idle old --condition 0 --short none` = the old behaviour; `--room 180` = idle CPU in a noisy room). Measured and dropped: cropping a lone "Max" and padding it with digital silence (Moonshine then returns nothing or invents words); the clip keeps its own pre-roll and trailing room tone and is only boosted.
- Always listening: Max has no sleep mode. Between conversations the microphone stays open and only his name starts a turn; the window's "Listening for Max" state is that wait, not a sleep ("go to sleep" just ends the conversation and returns to it). If the capture device disappears (headphones plugged in, Bluetooth connects, the default microphone or speakers are switched, a driver reset, the PC wakes from sleep) the capture stream is opened again by itself within about a second (INFO `microphone reopened`, WARN `microphone stream lost (reason)`).
- `[wake] name_anywhere` (default `true`): the name counts anywhere in the sentence ("what time is it, Max?", "Max what time is it", "hey Max", "so hey Max what time is it", "Thanks, Max. Open Chrome"). Mid-sentence it needs a comma or sentence punctuation next to it, a greeting before it, or to be the last word, so "set a max of 5", "at max volume", "mad Max", "Max said" do not wake him. `[wake] repeat_wake` (default `true`, `repeat_window_s` 10, `repeat_min_score` 40): two short clips in a row whose transcript is close to the name (a lone "Max" comes out of the transcriber as "Match" or "Months" now and then) count as "Max, Max": Max wakes on the second, so you do not have to shout. Log line: `wake phrase detected (repeated call)`.
- Waking and hearing commands while a video plays (measured, see below): `[audio] mic_lift` (default `true`, `mic_lift_max_db` 24) lifts a quiet microphone signal (peak between -50 and -32 dBFS) slowly toward -20 dBFS before the keyword spotter and the voice detector, `[wake] condition_quiet_clips` (default `true`) lifts a quiet wake clip of any length (Moonshine returned an empty transcript for speech at -60 dBFS RMS: the log showed `""` for 12 s of "speech"), and while the speaker loopback is above `[audio] media_loud_db` (default -45 dBFS RMS) and Max waits for his name, an open utterance is cut every `[wake] media_chunk_s` (default 4, 0 = never) seconds with `media_carry_ms` (default 1000) of overlap, so the wake check runs every ~3 s instead of waiting for a 20 s blob of the video's voice. The log says `wake: the speakers are playing (loopback N dBFS); idle utterances are cut every 4 s` and `mic lifted +N dB`. **Echo cancellation does not work on this laptop** (measured with `tools\echo_bench.ps1`): with the speakers loud the microphone is not linearly related to the loopback (coherence 0.01 at 100 % digital level, 0.4-0.6 only 20 dB lower; the best offline Wiener filter over a whole recording, a Hammerstein model with four nonlinearities and a block-wise least-squares fit all cancel 0.1-0.8 dB; a per-band suppressor driven by the loopback spectrum gains 0 dB), the driver stack already runs Windows' own echo cancellation, noise suppression and AGC on the microphone (`max_echo_rec` prints the effect list), and the two microphone channels are identical (no spatial filtering). No AEC library (WebRTC AEC3, SpeexDSP) was added because even an oracle linear canceller gets under 1 dB; the existing canceller stays for Max's own voice. Echo bench, wake hits over 3 media levels x 13 owner utterances per SNR (owner mixed in at 6 / 0 / -6 / -12 dB below the echo), before -> after: microphone as recorded (echo at -28..-38 dBFS RMS) 68 / 55 / 55 / 31 % -> 60 / 56 / 45 / 31 % with the wake delay's 90th percentile 6-8 s -> 1.5-2 s (no 20 s blobs); microphone 24 dB quieter 72 / 45 / 20 / 3 % -> 53 / 51 / 35 / 33 %; 36 dB quieter 43 / 8 / 7 / 0 % -> 45 / 25 / 7 / 8 %; command exact match at +6 dB with the microphone 36 dB quieter 12 -> 35 % (24 dB quieter: 38 -> 38 %); at +6 dB with the microphone 24 dB quieter hits fell 72 -> 53 % (the lift trades some of the best case for the weak ones; cells are 38-41 events, about +-7 points); false wakes on 314 s of media saying "max", "match", "months": 1 -> 1. The remaining limit is the signal-to-echo ratio, not the software: below -6 dB a single microphone that hears the video 20 dB louder than you cannot be helped by filtering. **Speaker-voice veto** (`[audio] speaker_veto`, default on): every wake and command heard while the speakers play (loopback >= `speaker_veto_playing_db`, -50 dBFS) is compared with the loopback of the same span (envelope correlation >= `speaker_veto_corr` 0.78, or the loopback decoded by the wake model says the wake phrase / `speaker_veto_text` 0.85 of the same words, tried from correlation `speaker_veto_assist` 0.30); a match is dropped and logged as `veto` in wake.log. Bench (docs/WAKE_BENCH.md): speaker clips saying "Max ..." that acted 20 / 17 / 8 / 0 -> 2 / 8 / 3 / 1 at +6 / 0 / -6 / -12 dB, media-alone false wakes 1 -> 0, owner hits unchanged (30 / 29 / 26 / 16 -> 32 / 29 / 26 / 17); not zero, and barge-in is not covered. Measure with `build\bin\max_wake_bench.exe --ref DUMP,... --owner DIR` (recordings from `max_echo_rec`, owner clips from `tools\make_echo_owner.ps1`; options `--snr`, `--front`, `--chunk`, `--gain-db`).
- Wake tuning 2026-12-02 (numbers in `docs/WAKE_BENCH.md`, section "2026-12-02 tuning"): under speakers the keyword spotter alone no longer wakes (an empty transcript woke him twice under a film on 12-01): the chunk's transcript must score at least `kws_near_miss_score` 55 against "Max" and the hit must lie inside the burst, otherwise the ~2 s clip around the hit gets its own wake check ("second look"). A spotter hit that no voice-detector utterance covered (a quiet call) is read as it comes (`[wake] kws_standalone`, default `true`) and judged on a ~2 s clip around it: transcript score >= 55, or in a quiet room an empty / confusion-word transcript when the hit is not a real word. While no speakers play the idle voice detector opens at `idle_vad_threshold_quiet` 0.30 (neg 0.18; with a film it stays 0.38 / 0.23), `idle_min_speech_ms` is 96 and frames above the negative threshold count toward it (`idle_count_neg`), "In Max" (a filler lead word) is a call, and `[audio] mic_lift_floor_db` is -58 (was -50: a soft call at a -54 dBFS peak stayed unheard).
- `[audio] echo_gate_tail_ms` (default 2000), `echo_gate_always` (default `false`): the loopback gate that keeps Max's own voice out of the microphone is applied only for `echo_gate_tail_ms` after Max last spoke. Before, any sound from the speakers (YouTube, music) was treated as echo and a quiet voice that did not beat it by `echo_margin_db` was silenced, so Max could not hear his name while a video played. `echo_gate_always = true` brings the old behaviour back. When the gate does silence loud frames the log says `mic: the echo gate silenced N loud frames`.
- `[app] hotkey` (default `"ctrl+alt+m"`, `""` = off), window app only: a global push-to-talk key. Press it and Max answers "Yeah?" and listens at once, no wake word, whatever else is going on (log: `push-to-talk hotkey pressed`, `wake: push-to-talk hotkey`). If another program owns the key, the log says `could not register the push-to-talk hotkey`.
- Wake log lines (always on, INFO, `data\max.log`): one `wake: heard ...` line for every utterance heard while waiting for the wake word, with its length, speech length, peak and RMS in dBFS, the voice detector's highest probability, the transcript, the best fuzzy wake score and the alias it was against, and the verdict; `wake: burst dropped before decoding` / `wake: sound under the VAD threshold, never opened` (at most one line a second, the rest are counted) for sound that never reached the decoder; `mic: N loud frames ... mute window` when speech arrived while the microphone was muted; `wake: N decodes in the last 60 s`. Privacy: the words of ordinary conversation in the room are not written. The transcript is logged only when it is 4 words or fewer, within 25 points of the wake threshold, or a match; otherwise only the number of words.
- Max waking every time, and the wake log. Max used to stop answering to "Hey Max" after a long idle (or an evening of music) until you pressed Stop and Start listening: the voice detector (an LSTM) and the keyword spotter (a streaming decoder) only had their state cleared when an utterance closed or the microphone was paused, so in a long quiet or media stretch it drifted, and a restart (which rebuilds both, the microphone and the echo gate) hid it. Now, while Max waits for his name, a watchdog (`src\ears\idle_watchdog.hpp`, on by default, `[wake] watchdog = false` turns it off) resets the voice detector and the keyword spotter after `stream_refresh_s` (30 s) of quiet audio, or at the next utterance boundary after `stream_refresh_max_s` (120 s) when media never lets it go quiet, and the keyword spotter after every utterance that did not wake him. It also recovers on its own (each at INFO in `max.log` and in the wake log): no microphone samples for 2 s or only exact zeros for 10 s reopens the capture device (backing off 2 s to 60 s), an utterance open for over `max_utterance_s` + 5 s is ended, a microphone left paused for 90 s while waiting is resumed, a mute window can never last longer than 5 s, and as a last resort `watchdog_dead_s` (600 s) of sound on the microphone with nothing at all seen by the voice detector does the same full reset as Stop / Start (once per 15 min). The window app reopens the microphone when Windows resumes from sleep (`WM_POWERBROADCAST`); a change of the default input device is noticed within a second.
- The wake log, `data\wake.log` (`[wake] log`, default `true`; `--check` has a "wake log" row; tray menu and the window's settings panel: **Wake log**, opens it in Notepad). Rolling, 2 MB with one old copy (`wake.log.1`), plain lines with a timestamp: `listen` (waiting for the wake word, listening started / stopped and why: Start / Stop listening, Quit, run ended), `mic` (opened, stream lost, STALLED, reopened, loud frames ignored inside a mute window or by the echo gate), `power` (sleep / resume), `speakers` (media playing or quiet), `idle` (every 5 s while there is sound, every 30 s in a quiet room: average and peak dBFS, the share of frames the voice detector fired on, microphone state, speakers, mic lift, refreshes so far), `heard` (every utterance: length, speech length, peak, what the keyword spotter said, what the speech model made of it and the best wake score, and `WOKE via ...` or `ignored: ...` with the reason; bursts that never reached the decoder), `wake` (the wake and `command captured (N s)`), `command` (`command captured (N s)` for follow-ups and interruptions), and `watchdog` (each recovery). Privacy: nothing said after the wake is written, only that a command was captured; the words of an utterance are logged under the same rule as `max.log`, never when it woke him.
- `[stt] moonshine_model` and `moonshine_wake_model`: `base` or `tiny`. `download_root` overrides `models\`.
- Speech-recognition evaluation: `build\bin\max_stt_eval.exe --wavs build\eval_wavs --phrases tools\eval\phrases.tsv [--size tiny] [--threads N] [--verbose]` (clips from `tools\make_eval_wavs.ps1`: 25 phrases x 2 SAPI voices x 3 rates, each clean, with pink noise at 10 dB SNR, and 30 dB quiet; reports word error rate, exact-command rate, wake hit/false wake, decode speed). Measured and dropped: high-pass, level normalisation and edge-silence trimming in front of Moonshine (no gain; trimming ruined noisy clips), tiny instead of base (WER 24% vs 16% in noise).
- `[tts] voice_id`, `model_id`, `offline_voice`: voices. The ElevenLabs key is stored in the vault, never in this file.
- `[gate] profile` (`relaxed` or `strict`), `allow_security_changes`, `extra_confirm_tools`.
- `[audio] capture_mode` (`max` default, `communications`, `dsp_aec`), `dsp_aes` (0-2): `dsp_aec` cleans the microphone with the Windows Voice Capture DSP (echo cancellation + noise suppression, speaker loopback as reference) before the wake word, listening and talk-over; it falls back to `max` if it cannot start. `max.exe --check` shows the active mode.
- `[audio] echo_cancel` (`auto`, `system`, `gate`, `off`), `echo_margin_db`: keeps Max's own voice out of the microphone. `auto` uses Windows' echo canceller only when Windows accepts the speakers as its reference (otherwise it would only colour your voice); else the plain microphone plus a loopback gate on the speaker output.
- `[audio] echo_aec` (default `true`): while Max speaks, an adaptive echo canceller (`src\ears\aec.*`: GCC-PHAT delay search plus a 256 ms partitioned frequency-domain NLMS filter that freezes during double talk) uses the speaker loopback as reference and subtracts his voice from the microphone; `src\ears\near_end.*` then decides on what is left whether you are talking (energy above Max's own leftover echo per band, plus the VAD). This is what lets you interrupt when the laptop speakers are as loud as you. `false` = the older level detector.
- Screen share tool (`src\app\screen_share.*`; tool `screen_share`; `[triton] screen_share_exe`, default `%USERPROFILE%\playground\TritonBundle\Triton Screen Share\dist\TritonScreenShare\TritonScreenShare.exe` when it exists; defaults live in code, not in `config_defaults()`). The Triton Screen Share bubble can't be seen by screenshots or UI Automation, so Max talks to the app's control pipe `\\.\pipe\TritonScreenShare` (one line in, one JSON line back; a busy pipe is retried for 6 s; if the pipe is missing the exe is started with `--background` and awaited for 10 s). Actions: `share_mirror` (default), `share_extend`, `stop`, `status`, `sound_on`, `sound_off`, `hide`, `unhide`; a share first waits (up to 6 s cold, 2.5 s warm) for `status.paired_nearby` to list the TV (it must be in Show here), sends `share`, then polls `status` for `connected:true` (8 s; 20 s cap for the whole call) and only then says "Sharing your screen to the TV."; an app without the `connected` field gets "Sent your screen to the TV." after 4 s of stable sharing; a timeout sends `stop`. Failures are spoken as one sentence ("I can't see the TV. It needs to be in Show here.", access denied, odd reply, ...) and logged (`screen_share` component: command, ok/error/mode/connected). Sound while sharing restarts the share with the flag; hide/unhide are refused while sharing. Local intents ("share my screen to the TV", "stop sharing", "mute the TV") run the tool through the same gate and never fall through to the model on failure. The gate allows it with no confirmation (`PolicyContext::allow_screen_share`, `docs\GATE_REVIEW.md` item 14). `--check` has a "screen share" row (Triton pipe found / not running). Tests: `tests\app\test_screen_share.cpp`.
- Watch mode (`srcpp\watch.*`; tools `watch_until`, `watch_list`, `watch_cancel`; no config keys). A watch names a window (title or program
  substring), a condition (`finished` default, `text_appears`, `text_gone`), the owner's follow-up in his words (`then`, empty = just tell him),
  a spoken line and a timeout (default 120 min, at most 5 watches). One poll thread looks at the window every ~2 s with UI Automation; no model
  call happens while waiting. `finished`: the Claude desktop app shows a live-region text "Claude is responding" and a group "Currently streaming
  message" (outside its sidebar) while it works; Claude Code in a console or terminal shows "esc to interrupt" in its footer (read from the
  terminal's UIA Text pattern; "esc to cancel" in a permission dialog counts as busy too). The marker must stay gone for 3 s. Any other window:
  its text stopped changing for 8 s after it had changed. If nothing was ever busy or changing, after 20 s Max says it already looked finished. A
  closed window counts as finished and Max says so; a timeout speaks "I stopped watching Claude after 2 hours; it never finished." and runs
  nothing. When a watch ends Max wakes without the wake word (like Ctrl+Alt+M), says the line, then runs `then` as a normal turn (risk gate and
  confirmations as always); during a conversation it waits for it to end. The follow-up is only the text stored when the watch was started: text
  read from the window is never passed on. Watches live in memory and do not survive a Max restart. `--check` has a "watch mode" row. Tests:
  `testspp	est_watch.cpp`.
- `[audio] duck_media` (default `true`), `duck_level` (default `0.15`), `duck_min_level` (default `0.02`): media ducking (`src\audio\duck.*`). From the moment Max is called (wake word, Ctrl+Alt+M, a follow-up) until he is idle again (follow-up window included; a 60 s safety cap counts from the last state change), every other program's Core Audio session that is playing louder than `duck_min_level` (meter peak) is faded in 150 ms to `duck_level` (15 %, about -16 dB) of its current volume, so you can be heard over a YouTube video at full volume; afterwards each goes back to exactly what it was. Only per-app mixer volumes are changed (never the master volume, Max's own voice, or system sounds); a session whose volume you or the app changed meanwhile is left alone, and a session that vanished and came back at the ducked volume is put right. Master volume commands ("volume down", "mute", `desktop_set_volume`) are a different knob and are never undone by the restore; pausing with a media key still restores the volume. The ducked sessions are noted in `data\duck_state.tsv` while ducking, so if Max is killed meanwhile the next start puts them back. Max restores on shutdown, Ctrl+C and console close. `--check` shows "media ducking: on (other apps to 15% while Max listens)". `duck_media = false` turns it off. Manual check: `max_duck_probe duck 3 PID`. Tests: `tests\app\test_duck.cpp`.
- `[audio] on_wake` (default `"duck"`): `"pause"` pauses media that is Playing when Max wakes (Windows media transport controls) and resumes only what Max paused after the conversation, unless you changed it meanwhile; programs without media controls are still ducked (`srcudio\media_session.*`, ledger `data\media_pause.tsv`).
- `[barge_in] plain_min_speech_ms` (default 192): how long you must talk before Max stops when the microphone has no echo canceller in front of the level detector (injected WAV input, headphones, `echo_aec = false`); a short "Stop." is about 300 ms long. `min_speech_ms` (300) still applies beside the echo canceller.
- `[barge_in] aec_margin_db` (default 4, presets low 6 / high 2.5) and `aec_min_ms` (default 192, presets 256 / 160): sensitivity of that detector. It never switches barge-in off for the session; the older keys apply to the level detector only.
- Talking over Max: the microphone stays open for the whole reply, also between two sentences while the model is still thinking. Max stops at once (output flushed, remaining sentences dropped, the model's turn interrupted), listens without the wake word (the audio from just before you started is kept, echo removed) and the next model turn starts with a note that you interrupted and what he had just said. A cough or a single stray word is ignored and he carries on. Measure it with the real speakers and microphone: `build\bin\max_barge_trial.exe --aec 1` (and `--aec 0` for the older detector); it plays through the default speakers at the current volume and mixes a synthetic owner clip digitally into the captured microphone signal at 0, -6 and -12 dB relative to the echo.
- `[app] barge_in`, `barge_in_sensitivity` (`low`, `normal`, `high`), `followup_window_s`, `chimes`.
- `[app] speak_progress` (default `false`): only the last message of a request is spoken; Max's replies after an action are a
  short "Done." and text written between tool calls is dropped (`true` speaks it too). The final message of an action turn that used tools
  is also cut to its first sentence when it runs past two (unless the owner asked a question or the reply reports a problem or asks something). The speaking rules are in
  `src\brain\persona_text.hpp`.
- `[app] early_think_ms` (default `250`, `0` = off): speculative thinking. After this much silence inside an utterance the
  ears transcribe what was said so far and the brain starts on it while the microphone keeps listening. If nothing more is
  said by the end-of-utterance point (`[wake] silence_ms`, or `complete_silence_ms` for a request that looks finished) that turn simply continues (its head start is the saving);
  if you carry on, it is interrupted and a fresh turn starts on the whole sentence, with a note that the fragment is
  superseded. While speculative, every tool request is held before the risk gate (nothing runs, nothing is asked aloud), and
  nothing is spoken, chimed or written to memory; a thrown-away turn has its held requests denied. The risk gate itself is
  unchanged.
- `[wake] complete_silence_ms` (default `300`, `0` = off): adaptive end of utterance. The transcript made at the early pause is kept: when only silence follows it is the final transcript (no second decode, about 100-250 ms saved), and when it looks finished (`wake::utterance_completeness`: a question, command form or yes/no that does not stop on "and", "to", "the", "in", "um"...) the utterance closes after this much silence instead of `silence_ms` (500). Requests that act at once (local actions, "stop") keep the normal time; a wrong cut is repaired by the continuation watch, and the microphone mute after the tick is 200 ms instead of 350 ms after such a cut so the first word of the rest is kept. Unfinished-looking sentences keep waiting as before (`dangling_wait_ms`).
- `[app] continue_grace_ms` (default `600`, `0` = off): continuing after a long pause. If a pause inside your sentence is
  longer than the closing silence, the utterance closes and Max starts thinking about the first part. From then until he
  starts to speak (or the first tool request goes through) the microphone stays open and, if you resume talking (no wake word
  needed), that turn is cancelled exactly like a thrown-away speculative turn (tools still held, nothing spoken, no memory
  entry) and a new turn starts on the first part and the continuation joined. A noise, a filler ("hmm") or an empty
  transcript does not cancel it; "stop" cancels it and nothing is said. Tool requests are held for `continue_grace_ms`
  after your sentence closes, in front of the risk gate (which is unchanged), so an action never runs on half a request; this
  only costs time on action turns. Inside the follow-up window, the bare name ("Max.") waits a moment for the request that
  follows instead of being answered as a turn of its own.
- `[app] local_intents` (default `true`): requests that need no model are handled at once. The whole utterance (after "Hey Max", "please",
  "can you ...") must be exactly one of: the time, the date or the day of the week; "open/launch/start" plus a well-known app (Calculator,
  Notepad, Paint, File Explorer, Task Manager, Settings, Chrome, Edge, Firefox, Word, Excel, PowerPoint, Outlook, Spotify, Snipping Tool,
  Camera, VS Code) or "open/go to" plus a well-known site (YouTube, Gmail, Google, GitHub, Reddit, Wikipedia, ...); "volume up/down", "mute",
  "unmute"; "pause", "resume", "next song", "previous song". Anything else, however close ("what time is the meeting", "open the pod bay
  doors", "open Chrome and go to YouTube"), goes to the model. Actions are not shortcuts around the safety system: each one is sent
  through the same risk gate and audit log, and the same `desktop_*` tool, as if the model had called it (`desktop_open_app`,
  `desktop_press_keys`, `desktop_set_volume`). Max says "Opened." or "Done." (cached stock phrases); if the tool fails (app not installed)
  the request goes to the model, and a denial is spoken. The exchange is written to memory like any other and the model's next prompt starts
  with a one-line note of what was done, so "and close it" makes sense. The matcher is `src\app\local_intents.cpp`
  (tests: `tests\app\test_local_intents.cpp`). `false` = everything goes to the model.
- `[app] spec_tts` (default `true`): while the model is still finishing a message, the audio of its first sentences (up to three) is fetched
  from ElevenLabs ahead of time, because a tool call can still follow in the same message and then the text is never spoken. Nothing is played
  until the message is confirmed to be the final answer, so narration before a tool call is still never heard; the fetch is cancelled when a tool
  call shows up. The cap on spoken length is unchanged. No effect with the offline voice. Stock phrases ("Done.", "Opened.", "Okay.") are
  played from the cache without any request.
- `[brain] warm_models` (default `true`): a fresh session starts on the light model and, in the background right after connecting, switches
  through the standard and deep models and back once, because the first `set_model` to each model was measured at 0.55-0.62 s and later
  ones at a few ms. A request that arrives meanwhile waits at most for the switch in flight. `false` = the old start (standard model, switch on demand).
- Timing: the log (`[app] log_level = "DEBUG"`) has one `turn marks ms from speech end:` line per turn and a `brain marks ms:` line, with the
  speech end, the model request, the first token, the end of the first sentence, the end of the message, the first audio sample and the
  tool and hold times (`tool request ...`); `--timing` prints the per-turn summary.
- Spoken answers are short: one to three sentences. When an answer that is not a long-by-nature request (a list, a story, a poem,
  dictation) runs past that, Max speaks the first three sentences and adds "Want more?" (a request for depth or research
  allows eight and "Want me to go deeper?"; a quick answer allows two). Failures, refusals and a closing question are never cut,
  and the full answer stays in the conversation. The rule is `condense_reply` in `src\brain\speech.cpp`.

## Permissions and safety

Every tool call Claude wants to make passes through the risk gate before it runs. The gate allows, denies, or asks for a
spoken confirmation depending on the action: with the default `relaxed` profile Max acts on its own and asks only before
deletions and sending things; `strict` asks more. Max's own files (the install folder, `data\`, `models\`, `claude\` and
`config.toml`) are protected from the tools, the vault is unreadable to them, and turning off the firewall, antivirus or
UAC, adding accounts and similar security changes need a spoken yes unless `allow_security_changes` is true. Task/agent
and screen-control or browser-automation tools are refused at start-up. The gate's design and rulings are in `docs\reference\`, and
its review is in `docs\GATE_REVIEW.md`.

`block_mode` (in `[gate]`, default `"ask"`) decides what happens to an action the gate would otherwise refuse: with `"ask"` Max says he
flagged it as risky and may have misheard you, and asks you to repeat two random words to go ahead (anything else, silence or a decline
drops only that action; nothing is remembered and later requests work as usual). Typing into Max's own window is not a question but a tool
error telling the model to focus the target app first. Reading or changing Max's own secrets (vault files, `unlock.dpapi`, `ask.token`)
and extracting saved credentials are always refused, whatever `block_mode` says; `"deny"` makes every refusal final again.

A plain yes/no question accepts the ordinary ways of answering ("yeah, go ahead Max", "okay do it", "sounds good", "not now thanks"); a
sentence that is neither is asked once more, never guessed. The two challenge words tolerate the small misspellings of a speech decoder.
A short answer ends after 300 ms of silence instead of 500 ms. If no usable answer comes in time (or the whole question has taken 40
seconds), Max says "I didn't catch that, so I left it.", the action is not done, the turn ends and he listens again. If an approved action
then takes a long time, Max says a short "still working" line every 20 seconds instead of staying silent. `data\max.log` records each
confirmation (the `gate:` lines: the question, what was heard, the decision) so a stuck one can be diagnosed; the two challenge words and
the tool input are never logged.

## Triton / ask endpoint

Max can answer questions for another local program, the Triton assistant. Switch it on with `[ask] enabled = true` in
`config.toml` (off by default). Max then listens on `http://127.0.0.1:8777/ask` (port: `[ask] port`):

```
POST /ask      Authorization: Bearer <token>      {"text": "why is the sky blue?"}
200 {"answer": "..."}    errors: {"error": "..."} with 401 (token), 400 (bad JSON, empty, over 2000 characters or 8 KB),
                         404 (other path), 405 (other method), 429 (a question is already running), 503 (brain not
                         ready or failed), 504 (no answer within [ask] timeout_s, default 45)
```

The token is one line of 64 hex characters in `datask.token`, made with the Windows random generator the first time and
reused afterwards; it is compared in constant time and never logged. Max answers from a separate Claude session (started
on the first question, kept warm, restarted if it dies and every ten questions), so it works while Max is idle, listening
or speaking and does not touch the voice conversation. Safety properties:

- This listener is bound to 127.0.0.1 only (the address is not configurable; the optional Wi-Fi listener below is separate), with small limits (8 KB headers and body,
  read timeouts, a few connections, one question at a time) and no other routes.
- The answering session has **no tools at all**: no built-in tools, no desktop tools, no memory or vault, no web. Its tool
  list is empty, every tool is also on its disallow list, and the authorizer behind both the permission and the hook
  callbacks denies everything. Text from Triton is only ever a question; nothing it says can make Max act on this PC.
- Because nothing can run, this path does not pass through (or around) the risk gate. A failure to start (for example the
  port is in use) only logs a warning; `max.exe --check` shows whether the endpoint is on.

### Asking over Wi-Fi (Triton on another PC)

A second listener, off by default, lets Triton on another machine of your network ask the same questions directly:

```
[ask]
enabled = true     # the loopback endpoint above must be on too
lan = true         # default false
lan_port = 8778    # default 8778 (must differ from port)
lan_allow = []     # IPv4 addresses / CIDRs, e.g. ["192.168.1.0/24", "192.168.1.40"]; empty = the same /24 as this PC
```

- It listens on `0.0.0.0:<lan_port>` (IPv4) behind **TLS 1.2+** (Windows Schannel; nothing is installed) and serves exactly
  the same `POST /ask`, JSON, errors (401, 400, 404, 405, 429, 503, 504) and `Authorization: Bearer <token>` (the same
  `data\ask.token`, constant-time compare) as the loopback endpoint, answered by the same tool-less Claude session (one question
  at a time across both listeners; a second one gets 429).
- Who may connect: the peer address is checked right after `accept()`, before any TLS, and a peer that is not allowed is closed
  (INFO `rejected a connection from <ip>` in `data\max.log`). Only private (RFC 1918: 10/8, 172.16/12, 192.168/16) addresses are
  ever accepted, even when `lan_allow` lists a public one. With an empty `lan_allow` the allowed peers are the same /24 as the
  active Wi-Fi / Ethernet IPv4 address of this PC (re-read every 30 s).
- Limits: 10 s to finish the TLS handshake, 15 s of silence and 30 s for a whole request, 8 KB headers and body, at most 4
  connections, 20 requests per minute per client address (then 429, bad tokens count too).
- The certificate is self-signed (ECDSA P-256, `CN=Max-<computer name>`, valid 10 years), made on the first start with
  `lan = true` and never by `--check`. Its private key is a **non-exportable** key in your Windows account's key storage
  (it can be used by programs running as you, but cannot be copied out); the certificate sits in `CurrentUser\My` (friendly
  name "Max ask (Wi-Fi)") and is found again after a restart through `data\ask_lan.thumb`. Its SHA-256 fingerprint (of the
  certificate bytes, lower-case hex, no colons) is in `data\ask_cert.sha256` (not secret): Triton pins that value instead of
  trusting a certificate authority. A certificate within 30 days of expiry, or one whose key is gone, is replaced and the
  fingerprint file changes. To start over, delete that certificate in `certmgr.msc` (Personal) and the two files.
- `max.exe --check` has an "ask over Wi-Fi" row: `off`, or `on, 0.0.0.0:8778, allow <list or subnet>, TLS cert fingerprint
  <first 16 hex>...; reachable only with the token ...`.
- Max never changes Windows Firewall. Allow the port once yourself, in an elevated (administrator) prompt, restricted to your
  subnet and to networks Windows marks Private (so a hotel or other Public network never matches; replace the path of your
  copy and the subnet of your Wi-Fi; one rule per program):

  ```
  netsh advfirewall firewall add rule name="Max ask (Wi-Fi)" dir=in action=allow protocol=TCP localport=8778 profile=private program="C:\path\to\Max\MaxApp.exe" remoteip=192.168.1.0/24
  netsh advfirewall firewall add rule name="Max ask (Wi-Fi) cli" dir=in action=allow protocol=TCP localport=8778 profile=private program="C:\path\to\Max\max.exe" remoteip=192.168.1.0/24
  ```

  Without a rule, Windows may show its "allow access" prompt the first time and otherwise blocks other machines. Remove with
  `netsh advfirewall firewall delete rule name="Max ask (Wi-Fi)"` (and `... cli`). Logged: INFO on start (port, allowlist,
  fingerprint prefix), on rejected peers and on failed handshakes; never the token or a question.
- Tests: `max_ask_tests` includes the allowlist and range logic, config parsing and a loopback TLS round trip (a Schannel
  client pinning the fingerprint: 200, 401, 404, oversized body, handshake and idle timeouts); its certificate is a separate
  one ("Max ask TEST ...") that is deleted when the tests end.

## Phone remote (iPhone)

Control Max from your iPhone on the home Wi-Fi: a small web page served by this PC (type, or hold to talk), carried out exactly
as if you had said it aloud, answer shown as text and optionally played on the phone. Off by default.

1. **Enable** (then restart Max):

   ```
   [phone]
   enabled = true
   port = 8780                # default
   allow = []                 # IPv4 / CIDR, private ranges only; empty = this PC's /24
   speak_on_pc = false        # true = also speak a phone answer on the PC speakers
   voice_on_phone = true      # make the answer audio for the phone
   confirm_timeout_s = 60     # how long a risk-gate question waits for Yes / No on the phone (5-600); no answer = No
   ```

2. **Firewall (you do this, once; Max never changes the firewall).** In an elevated prompt, restricted to your subnet and to
   Private networks (use the path of your copy and the subnet of your Wi-Fi):

   ```
   netsh advfirewall firewall add rule name="Max phone" dir=in action=allow protocol=TCP localport=8780 profile=private program="C:\path\to\Max\MaxApp.exe" remoteip=192.168.1.0/24
   ```

   Remove with `netsh advfirewall firewall delete rule name="Max phone"`.
3. **Pair.** In Max's window choose **Pair a phone** (settings panel or tray menu): it shows the address(es) and a 6-digit code
   valid 5 minutes, single use. On the iPhone open the address shown, `https://<ip>:8780/` (plain http is not served).
4. **Install the certificate (once).** Safari first warns about the certificate. Open `https://<ip>:8780/ca.cer`, allow the
   profile download, then Settings > General > VPN & Device Management > install "Max local CA - <computer>", then Settings >
   General > About > Certificate Trust Settings > switch it on. Reload the page; the microphone needs this trusted connection.
5. **Add to Home Screen** (Share > Add to Home Screen), open it, type the code and a name for the phone. The token stays in the
   phone; the code is dead after that. **Forget paired phones** (settings panel) revokes every phone at once.

**Voice input.** In the Home Screen app the mic button opens the iOS keyboard for dictation (no permission prompt). Tap the
More button (the three dots) to switch to Max's own microphone; a Safari tab keeps Max's microphone by default.

**Remote screen (optional, off by default).** See the PC screen on the phone and click and type where Max cannot (passwords).
Turn it on with `[phone] remote_control = true` and restart Max, then in the tray choose **Phone control PIN...** and set a
6-12 digit PIN (set only at the PC). The phone's More sheet then shows **Remote screen**. A banner on the PC shows while the
phone is in control; press `ctrl+alt+shift+x` (`remote_stop_hotkey`) to stop. Idle sessions end after `remote_idle_minutes`
(5). The lock screen and UAC prompts cannot be seen or driven from the phone. Details: `docs/PHONE_PLAN.md`, "Remote screen".

**Photo and document upload.** The page has an upload button that sends photos and documents from the phone to this PC (only paired phones can upload).

- Files are saved byte for byte, with no re-compression, in `Pictures\Max uploads` (the Pictures folder Windows reports, so a
  OneDrive-redirected one works; created on first use). A name that is already there is never overwritten: the new file becomes
  `name (2).jpg`, `name (3).jpg`, and so on.
- Allowed: photos (JPEG, PNG, HEIC/HEIF, AVIF, GIF, WebP, TIFF/DNG, BMP); PDF; Word, Excel and PowerPoint (`docx`, `xlsx`,
  `pptx`, `doc`, `xls`, `ppt`), Pages, Numbers and Keynote, OpenDocument (`odt`, `ods`, `odp`) and EPUB; RTF; and plain text
  (`txt`, `csv`, `md`, `json`, `log`, UTF-8). Max checks the content and the extension together, so a renamed file is refused.
  Video and everything else is refused. Executables, scripts, web and markup files (exe, msi, bat, ps1, jar, zip, html, svg
  and similar) are always refused, whatever they contain.
- Documents are saved with Windows' Mark-of-the-Web, so Office and Windows open them in Protected View. Photos are not marked.
  Up to 200 MB per file, at most 2 uploads at a time, and Max refuses when the disk would keep less than 1 GB free. Uploads are written straight to disk (never held in memory); a stalled upload (20 s without data) or one that takes
  more than 15 minutes is dropped, and an unfinished file is deleted. Max logs the size and result of each upload, never the name.
- Original quality: Safari may convert HEIC photos to JPEG when it hands them to a web page, depending on your iOS settings
  (Settings > Photos > Transfer to Mac or PC); Max saves whatever it receives.
- Say or type **"open my uploads folder"** (also "open the uploads folder", "open Max uploads", "show my uploads", "open the
  photos I sent") to open that folder in Explorer. It goes through the same risk gate as the other quick commands, by voice or
  from the phone.

### Talk to Max with Siri (app closed or phone locked)

An iPhone home-screen web app cannot keep the microphone or its JavaScript running in the background, so the hands-free way to
talk to Max is a Siri Shortcut: it dictates your request, sends it to Max and speaks the answer. In the phone page tap **Siri**
(next to Send to PC): the sheet shows the address, a **Copy key** button (this phone's token) and these steps.

1. Open Shortcuts > + > name it "Max".
2. Add "Dictate Text" (Prompt: "What should Max do?", Stop Listening: After Pause).
3. Add "Get Contents of URL": URL = `https://<address>:8780/api/ask`; Method POST; Headers: Authorization = Bearer `<paste key>`; Request Body JSON: "text" = Dictated Text, and a second field of type Boolean "voice" = true.
4. Add "Play Sound": Contents of URL.
5. Add a second "Get Contents of URL": URL = `https://<address>:8780/api/ask/result`; Method POST; the same Authorization header; Request Body JSON: Boolean "voice" = true.
6. Add a second "Play Sound": Contents of URL (the second one).
7. Say "Hey Siri, Max", speak your request. Tailscale must be connected when away from home.

Max answers within a few seconds (`[phone] siri_quick_ms`, default 7000, clamped 1000-9000: Siri reports "I ran into a problem" when one
action keeps it waiting about 10 s). For a longer task the first request returns Max's voice saying "On it." at once while Max keeps
working, and `/api/ask/result` (step 5) waits up to the same time for this phone's latest Siri turn and plays the result; when you
already heard the answer it returns a short silent clip. If the task is still running you hear "Still working on it. I'll show the
result in the Max app." Without "voice" both routes return JSON (`{"state":"running","answer":"On it.","turn_id"}`, `{"state":"none","answer":""}`).
Confirmations are JSON-only: for those add "Get Dictionary Value" "state"; "If" state is "confirm": "Dictate Text", then "Get Contents of
URL" POST `https://<address>:8780/api/ask/confirm` with JSON turn_id, confirm_id (from the first result) and yes = Dictated Text, then
"Get Dictionary Value" "answer" and "Speak Text". Fallback without voice: use "Get Dictionary Value" key "answer", then "Speak Text".

`POST /api/ask {"text"}` waits up to `siri_quick_ms` (7 s) and answers `{"state":"done","answer":...,"turn_id":...}` (plus `"audio_path"` when Max's
voice was made; with `"voice": true` that case is the `audio/wav` itself, headers `X-Max-State: done` and `X-Max-Answer: <URL-encoded answer>`), `{"state":"confirm","question":...,"say":"<question> Say yes or no.",...}`, `{"state":"error","answer":...}` or
`{"state":"running","answer":"On it.","turn_id"}` (Max keeps working; `/api/ask/result` or the Max app has the result). Failures (400, 401 excepted, 409, 503)
carry an `"answer"` sentence too. The key is a bearer token: anyone with it can control Max, so keep it only in your Shortcut
("Forget paired phones" revokes it). Confirmations use the same risk gate and the same Yes/No channel as the app (see Security).

From the app itself, spoken replies keep playing after you lock the phone when you sent the instruction in the app with the
speaker on (best effort on iOS: a silent loop keeps the page's audio session alive until the answer arrives).

### Away from home (Tailscale)

Max is never opened to the internet (no router ports, no public DNS). To reach it away from home, use
[Tailscale](https://tailscale.com), a private WireGuard network between your PC and your iPhone.

1. Install Tailscale on the PC and on the iPhone and sign in to the same account on both (your action; Max installs nothing).
2. Set `[phone] tailscale = true` and restart Max:

   ```
   [phone]
   tailscale = true           # also accept peers from 100.64.0.0/10 (Tailscale only); default false
   ```

   With it on, Max accepts peers from `100.64.0.0/10` in addition to your normal `allow` list (nothing else public, ever), adds
   this PC's Tailscale address (and its MagicDNS name, if `C:\Program Files\Tailscale\tailscale.exe` answers within 2 s) to the
   server certificate, and accepts `*.ts.net` as the Host. The certificate is re-made when the Tailscale address appears, at the
   next Max start (not while Max runs); your phone keeps trusting the same Max local CA.
3. Add the firewall rule (you run it in an elevated prompt, once; use the path of your copy of `MaxApp.exe`):

   ```
   netsh advfirewall firewall add rule name="Max phone (Tailscale)" dir=in action=allow protocol=TCP localport=8780 profile=any program="C:\path\to\Max\MaxApp.exe" remoteip=100.64.0.0/10
   ```

   Remove with `netsh advfirewall firewall delete rule name="Max phone (Tailscale)"`.
4. On the phone (Tailscale app connected, VPN on) open `https://<tailscale-ip>:8780/`. The Pair a phone dialog lists it first,
   marked "works away from home". The Max local CA is already trusted, so there is no new certificate to install.
5. Pair once more. A different address is a different web origin to Safari, so it has its own token and its own home-screen
   icon. It also works at home while Tailscale is on, so this one icon can replace the home-Wi-Fi one.

The PC must be awake (not asleep or hibernating) and Tailscale's iPhone app must be connected. `max.exe --check` shows
"tailscale on (100.x.y.z)", "tailscale on, not connected" or "tailscale off" in the phone remote row.

Security properties:

- Only private (RFC 1918) addresses, and only those in `allow` (default: this PC's /24), are accepted, checked before TLS (plus
  100.64.0.0/10 when `tailscale = true`).
  HTTPS only (TLS 1.2+). The CA and server keys are non-exportable keys in your Windows key store; `/ca.cer` serves only the
  public CA certificate. The CA is used for nothing else, but anyone who trusts it on a device trusts Max's server cert only
  for names/addresses in that cert: remove the profile from the phone when you no longer use the feature.
- A pairing code exists only while you have **Pair a phone** open (no code = pairing always fails); 5 wrong tries across all
  addresses kill it. The token (32 random bytes) is kept only as a SHA-256 in `data\phone_devices.json`, compared in constant
  time, sent only as an `Authorization: Bearer` header (no cookies); nothing logs tokens, codes or the text of an instruction.
- Requests with an unexpected `Host` (anything but an IP address, `name`, `name.local`, or `*.ts.net` with `tailscale = true`) or a foreign `Origin` are refused
  (DNS rebinding / CSRF); there are no CORS headers. The page has a strict Content-Security-Policy and no inline script.
- The risk gate is unchanged: a phone instruction goes through the same brain, tools and gate. A gate question is asked on the
  phone (Yes / No) instead of aloud; no answer in `confirm_timeout_s` is a No. The most dangerous actions (the spoken "repeat
  two words" challenge) cannot be approved from the phone. A stolen paired phone can approve what you could approve by voice
  (not those): use Forget paired phones.
- Limits: one phone instruction at a time (a second gets 409, and it cannot overlap a voice turn), 8 KB JSON, 30 s of audio,
  8 connections, 60 requests/min per address (authorised uploads and long polls do not count), long polls 25 s. Not reachable from outside the home network unless you turn on Tailscale (above).

## Memory and the remembered passphrase

Memory is a vault in `data\`: `vault.key` (the passphrase-derived key material, Argon2id), `core.mem` (long-lived facts),
`week.mem` (recent activity, summarised and compacted), `secrets.mem` (for example the ElevenLabs key), plus
`audit.log` and `max.log`. Everything sensitive is encrypted with AES-256-GCM. The passphrase is never stored in the clear:
if you choose "remember" at unlock, a copy is bound to your Windows account with DPAPI (`unlock.dpapi`), so the same user on
the same machine unlocks automatically; delete that file to make Max ask again. `unlock.fail` counts wrong attempts. There is
no recovery from a lost passphrase: keep a backup copy of `data\` somewhere safe.

**PIN instead of a passphrase.** At first start (or later with `max.exe --set-pin`, which keeps your memory) you can choose a
4 to 8 digit PIN. A short PIN alone could be guessed offline, so it is combined with a random secret that only this Windows
account can open (DPAPI): the vault key comes from Argon2id(PIN) mixed with that secret. A copied `data\` folder is useless
without both your Windows login and the PIN, and wrong PINs are slowed down on disk (`unlock.fail`: 1, 2, 4 ... 30 seconds,
and Max gives up for the session after six). Trade-off: a PIN vault is tied to this Windows account. After a Windows reinstall,
a new account or a PC move the memory cannot be opened, unless you also set the optional recovery passphrase that setup
offers (stored as `recovery.key`, a second wrapping of the same data key without the Windows binding; keep it somewhere safe).
With a recovery passphrase a copied `data\` folder is only as strong as that passphrase (it can be guessed offline), so Max
requires at least 16 characters: use four or more random words.
Type the recovery passphrase at the PIN prompt on the new account, then run `max.exe --set-pin` to bind a new PIN there.
Passphrase vaults keep working unchanged, and a Python Max can still open the vault files.

**What Max remembers.** The model saves facts about you with its `remember` tool, and as a safety net Max also keeps clear
personal statements ("my name is ...", "I like ...", "I live in ...", "remember that ...") that the model did not save
itself; it never keeps a sentence that mentions a password, PIN, code or card/account number, or holds a long number. Say "forget <fact>" to drop one, or "forget everything about me" (Max asks you to confirm first). Facts and the
recent-days notes are deflated before they are encrypted, so the vault stays a few kilobytes.

**Clearing caches.** `max.exe --clear-cache` (or "clear your cache", which asks first) deletes the cached stock voice phrases in
`cache\tts` (they are made again when needed). It never touches `data\` or your memory.

## Tests

`build.bat test` runs the unit tests. Test executables (in `build\bin`): `max_tests`, `max_brain_tests` (run from the
repository root), `max_gate_tests`, `max_gate_parity`, `max_ears_tests`, `max_app_tests`, `max_tts_tests`,
`max_desktop_tests`, `max_gui_tests`, `max_ask_tests`. Tests that need the speech models read them from the `MAX_MODELS_DIR` environment
variable (default `dist\Max\models`) and skip with a message when they are absent. The corpora and fixtures under `tests\`
are committed; the Python scripts in `tools\` that once regenerated them need the retired original implementation and fail
immediately with a message (see `docs\reference\` for the reference sources).

## Limitations

- Windows 11 x64 only; English speech models only.
- Recognition is Moonshine only (no Whisper fallback).
- Claude access needs the Claude Code CLI and a logged-in subscription (`claude login`).
- The ElevenLabs voice needs a key and a network; offline it falls back to the Windows voice.
- Barge-in switches itself off when the speakers are loud enough that your voice cannot be told from Max's.
- Computer control acts with your user's rights; the gate reduces, but cannot remove, the risk of automating a PC.
