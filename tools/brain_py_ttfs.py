"""Time the PYTHON Brain on one prompt (throwaway Memory in a temp folder, deny-all gate, defaults from config.toml
with the desktop tools left out): connect time and time to the first spoken sentence.  Uses the owner's logged-in Claude
subscription for ONE short request.

    python.exe -B -I tools\brain_py_ttfs.py "prompt" [MAX_DIR]
"""
import asyncio
import sys
import tempfile
import time
from pathlib import Path

prompt = sys.argv[1]
MAX_DIR = Path(sys.argv[2]) if len(sys.argv) > 2 else Path(r"C:\Users\shash\playground\max")
sys.dont_write_bytecode = True
sys.path.insert(0, str(MAX_DIR))
from maxbot import brain as brain_mod  # noqa: E402
from maxbot import config as config_mod  # noqa: E402
from maxbot.memory import Memory  # noqa: E402
from maxbot.vault import KdfParams  # noqa: E402


class MemoryOnlyGate:
    """Same policy as the C++ demo: only the three in-process memory tools, everything else denied."""

    async def authorize(self, tool_name, tool_input):
        if tool_name in ("mcp__max__remember", "mcp__max__forget", "mcp__max__recall"):
            return True, ""
        return False, "Blocked by the safety system."


async def main() -> None:
    tmp = tempfile.mkdtemp(prefix="max-py-ttfs-")
    cfg = config_mod.load_config(MAX_DIR / "config.toml")
    cfg["_root"] = tmp
    mem = Memory(tmp, kdf=KdfParams(1024, 1, 1), use_dpapi=False, sleep=lambda s: None, allow_weak_kdf_for_tests=True)
    mem.create("throwaway-python-ttfs-vault", quiet=True)
    b = brain_mod.Brain(cfg, mem, MemoryOnlyGate())
    b._desktop_tools = lambda: []  # same tool set as the C++ demo (memory tools only)
    t0 = time.perf_counter()
    await b.start()
    start_ms = (time.perf_counter() - t0) * 1000
    t1 = time.perf_counter()
    first = None
    out = []
    async for s in b.ask(prompt):
        now = (time.perf_counter() - t1) * 1000
        if first is None:
            first = now
        out.append(f"[{now:.0f} ms] {s}")
    total = (time.perf_counter() - t1) * 1000
    print(f"python: connect {start_ms:.0f} ms, first sentence {first:.0f} ms, done {total:.0f} ms, last_timing {({k: round((v - b.last_timing['start']) * 1000) for k, v in b.last_timing.items()})}")
    print(chr(10).join(out))
    print("python memory facts:", [(f[0], f[3]) for f in mem._core])
    await b.close()
    mem.lock()


asyncio.run(main())
