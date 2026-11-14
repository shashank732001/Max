$g
"""Print minimised disagreements from gate_diff output compactly: gate_triage.py DIR [family ...] [--max N]."""
import json, sys, glob
from collections import defaultdict
d = sys.argv[1]; fams = [a for a in sys.argv[2:] if not a.startswith("--")]
mx = 12
for f in sorted(glob.glob(d + "/*.disagreements.jsonl")):
    fam = f.split("\\")[-1].split("/")[-1].split(".")[0]
    if fams and fam not in fams: continue
    rows = [json.loads(l) for l in open(f, encoding="ascii")]
    if not rows: continue
    print(f"=== {fam}: {len(rows)} minimised rows")
    seen = defaultdict(int)
    for r in rows:
        b = r.get("bucket", "trace")
        seen[b] += 1
        if seen[b] > 1: continue
        if len(seen) > mx: break
        row = r["row"]
        if row.get("k") == "trace":
            print("  TRACE", row["id"], "py=", json.dumps(r["py"])[:300], "\n   cpp=", json.dumps(r["cpp"])[:300]); continue
        prof = row["cx"]["profile"] + ("+sec" if row["cx"]["allow_security_changes"] else "") + ("/taint" if row["st"] and row["st"]["tainted"] else "")
        print(" ", prof, row["t"], ascii(row["i"])[:300], "\n    py =", ascii(r["py"])[:200], "\n    cpp=", ascii(r["cpp"])[:200])
