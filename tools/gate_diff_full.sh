#!/bin/bash
echo "needs the original Python implementation, which has been retired; the committed corpus is the reference (see docs/reference)" >&2; exit 1
# Full differential run: every family at its default row count (x SCALE) as parallel processes.
#   tools/gate_diff_full.sh OUTDIR SEED [SCALE]      (use PY=... to override the venv python)
PY=${PY:-/c/Users/shash/playground/max/.venv/Scripts/python.exe}
OUT=$1; SEED=$2; SCALE=${3:-1.0}
HERE="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$OUT"
cp "$HERE/../build-gate/bin/max_gate_batch.exe" "$OUT/max_gate_batch.exe"   # private copy: rebuilding build-gate stays possible
export GATE_BATCH_EXE="$(cd "$OUT" && pwd -W)/max_gate_batch.exe"
$PY -B "$HERE/gate_diff.py" list > "$OUT/families.txt"
while read -r fam n; do
  m=$($PY -c "print(max(1,int($n*$SCALE)))")
  $PY -B "$HERE/gate_diff.py" run --family "$fam" --n "$m" --seed "$SEED" --out "$OUT" --sample-every ${SAMPLE_EVERY:-0} > "$OUT/log.$fam.txt" 2>&1 &
  while [ "$(jobs -r | wc -l)" -ge ${PAR:-6} ]; do sleep 2; done
done < "$OUT/families.txt"
wait
echo finished > "$OUT/DONE"
