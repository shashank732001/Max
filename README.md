# Max, native C++ port

This folder holds the native C++ rewrite of Max, the Windows voice assistant. The Python version in the sibling folder
`max` is the one that works today. This port is in progress, and its goal is a smaller, lighter build: no Python
runtime, no `.venv`, and a smaller memory footprint.

## Status

- **Built and tested:** the core library, the encrypted vault and memory (byte-compatible with the Python version in
  both directions), audio capture and playback, voice activity detection, Moonshine speech-to-text, the wake matcher,
  the Claude CLI driver, voice output (ElevenLabs and the offline Windows voice), the interruption detector, the
  desktop tools, the risk gate, and a console app (`max.exe`) that joins listening, Claude, memory and voice.
- **Computer control is switched off in this build.** The C++ risk gate matches the Python gate on the full comparison
  corpus, but its review (`docs/GATE_REVIEW.md`) is not finished, so `max.exe` only exposes the memory tools.
- **Not started:** the window, tray icon and start-with-Windows.

The Python version is the usable assistant today.

## Build

Requirements:

- Windows, 64-bit (x64)
- Visual Studio 2022 with the C++ toolset (MSVC) and a Windows SDK. The plan was verified with Visual Studio 2022
  Community 17.14 and MSVC 14.44.

Build from a terminal in this folder:

```bat
build.bat
```

`build.bat` sets up the Visual Studio environment for that run only, fetches the third-party dependencies if they are
missing, and builds the Release configuration. `build.bat test` also runs the unit tests and the vault cross-check.
`build.ps1` is an equivalent PowerShell script.

## Dependencies

All third-party code is in `third_party\`. `third_party\fetch.ps1` downloads each library from its official release
page and checks it against a pinned SHA-256 digest before unpacking. The libraries are:

| Library | Version | Used for |
|---|---|---|
| ONNX Runtime | 1.28.2 | Silero voice activity detection |
| sherpa-onnx | 2.0.1 | Moonshine speech-to-text (C API) |
| nlohmann/json | 3.12.0 | JSON |
| toml++ | 3.4.0 | `config.toml` |
| miniz | 3.1.2 | Deflate for vault payloads |
| Argon2 (reference) | 20190702 | Argon2id key derivation |
| doctest | 2.5.3 | Unit tests |
| PCRE2 | 10.49 | Regular expressions for the risk-gate port |

Windows APIs are used directly where possible: WinHTTP, WASAPI, CNG (AES-GCM, SHA-256, HMAC) and DPAPI.

Speech models are not copied into this folder. The programs read the Moonshine and Silero model files in place from the
Python Max folder. That location is set by the `MAX_PY_DIR` CMake variable, and the model paths can be given with
`--models` and `--silero`.

## Using it today

Use the Python version in `..\max` for everyday use. See that folder's `README.md` for setup and running. This C++ folder
is for development and testing of the port.
