"""The Python equivalent of max_listen.exe, built from the Python Max's own components, for numbers to compare.

    C:\\Users\\shash\\playground\\max\\.venv\\Scripts\\python.exe -B -I tools\\bench_py_listen.py [--wav F]... [--mic-idle SEC] [--json]

Uses maxbot.wake.SileroVad + Segmenter and maxbot.stt.MoonshineTranscriber with the same models and parameters,
prints the same JSON schema as `max_listen --json`.  --mic-idle opens the microphone with sounddevice (what the
Python app does) and runs the segmenter for SEC seconds, then reports process memory.  Read only; no vault, no
passphrase, nothing is written.
"""
from __future__ import annotations
$g

import argparse
import ctypes
import ctypes.wintypes as wt
import json
import queue
import sys
import time
import wave
from pathlib import Path

MAX_DIR = Path(r"C:\Users\shash\playground\max")
sys.dont_write_bytecode = True
sys.path.insert(0, str(MAX_DIR))

T_PROC_START = time.perf_counter()


def since_process_start_ms() -> float:
    create, exit_t, kern, user, now = (wt.FILETIME() for _ in range(5))
    k32 = ctypes.windll.kernel32
    k32.GetCurrentProcess.restype = wt.HANDLE
    ft = ctypes.POINTER(wt.FILETIME)
    k32.GetProcessTimes.argtypes = [wt.HANDLE, ft, ft, ft, ft]
    k32.GetProcessTimes(k32.GetCurrentProcess(), ctypes.byref(create), ctypes.byref(exit_t), ctypes.byref(kern), ctypes.byref(user))
    k32.GetSystemTimeAsFileTime(ctypes.byref(now))
    u = lambda f: (f.dwHighDateTime << 32) | f.dwLowDateTime  # noqa: E731
    return (u(now) - u(create)) / 10000.0


class PMC(ctypes.Structure):
    _fields_ = [("cb", wt.DWORD), ("PageFaultCount", wt.DWORD), ("PeakWorkingSetSize", ctypes.c_size_t),
                ("WorkingSetSize", ctypes.c_size_t), ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPagedPoolUsage", ctypes.c_size_t), ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                ("QuotaNonPagedPoolUsage", ctypes.c_size_t), ("PagefileUsage", ctypes.c_size_t),
                ("PeakPagefileUsage", ctypes.c_size_t), ("PrivateUsage", ctypes.c_size_t)]


def memory() -> dict:
    k32 = ctypes.windll.kernel32
    k32.GetCurrentProcess.restype = wt.HANDLE
    psapi = ctypes.windll.psapi
    psapi.GetProcessMemoryInfo.argtypes = [wt.HANDLE, ctypes.POINTER(PMC), wt.DWORD]
    pmc = PMC()
    pmc.cb = ctypes.sizeof(pmc)
    psapi.GetProcessMemoryInfo(k32.GetCurrentProcess(), ctypes.byref(pmc), pmc.cb)
    mb = 1024.0 * 1024.0
    return {"memory": "idle", "working_set_mb": round(pmc.WorkingSetSize / mb, 1), "private_mb": round(pmc.PrivateUsage / mb, 1),
            "peak_working_set_mb": round(pmc.PeakWorkingSetSize / mb, 1)}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--wav", action="append", default=[])
    ap.add_argument("--mic-idle", type=float, default=0.0)
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()

    import numpy as np

    from maxbot.audio_io import FRAME_SAMPLES, SAMPLE_RATE
    from maxbot.stt import MoonshineTranscriber
    from maxbot.wake import Segmenter, SegmenterConfig, SileroVad

    t0 = time.perf_counter()
    vad = SileroVad()
    stt = MoonshineTranscriber({"stt": {"download_root": str(MAX_DIR / "models")}})
    stt.preload()
    stt.transcribe_command(np.zeros(8000, np.float32))  # same warm-up as max_listen
    load_ms = (time.perf_counter() - t0) * 1000
    print(json.dumps({"ready": True, "model_load_ms": round(load_ms), "startup_to_ready_ms": round(since_process_start_ms())}), flush=True)

    seg = Segmenter(vad, SegmenterConfig())
    count = 0

    def handle(audio: np.ndarray, live: bool) -> None:
        nonlocal count
        t = time.perf_counter()
        text = stt.transcribe_command(audio)
        ms = (time.perf_counter() - t) * 1000
        count += 1
        print(json.dumps({"utterance": count, "audio_s": round(len(audio) / SAMPLE_RATE, 3), "text": text, "decode_ms": round(ms, 1),
                          "trailing_silence_s": seg.last_silence_s,
                          "speech_end_to_text_ms": round(ms + (seg.last_silence_s * 1000 if live else 0))}), flush=True)

    for path in args.wav:
        with wave.open(path) as w:
            rate, raw = w.getframerate(), w.readframes(w.getnframes())
        if rate != SAMPLE_RATE:
            raise SystemExit("bench_py_listen expects 16 kHz WAVs (use the *_16k.wav files)")
        pcm = np.frombuffer(raw, dtype="<i2").astype(np.float32) / 32768.0
        pcm = np.concatenate([pcm, np.zeros(int(SAMPLE_RATE * 1.5), np.float32)])
        seg.reset()
        print(json.dumps({"file": Path(path).name}), flush=True)
        for i in range(0, len(pcm) - FRAME_SAMPLES + 1, FRAME_SAMPLES):
            u = seg.feed(pcm[i:i + FRAME_SAMPLES])
            if u is not None:
                handle(u, False)

    if args.mic_idle > 0:
        import sounddevice as sd

        q: queue.Queue = queue.Queue()
        with sd.InputStream(samplerate=SAMPLE_RATE, channels=1, dtype="float32", blocksize=FRAME_SAMPLES,
                            callback=lambda indata, frames, t, status: q.put(indata[:, 0].copy())):
            end = time.time() + args.mic_idle
            while time.time() < end:
                try:
                    f = q.get(timeout=0.1)
                except queue.Empty:
                    continue
                u = seg.feed(f)
                if u is not None:
                    handle(u, True)
        print(json.dumps(memory()), flush=True)
    elif args.wav:
        print(json.dumps({**memory(), "memory": "after-files"}), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
