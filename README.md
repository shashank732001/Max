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
sherpa-onnx `asr-models` release and the Silero repository, and verifies every file by SHA-256.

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

On first start Max asks you to choose a passphrase and creates the vault in `data\`.

## Configuration

Settings live in `config.toml`. The app looks for it in the working folder, then next to the executable; the folder that
holds it is the config root, and `data\` and `models\` are resolved under it (relative paths in the file are relative to
that folder). Every key is optional; `config.example.toml` lists them with their defaults. Notable keys:

- `[brain] cli_path`: the Claude Code CLI. Resolution order: this key (relative to the config root), `claude\claude.exe`
  next to the executable, the `MAX_CLAUDE_CLI` environment variable, `PATH`. `cwd` is the agent's working folder
  (default: your home folder, never Max's own folder).
- `[wake] names`, `aliases`, `threshold`, `silence_ms`: how you call Max.
- `[stt] moonshine_model` and `moonshine_wake_model`: `base` or `tiny`. `download_root` overrides `models\`.
- `[tts] voice_id`, `model_id`, `offline_voice`: voices. The ElevenLabs key is stored in the vault, never in this file.
- `[gate] profile` (`relaxed` or `strict`), `allow_security_changes`, `extra_confirm_tools`.
- `[app] barge_in`, `barge_in_sensitivity` (`low`, `normal`, `high`), `followup_window_s`, `chimes`.

## Permissions and safety

Every tool call Claude wants to make passes through the risk gate before it runs. The gate allows, denies, or asks for a
spoken confirmation depending on the action: with the default `relaxed` profile Max acts on its own and asks only before
deletions and sending things; `strict` asks more. Max's own files (the install folder, `data\`, `models\`, `claude\` and
`config.toml`) are protected from the tools, the vault is unreadable to them, and turning off the firewall, antivirus or
UAC, adding accounts and similar security changes need a spoken yes unless `allow_security_changes` is true. Task/agent
and screen-control or browser-automation tools are refused at start-up. The gate's design and rulings are in `docs\reference\`, and
its review is in `docs\GATE_REVIEW.md`.

## Memory and the remembered passphrase

Memory is a vault in `data\`: `vault.key` (the passphrase-derived key material, Argon2id), `core.mem` (long-lived facts),
`week.mem` (recent activity, summarised and compacted), `secrets.mem` (for example the ElevenLabs key), plus
`audit.log` and `max.log`. Everything sensitive is encrypted with AES-256-GCM. The passphrase is never stored in the clear:
if you choose "remember" at unlock, a copy is bound to your Windows account with DPAPI (`unlock.dpapi`), so the same user on
the same machine unlocks automatically; delete that file to make Max ask again. `unlock.fail` counts wrong attempts. There is
no recovery from a lost passphrase: keep a backup copy of `data\` somewhere safe.

## Tests

`build.bat test` runs the unit tests. Test executables (in `build\bin`): `max_tests`, `max_brain_tests` (run from the
repository root), `max_gate_tests`, `max_gate_parity`, `max_ears_tests`, `max_app_tests`, `max_tts_tests`,
`max_desktop_tests`, `max_gui_tests`. Tests that need the speech models read them from the `MAX_MODELS_DIR` environment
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
