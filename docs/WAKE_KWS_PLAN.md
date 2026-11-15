# Acoustic keyword spotter for "Max"

Status: built (see README, "Acoustic wake word", and `[wake] kws` in config.example.toml). Model: sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01 (Apache 2.0, release tag kws-models, archive SHA-256 f170013b4716e41b62b9bfd809687c207cef798ef9bc6534d524e17af9b6561a). The plan below is the original; the decision rule differs: a bare "Max" hit is corroborated by the transcript (see src/wake/kws_policy.cpp).

Why: the text wake (VAD, Moonshine, matcher) has to guess a lone "Max" from one syllable with no context. A streaming keyword spotter
decides on the sound directly and does not depend on what Moonshine writes.

Plan:
1. Model: an open-vocabulary streaming zipformer from the sherpa-onnx `kws-models` release
   (https://github.com/k2-fsa/sherpa-onnx/releases/tag/kws-models). The asset list could not be read from the release page in this session; check the
   English entries (the gigaspeech zipformer 3.3M model is the expected one), their size and licence before anything is added to
   `tools\fetch_models.ps1` with a pinned SHA-256.
2. API: `SherpaOnnxKeywordSpotter` in the vendored 2.0.1 C header (`SherpaOnnxCreateKeywordSpotter`, `CreateKeywordStream`, `IsKeywordStreamReady`,
   `DecodeKeywordStream`, `GetKeywordResult`, `ResetKeywordStream`).
3. Keywords file: one line per keyword, BPE tokens then `@NAME`, e.g. `▁M AX @MAX` and `▁HE Y ▁M AX @HEY_MAX`, with optional per-keyword boost (`:2.0`)
   and threshold (`#0.25`). The tokens come from the model's `tokens.txt` / bpe model (`sherpa-onnx-cli text2token`).
4. Wiring: a second consumer of the mic frames in `Ears::wait_for_wake` (idle only), run in the same listening thread; a keyword hit counts as a wake
   exactly like a text match (remainder empty, then the usual "Yeah?" path). Config: `[wake] kws = false`, `kws_threshold`, `kws_boost`.
5. Acceptance: enable by default only if, with `max_wake_bench` (extended to feed the spotter), the hit rate on the bare "Max" / "Hey Max" set rises
   and the negative set (420 clips, including "Mac", "mix", "next", "Max Payne") gives no extra false wakes.
