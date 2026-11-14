$g
"""Regenerate every gate corpus (needs the Python Max venv): max\.venv\Scripts\python.exe -B tools\gate_gen_all.py"""
import subprocess, sys
from pathlib import Path
here = Path(__file__).resolve().parent
for name in ("gate_gen_tables.py", "gate_gen_assess.py", "gate_gen_helpers.py", "gate_gen_lib.py", "gate_gen_stateful.py"):
    subprocess.run([sys.executable, "-B", str(here / name)], check=True)
