# Personal wake-word model for Max (openWakeWord, reusing Triton's pipeline)

Status: plan only. Written 2026-12-02 from a read-only look at `C:\Users\shash\playground\TritonBundle\Voice Assistant` (called `TV` below).
Nothing in `src/` was touched.

## 0. What Triton does (facts found)

| Piece | Where (under `TV`) | Notes |
|---|---|---|
| Recorder | `record_samples.py` (Tk window, sounddevice, 16 kHz mono WAV) | Prompts read on screen; `--more` (quiet/far), `--far` (spoken prompts, walk away), `--test` (held-out set, never uploaded). Imports `assistant.py` only for `BASE_DIR, FRAME_SIZE, SAMPLE_RATE, find_mic` and refuses to record unless the "Rapoo" mic is found (`--any-mic` overrides). |
| Takes | `voice_samples\hey_triton\` : positive 255, negative 98, live 54 (saved real wakes), test 32, other_voices 12 | Same layout for hey_echo / hey_nova (50 pos + 22 neg each). `commands\` has 56 saved command clips. |
| Training | `cluster_training\` : `setup.sh`, `train.slurm`, `train_v100.slurm`, `train_hey_nova.py`, `my_voice.py`, `download_data.py`, `apply_patches.py`, `preflight.py`, `config.sh` | Port of the openWakeWord 2026 Colab notebook, split for a Slurm cluster whose GPU nodes have no internet. A100 (or V100), `--time=06:00:00`, observed ~1.5-2.5 h per phrase. Everything lives in `$WORK/hey_nova` (about 25-40 GB). Logs: `models\wakeword_*.log`. |
| Synthetic data | Piper `en_US-libritts_r-medium.pt` via `piper-sample-generator` | 12 000 train + 2 000 val clips (75 % positive-phrase side), many speakers; plus openWakeWord auto-generated sound-alikes and a hand list `NEGATIVE_PHRASES` per phrase in `train_hey_nova.py` (a dict keyed by phrase: **"max"/"hey max" are not in it yet**). |
| Negatives | ACAV100M precomputed features (2000 h, 10 % train / 1 % val), adversarial negative clips, the owner's own `negative\` takes (6 augmented copies each) | |
| Augmentation | MIT room impulse responses, 1 500 FMA music tracks as background, and (`my_voice.py`) each owner take x120 copies: speed 0.85-1.15, band-limit "other mic", RIR, gain 1/30..2.5x, music / own babble / hiss / rumble at 0-30 dB SNR, 5 % clipping, random placement in a 2 s clip | |
| Model | `WakewordModel`: Flatten(16x96) -> 2x [Linear 256, LayerNorm, ReLU] -> Linear 1 -> sigmoid, exported ONNX opset 14, input `onnx::Flatten_0 [batch,16,96]`, output `output [batch,1]`, about 1.8 MB | 3-stage curriculum (100 000 + 10 000 + 10 000 steps, lr 1e-4/1e-5/1e-6, negative weight ramps to 1500, doubles if fp/h above target). The snapshot with the best "your_voice" recall among those with <= 4 false alarms/h is exported. |
| Verifier | `train_voice_check.py` -> `models\hey_triton_verifier.pkl` (50 KB) | See section 3. |
| Streaming | `assistant.py` ~L845-940, `wake_check.py` | See section 4 / 6. |
| Result | 32/32 held-out takes, 0 false wakes on 218 clips (per owner) | |

## 1. Findings: can we train on THIS laptop?

Checked: i5-1135G7 (8 threads), 16 GB RAM, Intel Iris Xe only (no NVIDIA, `nvidia-smi` absent), 120 GB free on C:, Python 3.13 only
(`py -0` shows just 3.13). Torch 2.9.1 CPU exists but only in the Triton `.venv` (`TV\.venv`, has onnxruntime 1.31, scikit-learn 1.9, openwakeword 0.6, no torch there; torch is in the global Python).

Verdict: **do not train locally.**
- `piper-phonemize` (needed by the Piper generator) has no wheels for Python 3.13 (Triton's own `setup.sh` insists on 3.9-3.12).
- 12 000 Piper clips + augmentation + 120k MLP steps against a 17 GB ACAV feature file on 8 laptop threads is a day-plus, not hours, and the ~25 GB download has to be redone.
- The cluster setup from Triton is probably still in place (`$WORK/hey_nova`: venv, ACAV, RIRs, FMA, piper voice). Phrase-specific work is only the generation step plus training, 1.5-2.5 h per phrase on A100.
- Fallback if the cluster is gone: free Colab T4 with the original notebook (github.com/alfiedennen/openwakeword-colab-2026), same takes uploaded.

What CAN run locally (cheap, CPU, in the Triton venv): the verifier (`train_voice_check.py`, minutes), `wake_bench.py` style evaluation, the JSON export.

## 2. Plan A: recording session (owner, about 45 min total, 3 sittings OK)

Goal: enough own-voice takes that the owner outnumbers synthetic voices, as for Triton (255 positives). "Max" is one short syllable and much easier to false-fire than "Hey Triton", so negatives matter more.

Targets (train set, uploaded) plus a held-out **test** set per phrase (kept on the laptop, never uploaded, used for the final score):

| Set | Count | Condition mix |
|---|---|---|
| "Hey Max" | 150 train + 30 test | 40 normal, 20 quiet, 10 near-whisper, 20 louder/quick, 20 slow/casual, 20 across the room (3-4 m), 10 across the room quiet, 10 facing away. 30 of the 150 with music/video playing from the laptop speakers (this is how Max is actually used; use the media in the same room/volume you use). |
| "Max" (bare) | 150 train + 30 test | same mix |
| "Max, open Chrome" / "Hey Max, what time is it" (command follows in one breath) | 40 + 10 | normal / quick; trimmed to the wake part by `my_voice.trim` (it splits on a 0.4 s pause, so a run-on command may need the trailing part cut: keep the leading "Max" at the start of the take and rely on `PHRASE_SEC` 0.35-1.5 s; otherwise the take is skipped and reported by the trainer). Takes where a command follows are what `live/wake_*_cmd.wav` already means for Triton. |
| Negatives: near words | 60 | "Mac", "Mack", "maps", "match", "mix", "mask", "marks", "Matt", "relax", "Alex", "Max Payne", "max volume", "maximum", "tax", "backs", "Hey Mac", "hey Matt", "hey Jack"; each 3-4 times, normal and across the room |
| Negatives: normal speech | 60 sentences (~5 s) | the same SENTENCES list as Triton plus 20 about computers/volume/shopping; 10 read from across the room; 10 with TV playing |
| Negatives: room | 6 x 5 s | silence, fan, keyboard typing, laptop fan, a door |

Also keep (free, already written by Max itself): wake clips and near misses Max saves while running; after the model is live, a week of those is round-2 training data (as `voice_samples\hey_triton\live` was for Triton).

Simplest way to record on this laptop: reuse Triton's recorder, adapted. Do NOT run it unchanged (it imports `assistant`, which loads the whole Triton assistant and insists on a specific mic). Steps:
1. Copy `TV\record_samples.py` to `max-cpp\tools\record_wake_samples.py`.
2. Replace the `from assistant import ...` lines by constants: `SAMPLE_RATE=16000`, `FRAME_SIZE=1280`, `BASE_DIR=Path(__file__).parent.parent`, `Downsampler` = identity if the default mic is already 16 kHz else a `scipy.signal.resample_poly`, `find_mic` = `sd.default.device[0]` (the same mic Max uses; in `capture_mode = "max"` Max takes the raw mic, so record with the raw default mic, not a VoiceCapture-processed one).
3. Replace the style/phrase lists: `WAKE_WORD` = `hey_max` or `max`, `SIMILAR` = the near-word list above, `PHRASE` handling: `"max"` -> "Max". Add `--test` (already supported), `--far`, `--more` (already supported). Output dir `max-cpp\voice_samples\<word>\{positive,negative,test}`.
4. Run with Triton's venv, which already has sounddevice, numpy and tk:
   ```
   cd C:\Users\shash\playground\max-cpp
   "C:\Users\shash\playground\TritonBundle\Voice Assistant\.venv\Scripts\python.exe" tools\record_wake_samples.py --word hey_max
   ... --word hey_max --more      (quiet / far / media round)
   ... --word hey_max --far       (walk away; prompts are spoken)
   ... --word hey_max --test      (held-out, do not upload)
   ```
   and the same for `--word max`. Close Max first (it owns the mic), or record with Max paused.
5. Sanity check: peaks printed by the tool (`MIN_PEAK` 200 near / 60 far) and a listen to 5 random takes by the owner (not by this plan).

Privacy: takes stay local until the owner uploads `positive/` and `negative/` to the cluster. Never upload `test/`.

## 3. Plan B: training (cluster, with commands)

One-time prep (laptop): copy Triton's `cluster_training\` to e.g. `max-cpp\tools\wake_training\` and edit **the copy**:
- `train_hey_nova.py` `NEGATIVE_PHRASES`: add
  `"hey max": ["hey mac","hey matt","hey marks","hey mix","hey jack","hey mat","max","hey maps","hey match","hey relax"]` and
  `"max": ["mac","mask","maps","match","marks","matt","mix","relax","maximum","tax","backs","mass","alex","hey mac"]`.
- Consider `MAX_FP_PER_HOUR = 0.5` (a short word is easier to false-fire) and keep `PICK_FP_PER_HOUR = 4`.

Upload and run (PowerShell; same host/paths as Triton's README, adjust user/host):
```
scp -r tools\wake_training iwem119h@tinyx:/home/woody/iwem/iwem119h/cluster_training_max
ssh iwem119h@tinyx "mkdir -p $WORK/hey_nova/my_voice"
scp -r voice_samples\hey_max voice_samples\max iwem119h@tinyx:/home/woody/iwem/iwem119h/hey_nova/my_voice/   # exclude test\
# on the cluster (setup.sh only if $WORK/hey_nova is gone: ~30-60 min, login node):
cd $WORK/cluster_training_max
jid=$(WAKE_PHRASE="hey max" sbatch --parsable train.slurm)
WAKE_PHRASE="max" sbatch --dependency=afterany:$jid train.slurm
squeue --me ; tail -f wakeword_*.log          # watch "your_voice=" and "fp/hr="
```
The script reads `my_voice\<phrase with underscores>\positive\*.wav` (and `live\wake_*_cmd.wav`), so the folders must be named `hey_max` and `max`. Outputs: `$WORK/hey_nova/hey_max.onnx`, `max.onnx`, plus `<name>_output/<name>/positive_test` (synthetic many-voices clips, ~1 500 wavs).

Bring back:
```
scp iwem119h@tinyx:.../hey_nova/hey_max.onnx iwem119h@tinyx:.../hey_nova/max.onnx dist\Max\models\wake\
scp -r iwem119h@tinyx:.../hey_nova/hey_max_output/hey_max/positive_test models\hey_max_many_voices   # for the verifier
```
Verifier (local, CPU, minutes): from Triton's `train_voice_check.py`, copied to `max-cpp\tools\` with the same import trimming as the recorder, `--word hey_max` -> `models\hey_max_verifier.pkl`. It needs `voice_samples\<word>\{positive,negative}`, optionally `other_voices` and the many-voices folder.
Expected time: recording 45-60 min, cluster queue + 2 jobs 3-5 h wall (mostly waiting), verifier 10 min, export + C++ 2-3 days (section 5).

### Verifier internals and export to C++
`openwakeword.custom_verifier_model.train_verifier_model`: sklearn `Pipeline(FunctionTransformer(flatten), StandardScaler, LogisticRegression(C=0.001))` on the **16 x 96 embedding window** (flattened row-major, time-major, 1536 features) collected where the base model scored >= 0.5 on the owner's takes (positives, N=5 windows per clip) vs. negatives (own speech, other TTS voices, the many-voices clips). Confirmed from `hey_triton_verifier.pkl`: scaler mean/scale 1536, LR coef 1536, intercept -4.96, classes [0,1]. At runtime openWakeWord asks it only when the base score >= `custom_verifier_threshold` (Triton: 0.3 = `VERIFIER_GATE`) and **replaces** the base score with `predict_proba[:,1]`.

Port: `p = sigmoid( sum_i coef[i] * (x[i]-mean[i]) / scale[i] + intercept )` with `x` = the last 16 embeddings. Export (run in Triton's venv, which has sklearn):
```python
import pickle, json
p = pickle.load(open("models/hey_max_verifier.pkl","rb"))
sc, lr = p.steps[1][1], p.steps[2][1]
json.dump({"n":1536,"mean":sc.mean_.tolist(),"scale":sc.scale_.tolist(),
           "coef":lr.coef_[0].tolist(),"intercept":float(lr.intercept_[0])},
          open("dist/Max/models/wake/hey_max_verifier.json","w"))
```
Fold `coef/scale` into one weight vector at load time; ~1536 MACs per call. Parse with the nlohmann JSON already in the tree. Verify the C++ score against Python on 20 clips to 1e-4.

## 4. openWakeWord inference parts (for C++)

Files (all Apache-2.0, copy them; none are in Max yet):
- `TV\.venv\Lib\site-packages\openwakeword\resources\models\melspectrogram.onnx` (1.09 MB), `embedding_model.onnx` (1.33 MB). A second copy: `TritonBundle\Triton Launcher\voice-build\stage\openwakeword_models\`.
- Wake model: `TV\models\hey_triton.onnx` (reference; `max.onnx`/`hey_max.onnx` to come).
- Max already ships Silero (`dist\Max\models\silero_vad_v6.onnx`) and `src/audio/vad.*`; reuse it, do not add Triton's `silero_vad.onnx`.

Shapes (read with onnxruntime):
- `melspectrogram.onnx`: in `input [batch, samples]` float32 (**raw int16-scale values**, i.e. float samples x 32768, not -1..1); out `output [time, 1, frames, 32]`. Squeeze to `[frames, 32]`, then `x/10 + 2`.
- `embedding_model.onnx`: in `input_1 [N, 76, 32, 1]`; out `conv2d_19 [N, 1, 1, 96]` -> 96 floats.
- wake model: in `onnx::Flatten_0 [batch, 16, 96]`; out `output [batch, 1]`, already sigmoid.

Streaming pipeline (exactly as `openwakeword/utils.py` `AudioFeatures._streaming_features` and `Model.predict`):
1. Mic frames in Max are 512 samples (`audio::kFrameSamples`); accumulate to **1280 samples (80 ms)** blocks, int16 scale.
2. Keep a raw ring buffer. For each 1280 block run the mel model on the **last (1280 + 480) = 1760 samples** (the extra 160x3 samples give the window overlap); append the returned frames (about 8 per block; check) to a mel buffer (keep last 970 frames; init with ones `(76,32)`).
3. Embeddings: take the **last 76 mel frames** x 32 -> embedding model -> 96-vector. One new embedding per 80 ms block (the library computes the window ending at each 8-frame step; with 80 ms blocks that is exactly one). Append to a feature buffer (cap 120).
4. Wake model input: the **last 16 embeddings** = `[1,16,96]` (1.28 s of context). Score per 80 ms. openWakeWord zeroes the score for the first 5 frames after reset; do the same.
5. Initialisation: openWakeWord pre-fills the feature buffer by embedding 4 s of random int16 noise; use zeros/noise then 5-frame warmup.
6. `reset()` after a wake or a gap: refill the buffers as above.

ONNX Runtime: `CMakeLists.txt` L27 `ORT_DIR = third_party/onnxruntime/onnxruntime-win-x64-1.28.2`, `maxaudio` links `${ORT_DIR}/lib/onnxruntime.lib`, and L117 copies `onnxruntime.dll` next to every target; `dist\Max\onnxruntime.dll` exists. The models are plain opset-14-era ONNX (Triton runs them on ORT 1.31), so the C API / `onnxruntime_cxx_api.h` in the tree runs them unchanged: yes, confirmed feasible. Create one `Ort::Env`-shared session per model, 1 intra-op thread, CPU EP. Cost estimate: mel+embedding ~2-4 ms per 80 ms block on this CPU (to measure), well below Moonshine.

## 5. C++ integration design (do after the other builder's ears/wake changes land)

New: `src/wake/oww.hpp/.cpp` (library `maxwake` gets onnxruntime via `maxaudio`, or put it in `src/audio/oww.*` next to `kws.cpp` because it needs ORT; header-only interface in `src/wake` like `IKeywordSpotter`).

```cpp
struct OwwHit { std::string phrase; float score; int64_t end_sample; bool verified; };
class IWakeModel {            // src/wake/oww.hpp, no ORT in the header
 public:
  virtual ~IWakeModel() = default;
  virtual std::optional<OwwHit> feed(const float* s, size_t n) = 0;  // 512-sample mic frames in; hit when the rule fires
  virtual void set_strict(bool media) = 0;  virtual void reset() = 0;
};
```
Implementation `OwwDetector`: blocker 512->1280, mel/embedding/wake sessions, feature ring, per-phrase list of models (`hey_max`, `max`), optional `Verifier` (JSON), reuse the existing Silero probabilities for the speech check, rule below. Unit tests (doctest): ring/blocker, verifier math vs fixed vectors, rule state machine with scripted scores.

Rule = Triton's, from `assistant.py`:
- frame score `s >= threshold` for `patience` consecutive 80 ms frames (`hits` resets on a low frame).
- normal: threshold 0.5, patience 2. Media (`media_mode_`) or Max speaking: 0.75, patience 3. Screen share: 0.7.
- score above `verifier_gate` (0.3) -> replace by verifier probability (the threshold applies to the replaced score).
- before accepting: speech check: >= 0.24 s (3 frames of 80 ms; with 32 ms Silero frames, 8 frames) with p >= 0.5 in the 2 s before the hit (`wake_check.speech_check`); else ignore + log "wake ignored: no speech".
- on accept: reset buffers, emit wake with the audio ring; save 4 s wake clip. A near miss (best score >= 0.02 in a burst that ended without waking) is saved to `voice_samples\<word>\live\near_<score>.wav`; wake clips as `wake_<score>.wav` (and `_cmd` when a command followed). Budget: 40 MB each, oldest deleted first (Triton's `WAKE_CLIPS_MB`).

Plug-in at `ears.cpp`: `Ears::Deps` gets `std::shared_ptr<wake::IWakeModel> oww;` next to `kws`. `wait_for_wake` already receives every mic frame (the `segmenter_.feed(f.data())` loop, ~L549/634); add `if (d_.oww) if (auto h = d_.oww->feed(frame->samples.data(), ...)) -> woke = true` before / alongside the Silero segmenter. On an OWW hit: wake immediately, start capturing the command from the hit point (the audio after `end_sample`; the same path as the push-to-talk wake at ~L130) so no transcript match is needed. The transcript matcher, `kws` and `kws_policy` stay as: (a) the fallback when no model, (b) an optional confirm (`oww_confirm = "off"` default; `"transcript"` = reject if Moonshine hears a conflicting word and the transcript score < 40 on a command-bearing clip, off by default because Triton's own bench showed confirming with STT hurt recall: `bench/wake_confirm_bench.py`, 25/274 confirmed). The leading "Max" / "Hey Max" still must be stripped from the command transcript: strip by `strip_leading_words(oww.phrase_word_count)` as `command_remainder` does for transcript wakes.

Config (`[wake]`, defaults in `dist\Max\config.toml` commented, `config.example.toml` mirrored):
```
oww = true                       # use the personal wake model when its files exist (default true)
oww_dir = "models/wake"          # melspectrogram.onnx, embedding_model.onnx, <phrase>.onnx, <phrase>_verifier.json
oww_phrases = ["hey_max", "max"] # models to run; first = primary
oww_threshold = 0.5              # per-frame score
oww_patience = 2                 # consecutive 80 ms frames
oww_media_threshold = 0.75
oww_media_patience = 3
oww_verifier_gate = 0.3
oww_min_speech_ms = 240          # Silero speech needed in the 2 s before the hit
oww_confirm = "off"              # off | transcript
oww_save_clips = true            # live/ wake + near-miss clips for retraining
```
Fallback: if any of mel / embedding / a wake model file is missing or ORT fails to load, log one line `wake: oww unavailable (<reason>), using transcript + keyword spotter` and construct `Ears` exactly as today (null `oww`). A missing verifier alone = run without it with the stricter threshold 0.6. Per-phrase threshold overrides allow a stricter `max` (bare) than `hey_max`.

Evaluation (docs\WAKE_BENCH.md, `src/apps/max_wake_bench.cpp`): add `--oww DIR` (mirror of `--kws`; builds `OwwDetector`, feeds each cell's front-end output in 512-sample frames, counts hits). Cells already exist: media recordings (`rec_full/m10/m20`, `rec_music_full`) with owner clips at SNR 6/0/-6/-12, quiet-room peaks -12..-54 dBFS, room-only false wakes. Replace the SAPI owner clips (`build\echo_bench\owner`, 48 files, TTS: biased per the doc's caveat) with the held-out `test\` takes (30 + 30) and the negatives. Report: hit rate per cell for transcript | transcript+kws | oww, and false wakes per hour on the 3 media recordings, the music-only recording, room noise and a long stream of ordinary speech (`--stream`). Acceptance bar (suggested, mirroring Triton): >= 95 % of held-out takes in quiet/normal, >= 80 % at 0 dB media SNR, 0 false wakes on negatives and room, <= 1 false wake per 8 h of media.
Also test via `max_wake_bench` with `--front dsp` etc. so the OWW sees the same AEC-processed frames as the product.

## 6. Honest estimate and risks

Effort: recording 1 h (3 sittings), cluster 1-2 days wall (queue; compute ~4-5 h for both phrases), verifier and export half a day, C++ detector + tests 2 days, ears integration + config + bench mode 1-1.5 days, tuning on live saved clips 2-3 days of calendar time. Total about 1.5 working weeks, mostly waiting on training and live data.

Risks:
1. **"Max" is one short syllable.** openWakeWord models are much weaker on single short words; expect more near-miss false wakes ("match", "Mac", "mix"). "Hey Max" is the safe primary; bare "Max" should start stricter (0.6-0.7) or be verifier-only. Triton's 0/218 false wakes was for a three-syllable "Hey Triton", not a guide here.
2. The 32/32 number was on a hand-picked held-out set from one mic/room. Max uses the AEC/DSP front end and media playback; verify through the bench path, not only raw WAVs.
3. Feature-pipeline drift: the streaming mel (extra 480 samples overlap) differs slightly from offline mel. Mitigation: dump per-block embeddings from Python and compare C++ to 1e-3 before tuning anything.
4. Cluster availability (account/WORK may have expired; ~25-40 GB re-download, 30-60 min on the login node). Fallback Colab T4.
5. Verifier overfits the owner's voice: other household voices won't wake it; that is intended, but a cold or tired voice may drop. Train it on all conditions and keep `verifier_gate` at 0.3.
6. Single-owner takes recorded at a desk mic vs. Max on a laptop with speakers: record far/media takes on the real machine.
7. Training script edits are untested here (not run, nothing executed). Check `train_hey_nova.py` for any "hey_"-specific assumption before submitting a one-word phrase (e.g. Piper generation of a 1-word phrase and the trim `PHRASE_SEC` 0.35 s lower bound may reject very quick "Max" takes).
