# Development aid for the echo bench: reads a max_echo_rec dump, aligns reference and microphone on the common time line and reports
# the delay, the clock drift, the per-band linear coherence and what a long Wiener filter could cancel at best (the upper bound).
import sys, struct
import numpy as np
from scipy import signal

def load(path):
    refs, mics = [], []
    with open(path, 'rb') as f:
        d = f.read()
    p = 0
    while p + 13 <= len(d):
        t = d[p]; ts, n = struct.unpack_from('<dI', d, p + 1); p += 13
        x = np.frombuffer(d, dtype='<f4', count=n, offset=p); p += 4 * n
        (refs if t == 1 else mics).append((ts, x))
    return refs, mics

def timeline(recs, sr=16000):
    # contiguous stream: the start time is the least-late estimate (min over packets of end time - samples so far)
    cum = 0; best = 1e30
    for ts, x in recs:
        cum += len(x); best = min(best, ts - cum / sr)
    return best, np.concatenate([x for _, x in recs]).astype(np.float32)

if __name__ == '__main__':
    refs, mics = load(sys.argv[1])
    sr = 16000
    print('ref packets', len(refs), 'mic frames', len(mics), 'mic span', mics[-1][0] - mics[0][0], 's, samples', sum(len(x) for _, x in mics) / sr)
    print('ref samples', sum(len(x) for _, x in refs) / sr, 's span', refs[-1][0] - refs[0][0])
    tm, m = timeline(mics); tr, r = timeline(refs)
    # put both on a common axis
    t0 = min(tm, tr); 
    def pad(x, t):
        return np.concatenate([np.zeros(int(round((t - t0) * sr)), np.float32), x])
    m = pad(m, tm); r = pad(r, tr)
    n = min(len(m), len(r)); m = m[:n]; r = r[:n]
    print('rms mic %.1f dBFS, ref %.1f dBFS' % (10*np.log10(np.mean(m**2)+1e-12), 10*np.log10(np.mean(r**2)+1e-12)))
    # delay by windows of 8 s
    for a in range(0, n - 8 * sr, 8 * sr):
        mm = m[a:a + 8 * sr]; rr = r[a:a + 8 * sr]
        if np.mean(rr**2) < 1e-8: continue
        c = signal.correlate(mm, rr, mode='full', method='fft')
        lags = np.arange(-len(rr) + 1, len(mm))
        k = np.argmax(np.abs(c[(lags > -200) & (lags < 8000)])); l = lags[(lags > -200) & (lags < 8000)][k]
        print('t=%3d s delay %.1f ms  peak corr %.3f' % (a / sr, l / sr * 1000, np.abs(c[(lags > -200) & (lags < 8000)])[k] / np.sqrt(np.sum(mm**2) * np.sum(rr**2))))
    # coherence with the best delay
    c = signal.correlate(m[: 20 * sr], r[: 20 * sr], mode='full', method='fft'); lags = np.arange(-20 * sr + 1, 20 * sr)
    sel = (lags > -200) & (lags < 8000); l = lags[sel][np.argmax(np.abs(c[sel]))]
    rr = np.roll(r, l)
    f, coh = signal.coherence(m, rr, fs=sr, nperseg=1024)
    for lo, hi in ((100, 300), (300, 600), (600, 1000), (1000, 2000), (2000, 4000), (4000, 8000)):
        s = (f >= lo) & (f < hi)
        print('coherence %4d-%4d Hz: %.2f' % (lo, hi, coh[s].mean()))
    # upper bound: a 2048-tap least-squares (Wiener) filter over the whole recording, per-block FFT-domain estimate
    from numpy.fft import rfft
    nfft = 2048
    fs_, Pmr = signal.csd(rr, m, fs=sr, nperseg=nfft)
    _, Prr = signal.welch(rr, fs=sr, nperseg=nfft)
    _, Pmm = signal.welch(m, fs=sr, nperseg=nfft)
    resid = Pmm - np.abs(Pmr)**2 / (Prr + 1e-20)
    print('best static linear ERLE over whole file: %.1f dB' % (10*np.log10(Pmm.sum() / resid.sum())))
