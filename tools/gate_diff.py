"""Differential tester for the C++ risk gate: the Python gate (maxbot.riskgate, read only) is the oracle.

Usage (Python Max venv):
  max\\.venv\\Scripts\\python.exe -B tools\\gate_diff.py run   --family shell --n 20000 --seed 1 [--out DIR] [--no-min]
  max\\.venv\\Scripts\\python.exe -B tools\\gate_diff.py all   --scale 1.0 --seed 7           (every family, default sizes)
  max\\.venv\\Scripts\\python.exe -B tools\\gate_diff.py replay FILE.jsonl                      (rows with their expected value)

Row (assess): {"t": tool, "i": input, "cx": ctx dict, "f": facts|None, "st": relax state|None}
Row (trace):  {"k": "trace", "id", "ctx", "cfg", "steps": [...]}   (same format as tests/gate/corpus/stateful.jsonl)
For every row the Python verdict is computed in-process, the same row is sent to build-gate\\bin\\max_gate_batch.exe, and any
difference is reported, minimised (delta debugging on every string in the input) and appended to DIR/disagreements.jsonl.
"""
from __future__ import annotations
$g

import argparse
import asyncio
import copy
import json
import os
import subprocess
import sys
import threading
import time
from collections import Counter, defaultdict
from pathlib import Path

from gate_common import BASE_CTX, BUILD, CORPUS, mk_ctx, mk_state, rg

BATCH = Path(os.environ.get("GATE_BATCH_EXE", BUILD / "bin" / "max_gate_batch.exe"))
HERE = Path(__file__).resolve().parent


# ------------------------------------------------------------------------------------------------ C++ worker
class Cpp:
    def __init__(self, exe: Path = BATCH) -> None:
        self.exe = exe
        self.p: subprocess.Popen | None = None
        self.start()

    def start(self) -> None:
        self.p = subprocess.Popen([str(self.exe)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, bufsize=1 << 20)

    def close(self) -> None:
        if self.p:
            try:
                self.p.stdin.close()
            except Exception:  # noqa: BLE001
                pass
            self.p.wait(timeout=10)

    @staticmethod
    def enc(row: dict) -> bytes:
        return (json.dumps(row, ensure_ascii=True, separators=(",", ":")) + "\n").encode("ascii")

    def run(self, rows: list[dict]) -> list[dict]:
        """One result per row: {"v":..., "us":N}; a crashed worker yields {"v":{"exc":"CRASH"}} and is restarted."""
        payload = [self.enc(r) for r in rows]
        out: list[dict] = []
        err: list[BaseException] = []

        def writer() -> None:
            try:
                for b in payload:
                    self.p.stdin.write(b)
                self.p.stdin.flush()
            except BaseException as e:  # noqa: BLE001
                err.append(e)

        t = threading.Thread(target=writer, daemon=True)
        t.start()
        for _ in rows:
            line = self.p.stdout.readline()
            if not line:
                break
            out.append(json.loads(line))
        t.join(timeout=5)
        if len(out) < len(rows):  # the worker died: find the culprit by bisecting single rows on a fresh worker
            self.start()
            done = len(out)
            for r in rows[done:]:
                res = self.run_one(r)
                out.append(res)
        return out

    def run_one(self, row: dict) -> dict:
        try:
            self.p.stdin.write(self.enc(row))
            self.p.stdin.flush()
            line = self.p.stdout.readline()
            if not line:
                raise EOFError
            return json.loads(line)
        except Exception:  # noqa: BLE001
            self.start()
            return {"v": {"exc": "CRASH"}, "us": 0}


# ------------------------------------------------------------------------------------------------ Python oracle
def py_assess(row: dict):
    ctx = mk_ctx(row["cx"])
    t0 = time.perf_counter()
    try:
        v = rg.assess(row["t"], row["i"], ctx=ctx, facts=row["f"], state=mk_state(row["st"]))  # the gate is pure: no defensive copy (deep inputs)
        res = [v.decision.name, list(v.rules), v.reason, v.spoken_summary, v.challenge]
    except BaseException as e:  # noqa: BLE001 - RecursionError etc.: the oracle itself failed
        res = {"exc": type(e).__name__}
    return res, time.perf_counter() - t0


def py_trace(tr: dict) -> list[dict]:
    import gate_gen_stateful as gs
    gs.TRACES.clear()
    steps = [{k: v for k, v in s.items() if k != "exp"} for s in tr["steps"]]
    gs.run_trace(tr["id"], tr["ctx"], tr["cfg"], steps, tr.get("src", "fuzz"))
    return [s["exp"] for s in gs.TRACES[-1]["steps"]]


def norm(x):
    return json.loads(json.dumps(x))


def same(py, cpp) -> bool:
    if isinstance(py, dict) and "exc" in py:
        return isinstance(cpp, dict) and "exc" in cpp
    return norm(py) == norm(cpp)


# ------------------------------------------------------------------------------------------------ minimiser
def _strings(obj, path=()):
    if isinstance(obj, str):
        yield path, obj
    elif isinstance(obj, dict):
        for k, v in obj.items():
            yield from _strings(v, path + (k,))
    elif isinstance(obj, list):
        for i, v in enumerate(obj):
            yield from _strings(v, path + (i,))


def _set(obj, path, val):
    for p in path[:-1]:
        obj = obj[p]
    obj[path[-1]] = val


def diff_row(cpp: Cpp, row: dict) -> bool:
    py, _ = py_assess(row)
    cv = cpp.run_one(row)["v"]
    return not same(py, cv)


def minimise(cpp: Cpp, row: dict, budget: int = 400) -> dict:
    """Shrink every string of the input (chunk deletion, then single chars) while the disagreement persists."""
    row = copy.deepcopy(row)
    calls = 0
    # try dropping whole keys first
    if isinstance(row["i"], dict):
        for k in list(row["i"].keys()):
            cand = copy.deepcopy(row)
            del cand["i"][k]
            calls += 1
            if diff_row(cpp, cand):
                row = cand
    for st_key in ("f", "st"):
        if row.get(st_key) is not None:
            cand = copy.deepcopy(row)
            cand[st_key] = None
            calls += 1
            if diff_row(cpp, cand):
                row = cand
    for path, s in list(_strings(row["i"])):
        n = max(len(s) // 2, 1)
        cur = s
        while n >= 1 and calls < budget:
            i = 0
            progressed = False
            while i < len(cur) and calls < budget:
                cand_s = cur[:i] + cur[i + n:]
                cand = copy.deepcopy(row)
                _set(cand["i"], path, cand_s)
                calls += 1
                if diff_row(cpp, cand):
                    cur = cand_s
                    row = cand
                    progressed = True
                else:
                    i += n
            if not progressed or n == 1:
                n //= 2
            if n == 0:
                break
    return row


# ------------------------------------------------------------------------------------------------ runner
class Stats:
    def __init__(self) -> None:
        self.rows = 0
        self.dis = 0
        self.rules: Counter = Counter()
        self.pairs: Counter = Counter()
        self.decisions: Counter = Counter()
        self.max_py = 0.0
        self.max_cpp = 0
        self.slow: list = []
        self.py_exc = 0


def run_rows(name: str, rows, cpp: Cpp, st: Stats, out_dir: Path, minimise_on: bool = True, chunk: int = 400, keep_sample: int = 0,
             sample_every: int = 0) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    buckets: dict[str, int] = defaultdict(int)
    dis_f = open(out_dir / f"{name}.disagreements.jsonl", "w", encoding="ascii")
    samp_f = open(out_dir / f"{name}.sample.jsonl", "w", encoding="ascii") if sample_every else None
    buf: list[dict] = []

    def flush() -> None:
        if not buf:
            return
        pys = [py_assess(r) if r.get("k") != "trace" else (py_trace(r), 0.0) for r in buf]
        res = cpp.run(buf)
        for r, (pv, pt), cr in zip(buf, pys, res):
            st.rows += 1
            st.max_py = max(st.max_py, pt)
            st.max_cpp = max(st.max_cpp, cr["us"])
            if cr["us"] > 200_000:
                st.slow.append((cr["us"], json.dumps(r)[:300]))
            if r.get("k") == "trace":
                ok = norm(pv) == norm(cr["v"])
                if not ok and isinstance(cr["v"], list):
                    ok = all(norm(a) == norm(b) for a, b in zip(pv, cr["v"])) and len(pv) == len(cr["v"])
                if samp_f and sample_every and st.rows % sample_every == 0:
                    samp_f.write(json.dumps({**r, "steps": [{**s, "exp": e} for s, e in zip(r["steps"], pv)]}, ensure_ascii=True) + "\n")
                if not ok:
                    st.dis += 1
                    dis_f.write(json.dumps({"fam": name, "row": r, "py": pv, "cpp": cr["v"]}, ensure_ascii=True) + "\n")
                continue
            if isinstance(pv, dict):
                st.py_exc += 1
            else:
                st.rules.update(pv[1])
                st.decisions[pv[0]] += 1
                if len(pv[1]) > 1:
                    rs = sorted(set(pv[1]))
                    for i in range(len(rs)):
                        for j in range(i + 1, len(rs)):
                            st.pairs[(rs[i], rs[j])] += 1
                if not pv[1]:
                    st.rules["<none>"] += 1
            if samp_f and sample_every and st.rows % sample_every == 0:
                samp_f.write(json.dumps({**r, "e": pv}, ensure_ascii=True) + "\n")
            if not same(pv, cr["v"]):
                st.dis += 1
                sig = f"{r['t'].lower()[:12]}|{pv if isinstance(pv, dict) else pv[0]+':'+','.join(pv[1])}|{cr['v'] if isinstance(cr['v'], dict) else cr['v'][0]+':'+','.join(cr['v'][1])}"
                buckets[sig] += 1
                small = r
                if minimise_on and buckets[sig] <= 2:
                    try:
                        small = minimise(cpp, r)
                    except Exception:  # noqa: BLE001
                        small = r
                spv, _ = py_assess(small)
                dis_f.write(json.dumps({"fam": name, "bucket": sig, "row": small, "py": spv, "cpp": cpp.run_one(small)["v"], "orig": r if small is not r else None},
                                       ensure_ascii=True) + "\n")
                dis_f.flush()
        buf.clear()

    for r in rows:
        buf.append(r)
        if len(buf) >= chunk:
            flush()
    flush()
    dis_f.close()
    if samp_f:
        samp_f.close()


def main() -> None:
    sys.path.insert(0, str(HERE))
    import gate_gen_fuzz as gf
    import gate_gen_fuzz2  # noqa: F401  (registers more families)

    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=["run", "all", "replay", "list"])
    ap.add_argument("arg", nargs="?")
    ap.add_argument("--family", default="shell")
    ap.add_argument("--n", type=int, default=20000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--scale", type=float, default=1.0)
    ap.add_argument("--out", default=str(BUILD / "diff"))
    ap.add_argument("--no-min", action="store_true")
    ap.add_argument("--sample-every", type=int, default=0)
    ap.add_argument("--only", default="")
    a = ap.parse_args()
    out_dir = Path(a.out)
    if a.cmd == "list":
        for k, (_, n) in gf.FAMILIES.items():
            print(k, n)
        return
    cpp = Cpp()
    total = Stats()
    summary = {}
    t0 = time.time()
    if a.cmd == "replay":
        rows = [json.loads(line) for line in open(a.arg, encoding="utf-8") if line.strip()]
        st = Stats()
        run_rows("replay", (r["row"] if "row" in r else r for r in rows), cpp, st, out_dir, not a.no_min)
        print(f"replay rows={st.rows} disagreements={st.dis}")
        return
    fams = [a.family] if a.cmd == "run" else [f for f in gf.FAMILIES if not a.only or f in a.only.split(",")]
    for fam in fams:
        gen, default_n = gf.FAMILIES[fam]
        n = a.n if a.cmd == "run" else int(default_n * a.scale)
        st = Stats()
        ft = time.time()
        run_rows(fam, gen(a.seed, n), cpp, st, out_dir, not a.no_min, sample_every=a.sample_every)
        summary[fam] = {"rows": st.rows, "disagreements": st.dis, "seed": a.seed, "n": n, "py_exceptions": st.py_exc,
                        "max_cpp_us": st.max_cpp, "max_py_ms": round(st.max_py * 1000, 1), "decisions": dict(st.decisions),
                        "secs": round(time.time() - ft, 1)}
        print(f"{fam}: rows={st.rows} disagreements={st.dis} py_exc={st.py_exc} max_cpp_us={st.max_cpp} decisions={dict(st.decisions)} ({time.time()-ft:.0f}s)", flush=True)
        total.rules.update(st.rules)
        total.pairs.update(st.pairs)
        total.rows += st.rows
        total.dis += st.dis
        if st.slow:
            print("  SLOW:", st.slow[:3])
    cpp.close()
    out_dir.mkdir(parents=True, exist_ok=True)
    tag = a.family if a.cmd == "run" else "all"
    (out_dir / f"summary.{tag}.json").write_text(json.dumps(
        {"total_rows": total.rows, "total_disagreements": total.dis, "families": summary, "rules": dict(total.rules),
         "pairs": {"|".join(k): v for k, v in total.pairs.items()}}, indent=1), encoding="ascii")
    print(f"TOTAL rows={total.rows} disagreements={total.dis} in {time.time()-t0:.0f}s")


if __name__ == "__main__":
    main()
