"""Generate parity corpora for the Python library behaviours riskgate.py depends on (tests/gate/corpus/lib.jsonl).

difflib.SequenceMatcher.ratio, fnmatch.fnmatchcase, ntpath, ipaddress, urllib.parse.urlsplit/unquote, unicodedata NFKC,
str.lower/casefold/isprintable/isspace/split, re \\w \\d \\s and re.I classes, json.dumps(sort_keys) for the audit hash.
Row: {"fn": name, "a": [args], "e": expected}.  Expected values come from CPython itself (the venv of the Python Max).
"""
from __future__ import annotations

import difflib
import fnmatch
import ipaddress
import itertools
import json
import ntpath
import random
import re
import sys
import unicodedata
from collections import Counter
from urllib.parse import unquote, urlsplit

from gate_common import CORPUS, write_jsonl
import gate_gen_helpers as gh  # only for its sample strings (no side effects at import)

R = random.Random(7)
rows: list[dict] = []
counts: Counter = Counter()


def add(fn, args, exp):
    rows.append({"fn": fn, "a": args, "e": exp})
    counts[fn] += 1


def tryx(call):
    try:
        return call()
    except Exception as exc:  # noqa: BLE001
        return {"exc": type(exc).__name__}


def safe_str(s: str) -> bool:
    return all(not (0xD800 <= ord(c) <= 0xDFFF) for c in s)


def main() -> None:
    import maxbot.riskgate as rg
    words = list(rg.WORDS)
    # ---------------- difflib
    pairs = []
    for a, b in itertools.combinations(words, 2):
        pairs.append((a, b))
    texts = ["", "a", "ab", "abc", "abcabc", "aaaa", "aaaab", "yes", "yes please", "no way", "hold on", "falcon maple", "falkon mapel", "x" * 50 + "y",
             "the quick brown fox", "the quick brown fax", "security check i'm about to delete files yes or no", "i'm about to delete files yes or no",
             "please say falcon maple", "to confirm say falcon maple", "this can't be undone", "caf\u00e9", "ab" * 30, "ba" * 30, "abcde" * 10,
             "a b a b a b", "  ", " a", "a ", "\u4e2d\u6587", "aXbXcXd", "XaXbXcXd", "autojunk" * 40, "a" * 199 + "b", "b" + "a" * 199, "ab" * 120, "ba" * 120,
             "abcdefghij" * 25, "jihgfedcba" * 25, "the " * 60]
    for a, b in itertools.product(texts, texts):
        pairs.append((a, b))
    for _ in range(4000):
        a = "".join(R.choice("abcde ") for _ in range(R.randint(0, 60)))
        b = "".join(R.choice("abcde ") for _ in range(R.randint(0, 60)))
        pairs.append((a, b))
    for _ in range(600):  # >200 chars: the autojunk heuristic is active
        a = "".join(R.choice("abcdefgh ") for _ in range(R.randint(190, 400)))
        b = "".join(R.choice("abcdefgh ") for _ in range(R.randint(190, 400)))
        pairs.append((a, b))
    for a, b in pairs:
        add("difflib_ratio", [a, b], difflib.SequenceMatcher(None, a, b).ratio())

    # ---------------- fnmatch
    pats = ["*", "?", "a*", "*a", "a?c", "[abc]", "[!abc]", "[a-c]x", "[]]", "[!]]", "[", "a[", "[a", "*.*", "*\\*", "a\\b", "c:\\x\\*", "C:\\X\\*", "?.txt",
            "**", "a**b", "*[0-9]", "[a-]", "[-a]", "[z-a]", "x[!a-c]y", "\u00e9*", "[\u00e0-\u00ff]", "a.b", "a+b", "(a)", "a|b", "{a,b}", "^a$", "*?*", "***"]
    names = ["", "a", "abc", "a.b", "a\\b", "c:\\x\\y", "C:\\X\\Y", "x", "xy", "xay", "xdy", "5", "a5", "]", "[", "a[", "x.txt", "caf\u00e9", "\u00e9a", "\u00e9",
             "a+b", "(a)", "a|b", "{a,b}", "^a$", "ab\ncd", "a\nb", "-", "a-", "\\"]
    for p, n in itertools.product(pats, names):
        add("fnmatchcase", [n, p], fnmatch.fnmatchcase(n, p))
    for p in rg._wild_reps(rg._roots(gh.mk_ctx(gh.BASE_CTX))):
        for pat in (r"c:\users\u\playground\max\d*\v*", r"c:\x\*", "*vault*", r"*\id_*", r"c:\users\u\.ssh\*", r"c:\**"):
            add("fnmatchcase", [p, pat], fnmatch.fnmatchcase(p, pat))

    # ---------------- ntpath
    paths = list(dict.fromkeys(gh.EXTRA_PATHS + [x.replace("/", "\\") for x in gh.EXTRA_PATHS] + [
        "a/b/../c", "a\\b\\..\\..\\..\\c", "C:\\a\\..\\..", "C:a\\b", "C:..\\x", "\\\\s\\h\\..\\..\\x", "\\\\s\\h", "\\\\s", "\\\\s\\\\h", "\\\\?\\C:\\x\\..",
        "\\\\.\\C:\\x", "//?/C:/x", "c:/x\\y", "x:", "x:\\", "\\\\", "\\\\\\", "...", "a...", ". .", "a\\.\\.\\b", "a\\", "a\\\\", "\\a", "\u00e9\u00e8:\\x"]))
    for p in paths:
        if not safe_str(p):
            continue
        add("ntpath_normpath", [p], tryx(lambda p=p: ntpath.normpath(p)))
        add("ntpath_splitdrive", [p], tryx(lambda p=p: list(ntpath.splitdrive(p))))
        add("ntpath_dirname", [p], tryx(lambda p=p: ntpath.dirname(p)))
        for base in ("C:\\Users\\u", "D:\\x", "\\\\s\\h\\r", "c:", "C:\\"):
            add("ntpath_join", [base, p], tryx(lambda p=p, base=base: ntpath.join(base, p)))

    # ---------------- ipaddress
    hosts = ["127.0.0.1", "127.255.255.255", "10.0.0.1", "172.15.0.1", "172.16.0.1", "172.31.255.255", "172.32.0.0", "192.168.1.1", "192.167.1.1",
             "169.254.1.1", "0.0.0.0", "0.255.0.1", "1.0.0.0", "8.8.8.8", "::1", "::", "fc00::1", "fdff::1", "fe00::1", "fe80::1", "febf::1", "fec0::1",
             "2001:db8::1", "::ffff:127.0.0.1", "::ffff:7f00:1", "::127.0.0.1", "1.2.3", "1.2.3.4.5", "256.1.1.1", "01.2.3.4", "1.2.3.04", "0x7f.0.0.1",
             "2130706433", "0x7f000001", "127.1", "", "a", "1e3", "-1", "+1", "1_0", "١٢٣", "::1%eth0", "fe80::1%1", "[::1]", " 1.2.3.4", "1.2.3.4 ",
             "1.2.3.4\n", "0000:0000:0000:0000:0000:0000:0000:0001", "::ffff:0.0.0.1", "1::", "1:2:3:4:5:6:7:8", "1:2:3:4:5:6:7:8:9", "::g", "12345::"]
    nets = [ipaddress.ip_network(n) for n in ("127.0.0.0/8", "10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "169.254.0.0/16", "0.0.0.0/8", "::1/128",
                                              "fc00::/7", "fe80::/10")]
    for h in hosts:
        def call(h=h):
            a = ipaddress.ip_address(h)
            return [a.version, any(a in n for n in nets if a.version == n.version)]
        add("ipaddress_private", [h], tryx(call))

    # ---------------- urllib.parse
    urls = list(dict.fromkeys(gh.pools()[2] if False else []))
    urls += ["http://a.b/c?d#e", "HTTP://User:Pw@Host.COM:80/p;x?q=1#f", "//h/p", "h:80", "mailto:a@b", "file:///C:/x", "file://srv/x", "http://[::1]:80/x",
             "http://[::1/x", "http://::1]/x", "http://[fe80::1%25eth0]/", "http://a@b@c/", "http://a:b@/x", "http://:80/", "http://h:80:81/", "http://h:port/",
             "http://h:99999/", "http://h:-1/", "http://H\u2100.com/", "http://a.com\\b", "http://a b/", "  http://x.com  ", "\thttp://x.com", "http://x.com\n/a",
             "ht\ttp://x.com", "http://x.com/\r\nfoo", "javascript:alert(1)", "a:b:c", "1a://x", "a+b.c-d://x", "://x", "http:", "http:/", "http:///x", "x?y", "x#y",
             "http://x.com?y#z?w", "http://[v1.fe80::a+en1]/", "http://[]/", "http://[a]/", "http://x.com:/", "HTTPS://EXAMPLE.COM/A%20B", "http://\u00fcnicode.de/",
             "http://x\ufe55.com/", "http://x\u2100.com/", "http://x@\uff03.com/", "http://x\uff0f.com/", "http://[::1]\uff0f/"]
    for u in urls:
        if not safe_str(u):
            continue

        def call(u=u):
            p = urlsplit(u)
            try:
                host = p.hostname
            except ValueError as e:
                host = {"exc": "ValueError"}
            return [p.scheme, p.netloc, p.path, p.query, p.fragment, host]
        add("urlsplit", [u], tryx(call))
    unq = ["", "abc", "%41", "%41%42", "%e4%b8%ad", "%E4%B8%AD%E6%96%87", "%", "%4", "%zz", "%c3%a9", "%ff", "%c3", "a%20b", "%00", "%2f%5c", "a+b", "%F0%9F%98%80",
           "%c3%28", "C:%5CUsers%5Cu", "%25%34%31", "\u00e9%41"]
    for s in unq:
        add("unquote", [s], unquote(s))

    # ---------------- unicode
    sample_strings = ["", "abc", "ABC", "Stra\u00dfe", "\u0130stanbul", "\u03a3\u03c3\u03c2", "\u212a", "\u1e9e", "\ufb01", "\u00c5ngstr\u00f6m", "\u2126", "\u01c5",
                      "\u0345", "\u1f88", "\u0131", "I\u0307", "\ua64a", "\u13a0", "\u10d0\u1c90", "C:\\\u00c4\u00d6\u00dc", "\u03a3", "\u0399\u0308\u0301", "\U00010400",
                      "\U0001e900", "a\u200bb", "x\u00a0y", "\ufb03", "\uff21\uff22", "\u2160\u2161", "\u00b2\u00b3", "\u2460", "\u0663", "\u1e0b\u0323", "\u1e0d\u0307"]
    for s in sample_strings:
        for kind in ("lower", "casefold", "upper"):
            add("str_" + kind, [s], getattr(s, kind)())
        add("nfkc", [s], unicodedata.normalize("NFKC", s))
        add("split", [s], s.split())
        add("strip", [s], s.strip())
        add("isprintable", [s], s.isprintable())
    # every code point: casefold/lower, printable/space/word/digit classes in chunks
    cps = [c for c in range(0x110000) if not 0xD800 <= c <= 0xDFFF]

    def ranges(pred):
        out, start, prev = [], None, None
        for c in cps:
            if pred(chr(c)):
                if start is None:
                    start = c
                elif c != prev + 1:
                    out.append([start, prev])
                    start = c
                prev = c
            elif start is not None:
                out.append([start, prev])
                start = None
        if start is not None:
            out.append([start, prev])
        return out
    add("cp_isprintable", [], ranges(lambda ch: ch.isprintable()))
    add("cp_isspace", [], ranges(lambda ch: ch.isspace()))
    add("cp_re_w", [], ranges(lambda ch: bool(re.fullmatch(r"\w", ch))))
    add("cp_re_d", [], ranges(lambda ch: bool(re.fullmatch(r"\d", ch))))
    add("cp_re_s", [], ranges(lambda ch: bool(re.fullmatch(r"\s", ch))))
    add("cp_lower_diff", [], [[c, chr(c).lower()] for c in cps if chr(c).lower() != chr(c)])
    add("cp_casefold_diff", [], [[c, chr(c).casefold()] for c in cps if chr(c).casefold() != chr(c)])
    add("cp_nfkc_diff", [], [[c, unicodedata.normalize("NFKC", chr(c))] for c in cps if unicodedata.normalize("NFKC", chr(c)) != chr(c)])
    # combining-mark composition (NFKC with sequences)
    for base, mark in itertools.product("aeiouAEIOUnNcC\u1100\u1161", "\u0300\u0301\u0302\u0303\u0308\u0323\u0327\u0345\u11a8\u3099"):
        s = base + mark
        add("nfkc", [s], unicodedata.normalize("NFKC", s))
        s2 = base + "\u0323" + mark
        add("nfkc", [s2], unicodedata.normalize("NFKC", s2))
    for s in ["\uac00", "\u1100\u1161\u11a8", "\ud55c\uae00", "\u1112\u1161\u11ab", "\uac01\u11a8", "\u3131\u314f"]:
        add("nfkc", [s], unicodedata.normalize("NFKC", s))
    # re.I equivalences for a set of letters (does the single-char pattern match each probe?)
    probes = "kKsSiIlL\u212a\u017f\u0130\u0131\u00df\u1e9e\u03c3\u03c2\u03a3\u00b5\u03bc\u039c\u01c4\u01c5\u01c6\u0345\u03b9\u0399\u1fbe\u0390\u1fd3"
    for p in probes:
        add("re_i_match", [p, probes], "".join("1" if re.fullmatch(re.escape(p), q, re.I) else "0" for q in probes))

    # ---------------- json.dumps(sort_keys, default=str) as used by _canonical / _hash_text
    objs = [{}, [], "", "a", "caf\u00e9", "\u4e2d\U0001f600", 1, -0, 1.5, 1e22, 1e-7, 0.1, 123456789.123456789, True, None, [1, [2, [3]]], {"b": 1, "a": {"d": 1, "c": 2}},
            {"k": "\"quoted\" \\ back\n\t\r\x01\x7f"}, {"z": 1.0, "a": 2.5e300}, {"1": 1, "10": 2, "2": 3}, {"\u00e9": 1, "e": 2, "z": 3}, 10**20, -5, [None, True, False], {"u": "\u2028\u2029"}]
    for o in objs:
        add("json_dumps_sorted", [o], json.dumps(o, sort_keys=True))

    n = write_jsonl(CORPUS / "lib.jsonl", rows)
    (CORPUS / "lib.counts.json").write_text(json.dumps({"rows": n, "by_function": dict(sorted(counts.items()))}, indent=1), encoding="ascii")
    print(f"lib.jsonl: {n} rows")
    for k, v in sorted(counts.items()):
        print(f"  {k}: {v}")


if __name__ == "__main__":
    sys.exit(main())
