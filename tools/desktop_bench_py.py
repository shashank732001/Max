$g
"""Latency of the Python desktop operations on this machine (same operations as the C++ live check).
Usage: <max venv python> tools/desktop_bench_py.py <MAXPY dir>.  Read-only: lists windows, re-focuses the window already
in front, takes screenshots in memory (only sizes are printed)."""
import sys
import time

sys.path.insert(0, sys.argv[1])
from maxbot import desktop as d  # noqa: E402

be = d.Win32()
t = time.perf_counter()
for _ in range(20):
    d.do_list(be)
list_ms = (time.perf_counter() - t) / 20 * 1000
front = next(w.hwnd for w in be.windows() if w.foreground)
t = time.perf_counter()
for _ in range(10):
    d.do_focus(be, str(front), None)
focus_ms = (time.perf_counter() - t) / 10 * 1000
t = time.perf_counter()
ok, content = d.do_screenshot(d._grab, "screen")
first = (time.perf_counter() - t) * 1000
t = time.perf_counter()
for _ in range(5):
    d.do_screenshot(d._grab, "screen")
avg = (time.perf_counter() - t) / 5 * 1000
print(content[0]["text"], f"| base64 {len(content[1]['data'])*3//4} bytes")
print(f"[py] latency ms: list_windows {list_ms:.2f}, focus(already in front) {focus_ms:.2f}, screenshot first {first:.1f}, screenshot avg {avg:.1f}")
