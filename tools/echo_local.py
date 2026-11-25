# Development aid: block-wise least-squares echo fit (short FIR around the delay) -> is the echo path locally linear but time-varying?
import sys, os
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from echo_analyze import load, timeline
sr = 16000
refs, mics = load(sys.argv[1])
lag = int(float(sys.argv[2]) * 16); taps = int(sys.argv[3]); blk = int(float(sys.argv[4]) * sr)
tm, m = timeline(mics); tr, r = timeline(refs)
off = int(round((tr - tm) * sr))
r = np.concatenate([np.zeros(off, np.float32), r])[:len(m)]; m = m[:len(r)]
m = m.astype(np.float64); r = r.astype(np.float64)
res = []
for a in range(4 * sr, 60 * sr, blk):
    mm = m[a:a + blk]
    A = np.stack([r[a - lag + taps // 2 - k: a - lag + taps // 2 - k + blk] for k in range(taps)], axis=1)
    w, *_ = np.linalg.lstsq(A, mm, rcond=None)
    e = mm - A @ w
    res.append((10 * np.log10(np.mean(mm ** 2)), 10 * np.log10(np.mean(mm ** 2) / np.mean(e ** 2))))
res = np.array(res)
print('blocks of %.2f s, %d taps, delay %.1f ms: median ERLE %.1f dB, p25 %.1f p75 %.1f p90 %.1f; mean over energy-weighted: %.1f dB' % (
    blk / sr, taps, lag / 16, np.median(res[:, 1]), *np.percentile(res[:, 1], [25, 75, 90]), 10 * np.log10(np.sum(10 ** (res[:, 0] / 10)) / np.sum(10 ** ((res[:, 0] - res[:, 1]) / 10)))))
