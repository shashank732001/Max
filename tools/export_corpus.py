"""Export parity corpora from the working Python Max (read only) for the C++ unit tests.

Run with the Python Max interpreter, which must not write bytecode into that folder:

    C:\\Users\\shash\\playground\\max\\.venv\\Scripts\\python.exe -B -I tools\\export_corpus.py [MAX_DIR]

Writes tests/corpus/{wake,scrub,config,passphrase}_corpus.json.  The expected values are what the Python
implementation returns, never hand-written, so the C++ port is checked against the real behaviour.
"""
from __future__ import annotations
$g

import json
import os
import random
import sys
import tomllib
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE.parent / "tests" / "corpus"
MAX_DIR = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(r"C:\Users\shash\playground\max")
sys.dont_write_bytecode = True
sys.path.insert(0, str(MAX_DIR))

from maxbot import config as config_mod  # noqa: E402
from maxbot import vault as vault_mod  # noqa: E402
from maxbot import wake as wake_mod  # noqa: E402
from tests import test_wake, test_wake_name  # noqa: E402

OUT.mkdir(parents=True, exist_ok=True)


def dump(name: str, obj) -> None:
    (OUT / name).write_text(json.dumps(obj, ensure_ascii=False, indent=0, separators=(",", ":")), encoding="utf-8")
    print(f"wrote {name}")


# ------------------------------------------------------------------------------------------ wake
texts: list[str] = []
for table in (test_wake.POSITIVE, test_wake_name.POSITIVE):
    texts += [t for t, _ in table]
for table in (test_wake.NEGATIVE, test_wake_name.NEGATIVE):
    texts += list(table)
texts += [
    "can you please look up the opening hours of the library near the station for me Max",
    "it is at the max", "what is that, Max", "Hey, Max. Turn off the lights.", "hey  max", "HEY, MAX!!!",
    "hey max…", "Hey Max—what's up", "Max’s car", "hey mac’s", "heymax open chrome", "héy max", "hey máx",
    "hey\tmax", "hey\nmax what time", " hey max ", "okay, max.", "ok  max", "yo, max", "Max,", "Max…", "Maxx?", "MAKS!",
    "uh, hey max", "um um hey max", "well hey max", "hey hey max", "hey max max", "max max", "so, max, open", "and max open",
    "hey max?", "thanks max", "bye, Max", "good night max", "Mad Max", "mad, max", "stop it max", "go, max",
]
texts += ["open", "Max, open the", "play something and", "send it to my", "set the volume to", "open Chrome",
          "yes please", "turn it on", "turn it up", "stop", "", "I think so", "what's", "whats", "open the.", "to,"]

rng = random.Random(20260213)
greet = ["hey", "hay", "hi", "hello", "ok", "okay", "yo", "he", "hey,", "Hey", "OKAY", "hej", "ey", "hei", "a", "hey there", "heyy", ""]
name = ["max", "maxx", "maks", "macs", "mac", "mac's", "marks", "mark", "matt", "mix", "mux", "maxi", "maxine", "mack", "mocks",
        "mex", "Max", "MAX", "m ax", "ma x", "mas", "mass", "maxs", "makes", "max's", "maxed", "maximum"]
fill = ["", "", "uh", "um", "so", "well", "oh", "and", "but", "then", "yeah", "hmm", "right", "like", "please", "actually"]
punct = ["", ",", ".", "?", "!", " -", ",", "...", ":", ";", " —", "…"]
rest = ["", "", "open chrome", "what time is it", "turn the volume down", "is a good dog", "volume please", "out the volume",
        "what's the weather like?", "set a timer for five minutes", "are you there", "says hello", "payne is a good game",
        "can you hear me", "play some music", "to the", "at max", "up to the max"]
tail = ["", "", "", "max", "Max?", ", max", ", Max.", " max!", "mad max", "to the max", "at max", ", mac"]
for _ in range(5000):
    parts = [rng.choice(fill), rng.choice(greet), rng.choice(name) + rng.choice(punct), rng.choice(rest), rng.choice(tail)]
    rng.shuffle(parts) if rng.random() < 0.08 else None
    t = " ".join(p for p in parts if p)
    if rng.random() < 0.1:
        t = t.upper() if rng.random() < 0.5 else t.capitalize()
    if rng.random() < 0.05:
        t = t.replace(" ", "")
    if rng.random() < 0.05 and len(t) > 3:
        i = rng.randrange(len(t))
        t = t[:i] + t[i + 1:]
    texts.append(t)
seen: set[str] = set()
texts = [t for t in texts if not (t in seen or seen.add(t))]

PARAM_SETS = {
    "default": {},
    "no_names": {"names": []},
    "jarvis": {"aliases": ["hey jarvis"], "names": ["jarvis"]},
    "trail30": {"trailing_max_words": 30},
    "lead0": {"max_lead_words": 0},
    "lead3": {"max_lead_words": 3},
    "thr70": {"threshold": 70.0},
    "thr95": {"threshold": 95.0},
}


def run(params: dict, text: str) -> dict:
    m = wake_mod.WakeMatcher.from_config({"wake": params}).match(text)
    return {"matched": m.matched, "remainder": m.remainder, "words": m.words, "trailing": m.trailing}


cases = []
for pid, params in PARAM_SETS.items():
    subset = texts if pid in ("default", "no_names", "jarvis") else texts[:1200]
    for t in subset:
        cases.append({"p": pid, "text": t, **run(params, t)})
misc = {
    "normalize": [{"text": t, "out": wake_mod.normalize(t)} for t in texts[:400]],
    "strip_leading": [{"text": t, "n": n, "out": wake_mod.strip_leading_words(t, n)} for t in texts[:300] for n in (0, 1, 2, 3, 9)],
    "dangling": [{"text": t, "out": wake_mod.ends_with_dangling_word(t)} for t in texts[:600]],
    "dangling_extra": [{"text": t, "extra": ["please", "now"], "out": wake_mod.ends_with_dangling_word(t, ["please", "now"])} for t in texts[:200]],
    "fuzzy": [],
}
pairs = [("heymax", "heymax"), ("heymac", "heymax"), ("heymacs", "heymacs"), ("hey", "heymax"), ("", ""), ("a", ""), ("maxine", "max"),
         ("heymarks", "heymax"), ("okaymax", "okaymax"), ("kitten", "sitting"), ("héymax", "heymax")]
from rapidfuzz import fuzz  # noqa: E402

for a, b in pairs:
    misc["fuzzy"].append({"a": a, "b": b, "out": float(fuzz.ratio(a, b))})
dump("wake_corpus.json", {"params": PARAM_SETS, "cases": cases, **misc})

# ------------------------------------------------------------------------------------------ scrub
scrub_inputs = [
    "plain text with nothing secret", "my password is hunter2 ok", "the PIN is 4821", "api key: sk-abcdefghijklmnop1234",
    "Authorization: Bearer abcdefghijklmnopqrstuv", "xi-api-key=abcdef123456", "token = abc123", "secret to the vault is open sesame",
    "curl -H 'x-api-key: AAAAAAAAAAAAAAAAAAAA' https://x.y", "Bearer abcdefghijklmnopqrstuvwxyz0123456789",
    "eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxMjM0NTY3ODkwIn0.dBjftJeZ4CVPmB92K27uhbUJU1p1r_wW1gFWFOEjXk",
    "Connect-AzAccount -password hunter2hunter2", "ConvertTo-SecureString -String abc123 -AsPlainText", "ConvertTo-SecureString abc123",
    "https://user:pass123@example.com/path", "ftp://bob:s3cret@host/", "card 4111 1111 1111 1111 expires", "4111-1111-1111-1111",
    "a1b2c3d4e5f60718293a4b5c6d7e8f90a1b2c3d4", "d41d8cd98f00b204e9800998ecf8427e", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
    "QWxhZGRpbjpvcGVuIHNlc2FtZQQWxhZGRpbjpvcGVuIHNlc2FtZQ==", "pk_live_abcdefghijklmnopqrstu", "sk-ant-api03-abcdefghijklmnopqrstuvwx",
    "Password: Correct-Horse equals fine", "my passcode was 123456 yesterday.", "cvv is 123", "security code: 998",
    "what is the token for the build? the token is abc", "no secret here, just words and numbers 12345 and 6789",
    "Hunter2Hunter2 appears in this line", "the registered thing is HUNTER2hunter2 inside", "x" * 100, "word " * 300,
    "password is " + "y" * 100, "Éclair password: pässwörd ünïcode ok", "tab\tseparated password=abc\tmore",
    "pin number: 9999. then more", "API-KEY: abc", "api_key=abc", "apikey = abc", "authorization: basic dXNlcjpwYXNz",
    "proxy-authorization: Bearer abc.def.ghi", "line one\nline two password is zzz\nline three",
]
registered = ["hunter2hunter2", "sh0rt"]
for r in registered:
    vault_mod.register_secret(r)
scrub_cases = [{"text": t, "registered": True, "out": vault_mod.scrub(t)} for t in scrub_inputs]
vault_mod.clear_registered_secrets()
scrub_cases += [{"text": t, "registered": False, "out": vault_mod.scrub(t)} for t in scrub_inputs]
dump("scrub_corpus.json", {"registered": registered, "cases": scrub_cases})

# ------------------------------------------------------------------------------------------ passphrase policy
pw = ["", "short", "12345678", "1234567", "0000000000", "abcdefgh", "abcdefghij", "password", "Password", "passw0rd", "iloveyou",
      "correct horse battery staple", "aaaaaaaaaa", "abababababab", "abcabcabcabc", "abcdabcdabcd", "9876543210", "12341234", "1q2w3e4r5t",
      "heymaxheymax", "Maxmaxmaxmax", "héllo wörld pass", "cafe\u0301 cafe\u0301 cafe\u0301", "😀😀😀😀😀😀😀😀", "😀😁😂😃😄😅😆😇😈😉", "x" * 257, "x" * 256, "ab" * 129,
      "a b c d e f g h i j", "٠١٢٣٤٥٦٧٨٩", "12345678901", "11111111", "13579135", "AdministratoR", "letmein123", "qwertyuiop",
      "Tr0ub4dor&3", "the quick brown fox", "9" * 8, "1234567890", "2468246824"]
dump("passphrase_corpus.json", {"cases": [{"pw": p, "dpapi": d, "reasons": vault_mod.check_passphrase(p, dpapi=d)} for p in pw for d in (True, False)]})

# ------------------------------------------------------------------------------------------ config
snips = [
    "",
    "[audio]\ninput_device = \"\"\nqueue_frames = 400\n",
    "[wake]\naliases = [\"hey max\", \"hay max\"]\nthreshold = 90.5\nnames = []\n",
    "[brain]\ntools = [\n  \"Bash\", \"Read\",\n  \"Glob\",\n]\nmodel = \"x\"  # comment\nmax_turns = 7\nrequire_subscription = false\n",
    "[app]\nack_phrases = [\"Yeah?\", \"What's up?\"]\nchimes = true\nlog_max_bytes = 1_000_000\nfollowup_window_s = 1e1\n",
    "[gate]\nprofile = 'strict'\nextra_confirm_tools = [\"Bash\"]\n[memory]\ndata_dir = \"C:\\\\data\"\n",
    "[tts]\nvoice_id = \"abc\"\nspeed = 1.25\nstock_phrases = [\"a\", \"b\"]\n[new_section]\nx = {a = 1, b = \"two\"}\n[new_section.sub]\nflag = true\n",
    "title = \"top-level\"\nn = -5\nunicode = \"h\\u00e9llo \\U0001F600\"\nmulti = \"\"\"line1\nline2\"\"\"\n",
]
cfg_cases = []
for s in snips:
    merged = config_mod.deep_merge(config_mod.DEFAULTS, tomllib.loads(s))
    cfg_cases.append({"toml": s, "merged": merged, "raw": tomllib.loads(s)})
real = tomllib.loads((MAX_DIR / "config.toml").read_text(encoding="utf-8"))
real_cfg = config_mod.load_config(MAX_DIR / "config.toml")
real_cfg.pop("_root", None)
dump("config_corpus.json", {"cases": cfg_cases, "real_raw": real, "real_merged": real_cfg, "defaults": config_mod.DEFAULTS})

# ------------------------------------------------------------------------------------------ crypto vectors
import base64  # noqa: E402

from argon2.low_level import Type, hash_secret_raw  # noqa: E402
from cryptography.hazmat.primitives import hashes  # noqa: E402
from cryptography.hazmat.primitives.kdf.hkdf import HKDF  # noqa: E402

crypto_cases = {"argon2": [], "hkdf": []}
for t, m, p in ((2, 64, 1), (3, 1024, 2), (1, 256, 4), (4, 4096, 4)):
    pwd, salt = b"p\xc3\xa4ssword", bytes(range(16))
    crypto_cases["argon2"].append({"t": t, "m": m, "p": p, "pwd": base64.b64encode(pwd).decode(), "salt": base64.b64encode(salt).decode(),
                                   "out": hash_secret_raw(pwd, salt, t, m, p, 32, Type.ID, version=19).hex()})
for ikm, salt, info in ((b"k" * 32, b"s" * 16, b"maxbot/v1/kek"), (b"\x00" * 64, b"\x01" * 8, b"maxbot/v1/file/core"), (b"a", b"b", b"")):
    crypto_cases["hkdf"].append({"ikm": ikm.hex(), "salt": salt.hex(), "info": info.hex(),
                                 "out": HKDF(algorithm=hashes.SHA256(), length=32, salt=salt, info=info).derive(ikm).hex()})
dump("crypto_corpus.json", crypto_cases)
