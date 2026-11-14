# Third-party dependencies

Everything is fetched by `third_party\fetch.ps1` from the official release page below, verified against the
SHA-256 recorded here (the script aborts on a mismatch), and unpacked into its own directory. Nothing downloaded
is ever executed; the build only links the libraries and copies two runtime DLLs next to the executables.
`downloads\` and the unpacked directories are build inputs and are git-ignored.

| Component | Version | License | Used for | Official source | SHA-256 |
|---|---|---|---|---|---|
| ONNX Runtime (win-x64 zip: headers, import lib, `onnxruntime.dll`) | 1.28.2 | MIT | Silero VAD | https://github.com/microsoft/onnxruntime/releases/download/v1.28.2/onnxruntime-win-x64-1.28.2.zip | `c4eedd29489d5feca21866d054638416f3655bf6b18851b3b6b85c8313e95c35` |
| sherpa-onnx (win-x64 shared, MT CRT, Release, no-tts) | 2.0.1 | Apache-2.0 | Moonshine speech-to-text (C API) | https://github.com/k2-fsa/sherpa-onnx/releases/download/v2.0.1/sherpa-onnx-v2.0.1-win-x64-shared-MT-Release-no-tts.tar.bz2 | `a644dfe2f7944afec9a356d2557c0452380f20ffcf2f8c704653cfce37558596` |
| nlohmann/json (single header `json.hpp`) | 3.12.0 | MIT | JSON | https://github.com/nlohmann/json/releases/download/v3.12.0/json.hpp | `aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63` |
| toml++ (single header `toml.hpp`) | 3.4.0 | MIT | `config.toml` | https://raw.githubusercontent.com/marzer/tomlplusplus/v3.4.0/toml.hpp | `6b5172ad4dd6519aec67b919181fa7a38a2234131e5b2afa232dfe444819783e` |
| miniz (amalgamated source zip) | 3.1.2 | MIT | raw deflate/inflate for vault payloads | https://github.com/richgel999/miniz/releases/download/3.1.2/miniz-3.1.2.zip | `f0446d863f9c19926ad9483c523fdc42e42b8d4a6a431d27e09d49c79a140d9a` |
| phc-winner-argon2 (reference implementation, source tarball of tag 20190702) | 20190702 | CC0-1.0 / Apache-2.0 | Argon2id (byte-identical to argon2-cffi) | https://github.com/P-H-C/phc-winner-argon2/archive/refs/tags/20190702.tar.gz | `daf972a89577f8772602bf2eb38b6a3dd3d922bf5724d45e7f9589b5e830442c` |
| doctest (release tarball, uses `doctest/doctest.h`) | 2.5.3 | MIT | unit tests | https://github.com/doctest/doctest/releases/download/v2.5.3/doctest-v2.5.3.tar.gz | `eb4a39729d091e43d4d593888bf4d145ee9a0f0e13f7404484b6f2fb60d5d50f` |
| PCRE2 (release tarball, 8-bit library built from source, static, UTF + UCP, no JIT; builds via `third_party\pcre2\CMakeLists.txt`) | 10.49 | BSD-3-Clause (with the PCRE2 exemption) | regexes of the risk-gate port (look-around, Unicode classes) | https://github.com/PCRE2Project/pcre2/releases/download/pcre2-10.49/pcre2-10.49.tar.gz | `929f0b20e62879252a15886b06c89f1edef61a363cbd5826fb041080a5e557ae` |

Hash provenance: the ONNX Runtime, sherpa-onnx, doctest and miniz digests equal the digests GitHub publishes for
those release assets. GitHub publishes none for `json.hpp`, `toml.hpp` and the argon2 tag archive, so those three were
pinned on first download (trust on first use); re-verify them against the upstream tag if this ever matters more.

Windows components used straight from the SDK (no download): WinHTTP, WASAPI/MMDevice, CNG (`bcrypt.h`: AES-256-GCM,
SHA-256, HMAC, random), DPAPI (`dpapi.h`), `NormalizeString`.

Runtime DLLs shipped next to `max_listen.exe` / `max_tests.exe`: `onnxruntime.dll` (the official 1.28.2 build; it is the
same version sherpa-onnx 2.0.1 was built against and Moonshine runs on it) and `sherpa-onnx-c-api.dll`. The sherpa
package's own copy of `onnxruntime.dll` is deliberately not used, so there is exactly one ONNX Runtime in the process.

Model files are not committed: `tools\fetch_models.ps1` downloads them (Moonshine from the sherpa-onnx `asr-models` release,
Silero VAD from the official Silero repository) into `models\`, and `tools\make_dist.bat` copies them into `dist\Max\models`.  Tests and tools read them from `MAX_MODELS_DIR` (environment) or the CMake cache variable of the same name.

PCRE2 digest equals the SHA-256 GitHub publishes for the release asset (checked via the releases API).
