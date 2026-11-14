#!/bin/sh
echo "needs the original Python implementation, which has been retired; the committed corpus is the reference (see docs/reference)" >&2; exit 1
# Run the gate_diff families in parallel: tools/gate_diff_par.sh OUTDIR SEED SCALE_N [families...]
# (Git Bash / POSIX sh).  Each family is its own Python process; the C++ worker is one process per family.
PY=${PY:-/c/Users/shash/playground/max/.venv/Scripts/python.exe}
OUT=$1; SEED=$2; N=$3; shift 3
mkdir -p "$OUT"
FAMS=${*:-"shell shell_known paths paths_shell unicode unicode_words urls mcp desktop structure bash cmd dialogue taint"}
for f in $FAMS; do
  $PY -B "$(dirname "$0")/gate_diff.py" run --family "$f" --n "$N" --seed "$SEED" --out "$OUT" > "$OUT/log.$f.txt" 2>&1 &
done
wait
