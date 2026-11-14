"""Shared setup for the gate corpus generators (gate_gen_*.py).

Imports the REAL Python gate (``maxbot.riskgate``) from the Python Max folder (read only) and offers helpers to
write JSON-lines corpora.  Nothing here touches the owner's data: every path in a corpus is synthetic
(C:\\Users\\u\\...).  Run with the Python Max venv:  max\\.venv\\Scripts\\python.exe -B tools\\gate_gen_*.py
"""
from __future__ import annotations
$g

import json
import os
import sys
from pathlib import Path

MAX = os.environ.get("MAX_PY_DIR", r"C:\Users\shash\playground\max")
HERE = Path(__file__).resolve().parent
CORPUS = HERE.parent / "tests" / "gate" / "corpus"
BUILD = HERE.parent / "build-gate"
for _p in (MAX, os.path.join(MAX, "tests")):
    if _p not in sys.path:
        sys.path.insert(0, _p)
sys.dont_write_bytecode = True

import maxbot.riskgate as rg  # noqa: E402

# The synthetic policy context used by the Python tests (also the base of every generated context).
H = r"C:\Users\u"
M = H + r"\playground\max"
BASE_CTX = {
    "home": H, "max_root": M, "cwd": H, "python_base": r"C:\Users\u\AppData\Local\Programs\Python\Python313",
    "env": {"APPDATA": r"C:\Users\u\AppData\Roaming", "LOCALAPPDATA": r"C:\Users\u\AppData\Local",
            "TEMP": r"C:\Users\u\AppData\Local\Temp", "USERPROFILE": H, "WINDIR": r"C:\Windows",
            "PROGRAMDATA": r"C:\ProgramData", "SYSTEMDRIVE": "C:"},
    "extra_confirm_tools": [], "profile": "strict", "allow_security_changes": False,
}


def mk_ctx(d: dict) -> "rg.PolicyContext":
    return rg.PolicyContext(home=d["home"], max_root=d["max_root"], cwd=d["cwd"], python_base=d["python_base"],
                            env=dict(d["env"]), extra_confirm_tools=tuple(d["extra_confirm_tools"]),
                            profile=d["profile"], allow_security_changes=d["allow_security_changes"])


def mk_state(d: dict | None):
    if d is None:
        return None
    return rg.RelaxState(
        tainted=d["tainted"], taint_src=d["taint_src"], created=set(d["created"]),
        last_input=tuple(d["last_input"]) if d["last_input"] else None,
        fg=rg.Fg(**d["fg"]) if d["fg"] else None, downloaded=set(d["downloaded"]))


class Ctxs:
    """Registry that gives every distinct context dict a short id (corpora refer to contexts by id)."""

    def __init__(self) -> None:
        self.by_key: dict[str, str] = {}
        self.table: dict[str, dict] = {}

    def id(self, d: dict) -> str:
        key = json.dumps(d, sort_keys=True)
        if key not in self.by_key:
            cid = f"c{len(self.by_key)}"
            self.by_key[key] = cid
            self.table[cid] = d
        return self.by_key[key]


def write_jsonl(path: Path, rows) -> int:
    path.parent.mkdir(parents=True, exist_ok=True)
    n = 0
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        for r in rows:
            fh.write(json.dumps(r, ensure_ascii=True, separators=(",", ":"), sort_keys=False) + "\n")
            n += 1
    return n


def read_jsonl(path: Path):
    with open(path, encoding="utf-8") as fh:
        for line in fh:
            if line.strip():
                yield json.loads(line)


def verdict_json(v) -> list:
    return [v.decision.name, list(v.rules), v.reason, v.spoken_summary, v.challenge]


def hit_json(h) -> list:
    return [h.tier, h.rule, h.summary, h.seg, h.cls, h.mode, h.path, h.tag]
