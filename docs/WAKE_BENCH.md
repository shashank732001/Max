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
