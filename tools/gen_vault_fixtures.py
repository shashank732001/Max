"""Create vault fixtures with the PYTHON implementation, in a throwaway folder, for the C++ tests.

    C:\\Users\\shash\\playground\\max\\.venv\\Scripts\\python.exe -B -I tools\\gen_vault_fixtures.py OUT_DIR [MAX_DIR]

OUT_DIR must be a temp folder (build\\fixtures).  Passphrases are throwaway literals defined here; the owner's
real data folder and passphrase are never touched.  Writes OUT_DIR/manifest.json describing every fixture.
"""
from __future__ import annotations
$g

import base64
import json
import os
import random
import shutil
import sys
from pathlib import Path

out = Path(sys.argv[1]).resolve()
MAX_DIR = Path(sys.argv[2]) if len(sys.argv) > 2 else Path(r"C:\Users\shash\playground\max")
sys.dont_write_bytecode = True
sys.path.insert(0, str(MAX_DIR))
from maxbot.vault import DEFAULT_KDF, KdfParams, Vault  # noqa: E402

if "max\\data" in str(out).lower().replace("/", "\\") and "max-cpp" not in str(out).lower():
    raise SystemExit("refusing to write fixtures near the real data folder")
if out.exists():
    shutil.rmtree(out)
out.mkdir(parents=True)

rng = random.Random(7)
core_json = json.dumps({"facts": [f"synthetic fact number {i} about nothing real" for i in range(200)], "v": 1}).encode()
week_json = json.dumps({"days": {"2026-11-12": ["alpha", "beta"], "2026-11-13": ["gamma"]}}).encode()
secrets_raw = bytes(rng.randrange(256) for _ in range(600))  # incompressible: exercises codec 0
secrets_json = json.dumps({"elevenlabs": "xi-throwaway-0000"}).encode()


def b64(b: bytes) -> str:
    return base64.b64encode(b).decode()


manifest: dict = {"fixtures": []}


def make(name: str, passphrase: str, files: dict[str, bytes], kdf: KdfParams, dpapi: bool, weak: bool = False, then_change: str | None = None):
    d = out / name
    v = Vault(d, kdf=kdf, use_dpapi=dpapi, allow_weak_kdf_for_tests=weak, sleep=lambda s: None)
    v.create(passphrase, files, quiet=True)
    if then_change:
        v.change_passphrase(passphrase, then_change)
        passphrase = then_change
    v.lock()
    for stray in ("audit.log", ".lock"):
        (d / stray).unlink(missing_ok=True)
    manifest["fixtures"].append({
        "name": name, "dir": str(d), "passphrase": passphrase, "dpapi": dpapi,
        "kdf": [kdf.memory_kib, kdf.time_cost, kdf.lanes],
        "files": {k: b64(val) for k, val in files.items()},
    })


PASS = "tangerine-Quartz 7 lamp \u00e9\u2713"  # non-ASCII on purpose (NFC normalisation path)
make("prod_dpapi", PASS, {"core": core_json, "week": week_json, "secrets": secrets_raw}, DEFAULT_KDF, True)
make("prod_nodpapi", "Plain ASCII passphrase 42!", {"core": core_json, "week": week_json, "secrets": secrets_json}, DEFAULT_KDF, False)
make("min_changed", "first passphrase 1111", {"core": core_json, "secrets": secrets_json}, KdfParams(65536, 3, 1), True,
     then_change="second passphrase 2222")
# Edge payloads on a fast KDF: empty plaintext and exactly 1 MiB.
big = bytes(rng.choice(b"abcdefgh ") for _ in range(1 << 20))
make("edge_fast", "edge case passphrase 33", {"core": b"", "week": big, "secrets": b"x"}, KdfParams(1024, 1, 1), False, weak=True)

(out / "manifest.json").write_text(json.dumps(manifest, indent=1), encoding="utf-8")
print("fixtures written to", out)
