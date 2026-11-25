# Mixer for tools\make_echo_media.ps1: SAPI narration (OUT\speech\sNN.wav) over synthesised music-like tones.
import sys, wave, os, glob
import numpy as np
out = sys.argv[1]
SR = 16000
rng = np.random.default_rng(42)

def rd(p):
    with wave.open(p, 'rb') as w:
        x = np.frombuffer(w.readframes(w.getnframes()), dtype='<i2').astype(np.float32) / 32768.0
    return x

def wr(p, x):
    x = np.clip(x, -1, 1)
    with wave.open(p, 'wb') as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(SR)
        w.writeframes((x * 32767).astype('<i2').tobytes())

files = sorted(glob.glob(os.path.join(out, 'speech', 's*.wav')))
speech = []
for f in files:
    x = rd(f)
    x = x / max(1e-3, np.abs(x).max())
    speech.append(x)
    speech.append(np.zeros(int(SR * (0.3 + rng.random() * 0.9)), np.float32))
speech = np.concatenate(speech)
N = int(75 * SR)
sp = np.zeros(N, np.float32)
sp[:min(N, len(speech))] = speech[:N]

# music-like: chord progression with plucked harmonic tones, bass line, kick and hat noise
t = np.arange(N) / SR
music = np.zeros(N, np.float32)
chords = [(220.0, 277.2, 329.6), (196.0, 246.9, 293.7), (174.6, 220.0, 261.6), (196.0, 246.9, 392.0)]
beat = 0.5
for k in range(int(N / SR / beat)):
    t0 = int(k * beat * SR)
    ch = chords[(k // 8) % 4]
    L = int(0.45 * SR)
    tt = np.arange(L) / SR
    env = np.exp(-tt * 5.0)
    note = ch[k % 3]
    v = np.zeros(L, np.float32)
    for h in range(1, 6):
        v += np.sin(2 * np.pi * note * h * tt) / h
    seg = (0.18 * env * v).astype(np.float32)
    music[t0:t0 + L] += seg[:max(0, min(L, N - t0))]
    if k % 2 == 0:  # bass
        bt = np.sin(2 * np.pi * ch[0] / 2 * tt) * np.exp(-tt * 3.0)
        music[t0:t0 + L] += (0.3 * bt[:min(L, N - t0)]).astype(np.float32)
    if k % 4 == 0:  # kick
        Lk = int(0.15 * SR)
        tk = np.arange(Lk) / SR
        kick = np.sin(2 * np.pi * (120 * np.exp(-tk * 18)) * tk) * np.exp(-tk * 22)
        music[t0:t0 + Lk] += (0.5 * kick[:min(Lk, N - t0)]).astype(np.float32)
    # hat
    Lh = int(0.04 * SR)
    hat = rng.standard_normal(Lh).astype(np.float32) * np.exp(-np.arange(Lh) / SR * 90)
    music[t0:t0 + Lh] += (0.06 * hat[:min(Lh, N - t0)])
music /= max(1e-3, np.abs(music).max())
# music at -9 dB under the narration (narration peak 1.0), narration keeps its natural dynamics
mix = sp * 0.85 + music * 0.30
mix /= np.abs(mix).max()
for name, db in (('full', -1.0), ('m10', -11.0), ('m20', -21.0)):
    wr(os.path.join(out, f'media_{name}.wav'), mix * 10 ** (db / 20))
# music only (no words) at full level, for a false-wake control
wr(os.path.join(out, 'media_music_full.wav'), music / np.abs(music).max() * 10 ** (-1.0 / 20))
print('wrote media_full/m10/m20/music_full.wav,', N / SR, 's')
