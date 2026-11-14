"""Worst-case timing probe: every row of a family is run through the Python gate in a child process (killed after --limit
seconds: "py hangs") and through the C++ gate worker (timed; killed and restarted after --limit seconds).  Reports, per
row, both times and whether the verdicts agree; the slowest rows are written to DIR/timing.<family>.jsonl.

  max\\.venv\\Scripts\\python.exe -B tools\\gate_timing.py --family huge --n 150 --seed 3 --limit 20
"""
from __future__ import annotations
$g

import argparse
import json
import multiprocessing as mp
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))


def _child(fam, seed, n, idx, q):
    import itertools
    import gate_diff as gd
    import gate_gen_fuzz as gf
    import gate_gen_fuzz2  # noqa: F401
    row = next(itertools.islice(gf.FAMILIES[fam][0](seed, n), idx - 1, None))
    t0 = time.perf_counter()
    try:
        res, _ = gd.py_assess(row)
    except BaseException as e:  # noqa: BLE001
        res = {"exc": type(e).__name__}
    q.put((res, time.perf_counter() - t0))


def py_timed(fam, seed, n, idx, limit):
    q = mp.Queue()
    p = mp.Process(target=_child, args=(fam, seed, n, idx, q), daemon=True)
    p.start()
    p.join(limit)
    if p.is_alive():
        p.kill()
        p.join()
        return "HANG", limit
    return q.get()


def main() -> None:
    import gate_diff as gd
    import gate_gen_fuzz as gf
    import gate_gen_fuzz2  # noqa: F401
    ap = argparse.ArgumentParser()
    ap.add_argument("--family", default="huge")
    ap.add_argument("--n", type=int, default=100)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--limit", type=float, default=20.0)
    ap.add_argument("--out", default=str(gd.BUILD / "diff"))
    ap.add_argument("--min-ms", type=float, default=200.0)
    a = ap.parse_args()
    cpp = gd.Cpp()
    gen, _ = gf.FAMILIES[a.family]
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    slow = []
    worst_c = worst_p = 0.0
    hangs = bad = n = 0
    for row in gen(a.seed, a.n):
        n += 1
        pv, pt = py_timed(a.family, a.seed, a.n, n, a.limit)
        t0 = time.perf_counter()
        cres = cpp.run_one(row)
        ct = time.perf_counter() - t0
        worst_c, worst_p = max(worst_c, ct), max(worst_p, pt)
        agree = pv != "HANG" and gd.same(pv, cres["v"])
        if pv == "HANG":
            hangs += 1
        elif not agree:
            bad += 1
        if ct * 1000 > a.min_ms or pt * 1000 > a.min_ms or not agree:
            desc = {"t": row["t"], "cmd_len": len(json.dumps(row["i"])), "py_s": round(pt, 3), "cpp_s": round(ct, 3), "py": "HANG" if pv == "HANG" else (pv if isinstance(pv, dict) else pv[:2]),
                    "cpp": cres["v"] if isinstance(cres["v"], dict) else cres["v"][:2], "agree": agree, "idx": n}
            slow.append(desc)
            print(f"{a.family}#{n} {row['t']} len={desc['cmd_len']} py={desc['py_s']}s cpp={desc['cpp_s']}s py={desc['py']} cpp={desc['cpp']}", flush=True)
    (out / f"timing.{a.family}.jsonl").write_text("\n".join(json.dumps(s, ensure_ascii=True) for s in slow), encoding="ascii")
    print(f"{a.family}: rows={n} py_hangs={hangs} disagreements={bad} worst_cpp={worst_c:.2f}s worst_py={worst_p:.2f}s")
    cpp.close()


if __name__ == "__main__":
    mp.freeze_support()
    main()
