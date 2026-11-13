"""Export the Python desktop tools (maxbot/desktop.py) as JSON fixtures for the C++ parity tests.

Usage: <max venv python> tools/desktop_export.py <MAXPY dir> <out.json>

The Python Max is only imported, never modified.  The export holds:
  defs      the ten tool definitions (name, description, input_schema)
  keys      parse_key_sequence results / error texts
  match     match_window results
  clamp     clamp_volume results / error texts
  events    combo_events / text_chunks / scaled_size
  scenarios (state, tool, arguments) -> result text, is_error, image sizes and what the fake backend saw.
All values are synthetic (window titles, texts); nothing is read from the live desktop.
"""

from __future__ import annotations

import asyncio
import base64
import io
import json
import sys
import types

maxpy, out_path = sys.argv[1], sys.argv[2]
sys.path.insert(0, maxpy)

from maxbot import desktop as d  # noqa: E402
from maxbot.riskgate import Fg  # noqa: E402

BASE = [
    {"hwnd": 10, "title": "Inbox - Google Chrome", "process": "chrome.exe", "pid": 1},
    {"hwnd": 11, "title": "notes.txt - Notepad", "process": "notepad.exe", "pid": 2},
    {"hwnd": 12, "title": "Calculator", "process": "calculatorapp.exe", "pid": 3, "minimized": True},
    {"hwnd": 13, "title": "Chrome Settings", "process": "msedge.exe", "pid": 4},
    {"hwnd": 14, "title": "Ünicöde Titel €", "process": "", "pid": 5, "maximized": True},
]


def wins_from(cfg: list[dict]) -> list[d.Win]:
    return [d.Win(w["hwnd"], w["title"], w["process"], w["pid"], False, w.get("minimized", False), w.get("maximized", False)) for w in cfg]


class FakeBE:
    def __init__(self, st: dict) -> None:
        self.w = [dict(w) for w in st.get("windows", BASE)]
        self.fg = st["fg"] if "fg" in st else {"hwnd": 10, "title": "Inbox - Google Chrome", "process": "chrome.exe"}
        self.stubborn = set(st.get("stubborn", []))
        self.focus_works = st.get("focus_works", True)
        self.send_fail = st.get("send_fail", False)
        self.send_fg_change = st.get("send_fg_change")
        self.show_ignored = st.get("show_ignored", False)
        self.sent, self.raised, self.closed, self.shown = [], [], [], []

    def foreground(self):
        if self.fg is None:
            return None
        return Fg(hwnd=self.fg["hwnd"], process=self.fg["process"], title=self.fg["title"], cls="", pid=1)

    def windows(self):
        fgh = self.fg["hwnd"] if self.fg else None
        out = wins_from(self.w)
        return [d.Win(w.hwnd, w.title, w.process, w.pid, w.hwnd == fgh, w.minimized, w.maximized) for w in out]

    def send(self, events):
        if self.send_fail:
            raise OSError("blocked")
        self.sent.append([list(e) for e in events])
        c = self.send_fg_change
        if c and len(self.sent) == c["after"]:
            self.fg = {"hwnd": c["to"], "process": "notepad.exe", "title": "t"}

    def show(self, hwnd, cmd):
        self.shown.append([hwnd, cmd])
        if self.show_ignored:
            return
        for w in self.w:
            if w["hwnd"] == hwnd:
                w["minimized"], w["maximized"] = cmd == 6, cmd == 3

    def restore(self, hwnd):
        self.show(hwnd, 9)

    def raise_window(self, hwnd):
        self.raised.append(hwnd)
        if self.focus_works:
            w = next((x for x in self.w if x["hwnd"] == hwnd), None)
            self.fg = {"hwnd": hwnd, "process": w["process"] if w else "x.exe", "title": w["title"] if w else "t"}

    def close(self, hwnd):
        self.closed.append(hwnd)
        if hwnd not in self.stubborn:
            self.w = [w for w in self.w if w["hwnd"] != hwnd]


class FakeVol:
    def __init__(self, st):
        v = st.get("volume", {"level": 50, "muted": False})
        self.level, self.muted = v["level"], v["muted"]

    def get(self):
        return self.level, self.muted

    def set_level(self, v):
        self.level = v

    def set_mute(self, m):
        self.muted = m


class FakeClip:
    def __init__(self, st):
        self.text = st.get("clipboard", "")

    def get(self):
        return self.text

    def set(self, t):
        self.text = t


def run_scenario(sc: dict) -> dict:
    st = sc.get("state", {})
    be, vol, clip = FakeBE(st), FakeVol(st), FakeClip(st)
    opened = []
    approved_calls = []

    def fake_open(target, args):
        opened.append([target, args])
        if st.get("open_error"):
            return st["open_error"]
        add = st.get("open_add")
        if add:
            be.w.append(dict(add))
            if st.get("open_add_fg"):
                be.fg = {"hwnd": add["hwnd"], "process": add["process"], "title": add["title"]}
        return None

    def fake_grab(mode):
        g = st.get("grab", {"w": 3200, "h": 1800})
        if "error" in g:
            return None, g["error"]
        from PIL import Image

        return Image.new("RGB", (g["w"], g["h"]), (10, 20, 30)), ""

    kw = {}
    if "approved" in st:
        ap = st["approved"]

        def approved(name, args):
            approved_calls.append([name, args])
            if ap == "raise":
                raise RuntimeError("boom")
            return ap

        kw["approved"] = approved
    if "foreground_provider" in st:
        fp = st["foreground_provider"]
        kw["foreground"] = (lambda: None) if fp is None else (lambda: Fg(hwnd=fp["hwnd"], process=fp["process"], title=fp["title"], cls="", pid=1))
    d._open_target, d._grab = fake_open, fake_grab
    tools = {t.name: t for t in d.sdk_tools(_backend=be, _volume=vol, _clipboard=clip, **kw)}
    res = asyncio.run(tools[sc["tool"]].handler(sc["args"]))
    content = res["content"]
    images = []
    for c in content[1:]:
        from PIL import Image

        img = Image.open(io.BytesIO(base64.b64decode(c["data"])))
        images.append({"w": img.size[0], "h": img.size[1], "mime": c["mimeType"]})
    return {"text": content[0]["text"], "is_error": bool(res.get("is_error")), "images": images,
            "seen": {"sent": be.sent, "raised": be.raised, "closed": be.closed, "shown": be.shown, "opened": opened,
                     "clipboard": clip.text, "volume": [vol.level, vol.muted], "approved_calls": approved_calls}}


def S(tool, args, **state):
    return {"tool": tool, "args": args, "state": state}


def scenarios() -> list[dict]:
    out = []
    T = "desktop_"
    out += [S(T + "list_windows", {}), S(T + "list_windows", {}, windows=[]),
            S(T + "list_windows", {}, windows=[{"hwnd": i, "title": f"w{i} " + "t" * 90, "process": "p.exe", "pid": i} for i in range(1, 66)], fg=None)]
    # focus
    for args, st in [
        ({"title": "calc"}, {}), ({"handle": "11"}, {}), ({"handle": 11}, {}), ({"handle": "0xB"}, {}), ({}, {}),
        ({"title": "zzz"}, {}), ({"handle": "abc"}, {}), ({"handle": 999}, {}), ({"title": 5}, {}),
        ({"handle": 11}, {"focus_works": False}), ({"handle": 11}, {"focus_works": False, "fg": None}),
        ({"title": "ünic"}, {}), ({"title": "NOTEPAD"}, {}), ({"title": "msedge"}, {}), ({"handle": True}, {}),
        ({"handle": 1.5}, {}), ({"handle": "0b1011"}, {}), ({"handle": "011"}, {}), ({"handle": "1_1"}, {}), ({"handle": ""}, {"title": "x"}),
    ]:
        out.append(S(T + "focus_window", args, **st))
    # open
    for args, st in [
        ({"target": " notepad "}, {}), ({"target": "notepad", "args": ["a.txt", "b.txt"]}, {}), ({"target": ""}, {}), ({}, {}),
        ({"target": 5}, {}), ({"target": "x", "args": 5}, {}), ({"target": "nope.exe"}, {"open_error": "file not found"}),
        ({"target": "ms-settings:sound"}, {"open_add": {"hwnd": 20, "title": "Sound - Settings", "process": "applicationframehost.exe", "pid": 9}}),
        ({"target": "notepad"}, {"open_add": {"hwnd": 21, "title": "Untitled - Notepad", "process": "notepad.exe", "pid": 8}, "open_add_fg": True}),
        ({"target": "https://example.com", "args": "  "}, {}), ({"target": "calc", "args": "/x y"}, {}),
        ({"target": "app"}, {"fg": None}), ({"target": "app"}, {"fg": None, "open_add": {"hwnd": 30, "title": "App", "process": "", "pid": 1}, "focus_works": False}),
    ]:
        out.append(S(T + "open_app", args, **st))
    # keys / type
    for args, st in [
        ({"keys": "ctrl+l enter"}, {"fg": {"hwnd": 9, "title": "t", "process": "notepad.exe"}, "approved": 9}),
        ({"keys": "nosuchkey"}, {"approved": 10}), ({"keys": "ctrl+"}, {}), ({"keys": ""}, {}), ({"keys": 5}, {}), ({}, {}),
        ({"keys": "a b c"}, {"approved": 10, "send_fg_change": {"after": 1, "to": 1}}),
        ({"keys": "enter"}, {"approved": 9}), ({"keys": "ctrl+shift+t alt+tab, win+d volumemute f5 ctrl+/"}, {}),
        ({"keys": "enter"}, {"send_fail": True}), ({"keys": "enter"}, {"approved": 0}), ({"keys": "enter"}, {"approved": None}),
        ({"keys": "enter"}, {"approved": "raise"}), ({"keys": "enter"}, {"approved": 10, "fg": None}),
        ({"keys": " ".join(["a"] * 21)}, {}), ({"keys": "up down left right home end pageup pagedown insert delete"}, {}),
    ]:
        out.append(S(T + "press_keys", args, **st))
    for args, st in [
        ({"text": "hello"}, {"approved": 10}), ({"text": "hello"}, {"approved": 9}), ({"text": "hello"}, {}),
        ({"text": "hello"}, {"approved": 9, "fg": None}), ({"text": "x" * 100}, {"approved": 10, "send_fg_change": {"after": 1, "to": 77}}),
        ({"text": ""}, {}), ({}, {}), ({"text": 5}, {}), ({"text": "x" * 4001}, {}), ({"text": "x" * 4000}, {}),
        ({"text": "hé\n€\t\U0001F600 end\r\nline"}, {"approved": 10}), ({"text": "SECRET-TEXT"}, {"send_fail": True}),
        ({"text": "x" * 85}, {"approved": 10}),
        ({"text": "ab\r\n" * 30}, {"approved": 10, "send_fg_change": {"after": 2, "to": 5}}),
        ({"text": "hello"}, {"foreground_provider": {"hwnd": 9, "title": "t", "process": "n.exe"}, "approved": 9, "fg": {"hwnd": 1, "title": "o", "process": "o.exe"}}),
        ({"text": "hello"}, {"foreground_provider": None, "approved": 9}),
        ({"text": "hello"}, {"fg": {"hwnd": 10, "title": "", "process": "chrome.exe"}, "approved": 12}),
        ({"text": "hello"}, {"fg": {"hwnd": 10, "title": "T" * 100, "process": "chrome.exe"}, "approved": 12}),
    ]:
        out.append(S(T + "type_text", args, **st))
    # volume
    for args, vst in [
        ({}, {"level": 50, "muted": False}), ({"level": 30}, {}), ({"level": 400}, {}), ({"level": "loud"}, {}), ({"mute": True}, {}),
        ({"mute": "yes"}, {}), ({"level": 10, "mute": False}, {"level": 50, "muted": True}), ({"level": 49.6}, {}), ({"level": "40"}, {}),
        ({"level": 0.4}, {}), ({"level": -5}, {}), ({"level": 50.0}, {}), ({"level": True}, {}), ({"level": [1]}, {}), ({"level": 12.5}, {}),
        ({"level": 2.5}, {}), ({"level": 3.5}, {}), ({"level": "1e1"}, {}), ({"level": " 7 "}, {}), ({"level": "nan"}, {}), ({"level": "inf"}, {}),
        ({"level": 1e20}, {}), ({"level": 1e-7}, {}), ({"level": 123456789.5}, {}), ({"level": 20, "mute": "x"}, {}), ({"level": None, "mute": None}, {}),
        ({"level": "0x10"}, {}), ({"level": "1_0"}, {}), ({"level": ""}, {}), ({"level": {}}, {}),
    ]:
        out.append(S(T + "set_volume", args, volume=vst if vst else {"level": 50, "muted": False}))
    # screenshot
    for args, st in [
        ({}, {}), ({"target": "screen"}, {"grab": {"w": 3200, "h": 1800}}), ({"target": "foreground"}, {"grab": {"w": 800, "h": 600}}),
        ({"target": "bogus"}, {}), ({"target": 5}, {}), ({"target": "window"}, {"grab": {"w": 1568, "h": 1000}}),
        ({"target": "foreground"}, {"grab": {"error": "no visible foreground window"}}), ({"target": ""}, {"grab": {"error": ""}}),
        ({"target": "full"}, {"grab": {"w": 1000, "h": 3136}}), ({"target": "screen"}, {"grab": {"w": 1569, "h": 2}}),
        ({"target": "screen"}, {"grab": {"w": 3, "h": 1}}),
    ]:
        out.append(S(T + "screenshot", args, **st))
    # close
    for args, st in [
        ({"title": "notepad"}, {}), ({"handle": 12}, {}), ({"title": "nothing like this"}, {}), ({}, {}),
        ({"title": "notepad"}, {"stubborn": [11]}), ({"handle": "0x999"}, {}),
    ]:
        out.append(S(T + "close_window", args, **st))
    # window state
    for args, st in [
        ({"title": "notepad", "state": "minimize"}, {}), ({"title": "notepad", "state": "Restore"}, {}), ({"handle": 11, "state": "maximise"}, {}),
        ({"title": "notepad", "state": "explode"}, {}), ({"title": "zzz", "state": "restore"}, {}), ({"title": "notepad", "state": None}, {}),
        ({"title": "notepad"}, {}), ({"title": "notepad", "state": "maximize"}, {"show_ignored": True}),
        ({"title": "calc", "state": "normal"}, {}), ({"title": "calc", "state": " MINIMIZED "}, {}), ({"title": "notepad", "state": 5}, {}),
        ({"handle": 14, "state": "restore"}, {}), ({"handle": 14, "state": "minimize"}, {}),
    ]:
        out.append(S(T + "window_state", args, **st))
    # clipboard
    for args, st in [
        ({}, {"clipboard": ""}), ({"text": "hello"}, {"clipboard": "old"}), ({}, {"clipboard": "hello"}), ({"text": 5}, {"clipboard": "old"}),
        ({"text": "x" * 100001}, {"clipboard": "hello"}), ({"text": "x" * 100000}, {"clipboard": "hello"}), ({}, {"clipboard": "y" * 5000}),
        ({}, {"clipboard": "y" * 4000}), ({}, {"clipboard": "y" * 4001}), ({"text": "€\U0001F600"}, {}), ({}, {"clipboard": "€\U0001F600 x"}),
        ({"text": ""}, {"clipboard": "old"}), ({"text": None}, {"clipboard": "abc"}),
    ]:
        out.append(S(T + "clipboard", args, **st))
    return out


def tick_time():
    n = [0]

    def mono():
        n[0] += 1
        return n[0] * 0.3

    d.time = types.SimpleNamespace(sleep=lambda s: None, monotonic=mono)


def main() -> None:
    tick_time()
    obj = {"type": "object", "properties": {}}  # noqa: F841
    defs = [{"name": t.name, "description": t.description, "input_schema": t.input_schema}
            for t in d.sdk_tools(_backend=FakeBE({}), _volume=FakeVol({}), _clipboard=FakeClip({}))]

    def attempt(fn):
        try:
            return {"ok": fn()}
        except ValueError as e:
            return {"err": str(e)}

    key_specs = ["ctrl+l", "alt+tab", "win+d", "enter", "Ctrl+Shift+T enter", "ctrl+a, delete", "volumemute", "playpause", "f5", "ctrl+/",
                 "control+menu+del", "5", "", "   ", "ctrl+", "nosuchkey", "ctrl+nosuch", "a+b", "f99", "f0", "f24", "f1", "ctrl+ctrl+x+y z+",
                 None, 5, " ".join(["a"] * 21), " ".join(["a"] * 20), "+", "ctrl++", "ctrl+shift+alt+delete", "ESC", "  Tab  ,  space ",
                 "ctrl+;", "shift+'", "super+e", "cmd+r", "a,b,c", ",,a,,", "ctrl+é", "up+down", "ctrl+f13 f12", "mute stop mediastop",
                 "browserback browserforward browserrefresh browserhome", "nexttrack prevtrack medianext mediaprev previoustrack",
                 "prtsc printscreen capslock apps", "ctrl+[ ctrl+] ctrl+\\ ctrl+= ctrl+- ctrl+. ctrl+, ctrl+`", " enter "]
    keys = [{"spec": s, **attempt(lambda s=s: d.parse_key_sequence(s))} for s in key_specs]

    qs = [("NOTEPAD", None), ("notepad.exe", None), ("chrome", None), ("Chrome Set", None), ("calc", None), ("zzz", None), ("  ", None),
          (None, None), ("ünic", None), ("ÜNICÖDE", None), ("msedge", None), ("settings", None), ("Inbox", None), ("exe", None),
          ("calculatorapp", None), ("CalculatorApp.EXE", None), ("t", None), (None, 11), (None, "0xB"), (None, "12"), (None, 99), (None, "abc"),
          (None, ""), ("notepad", ""), ("notepad", 99), (None, " 13 "), (None, "-1"), (None, "+10"), (None, "0o12"), (None, "0b1010"), (None, "010"),
          (None, "1_0"), (None, "_10"), (None, "10_"), (None, True), (None, 11.0), (None, "0x"), (None, "0XA"), (None, 0)]
    wl = wins_from(BASE)
    wl[0] = d.Win(10, wl[0].title, wl[0].process, 1, True)
    match = []
    for q, h in qs:
        w, why = d.match_window(wl, q, h)
        match.append({"query": q, "handle": h, "hwnd": w.hwnd if w else None, "why": why})
    match_empty = d.match_window([], "x")[1]

    clamps = [0, 100, 30, -5, 250, 49.6, "40", 0.4, 0.5, 1.5, 2.5, 99.5, 100.5, -0.5, " 12 ", "1e1", "1_0", "1__0", "_1", "1_", "0x10", "", "  ", "abc",
              "nan", "inf", "-inf", "Infinity", "+7", "7.", ".5", "1e400", "-1e400", None, True, False, "loud", float("inf"), 1e20, -1e20, [1], {}, "١٢"]
    clamp = []

    def jv(v):  # JSON-safe spelling of the input
        if isinstance(v, float) and v in (float("inf"), float("-inf")):
            return {"$float": "inf" if v > 0 else "-inf"}
        return v

    for v in clamps:
        try:
            clamp.append({"in": jv(v), "ok": d.clamp_volume(v)})
        except ValueError as e:
            clamp.append({"in": jv(v), "err": str(e)})

    events = {
        "combo": [{"vks": v, "events": [list(e) for e in d.combo_events(v)]} for v in ([0x11, ord("L")], [0x0D], [0x11, 0x26], [0x5B, 0x44], [0x2E], [0x12, 0x09, 0x5D])],
        "chunks": [{"text": t, "size": s, "chunks": [[list(e) for e in c] for c in d.text_chunks(t, s)]} for t, s in
                   [("hé\n€", 40), ("\r\n", 40), ("x" * 100, 40), ("\U0001F600", 40), ("a\tb", 40), ("\r", 40), ("\n\r", 40), ("x" * 100, 7), ("", 40),
                    ("a\r\n\r\nb", 3), ("\U0001F600\U0001F600\U0001F600", 2), ("x" * 40, 40), ("x" * 41, 40)]],
        "scaled": [{"w": w, "h": h, "out": list(d.scaled_size((w, h)))} for w, h in
                   [(1000, 500), (3136, 1568), (1568, 3136), (1568, 1568), (1569, 1), (3200, 1800), (1, 5000), (1920, 1080), (5120, 1440), (7680, 4320), (3, 1)]],
    }

    sc = scenarios()
    results = [{**s, **run_scenario(s)} for s in sc]
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump({"base": BASE, "defs": defs, "keys": keys, "match": match, "match_empty": match_empty, "clamp": clamp, "events": events,
                   "scenarios": results}, f, ensure_ascii=True, indent=0, allow_nan=False)
    print(f"wrote {out_path}: {len(defs)} defs, {len(keys)} key specs, {len(match)} matches, {len(clamp)} clamps, {len(results)} scenarios")


main()
