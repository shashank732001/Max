"""Run the PYTHON Max end to end on a WAV, for a timing comparison with max.exe (throwaway vault, no owner secrets).

    python tools/app_py_timing.py <max-python-folder> <throwaway-folder> <wav> [run_seconds]

Builds the Python app from its own pieces (Memory, Ears with a file-fed microphone, Voice with the OFFLINE voice, Brain,
RiskGate) with a throwaway config + vault in <throwaway-folder> (created by this script with a throwaway passphrase), plays
the WAV in as the microphone, lets one request go through Claude, and prints the app's own "turn timing ms" log line and
the process memory.  The Python Max is only imported (read-only); nothing under its data folder is touched.
"""
from __future__ import annotations
$g

import asyncio
import ctypes
import json
import pathlib
import sys
import threading
import time
import wave

import numpy as np

root = sys.argv[1]
work = pathlib.Path(sys.argv[2]).resolve()
wav_path = sys.argv[3]
run_s = float(sys.argv[4]) if len(sys.argv) > 4 else 16.0
lead_s = float(sys.argv[5]) if len(sys.argv) > 5 else 0.5
sys.path.insert(0, root)

from maxbot import app as app_mod  # noqa: E402
from maxbot import config as config_mod  # noqa: E402
from maxbot import memory as memory_mod  # noqa: E402
from maxbot.audio_io import FRAME_SAMPLES, SAMPLE_RATE  # noqa: E402
from maxbot.ears import Ears  # noqa: E402
from maxbot.tts import Voice  # noqa: E402

PASSPHRASE = "tulip granite lantern river"


class FileMic:
    """Real-time paced microphone: silence, the WAV at `lead_s`, silence again."""

    def __init__(self, signal: np.ndarray, lead_s: float = 0.5) -> None:
        self._signal = np.concatenate([np.zeros(int(lead_s * SAMPLE_RATE), np.float32), signal, np.zeros(SAMPLE_RATE * 120, np.float32)])
        self._pos = 0
        self._t0 = None
        self._paused = threading.Event()
        self._ignore_until = 0.0

    @property
    def paused(self) -> bool:
        return self._paused.is_set()

    def start(self) -> None:
        if self._t0 is None:
            self._t0 = time.monotonic()

    def stop(self) -> None:
        pass

    def read(self, timeout: float = 0.5):
        due = int((time.monotonic() - self._t0) * SAMPLE_RATE) // FRAME_SAMPLES * FRAME_SAMPLES
        if self._pos + FRAME_SAMPLES > due:
            time.sleep(min(timeout, 0.01))
            return None
        end = self._pos + FRAME_SAMPLES
        chunk = self._signal[self._pos:end].copy()
        self._pos = end
        if self._paused.is_set() or time.monotonic() < self._ignore_until:
            return None
        frame = chunk.view(ears_frame_type())
        frame.ts = time.monotonic()
        return frame

    def pause(self) -> None:
        self._paused.set()

    def resume(self) -> None:
        self._ignore_until = time.monotonic() + 0.25
        self._paused.clear()

    def monitor(self) -> None:
        self._ignore_until = 0.0
        self._paused.clear()

    def flush(self) -> None:
        pass

    def mute_for(self, seconds: float) -> None:
        self._ignore_until = max(self._ignore_until, time.monotonic() + seconds)


def ears_frame_type():
    from maxbot.audio_io import TimedFrame  # noqa: PLC0415

    return TimedFrame


def read_wav(path: str) -> np.ndarray:
    with wave.open(path, "rb") as w:
        assert w.getnchannels() == 1 and w.getsampwidth() == 2 and w.getframerate() == SAMPLE_RATE
        return np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").astype(np.float32) / 32768.0


def rss_mb() -> float:
    class PMC(ctypes.Structure):
        _fields_ = [("cb", ctypes.c_ulong), ("PageFaultCount", ctypes.c_ulong), ("PeakWorkingSetSize", ctypes.c_size_t),
                    ("WorkingSetSize", ctypes.c_size_t), ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                    ("QuotaPagedPoolUsage", ctypes.c_size_t), ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                    ("QuotaNonPagedPoolUsage", ctypes.c_size_t), ("PagefileUsage", ctypes.c_size_t),
                    ("PeakPagefileUsage", ctypes.c_size_t)]

    pmc = PMC()
    pmc.cb = ctypes.sizeof(pmc)
    k32, ps = ctypes.windll.kernel32, ctypes.windll.psapi
    k32.GetCurrentProcess.restype = ctypes.c_void_p
    ps.GetProcessMemoryInfo.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_ulong]
    ps.GetProcessMemoryInfo(k32.GetCurrentProcess(), ctypes.byref(pmc), pmc.cb)
    return round(pmc.WorkingSetSize / 1048576, 1)


async def main() -> None:
    work.mkdir(parents=True, exist_ok=True)
    (work / "config.toml").write_text('[memory]\ndata_dir = "data"\n', encoding="utf-8")
    cfg = config_mod.load_config(work / "config.toml")
    cfg["app"]["followup_window_s"] = 4.0  # shorter than the default: nothing else will be said
    data_dir = config_mod.data_dir(cfg)
    log_path = app_mod.setup_logging(cfg)
    audit = app_mod.AuditLog(data_dir)
    memory = memory_mod.Memory(data_dir, audit=audit)
    memory.create(PASSPHRASE, quiet=True)
    mic = FileMic(read_wav(wav_path), lead_s)
    t0 = time.monotonic()
    ears = Ears(cfg, mic=mic)
    voice = Voice(cfg, None)
    app = app_mod.assemble_app(cfg, memory=memory, ears=ears, voice=voice, audit=audit)
    stop = threading.Event()
    print(json.dumps({"models_and_voice_ready_s": round(time.monotonic() - t0, 2)}), flush=True)

    def stopper() -> None:
        time.sleep(run_s / 2)
        print(json.dumps({"python_app_working_set_mb": rss_mb()}), flush=True)
        time.sleep(run_s / 2)
        stop.set()

    threading.Thread(target=stopper, daemon=True).start()
    await app_mod._run_until_stopped(app, stop)
    for line in log_path.read_text(encoding="utf-8").splitlines():
        if "timing ms" in line or "wake phrase" in line:
            print(line, flush=True)


asyncio.run(main())
