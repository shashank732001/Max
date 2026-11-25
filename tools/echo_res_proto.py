# Development aid: prototype of the residual echo suppressor on a recording of the real echo.  The owner utterances are mixed in digitally, the
# time-varying gain computed from the mixture is applied to the echo and to the owner signal separately, so the SIR gain (owner power / echo
# power, after - before) and the owner's loss are measured exactly.
import sys, os, wave, glob
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from echo_analyze import load, timeline

sr = 16000
N, H = 512, 256
win = np.sqrt(np.hanning(N + 1)[:N]).astype(np.float64)


def rd(p):
    with wave.open(p, 'rb') as w:
        return np.frombuffer(w.readframes(w.getnframes()), dtype='<i2').astype(np.float64) / 32768.0


def stft(x):
    nf = (len(x) - N) // H + 1
    idx = np.arange(N)[None, :] + H * np.arange(nf)[:, None]
    return np.fft.rfft(x[idx] * win, axis=1)


def istft(X, n):
    out = np.zeros(n)
    for i in range(X.shape[0]):
        out[i * H:i * H + N] += np.fft.irfft(X[i], N) * win
    return out


def make_bands(nbins=N // 2 + 1, nb=24):
    f = np.fft.rfftfreq(N, 1 / sr)
    edges = np.geomspace(100, 7600, nb + 1)
    b = np.zeros(nbins, int) - 1
    for i in range(nb):
        b[(f >= edges[i]) & (f < edges[i + 1])] = i
    return b, nb


def suppress(mic, ref, delay_ms, q=0.3, kappa=1.5, alpha=1.0, gmin_db=-15, eta=0.02, spread=2):
    M = stft(mic); R = stft(ref)
    d = int(round(delay_ms / 1000 * sr / H))
    nf = M.shape[0]
    Pm = np.abs(M) ** 2; Pr = np.abs(R) ** 2
    bidx, nb = make_bands()
    def band(P):
        out = np.zeros((P.shape[0], nb))
        for i in range(nb):
            out[:, i] = P[:, bidx == i].sum(axis=1)
        return out
    Bm = band(Pm); Br = band(Pr)
    Brd = np.zeros_like(Br)
    Brd[d:] = Br[:nf - d]
    # spread the reference over +-spread frames (delay jitter, reverberation)
    Brs = Brd.copy()
    for s in range(1, spread + 1):
        Brs[s:] = np.maximum(Brs[s:], Brd[:-s] * 0.5 ** s)
        Brs[:-s] = np.maximum(Brs[:-s], Brd[s:] * 0.5 ** s)
    g = np.full(nb, 0.05)
    G = np.ones((nf, nb))
    thr = 1e-6 * N
    for t in range(nf):
        act = Brs[t] > thr
        r = Bm[t] / (Brs[t] + 1e-12)
        up = act & (r >= g)
        dn = act & (r < g)
        g[up] *= np.exp(eta * q)
        g[dn] *= np.exp(-eta * (1 - q))
        E = kappa * g * Brs[t] * act
        G[t] = np.maximum(10 ** (gmin_db / 20), np.sqrt(np.maximum(0, 1 - alpha * E / (Bm[t] + 1e-12))))
    return M, G, bidx


def apply(M, G, bidx, n):
    Gb = np.ones(M.shape)
    for i in range(G.shape[1]):
        Gb[:, bidx == i] = G[:, i:i + 1]
    return istft(M * Gb, n)


def power(x, gate=None):
    return np.mean(x ** 2)


if __name__ == '__main__':
    dump = sys.argv[1]
    snr = float(sys.argv[2])
    delay_ms = float(sys.argv[3]) if len(sys.argv) > 3 else 93
    refs, mics = load(dump)
    tm, m = timeline(mics); tr, r = timeline(refs)
    off = int(round((tr - tm) * sr))
    r = np.concatenate([np.zeros(off), r])[:len(m)]; m = m[:len(r)].astype(np.float64)
    owner = sorted(glob.glob(os.path.join('build', 'echo_bench', 'owner', 'o0[1-9]_*.wav')))
    echo_ms = np.mean(m[4 * sr:70 * sr] ** 2)
    near = np.zeros_like(m)
    marks = []
    t = 6 * sr
    k = 0
    while t + 3 * sr < min(len(m), 70 * sr):
        x = rd(owner[(k * 5) % len(owner)])
        a = np.abs(x); act = x[a > 0.1 * a.max()]
        g = np.sqrt(echo_ms) * 10 ** (snr / 20) / np.sqrt(np.mean(act ** 2))
        near[t:t + len(x)] += g * x
        marks.append((t, t + len(x)))
        t += int(7 * sr); k += 1
    mix = m + near
    for params in ({}, {'q': 0.2}, {'q': 0.5}, {'kappa': 1.0}, {'kappa': 2.5}, {'gmin_db': -25}, {'alpha': 1.5}, {'eta': 0.005}, {'spread': 0}, {'spread': 5}):
        M, G, bidx = suppress(mix, r, delay_ms, **params)
        # components through the same gains
        Me = stft(m); Mn = stft(near)
        Gb = np.ones(M.shape)
        for i in range(G.shape[1]):
            Gb[:, bidx == i] = G[:, i:i + 1]
        eo = istft(Me * Gb, len(m)); no = istft(Mn * Gb, len(m))
        # powers over the owner's utterance windows (near) and the echo over the whole playback
        pn_in = np.mean(np.concatenate([near[a:b] for a, b in marks]) ** 2); pn_out = np.mean(np.concatenate([no[a:b] for a, b in marks]) ** 2)
        pe_in = np.mean(np.concatenate([m[a:b] for a, b in marks]) ** 2); pe_out = np.mean(np.concatenate([eo[a:b] for a, b in marks]) ** 2)
        sir_in = 10 * np.log10(pn_in / pe_in); sir_out = 10 * np.log10(pn_out / pe_out)
        pe_all_in = np.mean(m[4 * sr:70 * sr] ** 2); pe_all_out = np.mean(eo[4 * sr:70 * sr] ** 2)
        print('%-18s SIR in %+5.1f -> out %+5.1f dB (gain %+5.1f) | owner loss %5.1f dB | echo overall %5.1f dB' % (params, sir_in, sir_out, sir_out - sir_in, 10 * np.log10(pn_out / pn_in), 10 * np.log10(pe_all_out / pe_all_in)))
