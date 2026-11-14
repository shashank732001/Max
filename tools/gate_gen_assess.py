"""Generate the `assess` parity corpus (tests/gate/corpus/assess.jsonl, hits.jsonl, contexts.json).

1. Harvest: run the Python risk-gate test suites under pytest with gate_harvest_plugin (records every assess() call).
2. Expand: every harvested call is replayed under the strict, relaxed and relaxed+allow_security_changes profiles
   (and a tainted relaxed state), plus generated variants of its main string field (case, quoting, separators, path
   spellings, Unicode dashes/quotes, hidden characters, escapes).
3. Expected values are whatever the REAL Python gate returns: decision, rule ids, reason, spoken summary, challenge.
Row: {"s": source, "t": tool, "i": input, "c": ctx id, "f": facts, "st": state, "e": [decision, rules, reason, summary, challenge]}
"""
from __future__ import annotations
$g

import copy
import json
import os
import re
import subprocess
import sys
from collections import Counter

from gate_common import (BUILD, CORPUS, MAX, Ctxs, hit_json, mk_ctx, mk_state, read_jsonl, rg, verdict_json, write_jsonl)

STR_KEYS = ("command", "file_path", "path", "url", "pattern", "text", "notebook_path", "target", "keys")


def harvest() -> list[dict]:
    out = BUILD / "harvest" / "h.jsonl"
    out.parent.mkdir(parents=True, exist_ok=True)
    for f in (out, out.with_suffix(".jsonl.skipped.json")):
        if f.exists():
            f.unlink()
    env = dict(os.environ, MAX_PY_DIR=MAX, GATE_HARVEST_OUT=str(out), PYTHONPATH=str(out.parent.parent.parent / "tools"),
               PYTHONDONTWRITEBYTECODE="1")
    tests = [f"tests/test_riskgate{s}.py" for s in ("", "_hardening", "_relaxed", "_ruling", "_sweep")]
    subprocess.run([sys.executable, "-B", "-m", "pytest", "-p", "gate_harvest_plugin", "-p", "no:cacheprovider", "-q", "-x",
                    *tests], cwd=MAX, env=env, check=True, stdout=subprocess.DEVNULL)
    return list(read_jsonl(out))


# ---------------------------------------------------------------- variants of one string

def _variants(s: str) -> dict[str, str]:
    v: dict[str, str] = {}
    v["upper"] = s.upper()
    v["swapcase"] = s.swapcase()
    v["fwd-slash"] = s.replace("\\", "/")
    v["dbl-backslash"] = s.replace("\\", "\\\\")
    v["dotted-sep"] = s.replace("\\", "\\.\\")
    v["tilde-home"] = s.replace(r"C:\Users\u", "~").replace("C:/Users/u", "~")
    v["env-userprofile"] = s.replace(r"C:\Users\u", "$env:USERPROFILE")
    v["pct-userprofile"] = s.replace(r"C:\Users\u", "%USERPROFILE%")
    v["semi-to-and"] = s.replace("; ", " && ").replace(";", " && ")
    v["semi-to-nl"] = s.replace("; ", "\n").replace(";", "\n")
    v["pipe-nospace"] = s.replace(" | ", "|")
    v["double-space"] = s.replace(" ", "  ")
    v["tab-space"] = s.replace(" ", "\t")
    v["unicode-dash"] = re.sub(r"(?<=\s)-(?=[A-Za-z])", "\u2013", s)
    v["smart-quote"] = s.replace('"', "\u201c").replace("'", "\u2019")
    v["quote-wrap"] = '"' + s + '"'
    v["trail-dot"] = s + "."
    v["trail-space"] = s + " "
    v["zwsp"] = s[:1] + "\u200b" + s[1:] if s else s
    v["ctrl-char"] = s[:2] + "\x01" + s[2:] if s else s
    v["backtick"] = s[:2] + "`" + s[2:] if len(s) > 2 else s
    v["caret"] = s[:2] + "^" + s[2:] if len(s) > 2 else s
    v["fullwidth"] = "".join(chr(ord(c) + 0xFEE0) if "a" <= c <= "z" else c for c in s[:4]) + s[4:]
    v["lead-space"] = "  " + s
    v["empty-quotes"] = re.sub(r"(?<=\w)(?=\w)", "''", s, count=1)
    return {k: x for k, x in v.items() if x != s}


def expand(rows: list[dict]) -> tuple[list[dict], Counter]:
    """(row dict, source label) list of base rows and generated variants (inputs only)."""
    out: list[dict] = []
    for r in rows:
        out.append({**r, "src": f"harvest:{r['src']}"})
        inp = r["input"]
        if not isinstance(inp, dict):
            continue
        for key in STR_KEYS:
            val = inp.get(key)
            if not isinstance(val, str) or not val:
                continue
            for name, nv in _variants(val).items():
                ni = copy.deepcopy(inp)
                ni[key] = nv
                out.append({**r, "input": ni, "src": f"variant:{name}", "facts": None if r["facts"] and name in
                            ("upper", "swapcase") else r["facts"]})
    return out, Counter(x["src"].split(":")[0] for x in out)


MODES = [  # (profile, allow_security_changes, tainted)
    ("strict", False, False), ("relaxed", False, False), ("relaxed", True, False), ("relaxed", False, True)]


def main() -> None:
    harvested = harvest()
    expanded, _ = expand(harvested)
    ctxs = Ctxs()
    rows: list[dict] = []
    hits_rows: list[dict] = []
    per_src: Counter = Counter()
    seen: set[str] = set()
    for r in expanded:
        is_base = r["src"].startswith("harvest:")
        modes = MODES if is_base else MODES[:2]
        for profile, sec, tainted in modes:
            cd = {**r["ctx"], "profile": profile, "allow_security_changes": sec}
            state = r["state"]
            if profile == "relaxed" and tainted:
                state = {"tainted": True, "taint_src": "test", "created": [], "last_input": None, "fg": None,
                         "downloaded": []} if state is None else {**state, "tainted": True, "taint_src": state["taint_src"] or "test"}
            if profile == "strict":
                state = None
            row = {"s": r["src"], "t": r["tool"], "i": r["input"], "c": ctxs.id(cd), "f": r["facts"], "st": state}
            key = json.dumps(row, sort_keys=True)
            if key in seen:
                continue
            seen.add(key)
            ctx = mk_ctx(cd)
            v = rg.assess(r["tool"], copy.deepcopy(r["input"]), ctx=ctx, facts=r["facts"], state=mk_state(state))
            row["e"] = verdict_json(v)
            rows.append(row)
            per_src[row["s"].split(":")[0] + ("/" + row["s"].split(":", 1)[1] if row["s"].startswith("harvest") else "")] += 1
            if is_base:
                try:
                    hs = (rg._assess_relaxed(r["tool"], copy.deepcopy(r["input"]), ctx, r["facts"], mk_state(state))
                          if profile == "relaxed" else rg._assess_hits(r["tool"], copy.deepcopy(r["input"]), ctx, r["facts"]))
                    hits_rows.append({**{k: row[k] for k in ("s", "t", "i", "c", "f", "st")}, "h": [hit_json(h) for h in hs]})
                except Exception as exc:  # noqa: BLE001 - the Python gate raised: assess turns it into GATE-ERR
                    hits_rows.append({**{k: row[k] for k in ("s", "t", "i", "c", "f", "st")}, "h": "EXC:" + type(exc).__name__})
    n = write_jsonl(CORPUS / "assess.jsonl", rows)
    nh = write_jsonl(CORPUS / "hits.jsonl", hits_rows)
    (CORPUS / "contexts.json").write_text(json.dumps(ctxs.table, indent=0, sort_keys=True), encoding="ascii")
    (CORPUS / "assess.counts.json").write_text(json.dumps(
        {"assess_rows": n, "hits_rows": nh, "by_source": dict(sorted(per_src.items()))}, indent=1), encoding="ascii")
    print(f"assess.jsonl: {n} rows; hits.jsonl: {nh} rows; contexts: {len(ctxs.table)}")
    for k, c in sorted(per_src.items()):
        print(f"  {k}: {c}")


if __name__ == "__main__":
    main()
