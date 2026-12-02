#!/usr/bin/env python3
"""Records own-voice takes for the personal "Max" wake-word model.

Plan: docs/WAKE_MODEL_PLAN.md (section 2). Standalone: needs numpy, sounddevice and tkinter only.
It does not import Triton's assistant.py and uses the Windows default mic unless --device is given.

Output: wake_takes/<phrase>/<split>/<mode>_<nnn>.wav (16 kHz mono int16), one row per take in
wake_takes/manifest.csv. Existing takes are never overwritten: numbering continues after the highest
number already on disk.

Controls: Space / Enter / click = record the prompt on screen (it stops by itself).
          R = redo the last take (deletes it). Esc = quit; takes already saved are kept.
"""

import argparse
import csv
import datetime as dt
import math
import shutil
import sys
import tempfile
import threading
import time
import tkinter as tk
import wave
from collections import Counter
from dataclasses import dataclass
from pathlib import Path

import numpy as np
import sounddevice as sd

try:
    import winsound
except ImportError:  # not Windows: no beep cue
    winsound = None

SAMPLE_RATE = 16000
REPO_ROOT = Path(__file__).resolve().parents[2]          # max-cpp/
OUT_ROOT = REPO_ROOT / "wake_takes"
MANIFEST_FIELDS = ["file", "phrase", "split", "mode", "prompt", "seconds", "peak_dbfs", "clipped",
                   "recorded_at", "device"]

# Seconds recorded after the cue. Wake words are short; commands and sentences need longer.
SEC_WAKE, SEC_COMMAND, SEC_SENTENCE, SEC_ROOM = 2.0, 3.5, 4.0, 5.0
# Peak (1.0 = full scale) below which a take is rejected as "too quiet". Room noise is never rejected.
MIN_PEAK = {"normal": 0.004, "media": 0.004, "quiet": 0.002, "far": 0.002}

BG, FG, DIM = "#101018", "#f2f2f7", "#8a8aa0"
COLORS = {"ready": FG, "recording": "#e5484d", "ok": "#2ea043", "warn": "#d29922"}
MODE_COLORS = {"normal": "#3b6ea5", "quiet": "#7b5ea7", "far": "#2a9d8f", "media": "#c77c02", "room": "#5c5c70"}
METER_W, METER_H = 720, 22

# (mode, instruction on screen, weight). Weights are scaled to the session size (see alloc()).
WAKE_MIX = [
    ("normal", "Say it normally", 30),
    ("normal", "Say it a bit louder or quicker", 10),
    ("normal", "Say it slowly and casually", 10),
    ("quiet", "Say it quietly", 20),
    ("quiet", "Say it almost in a whisper", 10),
    ("far", "Stand across the room (3-4 m) and say it", 20),
    ("far", "Across the room, say it quietly", 10),
    ("far", "Across the room, facing away from the laptop", 10),
    ("media", "Play a video or music at your usual volume and say it over it", 30),
]
COMMAND_MIX = [
    ("normal", "Say the whole thing in one breath", 5),
    ("normal", "Say it quickly", 3),
    ("far", "Stand across the room and say it", 2),
]
COMMANDS = ["Max, open Chrome", "Max, what's the time", "Hey Max, what time is it", "Max, play some music",
            "Max, turn the volume down", "Max, what's the weather", "Max, open my calendar",
            "Max, set a timer", "Max, lock the screen", "Max, remind me at six"]
NEAR_WORDS = ["Mac", "maps", "match", "relax", "max out", "maximum", "Mack", "mix", "Marks", "wax", "tax"]
NEG_MODES = [("normal", "Not the wake word. Say it normally"),
             ("quiet", "Not the wake word. Say it quietly"),
             ("far", "Not the wake word. Say it from across the room")]
SENT_MODES = [("normal", "Read it normally"), ("far", "Read it from across the room"),
              ("media", "Play a video or TV and read it over it")]
SENTENCES = [
    "What's the weather like today?", "I'll be back in about twenty minutes.",
    "Can you send me that file later?", "The quick brown fox jumps over the lazy dog.",
    "Let's order some food for dinner tonight.", "I think the meeting moved to Thursday afternoon.",
    "Turn the music down a little, please.", "Remind me to call my parents tomorrow.",
    "I'm going to make some tea now.", "Did you see the message I sent?",
    "Hold on, give me a second.", "Nothing much, just working today.",
    "Okay, see you later then.", "No, I'll do that tomorrow morning.",
    "The download finished while I was in the shower.", "Can you check whether the printer is on?",
    "I need to buy milk, eggs and bread.", "Let's move the meeting to three o'clock.",
    "My laptop battery is almost empty.", "Could you open the window a little?",
    "That price seems too high for a small pizza.", "Please save the document before you close it.",
    "We watched a film about whales last night.", "The train was delayed by about ten minutes.",
    "Put the kettle on, I'll be down in a minute.", "Can you lower the volume on the speakers?",
    "I'll reply to the email after lunch.", "Where did I leave my keys this morning?",
    "Our flight lands just before midnight.", "Let's max out the budget for this trip.",
]

# Session sizes. Quick is about 200 takes (~15 min); full is the plan's session (~540 takes, ~45 min).
FULL = dict(wake_train=150, wake_test=30, cmd_train=40, cmd_test=10, near=60, sent=60, room=6)
QUICK = dict(wake_train=60, wake_test=20, cmd_train=0, cmd_test=0, near=24, sent=12, room=4)
ONLY_PHRASES = {"hey_max": "hey_max", "max": "max", "command": "max_command", "negatives": "negatives"}


@dataclass
class Take:
    phrase: str       # folder: hey_max | max | max_command | negatives
    split: str        # train | test  (negatives: train)
    mode: str         # normal | quiet | far | media | room
    instruction: str  # shown on screen
    prompt: str       # big text on screen
    seconds: float    # recording length after the cue
    group: str        # heading, progress is counted within a group


def alloc(mix, total):
    """Split `total` takes over the mix by weight, largest remainder first. Returns (mode, instruction, n)."""
    weights = [w for *_, w in mix]
    raw = [w * total / sum(weights) for w in weights]
    counts = [int(r) for r in raw]
    for i in sorted(range(len(mix)), key=lambda i: raw[i] - counts[i], reverse=True)[: total - sum(counts)]:
        counts[i] += 1
    return [(m, ins, n) for (m, ins, _), n in zip(mix, counts) if n > 0]


def build_plan(quick, only):
    c = QUICK if quick else FULL
    takes = []
    for phrase, label in (("hey_max", "Hey Max"), ("max", "Max")):
        for split in ("train", "test"):
            n = c[f"wake_{split}"]
            for mode, instr, k in alloc(WAKE_MIX, n):
                takes += [Take(phrase, split, mode, instr, label, SEC_WAKE, f"{label} - {split}")] * k
    for split in ("train", "test"):
        n = c[f"cmd_{split}"]
        i = 0
        for mode, instr, k in alloc(COMMAND_MIX, n) if n else []:
            for _ in range(k):
                takes.append(Take("max_command", split, mode, instr, COMMANDS[i % len(COMMANDS)],
                                  SEC_COMMAND, f"Max + command - {split}"))
                i += 1
    for i in range(c["near"]):
        mode, instr = NEG_MODES[(i // len(NEAR_WORDS)) % len(NEG_MODES)]
        takes.append(Take("negatives", "train", mode, instr, NEAR_WORDS[i % len(NEAR_WORDS)],
                          SEC_WAKE, "Negatives - near words"))
    for i in range(c["sent"]):
        mode, instr = SENT_MODES[i % len(SENT_MODES)]
        takes.append(Take("negatives", "train", mode, instr, SENTENCES[i % len(SENTENCES)],
                          SEC_SENTENCE, "Negatives - normal sentences"))
    for _ in range(c["room"]):
        takes.append(Take("negatives", "train", "room", "Stay quiet. Fan, keyboard or distant sounds are fine.",
                          "(room noise: say nothing)", SEC_ROOM, "Negatives - room noise"))
    if only:
        keep = {ONLY_PHRASES[o] for o in only}
        takes = [t for t in takes if t.phrase in keep]
    return takes


def dbfs(peak):
    return 20 * math.log10(max(peak, 1e-6))


def resample_fft(x, src, dst):
    """Band-limited resample of a whole take (FFT, fine for short speech clips)."""
    if len(x) == 0:
        return x
    n_out = int(round(len(x) * dst / src))
    spec = np.fft.rfft(x)
    out = np.zeros(n_out // 2 + 1, dtype=complex)
    m = min(len(spec), len(out))
    out[:m] = spec[:m]
    return np.fft.irfft(out, n_out) * (n_out / len(x))


def save_take(out_root, take, audio):
    """Writes the next free <mode>_<nnn>.wav (never overwrites). Returns the path."""
    folder = out_root / take.phrase / take.split
    folder.mkdir(parents=True, exist_ok=True)
    nums = [int(p.stem.rsplit("_", 1)[1]) for p in folder.glob(f"{take.mode}_*.wav")
            if p.stem.rsplit("_", 1)[1].isdigit()]
    n = max(nums, default=0) + 1
    pcm = (np.clip(audio, -1.0, 1.0) * 32767).astype("<i2")
    while True:
        path = folder / f"{take.mode}_{n:03d}.wav"
        try:
            with open(path, "xb") as f, wave.open(f, "wb") as w:
                w.setnchannels(1)
                w.setsampwidth(2)
                w.setframerate(SAMPLE_RATE)
                w.writeframes(pcm.tobytes())
            return path
        except FileExistsError:
            n += 1


def append_manifest(out_root, row):
    out_root.mkdir(parents=True, exist_ok=True)
    p = out_root / "manifest.csv"
    new = not p.exists()
    with open(p, "a", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=MANIFEST_FIELDS)
        if new:
            w.writeheader()
        w.writerow(row)


def remove_manifest_row(out_root, rel):
    p = out_root / "manifest.csv"
    if not p.exists():
        return
    with open(p, newline="", encoding="utf-8") as f:
        rows = [r for r in csv.DictReader(f) if r["file"] != rel]
    with open(p, "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=MANIFEST_FIELDS)
        w.writeheader()
        w.writerows(rows)


class Recorder:
    def __init__(self, root, plan, out_root, device, selftest=False):
        self.root, self.plan, self.out, self.selftest = root, plan, out_root, selftest
        self.index = 0          # next prompt to record
        self.kept = 0           # takes saved by this run and still on disk
        self.undo = None        # (index, path, rel) of the last saved take
        self.state = "idle"     # idle | recording
        self.lock = threading.Lock()
        self.recording = None   # list of audio chunks while a take is captured
        self.live_peak = 0.0
        self.meter_val = 0.0
        self.t0 = 0.0
        self.totals = Counter(t.group for t in plan)
        seen = Counter()
        self.pos = []
        for t in plan:
            seen[t.group] += 1
            self.pos.append(seen[t.group])
        self.rate = SAMPLE_RATE
        self.device = device
        self.stream, self.device_name = self._open_stream(device)
        self._build_ui()
        self.root.after(50, self._tick)
        self.render()
        if selftest:
            self.root.after(400, self.on_record)
            self.root.after(20000, self.root.destroy)  # safety net, the selftest must never hang

    # ---------- audio (callback thread only touches lists and floats) ----------

    def _open_stream(self, device):
        info = sd.query_devices(device, "input")
        native = int(info["default_samplerate"])
        last = None
        for rate in (SAMPLE_RATE, native):      # 16 kHz directly if the driver allows it, else resample
            try:
                s = sd.InputStream(device=device, samplerate=rate, channels=1, dtype="float32",
                                   callback=self._on_audio)
                s.start()
                self.rate = rate
                return s, info["name"]
            except sd.PortAudioError as e:
                last = e
        raise SystemExit(f"Could not open microphone {info['name']!r}: {last}")

    def _on_audio(self, indata, frames, time_info, status):
        x = indata[:, 0].copy()
        self.live_peak = float(np.max(np.abs(x))) if x.size else 0.0
        with self.lock:
            if self.recording is not None:
                self.recording.append(x)

    def _take_audio(self, seconds):
        with self.lock:
            chunks, self.recording = self.recording or [], None
        x = np.concatenate(chunks) if chunks else np.zeros(0, dtype=np.float32)
        if self.rate != SAMPLE_RATE:
            x = resample_fft(x, self.rate, SAMPLE_RATE)
        n = int(round(seconds * SAMPLE_RATE))
        x = x[:n]
        return np.pad(x, (0, n - len(x))).astype(np.float32)

    # ---------- UI (Tk thread only) ----------

    def _build_ui(self):
        r = self.root
        r.title("Max wake takes")
        r.configure(bg=BG)
        r.geometry("980x640")
        self.head = tk.Label(r, bg=BG, fg=DIM, font=("Segoe UI", 12))
        self.head.pack(pady=(16, 0))
        self.badge = tk.Label(r, bg=BG, fg="white", font=("Segoe UI Semibold", 12), padx=12, pady=2)
        self.badge.pack(pady=(10, 0))
        self.prompt = tk.Label(r, bg=BG, fg=FG, font=("Segoe UI Semibold", 44), wraplength=920)
        self.prompt.pack(pady=(14, 4))
        self.instruction = tk.Label(r, bg=BG, fg=FG, font=("Segoe UI", 18), wraplength=920)
        self.instruction.pack()
        self.meter = tk.Canvas(r, width=METER_W, height=METER_H, bg=BG, highlightthickness=0)
        self.meter.pack(pady=(26, 0))
        self.meter.create_rectangle(0, 0, METER_W, METER_H, fill="#23233a", width=0)
        self.bar = self.meter.create_rectangle(0, 0, 0, METER_H, fill=COLORS["ok"], width=0)
        self.level = tk.Label(r, bg=BG, fg=DIM, font=("Consolas", 11))
        self.level.pack()
        self.status = tk.Label(r, bg=BG, fg=FG, font=("Segoe UI", 13), wraplength=920)
        self.status.pack(pady=(14, 0))
        buttons = tk.Frame(r, bg=BG)
        buttons.pack(pady=(18, 0))
        self.rec_btn = tk.Button(buttons, text="Record  (Space)", width=18, takefocus=0, command=self.on_record)
        self.rec_btn.pack(side="left", padx=6)
        self.redo_btn = tk.Button(buttons, text="Redo last  (R)", width=14, takefocus=0, command=self.on_redo)
        self.redo_btn.pack(side="left", padx=6)
        r.bind("<space>", self.on_record)
        r.bind("<Return>", self.on_record)
        r.bind("<KP_Enter>", self.on_record)
        r.bind("r", self.on_redo)
        r.bind("R", self.on_redo)
        r.bind("<Escape>", lambda e: r.destroy())
        r.protocol("WM_DELETE_WINDOW", r.destroy)
        for w in (self.prompt, self.instruction):
            w.bind("<Button-1>", self.on_record)
        self._status("Press Space, Enter or click the prompt when you are ready. Each take stops by itself.")

    def _status(self, text, color="ready"):
        self.status.config(text=text, fg=COLORS[color])

    def render(self):
        if self.index >= len(self.plan):
            self.head.config(text=f"{len(self.plan)} of {len(self.plan)} prompts done this run")
            self.badge.config(text="  FINISHED  ", bg=MODE_COLORS["room"])
            self.prompt.config(text="All done")
            self.instruction.config(text=f"Takes are in {self.out}. Press Esc to close.")
            self.rec_btn.config(state="disabled")
            self.redo_btn.config(state="normal" if self.undo else "disabled")
            return
        t = self.plan[self.index]
        self.head.config(text=f"{t.group}     {self.pos[self.index]}/{self.totals[t.group]}"
                              f"        (prompt {self.index + 1} of {len(self.plan)} this run)")
        tag = "TEST: keep on laptop" if t.split == "test" else t.mode.upper()
        self.badge.config(text=f"  {tag}  ", bg=MODE_COLORS[t.mode])
        self.prompt.config(text=t.prompt)
        self.instruction.config(text=t.instruction)
        self.rec_btn.config(state="normal" if self.state == "idle" else "disabled")
        self.redo_btn.config(state="normal" if self.undo and self.state == "idle" else "disabled")

    def _tick(self):
        self.meter_val = max(self.live_peak, self.meter_val * 0.88)
        db = dbfs(self.meter_val)
        frac = min(1.0, max(0.0, (db + 60) / 60))
        colour = COLORS["ok"] if self.meter_val < 0.7 else (COLORS["warn"] if self.meter_val < 0.95
                                                           else COLORS["recording"])
        self.meter.coords(self.bar, 0, 0, int(METER_W * frac), METER_H)
        self.meter.itemconfig(self.bar, fill=colour)
        if self.state == "recording":
            left = max(0.0, self.plan[self.index].seconds - (time.monotonic() - self.t0))
            self.level.config(text=f"RECORDING  {left:.1f} s left   |   level {db:.0f} dBFS")
        else:
            self.level.config(text=f"level {db:.0f} dBFS")
        self.root.after(50, self._tick)

    # ---------- actions ----------

    def on_record(self, _=None):
        if self.state != "idle" or self.index >= len(self.plan):
            return
        take = self.plan[self.index]
        if winsound:  # cue without blocking: the capture starts right away
            threading.Thread(target=winsound.Beep, args=(1200 if take.mode != "room" else 500, 150),
                             daemon=True).start()
        with self.lock:
            self.recording = []
        self.state = "recording"
        self.t0 = time.monotonic()
        self.render()
        self._status(f"Recording... say it now ({take.seconds:.0f} s)", "recording")
        self.root.after(int(take.seconds * 1000), self._on_take_done)

    def _on_take_done(self):
        take = self.plan[self.index]
        audio = self._take_audio(take.seconds)
        self.state = "idle"
        peak = float(np.max(np.abs(audio)))
        db = dbfs(peak)
        if take.mode != "room" and peak < MIN_PEAK[take.mode]:
            self.render()
            self._status(f"Too quiet ({db:.0f} dBFS), nothing saved. Press Space to say it again.", "warn")
            return
        path = save_take(self.out, take, audio)
        rel = path.relative_to(self.out).as_posix()
        clipped = peak >= 0.99
        append_manifest(self.out, {
            "file": rel, "phrase": take.phrase, "split": take.split, "mode": take.mode,
            "prompt": take.prompt, "seconds": take.seconds, "peak_dbfs": f"{db:.1f}",
            "clipped": int(clipped), "recorded_at": dt.datetime.now().isoformat(timespec="seconds"),
            "device": self.device_name})
        self.undo = (self.index, path, rel)
        self.kept += 1
        self.index += 1
        self.render()
        msg = f"Saved {rel}  (peak {db:.0f} dBFS)"
        if clipped:
            msg += "   CLIPPED: too loud, press R to redo"
        self._status(msg, "warn" if clipped else "ok")
        if self.selftest:
            self.root.after(200, self.root.destroy)

    def on_redo(self, _=None):
        if self.state != "idle" or self.undo is None:
            return
        idx, path, rel = self.undo
        self.undo = None
        path.unlink(missing_ok=True)
        remove_manifest_row(self.out, rel)
        self.kept -= 1
        self.index = idx
        self.render()
        self._status("Last take deleted. Press Space to record it again.")

    def close(self):
        if self.stream is not None:
            self.stream.stop()
            self.stream.close()
            self.stream = None


# ---------- startup helpers ----------

def list_devices():
    default = sd.default.device[0]
    for i, d in enumerate(sd.query_devices()):
        if d["max_input_channels"] > 0:
            mark = "*" if i == default else " "
            print(f"{mark} {i:3d}  {d['name']}  ({d['max_input_channels']} ch, {d['default_samplerate']:.0f} Hz)")
    print("* = Windows default input (used when --device is not given)")


def resolve_device(arg):
    if arg is None:
        idx = sd.default.device[0]
        if idx is None or int(idx) < 0:
            raise SystemExit("No default input device. Run with --list-devices and pass --device.")
        return int(idx)
    if arg.isdigit():
        return int(arg)
    matches = [i for i, d in enumerate(sd.query_devices())
               if d["max_input_channels"] > 0 and arg.lower() in d["name"].lower()]
    if not matches:
        raise SystemExit(f"No input device matches {arg!r}. Run with --list-devices.")
    return matches[0]


def selftest(device_arg):
    """Opens the window, records 0.5 s from the mic into a temp folder, checks the WAV, closes, deletes."""
    device = resolve_device(device_arg)
    tmp = Path(tempfile.mkdtemp(prefix="wake_takes_selftest_"))
    problems = []
    try:
        root = tk.Tk()
        plan = [Take("selftest", "train", "room", "selftest", "(selftest: 0.5 s)", 0.5, "Selftest")]
        app = Recorder(root, plan, tmp, device, selftest=True)
        root.mainloop()                     # returns when the window closes (auto-closed below)
        app.close()
        if app.kept != 1:
            problems.append(f"expected 1 saved take, got {app.kept}")
        else:
            path = tmp / "selftest" / "train" / "room_001.wav"
            with wave.open(str(path), "rb") as w:
                ch, sw, rate, n, comp = (w.getnchannels(), w.getsampwidth(), w.getframerate(),
                                         w.getnframes(), w.getcomptype())
            if (ch, sw, rate, comp) != (1, 2, SAMPLE_RATE, "NONE"):
                problems.append(f"bad format: channels={ch} width={sw} rate={rate} comp={comp}")
            if n != int(0.5 * SAMPLE_RATE):
                problems.append(f"bad length: {n} frames, expected {int(0.5 * SAMPLE_RATE)}")
            # never overwrite: a second take of the same mode must get the next number
            again = save_take(tmp, plan[0], np.zeros(SAMPLE_RATE // 10, dtype=np.float32))
            if again.name != "room_002.wav" or not path.exists():
                problems.append(f"numbering/overwrite check failed: {again.name}")
            print(f"Mic: {app.device_name} (opened at {app.rate} Hz, saved as 16 kHz)")
            print(f"Recorded a 0.5 s take: {ch} ch, {8 * sw} bit, {rate} Hz, {n} frames")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    if problems:
        print("SELFTEST FAIL: " + "; ".join(problems))
        return 1
    print("Tk window opened and closed. Temp take deleted. SELFTEST PASS")
    return 0


def main(argv=None):
    sys.stdout.reconfigure(errors="replace")
    ap = argparse.ArgumentParser(description="Record own-voice takes for the Max wake-word model.")
    ap.add_argument("--quick", action="store_true", help="short ~15 min session (about 200 takes)")
    ap.add_argument("--only", nargs="+", choices=list(ONLY_PHRASES),
                    help="record just these sets (for splitting the session over several sittings)")
    ap.add_argument("--device", help="input device index or part of its name (default: Windows default mic)")
    ap.add_argument("--list-devices", action="store_true", help="list input devices and exit")
    ap.add_argument("--selftest", action="store_true",
                    help="record 0.5 s to a temp folder, check the WAV, auto-close the window")
    args = ap.parse_args(argv)

    if args.list_devices:
        list_devices()
        return 0
    if args.selftest:
        return selftest(args.device)

    device = resolve_device(args.device)
    plan = build_plan(args.quick, args.only)
    if not plan:
        ap.error("nothing to record with these options")
    minutes = sum(t.seconds + 2.5 for t in plan) / 60
    root = tk.Tk()
    app = Recorder(root, plan, OUT_ROOT, device)
    print(f"Mic: {app.device_name}. {len(plan)} prompts, about {minutes:.0f} min. Saving to {OUT_ROOT}")
    root.mainloop()
    app.close()
    print(f"Done: {app.kept} takes kept from this run in {OUT_ROOT}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
