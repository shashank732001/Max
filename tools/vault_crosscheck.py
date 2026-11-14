"""Prove vault compatibility in both directions using the real executables (throwaway vaults only).

    C:\\Users\\shash\\playground\\max\\.venv\\Scripts\\python.exe -B -I tools\\vault_crosscheck.py TOOL_EXE WORK_DIR [MAX_DIR]

 1. C++ creates a vault (production KDF, with and without DPAPI) -> Python unlocks it and reads the same plaintext.
 2. Python writes a new file into it -> C++ reads it.
 3. Python changes the passphrase -> C++ unlocks with the new one; C++ changes it back -> Python unlocks.
Exits non-zero on any mismatch.
"""
from __future__ import annotations
$g

import os
import shutil
import subprocess
import sys
from pathlib import Path

tool = Path(sys.argv[1]).resolve()
work = Path(sys.argv[2]).resolve()
MAX_DIR = Path(sys.argv[3]) if len(sys.argv) > 3 else Path(r"C:\Users\shash\playground\max")
sys.dont_write_bytecode = True
sys.path.insert(0, str(MAX_DIR))
from maxbot.vault import Vault, WrongPassphrase  # noqa: E402

if work.exists():
    shutil.rmtree(work)
work.mkdir(parents=True)

core = (b'{"facts": ["cpp wrote this"], "pad": "' + b"0123456789" * 300 + b'"}')
week = b'{"days": {}}'
secrets = bytes(range(256)) * 3


def run(*args: str, env_extra: dict[str, str]) -> subprocess.CompletedProcess:
    env = dict(os.environ)
    env.update(env_extra)
    return subprocess.run([str(tool), *args], env=env, capture_output=True, text=True)


def check(cond: bool, msg: str) -> None:
    print(("PASS  " if cond else "FAIL  ") + msg)
    if not cond:
        raise SystemExit(1)


for label, dpapi in (("dpapi", True), ("nodpapi", False)):
    d = work / label
    d.mkdir()
    for n, data in (("core", core), ("week", week), ("secrets", secrets)):
        (work / f"{label}_{n}.in").write_bytes(data)
    pw1, pw2 = f"cpp-created passphrase {label} 1", f"changed by python {label} 2"
    args = ["create", str(d), "--core", str(work / f"{label}_core.in"), "--week", str(work / f"{label}_week.in"),
            "--secrets", str(work / f"{label}_secrets.in")]
    if not dpapi:
        args.append("--no-dpapi")
    r = run(*args, env_extra={"MAX_VAULT_PASSPHRASE": pw1})
    check(r.returncode == 0, f"[{label}] C++ created a vault with production KDF parameters ({r.stderr.strip()})")

    v = Vault(d, sleep=lambda s: None)
    v.unlock(pw1)
    check(v.read("core") == core and v.read("week") == week and v.read("secrets") == secrets,
          f"[{label}] Python unlocked the C++ vault and read identical plaintext for core, week and secrets")
    new_core = b'{"facts": ["python wrote this", "second"]}'
    v.write("core", new_core)
    v.lock()

    out = work / f"{label}_core.out"
    r = run("read", str(d), "core", str(out), env_extra={"MAX_VAULT_PASSPHRASE": pw1})
    check(r.returncode == 0 and out.read_bytes() == new_core, f"[{label}] C++ read the file Python re-wrote")

    v = Vault(d, sleep=lambda s: None, use_dpapi=dpapi)
    v.change_passphrase(pw1, pw2)
    v.unlock(pw2)
    check(v.read("secrets") == secrets, f"[{label}] Python changed the passphrase; data key unchanged")
    v.lock()
    r = run("read", str(d), "secrets", str(work / f"{label}_sec.out"), env_extra={"MAX_VAULT_PASSPHRASE": pw2})
    check(r.returncode == 0 and (work / f"{label}_sec.out").read_bytes() == secrets, f"[{label}] C++ unlocked with Python's new passphrase")
    r = run("read", str(d), "secrets", str(work / "x.out"), env_extra={"MAX_VAULT_PASSPHRASE": pw1})
    check(r.returncode == 10, f"[{label}] C++ rejects the old passphrase (exit {r.returncode})")
    (d / "unlock.fail").unlink(missing_ok=True)

    pw3 = f"changed by cpp {label} 3"
    r = run("chpass", str(d), env_extra={"MAX_VAULT_PASSPHRASE": pw2, "MAX_VAULT_NEWPASS": pw3})
    check(r.returncode == 0, f"[{label}] C++ changed the passphrase ({r.stderr.strip()})")
    v = Vault(d, sleep=lambda s: None)
    v.unlock(pw3)
    check(v.read("core") == new_core, f"[{label}] Python unlocked with C++'s new passphrase and read the data")
    v.lock()
    try:
        Vault(d, sleep=lambda s: None).unlock(pw2)
        check(False, f"[{label}] Python must reject the old passphrase")
    except WrongPassphrase:
        check(True, f"[{label}] Python rejects the pre-change passphrase")

print("ALL VAULT CROSS-CHECKS PASSED")
