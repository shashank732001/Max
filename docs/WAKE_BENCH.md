# Wake / echo benchmark (max_wake_bench --ref)

Offline: no microphone, no speakers.  Replays recordings of this laptop's real microphone + WASAPI loopback (`build\echo_bench\rec_*.dump`,
made by `max_echo_rec`), mixes owner clips (`build\echo_bench\owner\*.wav`) into the microphone digitally, passes the result through a front end,
then through the real wake chain (Silero VAD -> Segmenter -> Moonshine -> WakeMatcher + keyword spotter).  "Hit" = the wake chain woke on the clip.

## Fronts (`--front a,b,...`)

| name | what it is |
|---|---|
| `max` (= `none`) | the raw microphone, as `capture_mode = "max"` delivers it |
| `dsp`, `dsp1`, `dsp2` | `ears::DspAec` from src/ears/dsp_aec.cpp, the same code the product runs: Voice Capture DSP, AEC + NS, AES 0 / 1 / 2, loopback replayed with its original time stamps |
| `dsp+lift` | `dsp` followed by the product's `QuietLift` |
| `lift`, `agc`, `hpNNN`, `preNN` | older experiments |

## Cases

- Media: three recordings with media at three levels (`rec_full`, `rec_m10`, `rec_m20`) plus `rec_music_full` (music only, used for false wakes and echo reduction).
  Owner clips mixed in at `--snr` dB relative to the echo at the microphone.  With the media level fixed, SNR is the voice level: 6 = loud, 0 = normal,
  -6 / -12 = quiet / very quiet next to the movie.
- Quiet room: `--quiet PEAK_DB,...` puts the owner clips at that absolute peak level (dBFS, -12 = normal speech, -24 / -30 / -36 = quiet) over synthetic pink
  room noise (`--room-db`, default -68 dBFS RMS = the recorded laptop's noise floor), silent reference.  Also prints wakes on the room alone.
- Echo reduction: mic vs front-end output energy over the media-alone pass (first 3 s skipped), per recording.

## Rerun the baseline

Build first (`...\scratchpad\build_locked.ps1 test`, or `build.bat`).  From `C:\Users\shash\playground\max-cpp` (about 2.5 minutes in total):

```
set B=build\echo_bench
build\bin\max_wake_bench.exe --ref %B%\rec_full.dump,%B%\rec_m10.dump,%B%\rec_m20.dump,%B%\rec_music_full.dump --owner %B%\owner --snr 6,0,-6,-12 --front max,lift,dsp,dsp+lift --chunk 4 --quiet -12,-30,-36,-42,-48,-54 --threads 2 > %B%\run1.txt
build\bin\max_wake_bench.exe --ref %B%\rec_moderate50.dump --owner %B%\owner --snr 6,0,-6,-12 --front max,dsp,dsp1,dsp2 --chunk 4 --threads 2 > %B%\run2.txt
```

`build\echo_bench\baseline_2026-12-02.txt` is these two runs plus a summary.  The same through the wrapper:
`tools\echo_bench.ps1 -BenchArgs '--front max,dsp --chunk 4 --snr 6,0,-6,-12 --quiet -12,-30,-36,-42,-48,-54'`.

New recording (50 s, word-free, moderate; plays through the speakers at the current system volume):

```
python -c "import wave,numpy as np;w=wave.open('build/echo_bench/media_music_full.wav');x=np.frombuffer(w.readframes(w.getnframes()),'<i2')[:800000]*0.316;o=wave.open('build/echo_bench/media_moderate50.wav','wb');o.setnchannels(1);o.setsampwidth(2);o.setframerate(16000);o.writeframes(x.astype('<i2').tobytes());o.close()"
build\bin\max_echo_rec.exe --play build\echo_bench\media_moderate50.wav --out build\echo_bench\rec_moderate50.dump
```

## Caveats

- Owner clips are SAPI TTS (David / Zira, two rates), not the owner's voice: wake hit rates are biased (clean, no breath/room, one voice character).
  Real-voice clips would need new recordings of the owner.
- The recordings were made 2026-11-25 at one system volume; the media narration itself contains "max" / "match" / "months", so false wakes on the media are a stress test.
- A fresh DSP is created for every case, so it converges from scratch inside each 80 s recording (same as right after Max starts).
- The bench stops at the DSP: the product's later echo gate / near-end logic is not replayed.

## 2026-12-02 tuning (quiet / normal "Max" wakes, last night's false wakes)

Front of record is `max` (`capture_mode = "max"`); `lift` is `max` + the product's `QuietLift`, which the product also runs in that mode.  `dsp_aec` code is untouched.
Same runs as above (`--front max,lift`, media at 6 / 0 / -6 / -12 dB, quiet room, 314 s of media alone); outputs in `build\echo_bench\tune\`.
Bench changes: `--cfg wake.key=value,...` (config overrides), `--standalone 0|1`, `--second-look 0|1`, `--no-media`, `--lift-floor/--lift-engage/--lift-max`, `--clip-floor`, `--room-db`;
the quiet-room cases now run as the product does in a quiet room (no media chunking, no media rules: the old rows were judged with `media = true`; "room alone" 0 wakes either way).
Command: `tune\run.sh EXE OUT [args]` (media + quiet) or `tune\runq.sh` (quiet only); final = `--standalone 1 --lift-floor -58` (all other values are the new code defaults).

| # | change | kept | media hits 6 / 0 / -6 / -12 dB (max) | media false wakes (314 s) | quiet-room hits (max) -48 / -54 dBFS | quiet-room hits (lift) -48 / -54 dBFS |
|---|---|---|---|---|---|---|
| 0 | baseline (baseline_2026-12-02.txt) | | 26 / 22 / 18 / 12 of 38-40 | 1 | 13 / 0 of 23 | 9 / 0 |
| 1 | F1: media hit needs transcript score >= 55 and offset >= 0 | yes | 23 / 22 / 18 / 12 | 1 | 13 / 0 | 9 / 0 |
| 2a | M1 idle VAD 0.30 / 0.18 / 96 ms everywhere | no | 20 / 18 / 18 / 12 (of 36-38) | 2 | 15 / 0 | 10 / 0 |
| 2b | same, 0.32 / 0.20 | no | 20 / 18 / 18 / 11 | 2 | 14 / 0 | 10 / 0 |
| 2c | `idle_count_neg` + 96 ms at 0.38 / 0.23 | yes (harmless) | 23 / 22 / 18 / 12 | 1 | 13 / 0 | 9 / 0 |
| 2d | 0.30 / 0.18 only without speakers (`idle_vad_threshold_quiet`) | yes | 23 / 22 / 18 / 12 | 1 | 15 / 0 | 10 / 0 |
| 3 | M2 `kws_standalone` (quiet: -51 dBFS 22 -> 30 -> 35 %) | yes | 23 / 21 / 18 / 11 (media: no standalone clips, noise +-1) | 1 | 15 / 0 | 10 / 0 |
| 3b | media "second look" (clip around a rejected hit gets its own wake check) | yes | 25 / 21 / 18 / 11 | 1 | 15 / 0 | 10 / 0 |
| 4 | M4 `mic_lift_floor_db` -50 -> -58 (engage stays -32) | yes | unchanged | 1 | 15 / 0 | **19 / 5** (full run: 18 / 5) |
| 4b | `condition_floor_db` -58 (clip conditioning) | no (identical to 4; key kept, default -50) | | | | 19 / 5 |
| 4c | lift floor -62, engage -40 | no (-48: 17) | | | | 17 / 6 |
| 5 | M5 bare MAX threshold 0.10 -> 0.07, boost 1.5 -> 2.0 | no (no change in any cell) | same | same | same | same |

Final (`max` / `lift`): media 25 / 21 / 18 / 11 of 38-40 and 25 / 21 / 18 / 12; quiet room (23 clips per level) -42 100 / 91 %, -45 87 / 96 %, -48 65 / 78 %, -51 35 / 43 %, -54 0 / 22 %, room alone 0 wakes;
media alone 1 wake in 314 s (rec_m20 "Max bean was released in 2001": the transcript itself says "Max" at the start, unchanged by this work), word-free rec_moderate50 0 wakes in 54 s and
wake hits 8/8, 8/8, 8/8 (was 6/8), 7/9.  Louder room (`--room-db -60`): -48 dBFS is 0 % for `max` and 4 % for `lift` with floor -50 and -58 alike, 0 wakes on the room alone.
Not met: media hits at 0 / -6 dB did not rise (22 / 18 -> 21 / 18).  Those misses are the film's speech winning the transcript and the spotter hearing nothing (`--verbose`); the
only lever that is left is the spotter (M5 changed nothing).  The +6 dB loss from 26 to 25 is the price of F1: three of the old hits were empty-transcript wakes, the class that woke him under the film.
Quiet-room false wakes stayed 0 in every run.  Caveats: SAPI voices, one noise recording, 23 clips per cell (+-10 points); the -54 dBFS cells need `lift` (the lift engages at -58 now).

## Raw capture AEC (2026-12-02): does a linear microphone path let the canceller work?

Hypothesis: the shared-mode mic is vendor-processed (NS / AGC / beamforming), so mic vs loopback is nonlinear; open it RAW (`AUDCLNT_STREAMOPTIONS_RAW`) and the NLMS (or the Voice Capture DSP) can cancel.
Result: **no.  Raw capture is accepted on this laptop but gives no echo reduction; nothing was made selectable and `capture_mode = "max"` is unchanged.**

Tools (all opt-in, product path untouched): `CaptureOptions::raw` (src\audio\capture.*, nothing in the app sets it); `max_echo_rec --raw 1` (records the mic RAW; also prints whether RAW was accepted and the effect list);
`max_wake_bench --front aec` (the product's NLMS `EchoCanceller` on every frame, i.e. what a "raw_aec" mode would run) and, for every front, the median per-32 ms block reduction next to the energy ratio ("echo reduction" line).

Device: default mic "Microphone Array" (Intel Smart Sound, 48 kHz 2 ch float).  Plain stream effect list: AEC, NS, AGC, OEM 6f64adce, 6f64adc4 all ON.  With RAW requested `SetClientProperties` is accepted and the effect list comes back empty
(so Windows did bypass its effects; the endpoint's registry property RawProcessingSupported reads 0, so the driver's own firmware path is not bypassed).

Recordings (never committed; `build\echo_bench\raw\`): 25 s each, film narration (`media_m10`, -30 dBFS) and music (`media_moderate50`, -30 dBFS), system volume 81 %, plain vs raw mic, mic + loopback in one dump.
Single-talk blocks = every loud block of the media-alone pass after 3 s (nobody talking).

| recording | mic stream | stock NLMS (recorder) | `aec` front, energy / median block | `dsp` front, energy / median block |
|---|---|---|---|---|
| film | plain | -1.2 dB | -0.6 / -1.8 dB | +1.8 / +7.4 dB |
| film | raw | -1.4 dB | -0.5 / -0.3 dB | +1.2 / +4.2 dB |
| music | plain | -6.7 dB | -0.1 / -0.9 dB | -0.1 / -0.7 dB |
| music | raw | -8.6 dB | -0.0 / -1.5 dB | +1.4 / +3.5 dB |

Target was >= 15 dB: missed by about 14 dB in every row.  Why (offline, same dumps): waveform cross-correlation of mic against the best-lag loopback is 0.02 to 0.05 over 4 s windows (0.06 to 0.1 median, 0.37 max over 0.25 s windows, 150-600 Hz), coherence 0.01 in every band, in raw and plain alike;
the 100 Hz envelopes do correlate (0.4 at about 100 ms), so the echo is there (mic about 13 dB under the loopback) but its waveform is not predictable from the loopback.  The mic-to-loopback band ratios of raw and plain differ by 1-2 dB only.
The loopback itself is 12 dB louder than the file (a render-side effect), and the speaker-protection / hardware DSP after the loopback tap and the mic-array firmware are outside Windows' RAW switch.
Alignment is not the problem: shifting the reference time stamps by -80 to +200 ms moves the `dsp` front only between +0.7 and +1.5 dB (energy; median block +0.8 to +6.8 dB), and the NLMS finds its own delay (-0.5 dB at every shift).

Owner-clip wake hits (SAPI clips mixed at SNR +6 / 0 / -6 / -12 dB, 4 clips per cell, so +-25 points; media alone 0 false wakes in all 12 runs):

| recording | front | hits +6 / 0 / -6 / -12 |
|---|---|---|
| film plain | max / aec / dsp | 2 3 1 1 of 4 / 2 2 1 0 / 1 1 1 0 |
| film raw | max / aec / dsp | 4 2 2 0 / 4 2 0 0 / 3 1 1 0 |
| music plain | max / aec / dsp | 3 3 3 2 / 3 3 1 0 / 3 3 2 0  (3 3 3 4 clips) |
| music raw | max / aec / dsp | 4 4 2 1 / 4 4 1 0 / 4 3 0 0 |

Raw capture itself does not change the plain-front rate beyond that noise; `aec` and `dsp` never beat `max` and lose at -6 / -12 dB, as in the 2026-11-25 baseline.
Conclusion: on this laptop no linear canceller (NLMS, DSP) can remove the speaker sound, raw or not.  What remains is the suppressor route (spectral subtraction driven by the loopback, ECHO_NOISE_PLAN section 4), the speaker veto, or an external reference; raw capture is worth retrying on a USB / headset mic.
Reproduce: `max_echo_rec --play X.wav --out D.dump --raw 1`, then `max_wake_bench --ref D.dump --owner build\echo_bench\owner --snr 6,0,-6,-12 --front max,aec,dsp --chunk 4` (rename the dump so it does not contain "music": those are skipped for owner clips).


## Speaker-voice veto (2026-12-02)

Max must never act on speech that came out of the laptop's own speakers.  `src/ears/speaker_veto.*` compares a wake / command utterance with the WASAPI loopback of the same time span
(`EchoGate::loopback()`, a 10 s ring that is always filled while the loopback runs): log band-energy envelope correlation (20 mel-ish bands, 8 ms hop, lags -100..600 ms) and, from correlation 0.30, the loopback decoded with the wake
model (veto when it holds the wake phrase, or 85 % of the microphone transcript words).  Veto = correlation >= 0.78 OR transcript match.  Only runs when the loopback RMS over the span is >= -50 dBFS (quiet room: no decode, no change).
Points: A = wake match final in `Ears::wait_for_wake`; B = `listen` / `listen_reply` transcript, the dangling-sentence extensions and the continuation watch.  Barge-in (`listen_interrupt`) is not covered.
Each decision is a `veto` line in wake.log (speakers dBFS, correlation, lag, transcript match, overlap).  Config: `[audio] speaker_veto`, `speaker_veto_corr`, `speaker_veto_assist`, `speaker_veto_text`, `speaker_veto_playing_db`.

Bench (`max_wake_bench --ref ... --owner ... --snr 6,0,-6,-12 --front lift --chunk 4 --quiet-clips 1 [--veto 1] [--speaker 1] [--veto-corr X --veto-assist X --veto-text X]`; 5 recordings, 367 s of media, 48 owner clips, ~48 events per SNR).
`--speaker 1` plays the owner clips through the speakers instead: into the loopback, and into the microphone 96 ms later (the recording's own echo delay), high-passed and soft-clipped, at the SNR relative to the echo, on top of the real media echo.

| case | veto | +6 | 0 | -6 | -12 | media-alone false wakes |
|---|---|---|---|---|---|---|
| owner voice, hits | off | 30 | 29 | 26 | 16 | 1 |
| owner voice, hits | on (corr 0.78, text 0.85) | 32 | 29 | 26 | 17 | 0 |
| speakers say "Max ..." (clips played), acts | off | 20 | 17 | 8 | 0 | 1 |
| speakers say "Max ..." (clips played), acts | on | 2 | 8 | 3 | 1 | 0 |

(Hit counts differ in the denominators by 0-3 events because events a media-alone wake covers are excluded; the owner rate is unchanged within noise.  Earlier settings: text 0.6 cost the owner 1 / 3 / 4 / 1 hits; corr 0.62 cost 0 / 1 / 4 / 4.)
Facts that set the thresholds: this laptop's real media echo correlates with its loopback only 0.51-0.78 (nonlinear vendor path), the owner's utterances over media reach 0.72 (median 0.36), speaker clips median 0.59 (max 0.79), the one media-alone false wake ("Max bean was released ...") 0.71.
So the envelope alone cannot separate them; the 0.78 cut vetoes only near-copies and the transcript carries the rest.  **Not zero**: 12 of 48 speaker-clip wakes still got through at 0 dB (8) and -6 dB (3), when the keyword spotter woke on audio whose transcript did not match the loopback's.
Cost: one extra Moonshine decode of the loopback span only when the loopback plays and the envelope correlation is >= 0.30; no decode in a quiet room.
