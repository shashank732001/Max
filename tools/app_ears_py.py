"""Run the PYTHON Max's Ears (wake -> remainder) on WAV files through a file-fed fake microphone, for comparison with maxears.

    python tools/app_ears_py.py <max-python-folder> file.wav [file.wav ...]

Prints one JSON line per file: the remainder returned by Ears.wait_for_wake() and a few timings.  Read-only use of the
Python Max (its config.toml, models and package are only read); no vault, no passphrase, no network.
"""
from __future__ import annotations
$g

import json
import sys
import time
import wave

import numpy as np

root = sys.argv[1]
sys.path.insert(0, root)

from maxbot import config as config_mod  # noqa: E402
from maxbot import ears as ears_mod  # noqa: E402
from maxbot.audio_io import FRAME_SAMPLES, SAMPLE_RATE  # noqa: E402


def read_wav(path: str) -> np.ndarray:
    with wave.open(path, "rb") as w:
        assert w.getnchannels() == 1 and w.getsampwidth() == 2
        rate = w.getframerate()
        data = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").astype(np.float32) / 32768.0
    if rate != SAMPLE_RATE:
        raise SystemExit(f"{path}: expected 16 kHz, got {rate}")
    return data


class FileMic:
    """Real-time paced microphone that plays `signal` (after `lead_s` of silence), then silence forever."""

    def __init__(self, signal: np.ndarray, lead_s: float = 0.3) -> None:
        self._signal = np.concatenate([np.zeros(int(lead_s * SAMPLE_RATE), np.float32), signal, np.zeros(SAMPLE_RATE * 3, np.float32)])
        self._pos = 0
        self._t0 = None
        self.paused = False

    def start(self) -> None:
        if self._t0 is None:
            self._t0 = time.monotonic()

    def stop(self) -> None:
        pass

    def read(self, timeout: float = 0.5):
        due = int((time.monotonic() - self._t0) * SAMPLE_RATE) // FRAME_SAMPLES * FRAME_SAMPLES
        if self._pos + FRAME_SAMPLES > due:
            time.sleep(0.01)
            return None
        end = self._pos + FRAME_SAMPLES
        chunk = self._signal[self._pos:end] if end <= len(self._signal) else np.zeros(FRAME_SAMPLES, np.float32)
        self._pos = end
        return chunk.copy()

    def pause(self) -> None: ...
    def resume(self) -> None: ...
    def monitor(self) -> None: ...
    def flush(self) -> None: ...
    def mute_for(self, s: float) -> None: ...


def main() -> None:
    cfg = config_mod.load_config(None)
    cfg.setdefault("wake", {})["dangling_wait_ms"] = 0.0  # same as the C++ test
    for path in sys.argv[2:]:
        mic = FileMic(read_wav(path))
        ears = ears_mod.Ears(cfg, mic=mic)
        t0 = time.monotonic()
        remainder = ears.wait_for_wake()
        total = time.monotonic() - t0
        timing = ears.pop_timing()
        out = {
            "file": path.replace("\\", "/").rsplit("/", 1)[-1],
            "remainder": remainder,
            "wait_s": round(total, 3),
            "closed_to_command_ms": round((timing["command"] - timing["closed"]) * 1000, 1) if "command" in timing and "closed" in timing else None,
        }
        print(json.dumps(out), flush=True)
        ears.close()


if __name__ == "__main__":
    main()
