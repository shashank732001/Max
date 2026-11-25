# Development aid for the echo bench: how well can the microphone's band energies be predicted from the loopback's (the magnitude-domain
# echo model of the residual suppressor)?  Prints, per band, the correlation of the log energies at the best delay and the spread of
# the mic/reference energy ratio (the quieter the spread, the better a per-band gain predicts the echo).
import sys
import numpy as np
from echo_analyze import load, timeline

sr = 16000
N, H = 512, 256  # 32 ms frames, 16 ms hop
win = np.hanning(N).astype(np.float32)
edges = [100, 200, 300, 400, 510, 630, 770, 920, 1080, 1270, 1480, 1720, 2000, 2320, 2700, 3150, 3700, 4400, 5300, 6400, 8000]


def bands(x):
    nf = (len(x) - N) // H
    idx = np.arange(N)[None, :] + H * np.arange(nf)[:, None]
    X = np.abs(np.fft.rfft(x[idx] * win, axis=1)) ** 2
    f = np.fft.rfftfreq(N, 1 / sr)
    out = np.zeros((nf, len(edges) - 1))
    for b in range(len(edges) - 1):
        s = (f >= edges[b]) & (f < edges[b + 1])
        out[:, b] = X[:, s].sum(axis=1)
    return out


for path in sys.argv[1:]:
    refs, mics = load(path)
    tm, m = timeline(mics)
    tr, r = timeline(refs)
    off = int(round((tr - tm) * sr))
    r = np.concatenate([np.zeros(off, np.float32), r])[:len(m)]
    m = m[:len(r)]
    Em, Er = bands(m), bands(r)
    nf = len(Em)
    print(path)
    for lag_f in (4, 5, 6, 7, 8):
        # lag in frames of 16 ms
        a = Em[lag_f:]
        b = Er[:nf - lag_f]
        c = [np.corrcoef(np.log(a[:, k] + 1e-12), np.log(b[:, k] + 1e-12))[0, 1] for k in range(a.shape[1])]
        print('  lag %2d frames (%3d ms): mean log-energy correlation %.2f  [%s]' % (lag_f, lag_f * 16, np.mean(c), ' '.join('%.2f' % v for v in c[::2])))
    lag_f = 6
    a = Em[lag_f:]
    b = Er[:nf - lag_f]
    act = b.sum(axis=1) > 1e-4
    ratio_db = 10 * np.log10((a + 1e-12) / (b + 1e-12))
    print('  mic/ref energy ratio dB per band, median and spread (p10..p90) while the reference plays:')
    for k in range(a.shape[1]):
        v = ratio_db[act, k]
        print('   %4d-%4d Hz: median %6.1f  p10 %6.1f  p90 %6.1f' % (edges[k], edges[k + 1], np.median(v), np.percentile(v, 10), np.percentile(v, 90)))
