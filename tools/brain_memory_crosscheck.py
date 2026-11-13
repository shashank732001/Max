"""Memory parity between the Python memory.py and the C++ maxmemory (throwaway vaults only).

    python.exe -B -I tools\\brain_memory_crosscheck.py fixtures OUT_DIR [MAX_DIR]
        Python runs every scenario in OUT_DIR\\<name>\\ and writes OUT_DIR\\manifest.json (ops, per-op results,
        decrypted plaintext of core/week/secrets).  The C++ unit tests replay the same ops with the C++ Memory and
        compare results and plaintext bytes, and open the Python-written vaults.
    python.exe -B -I tools\\brain_memory_crosscheck.py cross TOOL_EXE WORK_DIR [MAX_DIR]
        Mixed runs: Python does the first part of a scenario and the C++ tool the rest (and the other way round);
        Python then reads the result and it must equal the all-Python run.

Passphrases are throwaway literals; the owner's data folder is never touched (paths containing "max\\\\data" refused).
"""
from __future__ import annotations

import base64
import json
import shutil
import subprocess
import sys
from datetime import datetime
from pathlib import Path

mode = sys.argv[1]
MAX_DIR = Path(sys.argv[4] if mode == "cross" and len(sys.argv) > 4 else sys.argv[3] if mode == "fixtures" and len(sys.argv) > 3
               else r"C:\Users\shash\playground\max")
sys.dont_write_bytecode = True
sys.path.insert(0, str(MAX_DIR))
from maxbot import memory as memmod  # noqa: E402
from maxbot.memory import Memory, MemoryFull  # noqa: E402
from maxbot.vault import KdfParams, Vault, VaultError, clear_registered_secrets  # noqa: E402

PASS = "correct horse \u00e9 battery staple 17"  # throwaway


def ts(s: str) -> datetime:
    return datetime.strptime(s, "%Y-%m-%d %H:%M")


class PyRunner:
    """Executes ops with the Python Memory and an injected clock; results use the same shape as the C++ runner."""

    def __init__(self, d: Path):
        self.now = ts("2026-01-01 00:00")
        self.mem = Memory(d, clock=lambda: self.now, kdf=KdfParams(1024, 1, 1), use_dpapi=False,
                          sleep=lambda s: None, allow_weak_kdf_for_tests=True)

    def run(self, ops: list[dict]) -> list[dict]:
        out = []
        for op in ops:
            name = op["op"]
            if "at" in op:
                self.now = ts(op["at"])
            r: dict = {"op": name}
            try:
                if name == "create":
                    self.mem.create(PASS, quiet=True)
                elif name == "unlock":
                    self.mem.unlock(PASS)
                elif name == "lock":
                    self.mem.lock()
                elif name == "remember":
                    r["id"] = self.mem.remember(op["fact"], op.get("cat", "general"))
                elif name == "forget":
                    r["removed"] = self.mem.forget(op["id"])
                elif name == "log":
                    self.mem.log(op["text"])
                elif name == "context":
                    r["text"] = self.mem.context()
                elif name == "set_secret":
                    self.mem.set_secret(op["name"], op["value"])
                elif name == "get_secret":
                    r["value"] = self.mem.get_secret(op["name"])
                elif name == "rollover":
                    self.mem.rollover(SUMM[op.get("summ", "none")])
                else:
                    raise SystemExit("unknown op " + name)
            except MemoryFull:
                r["err"] = "MemoryFull"
            except ValueError:
                r["err"] = "ValueError"
            except VaultError:
                r["err"] = "VaultError"
            out.append(r)
        return out


def _trunc(raw: str) -> str:
    body = raw.split("\n", 1)[1].replace("\n", "; ")
    return memmod._truncate("S: " + body, 40)


def _fail(raw: str) -> str:
    raise RuntimeError("boom")


SUMM = {
    "none": None,
    "trunc": _trunc,
    "fail": _fail,
    "long": lambda raw: "L " + "word " * 400,
    "secret": lambda raw: "key sk-ant-api03-ABCDEFGHIJKLMNOPQRSTUV0123456789 ok",
}


def plaintext(d: Path) -> dict[str, str]:
    v = Vault(d, kdf=KdfParams(1024, 1, 1), use_dpapi=False, sleep=lambda s: None, allow_weak_kdf_for_tests=True)
    v.unlock(PASS)
    out = {n: base64.b64encode(v.read(n) or b"").decode() for n in ("core", "week", "secrets")}
    v.lock()
    return out


def scenarios() -> dict[str, list[dict]]:
    sc: dict[str, list[dict]] = {}

    # basics: facts, categories, duplicates (case-insensitive), forget, unicode, secrets redaction, empty after scrub
    ops = [{"op": "create", "at": "2026-11-13 09:00"}]
    for i, (fact, cat) in enumerate([
        ("prefers Chrome over Edge", "preferences"), ("Likes TEAL", "Preference"), ("likes teal", "p"),
        ("  lots   of \t whitespace\n here ", " WORK "), ("\u00fcber caf\u00e9 \u2713 \U0001F600 emoji", "place"),
        ("Stra\u00dfe", "general"), ("STRASSE", "general"), ("my key is sk-ant-api03-ABCDEFGHIJKLMNOPQRSTUV0123456789", "account"),
        ("sk-ant-api03-ABCDEFGHIJKLMNOPQRSTUV0123456789", "account"), ("...", "x"), ("", "g"), ("password is hunter22222", "g"),
        ("a" * 400, "nonsense"), ("b" * 238 + "\U0001F600\U0001F600\U0001F600\U0001F600", "device"), ("Dentist on Tuesdays", "schedule"),
        ("allergic to nothing", "health"), ("sister Anna", "person"),
    ]):
        ops.append({"op": "remember", "fact": fact, "cat": cat, "at": f"2026-11-13 09:{i:02d}"})
    ops += [{"op": "forget", "id": "c2"}, {"op": "forget", "id": "c999"}, {"op": "remember", "fact": "after forget"},
            {"op": "context"}, {"op": "set_secret", "name": "elevenlabs", "value": "xi-throwaway-0000000000"},
            {"op": "set_secret", "name": "Bad Name", "value": "x"}, {"op": "set_secret", "name": "empty", "value": ""},
            {"op": "get_secret", "name": "elevenlabs"}, {"op": "get_secret", "name": "nope"},
            {"op": "remember", "fact": "token xi-throwaway-0000000000 is for tts"}, {"op": "context"},
            {"op": "lock"}, {"op": "remember", "fact": "while locked"}, {"op": "unlock"}, {"op": "context"}]
    sc["basics"] = ops

    # week log: same day, secrets, long lines, rollover over a multi-day gap with a summarizer
    ops = [{"op": "create", "at": "2026-11-01 08:00"}]
    days = ["2026-11-01", "2026-11-02", "2026-11-03", "2026-11-05", "2026-11-06"]
    for d in days:
        for h in range(3):
            ops.append({"op": "log", "text": f"{d} chat number {h} about plans, and a very long tail " + "x" * (h * 120),
                        "at": f"{d} 1{h}:0{h}"})
    ops += [{"op": "log", "text": "my password is hunter22222 ok", "at": "2026-11-06 20:15"},
            {"op": "log", "text": "   ", "at": "2026-11-06 20:16"}, {"op": "context", "at": "2026-11-06 21:00"},
            {"op": "rollover", "summ": "trunc", "at": "2026-11-06 22:00"}, {"op": "context", "at": "2026-11-06 22:01"},
            # gap of nine days: everything older than 7 days is dropped, the log call rolls over by itself
            {"op": "log", "text": "back after a long break", "at": "2026-11-15 09:05"}, {"op": "context", "at": "2026-11-15 09:06"},
            {"op": "rollover", "summ": "fail", "at": "2026-11-15 23:59"}, {"op": "context", "at": "2026-11-15 23:59"},
            {"op": "log", "text": "next day", "at": "2026-11-16 00:01"},
            {"op": "rollover", "summ": "long", "at": "2026-11-16 00:02"}, {"op": "rollover", "summ": "secret", "at": "2026-11-16 00:03"},
            {"op": "rollover", "summ": "trunc", "at": "2026-11-16 00:04"}, {"op": "context", "at": "2026-11-16 00:05"},
            {"op": "context", "at": "2026-11-30 10:00"}, {"op": "rollover", "at": "2026-11-30 10:00"}, {"op": "context", "at": "2026-11-30 10:01"},
            {"op": "lock"}, {"op": "unlock"}, {"op": "context", "at": "2026-11-30 10:02"}]
    sc["week_gap"] = ops

    # caps: a day larger than 12,000 bytes drops oldest lines; the week cap drops the oldest days; the 200-fact limit
    ops = [{"op": "create", "at": "2026-11-10 08:00"}]
    for day in (10, 11, 12, 13):
        for i in range(60):
            ops.append({"op": "log", "text": f"entry {day}-{i} " + ("word " * 55) + "\u00e9\u2713", "at": f"2026-11-{day} {i % 24:02d}:{i % 60:02d}"})
    ops += [{"op": "context", "at": "2026-11-13 23:00"}, {"op": "rollover", "summ": "trunc", "at": "2026-11-14 01:00"},
            {"op": "context", "at": "2026-11-14 01:01"}]
    sc["caps"] = ops

    ops = [{"op": "create", "at": "2026-11-13 09:00"}]
    for i in range(90):
        ops.append({"op": "remember", "fact": f"fact {i} " + "lorem ipsum " * (17 + i % 3), "cat": "g", "at": "2026-11-13 09:30"})
    ops += [{"op": "context"}, {"op": "forget", "id": "c3"}, {"op": "remember", "fact": "fits after forgetting " + "q" * 200},
            {"op": "remember", "fact": "fits after forgetting " + "q" * 200}]
    sc["core_full"] = ops

    ops = [{"op": "create", "at": "2026-11-13 09:00"}]
    for i in range(205):
        ops.append({"op": "remember", "fact": f"s{i} dolor", "at": "2026-11-13 09:30"})
    ops += [{"op": "context"}]
    ops += [{"op": "set_secret", "name": f"k{i}", "value": f"value-number-{i}-abcdefgh"} for i in range(18)]
    sc["fact_limit"] = ops
    return sc


def run_fixtures(out: Path) -> None:
    if "max\\data" in str(out).lower().replace("/", "\\") and "max-cpp" not in str(out).lower():
        raise SystemExit("refusing to write near the real data folder")
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    manifest = []
    for name, ops in scenarios().items():
        clear_registered_secrets()
        d = out / name
        d.mkdir()
        r = PyRunner(d)
        results = r.run(ops)
        final_ctx = r.mem.context()
        final_at = r.now.strftime("%Y-%m-%d %H:%M")
        r.mem.lock()
        manifest.append({"name": name, "dir": str(d), "pass": PASS, "ops": ops, "results": results, "plain": plaintext(d),
                         "final_at": final_at, "final_context": final_ctx})
    (out / "manifest.json").write_text(json.dumps(manifest, ensure_ascii=False), encoding="utf-8")
    print(f"memory fixtures written to {out} ({len(manifest)} scenarios)")


def cpp_run(tool: str, d: Path, ops: list[dict]) -> list[dict]:
    script = d.parent / (d.name + ".script.json")
    outp = d.parent / (d.name + ".out.json")
    script.write_text(json.dumps({"dir": str(d), "pass": PASS, "ops": ops}, ensure_ascii=False), encoding="utf-8")
    subprocess.run([tool, str(script), str(outp)], check=True)
    return json.loads(outp.read_text(encoding="utf-8"))


def run_cross(tool: str, work: Path) -> int:
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    failures = 0
    checks = 0
    for name, ops in scenarios().items():
        clear_registered_secrets()
        ref_dir = work / (name + "_py")
        ref_dir.mkdir()
        ref = PyRunner(ref_dir)
        ref_results = ref.run(ops)
        ref.mem.lock()
        ref_plain = plaintext(ref_dir)

        # all-C++ run: results equal Python's, Python can read the vault and sees identical plaintext
        clear_registered_secrets()
        d = work / (name + "_cpp")
        d.mkdir()
        res = cpp_run(tool, d, ops)
        plain = plaintext(d)
        checks += 2
        if res != ref_results:
            failures += 1
            print(f"FAIL {name}: C++ results differ from Python", [(a, b) for a, b in zip(res, ref_results) if a != b][:2])
        if plain != ref_plain:
            failures += 1
            print(f"FAIL {name}: C++-written plaintext differs from Python-written plaintext")
        # Python reads the C++ vault: context text identical at the final clock
        clear_registered_secrets()
        py = PyRunner(d)
        py.now = ts(ops[-1].get("at", "2026-11-30 10:00")) if "at" in ops[-1] else py.now
        py.mem.unlock(PASS)
        ctx_cpp = py.mem.context()
        clear_registered_secrets()
        py2 = PyRunner(ref_dir)
        py2.now = py.now
        py2.mem.unlock(PASS)
        checks += 1
        if ctx_cpp != py2.mem.context():
            failures += 1
            print(f"FAIL {name}: Python reading C++ vault gives different context")
        py.mem.lock()
        py2.mem.lock()

        # mixed: Python first half, C++ second half; then C++ first half, Python second half
        for first, label in (("py", "py_then_cpp"), ("cpp", "cpp_then_py")):
            cut = len(ops) // 2
            while cut < len(ops) and ops[cut]["op"] in ("unlock",):
                cut += 1
            md = work / f"{name}_{label}"
            md.mkdir()
            clear_registered_secrets()
            if first == "py":
                p = PyRunner(md)
                r1 = p.run(ops[:cut])
                p.mem.lock()
                r2 = cpp_run(tool, md, [{"op": "unlock"}] + ops[cut:])[1:]
            else:
                r1 = cpp_run(tool, md, ops[:cut])
                clear_registered_secrets()
                p = PyRunner(md)
                p.now = ts("2026-01-01 00:00")
                for o in reversed(ops[:cut]):
                    if "at" in o:
                        p.now = ts(o["at"])
                        break
                p.mem.unlock(PASS)
                r2 = p.run(ops[cut:])
                p.mem.lock()
            checks += 2
            if r1 + r2 != ref_results:
                failures += 1
                diffs = [(a, b) for a, b in zip(r1 + r2, ref_results) if a != b][:2]
                print(f"FAIL {name} {label}: results differ", diffs)
            if plaintext(md) != ref_plain:
                failures += 1
                print(f"FAIL {name} {label}: plaintext differs")
    print(f"memory cross-check: {checks} checks, {failures} failures")
    return 1 if failures else 0


if mode == "fixtures":
    run_fixtures(Path(sys.argv[2]))
elif mode == "cross":
    sys.exit(run_cross(sys.argv[2], Path(sys.argv[3])))
else:
    raise SystemExit(__doc__)
