# Development aid: how much of the microphone can a NONLINEAR (Hammerstein: static nonlinearity + FIR) model of the speaker path predict from the
# loopback?  Fits least squares on the first half of the recording and reports the prediction gain on the second half, per basis set.
import sys
import numpy as np
import os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from echo_analyze import load, timeline
sr = 16000
refs, mics = load(sys.argv[1])
lag = int(float(sys.argv[2]) * 16) if len(sys.argv) > 2 else 1480
taps = int(sys.argv[3]) if len(sys.argv) > 3 else 96
tm, m = timeline(mics); tr, r = timeline(refs)
off = int(round((tr - tm) * sr))
r = np.concatenate([np.zeros(off, np.float32), r])[:len(m)]; m = m[:len(r)]
seg = slice(4 * sr, 60 * sr)
m = m[seg].astype(np.float64); r = r[seg].astype(np.float64)
r = r / np.abs(r).max()
bases = {
    'linear': [lambda x: x],
    'lin+cubic': [lambda x: x, lambda x: x ** 3],
    'lin+tanh3+tanh8': [lambda x: x, lambda x: np.tanh(3 * x), lambda x: np.tanh(8 * x)],
    'lin+|x|x+x3+tanh6': [lambda x: x, lambda x: np.abs(x) * x, lambda x: x ** 3, lambda x: np.tanh(6 * x)],
}
half = len(m) // 2
for name, fs in bases.items():
    cols = []
    for f in fs:
        fx = f(r)
        for k in range(taps):
            cols.append(np.roll(fx, lag - taps // 2 + k))
    A = np.stack(cols, axis=1)
    AtA = A[:half].T @ A[:half]; Atb = A[:half].T @ m[:half]
    w = np.linalg.solve(AtA + 1e-6 * np.trace(AtA) / len(AtA) * np.eye(len(AtA)), Atb)
    for tag, sl in (('train', slice(0, half)), ('test', slice(half, None))):
        e = m[sl] - A[sl] @ w
        print('%-22s %-5s taps %d: mic %.1f dB  residual %.1f dB  ERLE %.1f dB' % (name, tag, taps, 10 * np.log10(np.mean(m[sl] ** 2)), 10 * np.log10(np.mean(e ** 2)), 10 * np.log10(np.mean(m[sl] ** 2) / np.mean(e ** 2))))
