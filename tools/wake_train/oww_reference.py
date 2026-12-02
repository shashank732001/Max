"""Per-block openWakeWord scores for a 16 kHz mono WAV (padded with 1 s silence each side, fed in 1280-sample blocks).

  python oww_reference.py clip.wav --wake hey_triton.onnx [--verifier v.pkl] [--out ref.json]
  python oww_reference.py clip.wav --wake ... --compare probe_output.txt   # prints max abs diff vs max_oww_probe
Blocks 0-15 are skipped in the comparison: Python seeds its feature buffer with random noise (C++ uses zeros).
"""
import argparse, json, os, sys, wave
import numpy as np
from openwakeword.model import Model

WARM = 16

def scores(pcm, wake, verifier):
    key = os.path.splitext(os.path.basename(wake))[0]  # openWakeWord names the model after the file
    kw = dict(custom_verifier_models={key: verifier}, custom_verifier_threshold=0.3) if verifier else {}
    m = Model(wakeword_models=[wake], inference_framework="onnx", **kw)
    return [float(m.predict(pcm[o:o + 1280])[key]) for o in range(0, len(pcm) - 1279, 1280)]

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("wav"); ap.add_argument("--wake", required=True)
    ap.add_argument("--verifier"); ap.add_argument("--out"); ap.add_argument("--compare")
    a = ap.parse_args()
    with wave.open(a.wav) as w:
        assert w.getframerate() == 16000 and w.getnchannels() == 1 and w.getsampwidth() == 2, "need 16 kHz mono 16-bit"
        pcm = np.frombuffer(w.readframes(w.getnframes()), dtype=np.int16)
    pcm = np.concatenate([np.zeros(16000, np.int16), pcm, np.zeros(16000, np.int16)])
    pcm = pcm[: len(pcm) // 1280 * 1280]  # C++ emits whole blocks only
    base = scores(pcm, a.wake, None)
    final = scores(pcm, a.wake, a.verifier) if a.verifier else base
    if a.out:
        json.dump({"base": base, "final": final}, open(a.out, "w"))
    print(f"{len(base)} blocks, max base {max(base):.4f}, max final {max(final):.4f}")
    if a.compare:
        rows = [l.split() for l in open(a.compare) if l.strip()]
        n = min(len(rows), len(base))
        db = max(abs(float(rows[i][1]) - base[i]) for i in range(WARM, n))
        df = max(abs(float(rows[i][2]) - final[i]) for i in range(WARM, n))
        print(f"C++ blocks {len(rows)}; max abs diff base {db:.2e}, final {df:.2e}")
        sys.exit(0 if max(db, df) < 1e-3 else 1)

if __name__ == "__main__":
    main()
