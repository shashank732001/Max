"""pytest plugin: records every call to maxbot.riskgate.assess made by the Python risk-gate test suites.

Used by gate_gen_corpora.py (``python -m pytest -p gate_harvest_plugin ...``).  It only OBSERVES: it wraps the module
attribute ``assess`` (the tests import it by name, so the wrapper must be installed before collection) and appends the
call's inputs to the file named by $GATE_HARVEST_OUT as JSON lines.  Nothing in the max folder is modified.
Rows whose input cannot survive a JSON round trip unchanged are counted in the "skipped" tally, not recorded.
"""
from __future__ import annotations

import dataclasses
import json
import os
import sys

MAX = os.environ.get("MAX_PY_DIR", r"C:\Users\shash\playground\max")
for p in (MAX, os.path.join(MAX, "tests")):
    if p not in sys.path:
        sys.path.insert(0, p)

import maxbot.riskgate as rg  # noqa: E402

_OUT = os.environ.get("GATE_HARVEST_OUT", "harvest.jsonl")
_orig = rg.assess
_seen: set[str] = set()
_skipped = {"ctx_none": 0, "unserialisable": 0}


def _roundtrips(x) -> bool:
    try:
        return json.loads(json.dumps(x)) == x
    except (TypeError, ValueError):
        return False


def _enc_state(st):
    if st is None:
        return None
    return {
        "tainted": st.tainted, "taint_src": st.taint_src, "created": sorted(st.created),
        "last_input": list(st.last_input) if st.last_input else None,
        "fg": dict(st.fg._asdict()) if st.fg is not None else None, "downloaded": sorted(st.downloaded),
    }


def _enc_ctx(c):
    return {"home": c.home, "max_root": c.max_root, "cwd": c.cwd, "python_base": c.python_base, "env": dict(c.env),
            "extra_confirm_tools": list(c.extra_confirm_tools), "profile": c.profile,
            "allow_security_changes": c.allow_security_changes}


def _wrapper(tool_name, tool_input, *, ctx=None, facts=None, state=None):
    try:
        if ctx is None:
            _skipped["ctx_none"] += 1
        elif not (isinstance(tool_name, str) and _roundtrips(tool_input) and _roundtrips(facts)
                  and all(isinstance(k, str) and isinstance(v, str) for k, v in ctx.env.items())):
            _skipped["unserialisable"] += 1
        else:
            row = {"tool": tool_name, "input": tool_input, "ctx": _enc_ctx(ctx), "facts": facts, "state": _enc_state(state)}
            key = json.dumps(row, sort_keys=True)
            if key not in _seen:
                _seen.add(key)
                cur = os.environ.get("PYTEST_CURRENT_TEST", "").split("::")[0].replace("\\", "/")
                row["src"] = cur.split("/")[-1] or "unknown"
                with open(_OUT, "a", encoding="utf-8") as fh:
                    fh.write(json.dumps(row, sort_keys=True) + "\n")
    except Exception:  # noqa: BLE001 - observation must never change the test outcome
        pass
    return _orig(tool_name, tool_input, ctx=ctx, facts=facts, state=state)


rg.assess = _wrapper


def pytest_unconfigure(config):  # noqa: ARG001
    with open(_OUT + ".skipped.json", "w", encoding="utf-8") as fh:
        json.dump(_skipped, fh)
