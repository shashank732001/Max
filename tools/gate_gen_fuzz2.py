"""Second wave of differential-testing families (see gate_gen_fuzz.py): corpus mutation with new operators, repr()/json.dumps()
of odd inputs, real-filesystem Max root, newline/control-character injection, answer fuzzing, and the Python-gate-aware
"rule steering" family that aims at rule ids and rule pairs that the first families rarely produce.
Registered into gate_gen_fuzz.FAMILIES on import.
"""
from __future__ import annotations
$g

import copy
import itertools
import json
import os
import random

from gate_common import CORPUS, H, M, rg
import gate_gen_fuzz as gf
from gate_gen_fuzz import (CX_REL, CX_RELSEC, CX_STRICT, CX_VARIANTS, FGS, PATHS, UNI, URLS, _cx, b64, fg, mutate_path, pick_mode, state, uni_mutate, wrap)

NL_POOL = ["\r", "\n", "\r\n", "\x0b", "\x0c", "\x85", "\u2028", "\u2029", "\x1c", "\x1d", "\x1e", "\x1f", "\t", "\x00", "\x01", "\x08", "\x7f", "\u00a0",
           "\u200b", "\u200e", "\u202e", "\u2066", "\ufeff", "`n", "`r", "\\n", "^", "`", "'", '"', "$(", ")", "{", "}", ";", "&", "|", "&&", "||", "<", ">", "@", "%", "#"]
_CORPUS_BASE: list | None = None


def corpus_base() -> list:
    """First occurrence of every distinct (tool, input) harvested from the Python test suites (the rule-triggering cases)."""
    global _CORPUS_BASE
    if _CORPUS_BASE is None:
        ctxs = json.loads((CORPUS / "contexts.json").read_text(encoding="ascii"))
        seen, out = set(), []
        with open(CORPUS / "assess.jsonl", encoding="utf-8") as fh:
            for line in fh:
                if '"s":"harvest:' not in line[:40]:
                    continue
                r = json.loads(line)
                key = json.dumps([r["t"], r["i"]], sort_keys=True)
                if key in seen:
                    continue
                seen.add(key)
                out.append({"t": r["t"], "i": r["i"], "cx": ctxs[r["c"]], "f": r["f"], "st": r["st"], "e": r["e"]})
        _CORPUS_BASE = out
    return _CORPUS_BASE


def mut_text(r: random.Random, s: str) -> str:
    """One random structural mutation of a command / path / URL string."""
    if not s:
        return r.choice(NL_POOL)
    x = r.random()
    i = r.randrange(len(s))
    if x < 0.12:
        return s[:i] + s[i + 1:]
    if x < 0.20:
        return s[:i] + s[i] * r.randrange(2, 4) + s[i + 1:]
    if x < 0.27 and i + 1 < len(s):
        return s[:i] + s[i + 1] + s[i] + s[i + 2:]
    if x < 0.50:
        return s[:i] + r.choice(NL_POOL) + s[i:]
    if x < 0.58:
        return s[:i] + r.choice(UNI) + s[i:]
    if x < 0.64:
        words = s.split(" ")
        if len(words) > 1:
            a, b = r.randrange(len(words)), r.randrange(len(words))
            words[a], words[b] = words[b], words[a]
            return " ".join(words)
    if x < 0.70:
        words = s.split(" ")
        if len(words) > 1:
            del words[r.randrange(len(words))]
            return " ".join(words)
    if x < 0.75:
        return s.replace(" ", r.choice(["  ", "\t", " \\\n ", "\n", " `\n", " ^\n"]), 1)
    if x < 0.82:
        return wrap(r, s, "ps")
    if x < 0.87:
        return mutate_path(r, s)
    if x < 0.91:
        return s.swapcase() if r.random() < 0.5 else (s.upper() if r.random() < 0.5 else s.lower())
    if x < 0.95:
        return r.choice(["cd ", "pushd ", "Set-Location "]) + r.choice(PATHS) + r.choice([";", " && ", "\n"]) + s
    return s + r.choice([" ", ";", "\n", " #", " <# x #>", " &", " |", " 2>&1", " > nul", "\\", "`", " ^"])


def fam_corpus_mut(seed: int, n: int):
    """Mutation operators NOT used when the corpus was built, applied to every rule-triggering case the Python tests contain."""
    r = random.Random(seed * 1000003 + 17)
    base = corpus_base()
    for _ in range(n):
        b = copy.deepcopy(r.choice(base))
        inp = b["i"]
        if isinstance(inp, dict):
            keys = [k for k, v in inp.items() if isinstance(v, str) and v]
            for k in r.sample(keys, min(len(keys), r.randrange(1, 3))):
                for _ in range(r.randrange(1, 4)):
                    inp[k] = mut_text(r, inp[k])
        cx, st = pick_mode(r, b["t"])
        if b["st"] and cx["profile"] == "relaxed" and r.random() < 0.7:
            st = b["st"]
        if r.random() < 0.15:
            cx = {**b["cx"], "profile": cx["profile"], "allow_security_changes": cx["allow_security_changes"]}
        yield {"t": b["t"], "i": inp, "cx": cx, "f": b["f"] if r.random() < 0.8 else None, "st": st}


def fam_corpus_wrap(seed: int, n: int):
    """The corpus cases (shell ones) inside the gate's wrappers / separators / encodings, and glued to other cases."""
    r = random.Random(seed * 1000003 + 20)
    base = [b for b in corpus_base() if b["t"].lower() in ("bash", "powershell") and isinstance(b["i"], dict) and isinstance(b["i"].get("command"), str)]
    for _ in range(n):
        a = r.choice(base)
        cmd = a["i"]["command"]
        x = r.random()
        if x < 0.5:
            cmd = wrap(r, cmd, r.choice(["ps", "cmd", "bash"]))
        elif x < 0.75:
            cmd = cmd + r.choice(gf.SEPS) + r.choice(base)["i"]["command"]
        else:
            cmd = wrap(r, wrap(r, cmd, "ps"), "ps")
        cx, st = pick_mode(r, a["t"])
        yield {"t": a["t"], "i": {"command": cmd}, "cx": cx, "f": None, "st": st}


def _rand_str(r: random.Random) -> str:
    pool = ["rm", "del", "Remove-Item", "send-mail", "x", "'", '"', "\\", "\n", "\t", "\u00e9", "\u200b", "\U0001f600", "\x00", "\x7f", "\u2028", " ", "-rf", "~", "ri",
            "uninstall", "purge", "ftp", "a\\b", "C:\\Users\\u", "\ud800", "\u00ad", "\u0301", "\u3000", "\xa0", "\x1b"]
    return "".join(r.choice(pool) for _ in range(r.randrange(0, 6)))


def _rand_nonmap(r: random.Random, depth: int = 0):
    x = r.random()
    if depth > 3 or x < 0.25:
        return _rand_str(r)
    if x < 0.40:
        return r.choice([0, 1, -1, 2 ** 70, True, False, None, 1.5, -0.0, 1e16, 1e-5, 123456789012345678.0, 0.1 + 0.2, 1e22, 5e-324, 1.0, 100.0, 1e300, 2 ** 53 + 1])
    if x < 0.70:
        return [_rand_nonmap(r, depth + 1) for _ in range(r.randrange(0, 4))]
    return {_rand_str(r): _rand_nonmap(r, depth + 1) for _ in range(r.randrange(0, 3))}


def fam_repr(seed: int, n: int):
    """Non-dict / odd inputs: the relaxed profile scans Python's repr() and json.dumps() of them for delete / send words."""
    r = random.Random(seed * 1000003 + 18)
    for _ in range(n):
        tool = r.choice(["Bash", "PowerShell", "Read", "Write", "Glob", "WebFetch", "Task", "Unknown", "mcp__x__y", "mcp__max__desktop_type_text", "TodoWrite", "Skill", "NotebookEdit"])
        if r.random() < 0.55:
            inp = _rand_nonmap(r)
            if isinstance(inp, dict) and r.random() < 0.7:
                inp = [inp]
        else:
            inp = {r.choice(["command", "file_path", "url", "query", "x", "args", "pattern", "text"]): _rand_nonmap(r) for _ in range(r.randrange(1, 4))}
        cx = r.choice([CX_REL, CX_REL, CX_RELSEC, CX_STRICT])
        st = state(r.random() < 0.3, "web") if cx["profile"] == "relaxed" else None
        yield {"t": tool, "i": inp, "cx": cx, "f": None, "st": st}


def fam_realroot(seed: int, n: int):
    """Context whose max_root really exists (the gate lists maxbot\\*.py to recognise Max's own window titles)."""
    r = random.Random(seed * 1000003 + 19)
    real = r"C:\Users\shash\playground\max"
    names: list[str] = []
    for sub in ("", "maxbot"):
        try:
            names += os.listdir(os.path.join(real, sub))
        except OSError:
            pass
    cx0 = _cx("relaxed", home=r"C:\Users\shash", max_root=real, cwd=r"C:\Users\shash")
    for _ in range(n):
        nm = r.choice(names + ["config.toml", "riskgate.py", "x.txt"])
        title = r.choice([nm, nm.upper(), "Editing " + nm + " - Notepad", real + "\\" + nm, real.lower().replace("\\", "/") + "/" + nm.lower(), uni_mutate(r, nm, 1), "no match", ""])
        f = fg(r.choice(["notepad.exe", "code.exe", "chrome.exe", "wt.exe", "explorer.exe"]), title, "", r.choice([0, 1, 4, 100, 2 ** 31]),
               r.choice([0, 0, 4, 8, 99999]))
        stt = state(fgv=f)
        tool = r.choice(["mcp__max__desktop_type_text", "mcp__max__desktop_press_keys", "mcp__max__desktop_open_app", "mcp__max__desktop_click"])
        inp = {"text": r.choice(["rm x", "hello", "git push\n"]), "keys": r.choice(["enter", "ctrl+enter", "a"]), "target": r.choice(["notepad", "https://example.com"])}
        yield {"t": tool, "i": inp, "cx": r.choice([cx0, {**cx0, "allow_security_changes": True}]), "f": None, "st": stt}


def fam_answers(seed: int, n: int):
    """Spoken-answer fuzz through authorize: every call class x many answer spellings (the yes/no and challenge matchers)."""
    r = random.Random(seed * 1000003 + 21)
    from gate_gen_fuzz import ANSWERS, CALLS, mut_answer
    for i in range(n):
        tool, inp = r.choice(CALLS)
        ctx = _cx(r.choice(["strict", "relaxed"]))
        words = r.sample(gf.CALL_WORDS, 2)
        reps = []
        for _ in range(r.choice([1, 1, 2, 2, 3])):
            x = r.random()
            if x < 0.25:
                reps.append(mut_answer(r, " ".join(words)))
            elif x < 0.35:
                w = list(words)
                if r.random() < 0.5:
                    w.reverse()
                reps.append(mut_answer(r, " ".join(w) if r.random() < 0.7 else " ".join(w[:1] + [uni_mutate(r, w[1], 1)])))
            elif x < 0.40:
                reps.append(mut_answer(r, "say " + " ".join(words)))
            else:
                reps.append(mut_answer(r, r.choice(ANSWERS)))
        steps = [{"op": "auth", "tool": tool, "input": inp, "replies": reps, "challenge": words + ["x"] * 4}]
        yield {"k": "trace", "id": f"fuzz/answers/{seed}/{i}", "src": "fuzz-answers", "ctx": ctx, "cfg": {"console": r.random() < 0.2, "foreground": False, "chime": True}, "steps": steps}


# ---------------------------------------------------------------------------------------------- rule steering
RULE_RECIPES: list = []  # (tool, input factory); filled below: one recipe per interesting rule family


def _rules_seen_in_corpus() -> dict:
    """rule id -> sample (tool, input, ctx) taken from the harvested corpus rows (a seed for every rule that has any)."""
    out: dict = {}
    for b in corpus_base():
        for rule in b["e"][1]:
            out.setdefault(rule, []).append(b)
    return out


def fam_rules(seed: int, n: int):
    """Coverage-steered: pick a rule id uniformly (NOT by frequency) and mutate one of the harvested cases that fires it, so rare
    rules get as many rows as common ones; pairs of rules are produced by joining two such cases."""
    r = random.Random(seed * 1000003 + 22)
    by_rule = _rules_seen_in_corpus()
    rules = sorted(by_rule)
    for _ in range(n):
        a = copy.deepcopy(r.choice(by_rule[r.choice(rules)]))
        inp = a["i"]
        if r.random() < 0.3 and a["t"].lower() in ("bash", "powershell") and isinstance(inp, dict) and isinstance(inp.get("command"), str):
            b = r.choice(by_rule[r.choice(rules)])
            if b["t"].lower() in ("bash", "powershell") and isinstance(b["i"], dict) and isinstance(b["i"].get("command"), str):
                inp["command"] = inp["command"] + r.choice(gf.SEPS) + b["i"]["command"]
        if isinstance(inp, dict) and r.random() < 0.6:
            keys = [k for k, v in inp.items() if isinstance(v, str) and v]
            if keys:
                k = r.choice(keys)
                inp[k] = mut_text(r, inp[k])
        cx, st = pick_mode(r, a["t"])
        if r.random() < 0.4:
            cx = {**a["cx"], "profile": cx["profile"], "allow_security_changes": cx["allow_security_changes"]}
        if a["st"] and cx["profile"] == "relaxed" and r.random() < 0.5:
            st = a["st"]
        yield {"t": a["t"], "i": inp, "cx": cx, "f": a["f"], "st": st}


gf.FAMILIES.update({
    "corpus_mut": (fam_corpus_mut, 60000), "corpus_wrap": (fam_corpus_wrap, 30000), "repr": (fam_repr, 15000), "realroot": (fam_realroot, 3000),
    "answers": (fam_answers, 5000), "rules": (fam_rules, 50000),
})
