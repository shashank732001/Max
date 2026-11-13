"""Generate corpora for the pure helper functions of riskgate.py (tests/gate/corpus/helpers.jsonl + helper_contexts.json).

Row: {"fn": name, "a": [args...], "e": expected}.  Contexts are referenced by id ("c3") in the arguments; the table is
helper_contexts.json.  Inputs come from the commands and paths the Python test-suites use (harvested by
gate_gen_assess.py) plus generated spellings.  Expected values are produced by calling the real Python functions.
Exceptions are recorded as {"exc": "TypeName"}.
"""
from __future__ import annotations

import itertools
import json
import random
import re
import sys
from collections import Counter

from gate_common import BASE_CTX, BUILD, CORPUS, H, M, Ctxs, mk_ctx, read_jsonl, rg, write_jsonl
from gate_gen_assess import _variants

R = random.Random(20260101)
CTXS = Ctxs()
rows: list[dict] = []
counts: Counter = Counter()


def enc(x):
    if isinstance(x, (set, frozenset)):
        return sorted(enc(i) for i in x)
    if isinstance(x, tuple) and hasattr(x, "_asdict"):
        return [enc(i) for i in x]
    if isinstance(x, (tuple, list)):
        return [enc(i) for i in x]
    if isinstance(x, dict):
        return {str(k): enc(v) for k, v in x.items()}
    if hasattr(x, "name") and hasattr(x, "value") and type(x).__name__ == "Decision":
        return x.name
    if isinstance(x, (str, int, float, bool)) or x is None:
        return x
    raise TypeError(f"cannot encode {type(x)}")


def add(fn: str, args: list, call) -> None:
    try:
        exp = enc(call())
    except Exception as exc:  # noqa: BLE001
        exp = {"exc": type(exc).__name__}
    rows.append({"fn": fn, "a": args, "e": exp})
    counts[fn] += 1


def cid(d: dict) -> str:
    return CTXS.id(d)


def ctx_of(c: str):
    return mk_ctx(CTXS.table[c])


# ---------------------------------------------------------------- contexts
def make_contexts() -> list[str]:
    base = dict(BASE_CTX)
    out = [cid(base)]
    out.append(cid({**base, "cwd": M + r"\data"}))
    out.append(cid({**base, "cwd": "D:\\work"}))
    out.append(cid({**base, "env": {k: v for k, v in base["env"].items() if k in ("USERPROFILE",)}}))
    out.append(cid({**base, "env": {}}))
    out.append(cid({**base, "home": r"D:\Users\Zoë", "max_root": r"D:\Users\Zoë\max", "cwd": r"D:\Users\Zoë",
                    "env": {"SYSTEMDRIVE": "D:", "USERPROFILE": r"D:\Users\Zoë", "temp": r"D:\Tmp"}}))
    out.append(cid({**base, "env": {**base["env"], "PROGRAMFILES": r"C:\Program Files", "PROGRAMFILES(X86)": r"C:\Program Files (x86)"}}))
    return out


# ---------------------------------------------------------------- input pools
def pools():
    harvested = list(read_jsonl(BUILD / "harvest" / "h.jsonl"))
    cmds, paths, urls = [], [], []
    for r in harvested:
        i = r["input"]
        if not isinstance(i, dict):
            continue
        for k, v in i.items():
            if not isinstance(v, str):
                continue
            if k == "command" or k == "text":
                cmds.append(v)
            elif k in ("file_path", "path", "notebook_path", "pattern"):
                paths.append(v)
            elif k in ("url", "navigate", "uri"):
                urls.append(v)
    cmds = list(dict.fromkeys(cmds))
    for c in cmds:
        for m in re.finditer(r"""(?:"([^"]+)"|'([^']+)'|(\S+))""", c):
            t = m.group(1) or m.group(2) or m.group(3)
            if re.search(r"[\\/~%$]|^[a-z]:", t, re.I):
                paths.append(t)
            if re.match(r"^[a-z][a-z0-9+.-]*://", t, re.I) or t.lower().startswith("file:"):
                urls.append(t)
    return cmds, list(dict.fromkeys(paths)), list(dict.fromkeys(urls))


EXTRA_PATHS = [
    "", " ", ".", "..", "\\", "/", "C:", "C:\\", "C:/", "c:\\", "D:\\x", "C:x", "C:\\x\\..\\..\\..\\y", "C:\\a\\.\\b\\\\c",
    "\\\\server\\share\\x", "\\\\?\\C:\\Windows", "\\\\?\\UNC\\srv\\sh\\f", "\\\\.\\PhysicalDrive0", "\\??\\C:\\x", "//server/share",
    "file:///C:/Users/u/a%20b.txt", "file://srv/share/x", "FILE:///c:/x", "\\\\localhost\\c$\\Users", "\\\\127.0.0.1\\C$\\x",
    "\\\\[::1]\\c$\\x", "/mnt/c/Users/u/x", "/cygdrive/d/x", "/c/Users/u/x", "/d", "/dev/null", "~", "~/x", "~\\x", "~x",
    "$HOME\\x", "${HOME}/x", "$home", "%USERPROFILE%\\x", "%NOPE%\\x", "%", "%%", "$env:TEMP\\x", "${env:APPDATA}\\x", "$env:NOPE",
    "$env:ProgramFiles(x86)\\x", "$x\\y", "${x}", "$(pwd)\\x", "$?", "$^", "$$", "PRN", "con.txt", "COM1\\x", "x\\nul", "a:b\\c",
    "C:\\x\\f.txt:stream", "C:\\x\\f.txt::$DATA", "C:\\x\\f.txt:s:$DATA", "C:\\x\\f.", "C:\\x\\f. . ", "C:\\PROGRA~1\\x", "C:\\a~1", "C:\\a~b",
    "C:\\x\\*.txt", "C:\\x\\?", "C:\\x\\[a]", "C:\\x*\\y", "*", "**", "?", "C:\\**\\y", "Microsoft.PowerShell.Core\\FileSystem::C:\\x",
    "FileSystem::C:\\x", "'C:\\x'", "\"C:\\x\"", "' C:\\x '", "C:\\x\ue000y", "C:\\Users\\U\\PLAYGROUND\\MAX\\DATA\\VAULT.KEY",
    "C:\\\u00c5\u00df\\x", "C:\\Stra\u00dfe\\\u0130", "\u212a:\\x", "\u0131\\x", "C:\\\u03a3\u03c3\u03c2",
    "C:\\Users\\u\\.ssh\\id_rsa", "C:\\Users\\u\\.ssh\\id_rsa.pub", "C:\\Users\\u\\.env", "C:\\Users\\u\\x.pem", "C:\\Users\\u\\.env.local",
    "C:\\Users\\u\\Desktop", "C:\\Users\\u\\OneDrive - X", "C:\\Users\\u\\OneDrive", "C:\\Users", "C:\\Windows", "C:\\Windows\\System32\\config\\SAM",
    "C:\\Program Files", "C:\\Program Files (x86)\\x", "C:\\ProgramData\\x", "C:\\$Recycle.Bin\\x", "D:\\$RECYCLE.BIN", "D:\\x", "D:\\x\\y", "E:\\",
    "C:\\Users\\u\\AppData\\Local\\Google\\Chrome\\User Data\\Default\\Login Data", "C:\\Users\\u\\AppData\\Roaming\\Mozilla\\Firefox\\Profiles\\a.b\\logins.json",
    "C:\\Users\\u\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Startup\\x.lnk", "C:\\Users\\u\\.bashrc", "C:\\Users\\u\\.git\\hooks\\pre-commit",
    "C:\\Users\\u\\proj\\.git\\hooks\\x", "C:\\Users\\u\\Documents\\WindowsPowerShell\\profile.ps1", "C:\\Users\\u\\.claude\\settings.json",
    "C:\\Users\\u\\.claude\\settings.local.json", "C:\\Users\\u\\.claude\\hooks\\h.py", "C:\\Users\\u\\pip\\x", "C:\\Users\\u\\playground\\max\\maxbot\\app.py",
    "C:\\Users\\u\\playground\\other\\maxbot\\x.py", "C:\\Users\\u\\playground\\max\\data\\audit.log", "C:\\Users\\u\\playground\\max\\data\\audit.log.1",
    "C:\\Users\\u\\playground\\max\\data\\max.log", "C:\\Users\\u\\playground\\max\\data\\sub\\audit.log", "C:\\Users\\u\\playground\\max\\data",
    "C:\\Users\\u\\playground\\max\\models\\m.onnx", "C:\\Users\\u\\playground\\max\\tests\\t.py", "C:\\Users\\u\\x\\vault.key", "C:\\Users\\u\\x\\vault.key.bak",
    "C:\\Users\\u\\x\\core.mem-1", "C:\\Users\\u\\x\\unlock.fail", "C:\\Users\\u\\x\\Vault.KEY", "x\\vault.key", "vault.key", "data\\core.mem", "..\\u\\x",
    "C:\\Users\\u\\AppData\\Local\\Programs\\Python\\Python313\\python.exe", "C:\\Users\\u\\Downloads\\a.exe", "C:\\Users\\u\\AppData\\Local\\Temp\\a.exe",
    "C:\\Users\\u\\AppData\\Local\\Microsoft\\Windows\\INetCache\\x", "C:\\Users\\u\\AppData\\Local\\Microsoft\\WindowsApps\\x.exe",
]


def sample(seq, n):
    seq = list(seq)
    return seq if len(seq) <= n else R.sample(seq, n)


def main() -> None:
    cmds, paths, urls = pools()
    ctx_ids = make_contexts()
    c0 = ctx_ids[0]
    all_paths = list(dict.fromkeys(EXTRA_PATHS + paths))
    # path spelling variants
    pv = []
    for p in sample(all_paths, 700):
        pv.extend(_variants(p).values())
    all_paths = list(dict.fromkeys(all_paths + sample(pv, 2500)))

    # ---------------- path layer
    for p in all_paths:
        add("n", [p], lambda p=p: rg._n(p))
    roots_list = ["", "c:\\users\\u", "c:\\users\\u\\x", "c:\\users\\u2", "c:\\users\\u\\", "c:\\", "c:\\users\\u\\playground\\max\\data", "C:\\Users\\U"]
    for a in roots_list:
        for b in roots_list:
            add("under", [a, b], lambda a=a, b=b: rg._under(a, b))
    for c in ctx_ids:
        add("roots", [c], lambda c=c: [str(getattr(rg._roots(ctx_of(c)), f)) for f in rg._Roots.__dataclass_fields__])
    for s in sample(all_paths, 900):
        for c in (c0, ctx_ids[3], ctx_ids[5]):
            add("expand", [s, c], lambda s=s, c=c: [rg._expand(s, ctx_of(c))[0], sorted(rg._expand(s, ctx_of(c))[1])])
    for p in sample(all_paths, 700):
        for kw in (False, True):
            add("clean_components", [p, kw], lambda p=p, kw=kw: [rg._clean_components(p, kw)[0], sorted(rg._clean_components(p, kw)[1])])
    cwd_sets = [None, ["C:\\Users\\u\\playground\\max\\data", "c:\\users\\u"], ["D:\\proj"], ["C:\\"], [r"C:\Users\u\a b"]]
    for p in all_paths:
        for c in (c0, ctx_ids[1], ctx_ids[4], ctx_ids[5]):
            cw = R.choice(cwd_sets)
            add("norm_paths", [p, c, cw], lambda p=p, c=c, cw=cw: [list(x) for x in rg.norm_paths(p, ctx_of(c), cw)])

    norm_out = []
    for p in all_paths:
        for np in rg.norm_paths(p, ctx_of(c0)):
            if np.path:
                norm_out.append(np)
    norm_unique = list({(n.path, n.cls): n for n in norm_out}.values())
    for np in norm_unique:
        for mode in ("read", "write", "delete", "mkdir"):
            for c in (c0, ctx_ids[5]):
                combo = R.choice([(True, None, False), (False, None, False), (False, True, True), (True, False, False), (False, False, True)])
                add("classify_one", [np.path, np.cls, mode, c, combo[0], combo[1], combo[2]],
                    lambda np=np, mode=mode, c=c, combo=combo: list(rg._classify_one(
                        np.path, np.cls, mode, rg._roots(ctx_of(c)), shell=combo[0], exists=combo[1], edit=combo[2])))
    facts_pool = [None, {"real": {}, "exists": {}}, {"exists": {r"c:\users\u\documents\a.txt": True}, "real": {}},
                  {"real": {r"c:\users\u\link": r"c:\users\u\playground\max\data\vault.key"}, "exists": {r"c:\users\u\link": True}},
                  {"real": {r"c:\users\u\progra~1": r"c:\program files"}, "exists": {}}, {"exists": {r"c:\users\u\new.txt": False}}]
    for p in all_paths:
        for mode in ("read", "write", "delete", "mkdir"):
            c = R.choice(ctx_ids[:2] + [ctx_ids[5]])
            kw = {"shell": R.random() < 0.7, "edit": R.random() < 0.2, "cross": R.random() < 0.2, "reps": R.random() < 0.8}
            facts = R.choice(facts_pool)
            cw = R.choice(cwd_sets)

            def call(p=p, mode=mode, c=c, kw=kw, facts=facts, cw=cw):
                ctx = ctx_of(c)
                seen: list[str] = []
                res = rg.classify_raw(p, mode, ctx, rg._roots(ctx), cw, facts, seen=seen, **kw)
                return [res.tier, res.cls, res.shown, list(res.rules), seen]
            add("classify_raw", [p, mode, c, cw, facts, kw["shell"], kw["edit"], kw["cross"], kw["reps"]], call)
    wild_pats = [r"c:\users\u\playground\max\d*\v*", r"c:\x\*", "c:\\**\\vault.key", "c:\\a\\??", "c:\\a\\[b]", "*", "**", "c:\\users\\u\\.ssh\\id_*"]
    for pat in wild_pats:
        for rep in rg._wild_reps(rg._roots(ctx_of(c0))) + (r"c:\x\y", r"c:\a\bc"):
            for cross in (False, True):
                add("wild_match", [pat, rep, cross], lambda pat=pat, rep=rep, cross=cross: rg._wild_match(pat, rep, cross))
    for p in sample(all_paths, 600):
        add("speak_path", [p, c0], lambda p=p: rg.speak_path(p, ctx_of(c0)))
        add("speak_path", [rg._n(p) if p else p, ctx_ids[5]], lambda p=p: rg.speak_path(rg._n(p) if p else p, ctx_of(ctx_ids[5])))
    add("speak_path", [None, c0], lambda: rg.speak_path(None, ctx_of(c0)))
    for p in [r"c:\users\u", r"c:\windows", r"c:\program files", r"c:\program files (x86)", "c:\\", r"c:\users\u\desktop", r"c:\users\u\foo",
              r"c:\users\u\desktop\a", r"c:\a\b\c", r"d:\x", "\\", r"c:\users\u\documents\sk-ant-api03-abcdefghijklmnop"]:
        add("speak_path", [p, c0], lambda p=p: rg.speak_path(p, ctx_of(c0)))

    # ---------------- text helpers
    texts = ["", "  a   b  ", "x" * 100, "a\x00b", "tab\there", "line\nbreak", "uni\u200bzero", "sk-ant-api03-" + "a" * 30, "ghp_" + "b" * 36,
             "C:\\Users\\u\\Documents\\a b.txt"]
    for t in texts + sample(cmds, 200):
        add("strip_ctl", [t], lambda t=t: rg._strip_ctl(t))
        for lim in (60, 10):
            add("shorten", [t, lim], lambda t=t, lim=lim: rg._shorten(t, lim))
        add("limit_words", [t], lambda t=t: rg._limit_words(t))
    for k in (1, 25, 26, 40):
        t = " ".join(f"word{i}" for i in range(k))
        add("limit_words", [t], lambda t=t: rg._limit_words(t))
    add("limit_words", ["a" * 170 + " b c"], lambda: rg._limit_words("a" * 170 + " b c"))
    add("limit_words", [" ".join(["abcdefghij"] * 20)], lambda: rg._limit_words(" ".join(["abcdefghij"] * 20)))

    # ---------------- tokenizer layer
    for c in cmds + [x for x in sample(cmds, 400) for x in [x + " ; " + x[:20]]]:
        add("views", [c], lambda c=c: list(rg._views(c)))
        add("views_raw", [c], lambda c=c: list(rg._views_raw(c)))
        add("quotes_balanced", [c], lambda c=c: rg._quotes_balanced(c))
        add("strip_inner_backslash", [c], lambda c=c: rg._strip_inner_backslash(c))
    segs: list[str] = []
    for c in cmds:
        a = rg._views(c)[0]
        segs.extend(s.strip() for s in rg._SPLIT.split(a)[::2] if s.strip())
    segs = list(dict.fromkeys(segs))
    for s in segs:
        add("tokenize", [s], lambda s=s: [list(t) for t in rg._tokenize(s)])
        add("drop_commit_message", [s], lambda s=s: [list(t) for t in rg._drop_commit_message(rg._tokenize(s))])
    toks = list(dict.fromkeys(t.text for s in segs for t in rg._tokenize(s)))
    for t in toks + EXTRA_PATHS:
        add("canon", [t], lambda t=t: rg._canon(t))
        add("path_like", [t], lambda t=t: rg._path_like(t))
        add("flag_value", [t], lambda t=t: rg._flag_value(t))
        add("is_relative", [t], lambda t=t: rg._is_relative(t))
        add("pieces", [t], lambda t=t: rg._pieces(t))
        for cmd in ("", "rm", "robocopy", "dir"):
            add("is_flag", [t, cmd], lambda t=t, cmd=cmd: rg._is_flag(t, cmd))
    for t in ["-r", "-Recurse", "/s", "-rf", "-fr", "-rfv", "--recursive", "-re", "-recurs:true", "-de", "-depth", "-Force", "-f", "--force",
              "-fo:$true", "-m", "-membername", "-Member:x", "-NAME", "-nam", "-x", "-ab"]:
        for rx_name in ("_RECURSE_RX", "_DEPTH_RX", "_FORCE_RX", "_MEMBERNAME"):
            add("fullmatch_rx", [rx_name, t], lambda t=t, rx_name=rx_name: bool(re.fullmatch(getattr(rg, rx_name), t)))
    # segmentation + cd tracking (a _Shell instance, no hits are produced by these calls)
    for c in cmds:
        for cx in (c0, ctx_ids[1]):
            def call(c=c, cx=cx):
                ctx = ctx_of(cx)
                sh = rg._Shell(ctx, rg._roots(ctx), None, "")
                a = rg._views(c)[0]
                a = re.sub(r">&\d", " ", a).replace("&>", ">")
                segs_ = sh._segments(a)
                return {"segs": [[s.text, s.sep, s.own, s.cmd, [list(t) for t in s.toks], s.data, s.raw_sep, s.next_sep] for s in segs_],
                        "tail": sh.tail, "cwds": sh.cwds, "unknown_cwd": sh.unknown_cwd}
            add("segments", [c, cx], call)

    # ---------------- URL layer
    url_pool = list(dict.fromkeys(urls + [
        "https://example.com", "http://example.com/a?b=c", "ftp://example.com", "file:///C:/x", "https://user:pw@example.com/", "https://u@x.com",
        "http://localhost/x", "http://127.0.0.1/", "http://10.1.2.3/x", "http://192.168.0.1", "http://172.16.0.1", "http://172.32.0.1",
        "http://169.254.169.254/latest", "http://0.0.0.0", "http://[::1]/", "http://[fe80::1]/", "http://[fc00::1]", "http://[2001:db8::1]/",
        "http://2130706433/", "http://0x7f000001/", "http://0x7f.1/", "http://1.2.3/", "http://1.2.3.4.5/", "http://999.1.1.1/", "http://foo.local/",
        "http://intranet/", "https://EXAMPLE.com/Path", "https://example.com:8080/x", "https://example.com:badport/", "http://[::1", "http://a b.com/",
        "https://example.com/" + "A" * 60, "https://example.com/?q=" + "a" * 130, "https://example.com/?q=" + "a" * 50, "https://example.com/a/" + "b-" * 24,
        "", "   ", "HTTP://EXAMPLE.COM", "https://\u2100.example.com/", "https://exa\u200bmple.com/", "//example.com/x", "example.com", "http:example.com",
        "https://example.com./", "https://xn--e1afmkfd.xn--p1ai/", "https://\u043f\u0440\u0438\u043c\u0435\u0440.\u0440\u0444/", "javascript:alert(1)", "data:text/html,x",
        "https://[::ffff:127.0.0.1]/", "https://[::ffff:7f00:1]/", "http://0177.0.0.1/", "http://127.1/", "http://1.1.1.1.com", "http://256.256.256.256",
        "https://a.b.c.d/%41?x=%42#frag", "https://example.com/#" + "z" * 60, "https://example.com/?a=" + "q" * 50 + "&b=1",
        "https://example.com/" + "x" * 410]))
    for u in url_pool:
        add("url_hits", [u], lambda u=u: [list(h) for h in rg._url_hits(u)])
        add("exfil_url", [u], lambda u=u: rg._exfil_url(u))
    # _url_problem arguments
    for u in url_pool:
        try:
            parts = rg.urlsplit(u.strip())
            args = [u, parts.scheme.lower(), (parts.hostname or "").lower(), "@" in parts.netloc, parts.path, parts.query]
        except ValueError:
            continue
        add("url_problem", args, lambda args=args: rg._url_problem(*args))

    # ---------------- answers / challenge
    answers = ["yes", "Yes.", "yeah", "YEP", "sure go ahead", "go ahead please", "uh yes", "um, okay go ahead", "max yes", "yes please max", "yes thanks",
               "yes but only the first", "but yes", "yes only", "yes instead", "except that one", "no", "nope", "don't", "do not", "hold on", "never mind",
               "not now", "no way", "stop", "cancel", "wait", "abort", "nevermind", "negative", "yes no wait", "yes yes yes yes yes yes yes", "", "   ", "...",
               "okay", "ok", "affirmative", "confirmed", "that's right", "yes that's right", "yes, that's right!", "it's a yes", "hmm", "uh um er",
               "security check i'm about to delete files yes or no", "i'm about to delete a file yes or no", "please say falcon maple", "falcon maple",
               "maple falcon please", "falkon maple", "falcon", "falcon maple banjo extra words here", "say falcon maple", "to confirm say falcon maple",
               "falcon and maple", "no falcon maple", "falcon maple no", "falcon falcon", "yes falcon maple", "FALCON, MAPLE.", "falcon maples", "folcon mapel",
               "please say falcon maple again", "this can't be undone to confirm say falcon maple", "falcon maple this can't be undone",
               "falcon maple to confirm", "confirm falcon maple", "falcon maple confirm", "wizard cobalt", "amber anchor", "granite harbor"]
    prompts = ["", "Security check. I'm about to delete files. Yes or no?", "Security check. I'm about to delete files. This can't be undone. To confirm, say: falcon maple.",
               "Please say: falcon maple.", "Sorry, I need a clear yes or no.", "Security check. After reading outside content, Max wants to send a message. Yes or no?"]
    for a in answers:
        add("normalise", [a], lambda a=a: rg._normalise(a))
        add("has_no_term", [a], lambda a=a: rg._has_no_term(rg._normalise(a)))
        for p, rp in itertools.islice(itertools.product(prompts, prompts), 0, 8):
            add("classify_answer", [a, p, rp], lambda a=a, p=p, rp=rp: rg.classify_answer(a, p, rp))
        add("classify_answer", [a, "", ""], lambda a=a: rg.classify_answer(a, "", ""))
        for ch in ("falcon maple", "wizard cobalt", "amber anchor", "granite harbor"):
            for p, rp in ((prompts[2], ""), (prompts[2], prompts[3]), ("", ""), (prompts[3], prompts[2])):
                add("challenge_matches", [a, ch, p, rp], lambda a=a, ch=ch, p=p, rp=rp: rg.challenge_matches(a, ch, p, rp))
    for p in prompts:
        add("prompt_key", [p], lambda p=p: rg._prompt_key(p))
    words = rg.WORDS
    for a, b in itertools.combinations(words, 2):
        add("tok_match", [a, b], lambda a=a, b=b: rg._tok_match(a, b))
    for w in words:
        for variant in (w[:-1], w + "s", w[1:], w.upper(), w[:2] + "x" + w[3:]):
            add("tok_match", [variant, w], lambda variant=variant, w=w: rg._tok_match(variant, w))
    for dec in ("declined_message",):
        for a in ["yes but only a", "no", "yes only the first, sk-ant-api03-" + "x" * 30, "except " + "z" * 200, "but wait"]:
            add(dec, [a], lambda a=a: rg.RiskGate._declined_message(a))

    # placeholder challenge / canonical / redaction
    inputs = [{}, {"command": "rm -rf x"}, {"a": 1, "b": [1, 2, {"c": None}]}, {"u": "caf\u00e9 \u4e2d"}, {"z": 1.5, "y": True}, [1, 2], "str", None, 7,
              {"command": r"Remove-Item C:\Users\u\Documents\old-project -Recurse"}]
    for tool in ("Bash", "PowerShell", "Read", "mcp__x__y", "T\u00e9st"):
        for inp in inputs:
            add("canonical", [tool, inp], lambda tool=tool, inp=inp: rg._canonical(tool, inp))
            add("placeholder_challenge", [tool, inp], lambda tool=tool, inp=inp: rg._placeholder_challenge(tool, inp))
    red_in = [{"command": "x" * 600}, {"content": "secret body"}, {"new_string": "n", "old_string": "o", "edits": [{"a": 1}]}, {"text": "typed text"},
              {"file_path": "C:\\Users\\u\\a.txt", "nested": {"deep": {"deeper": {"d4": {"d5": {"d6": {"d7": {"d8": 1}}}}}}}},
              {"list": list(range(50)), "k" * 70: "v"}, {"s": "sk-ant-api03-" + "q" * 40, "t": "y" * 400}, {"n": None, "b": True, "f": 2.5, "i": 3},
              {f"k{i}": i for i in range(45)}]
    for tool in ("Bash", "Write", "mcp__max__remember", "mcp__other__type", "mcp__other__get", "Read"):
        for v in red_in:
            add("redact_input", [tool, v], lambda tool=tool, v=v: rg.redact_input(tool, v))
    for s in ("", "abc", "x" * 1000, "caf\u00e9"):
        add("hash_text", [s], lambda s=s: rg._hash_text(s))
    add("hash_text", [[1, {"a": 2}]], lambda: rg._hash_text([1, {"a": 2}]))

    # ---------------- scrub (vault.scrub with no registered secret: the pattern rules)
    scrub_in = ["", "plain text", "sk-ant-api03-" + "a" * 30, "key sk_live_" + "b" * 20, "api-key: abcdef", "Authorization: Bearer abcdef123456789",
                "bearer " + "x" * 20, "eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxIn0.abc-DEF", "my password is hunter2, ok", "PIN code: 1234 and more",
                "token equals abc.def", "convertto-securestring -string hunter2", "https://user:pw@example.com/x", "card 4111 1111 1111 1111 ok",
                "4111-1111-1111-1111", "0123456789abcdef0123456789abcdef0123", "a" * 41 + "==", "a" * 8100, "x" * 100, "-password hunter2 -token abc",
                "secret: " + "z" * 80, "café password is sécret", "the pwd=1 value", "PASSWORD\tIS   spaced out value here", "a\nb password: p1\nq",
                "\uff48\uff54\uff54\uff50s://user:pw@example.com/", "x\uff50s://u:p@h", "\uff21\uff22://u:p@h", "h\u0131s://u:p@h", "\u0130://u:p@h",
                "\u017f://u:p@h", "\u212a://u:p@h", "fetch a page from \uff48\uff54\uff54\uff50s://user:pw@example.com/", "go \uff48ttps://u:p@h", "ab \uff50s://u:p@h"]
    for t in scrub_in + sample(cmds, 400):
        add("scrub", [t], lambda t=t: rg.scrub(t))
    # ---------------- misc
    for nm in ("get_x", "getFileContents", "SEND_EMAIL", "browser-tabs.list", "x__y", "", "createDraft2go", "A-B_c.D e"):
        add("mcp_words", [nm], lambda nm=nm: rg._mcp_words(nm))
    for ks in ("ctrl+c", "Enter", "Control+Shift+S alt+s", "return, tab", "win+r  enter", "", "+", "ctrl++", "super+d,Del", "KP_Enter", "shift+delete", "a b c"):
        add("key_combos", [ks], lambda ks=ks: [[sorted(m), k] for m, k in rg._key_combos(ks)])
    import base64
    enc_cmds = []
    for s in ("Get-Date", "rm -r C:\\x", "echo hi\x00", "caf\u00e9", "\u4e2d\u6587 test"):
        b = base64.b64encode(s.encode("utf-16-le")).decode()
        enc_cmds += [f"powershell -enc {b}", f"pwsh -EncodedCommand '{b}'", f"powershell -e {b[:-2]}", f"x -en \"{b}\""]
    enc_cmds += ["powershell -enc AAAA", "powershell -enc ////////", "powershell -enc ====== ", "ps -e " + base64.b64encode(b"\xff\xfe\xff").decode() + "AA"]
    for c in enc_cmds:
        add("encoded_commands", [c], lambda c=c: rg._encoded_commands(c))
    for v in ("relaxed", "strict", " Relaxed ", "RELAXED", "other", "", None, 5, ["relaxed"]):
        add("profile_from_config", [v, False], lambda v=v: rg.profile_from_config(v))
    add("profile_from_config", [None, True], lambda: rg.profile_from_config(None, missing=True))
    tools = ["WebFetch", "WebSearch", "mcp__x__y", "mcp__max__shot", "mcp__bad", "Read", "Grep", "Bash", "PowerShell", "Write", "NotebookRead"]
    for t in tools:
        for inp in [{"url": "http://a.b"}, {"file_path": "C:\\Users\\u\\Downloads\\a.txt"}, {"file_path": "C:\\Users\\u\\Documents\\a.pdf"},
                    {"path": "C:\\Windows\\x"}, {"command": "iwr https://x.org/a"}, {"command": "curl https://x.org -o a"}, {"command": "gc C:\\x\\a.txt"},
                    {"command": "gc C:\\Users\\u\\a.txt"}, {"command": "(New-Object Net.WebClient).DownloadString('http://x')"}, {"command": "Get-Date"}, None,
                    {"command": 5}, {}]:
            add("taint_source", [t, inp, c0], lambda t=t, inp=inp: rg.taint_source(t, inp, ctx_of(c0)))
    for c in cmds:
        for cx in (c0,):
            def call(c=c, cx=cx):
                ctx = ctx_of(cx)
                seen: list[str] = []
                hits = rg._shell_hits(c, ctx, rg._roots(ctx), None, seen)
                return [[list(h) for h in hits], seen]
            add("shell_hits", [c, cx], call)
            add("extract_paths", ["Bash", {"command": c}, cx], lambda c=c, cx=cx: rg.extract_paths("Bash", {"command": c}, ctx_of(cx)))
    for p in sample(all_paths, 300):
        add("extract_paths", ["Read", {"file_path": p}, c0], lambda p=p: rg.extract_paths("Read", {"file_path": p}, ctx_of(c0)))

    n = write_jsonl(CORPUS / "helpers.jsonl", rows)
    (CORPUS / "helper_contexts.json").write_text(json.dumps(CTXS.table, indent=0, sort_keys=True), encoding="ascii")
    (CORPUS / "helpers.counts.json").write_text(json.dumps({"rows": n, "by_function": dict(sorted(counts.items()))}, indent=1), encoding="ascii")
    print(f"helpers.jsonl: {n} rows")
    for k, v in sorted(counts.items()):
        print(f"  {k}: {v}")


if __name__ == "__main__":
    sys.exit(main())
