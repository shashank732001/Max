"""Generate tests/gate/corpus/json.jsonl: the gate's JSON parser/serialiser against CPython's json module.

Row: {"fn": "json_roundtrip", "a": [text], "e": json.dumps(json.loads(text)) | "ERR"}   (loads raising anything -> "ERR")
Texts are valid and invalid JSON built from a seeded grammar plus hand-written edge cases (surrogates, NaN, big ints, duplicate
keys, escapes, whitespace, depth).  Run with the Python Max venv:  max\\.venv\\Scripts\\python.exe -B tools\\gate_gen_json.py
"""
from __future__ import annotations
$g

import json
import random

from gate_common import CORPUS, write_jsonl

EDGE = [
    '{"a":"\\ud800"}', '{"a":"\\udc00"}', '"\\ud83d\\ude00"', '"\\ud83d"', '"\\ud83dx"', '"\\ude00\\ud83d"', '"\\ud83d\\ud83d\\ude00"', '"\\uD83D\\uDE00"', '"\\u0000"',
    '"\\u00e9"', '"é"', '"\U0001f600"', '"\\/"', '"\\b\\f\\n\\r\\t"', '"\\x"', '"\\u12"', '"\\u12g4"', '"\\"', '"abc', 'abc"', '"a\nb"', '"a\tb"', '"\x7f"',
    "NaN", "Infinity", "-Infinity", "[NaN, Infinity, -Infinity]", "nan", "inf", "+1", "-", "--1", "01", "-01", "0", "-0", "-0.0", "0.0", "1.", ".5", "1e5", "1E5", "1e+5", "1e-5",
    "1e", "1e+", "1.5e300", "1e400", "-1e400", "123456789012345678901234567890", "-123456789012345678901234567890", "9223372036854775807", "9223372036854775808",
    "-9223372036854775808", "-9223372036854775809", "18446744073709551615", "18446744073709551616", "0.1", "0.30000000000000004", "100.0", "1e22", "1e16", "1e15",
    "123456789012345680000", "5e-324", "2.2250738585072014e-308", "1.7976931348623157e308", "true", "false", "null", "True", "None", "tru", "nulll", "[]", "{}", "[ ]", "{ }",
    "[1,]", "[,1]", "{,}", '{"a":1,}', '{"a"}', '{"a":}', '{a:1}', "{'a':1}", '{"a":1 "b":2}', '{"a":1,"a":2}', '{"a":1,"b":2,"a":3}', '{"":1}', '{"a":{"a":{"a":1}}}',
    " [1] ", "\t[1]\n", " [1]", "﻿[1]", "[1] x", "[1][2]", "", " ", "\n", '"\\u0041"', '"\\u00411"', '["a","b"', '{"a":[1,2,{"b":null}]}', '[[[[[[[[[[1]]]]]]]]]]',
    "[1e5,1E-5,-0,-0.0,0.5,123456789.123456789]", '{"k\\u00e9y":"v"}', '{"k\\ud800":1}', '["\\ud800\\ud800"]', '["\\udbff\\udfff"]', '["\\udbff\\udfff\\udfff"]',
    "[1, 2\n, 3]", '{"a" : 1 , "b" : [ ] }', '{"a":1}}', "[[]", "]", "}", '"\\ud800\\u0041"', '"a\\u0000b"', "1 2", "[1 2]", "0x10", "1_000", "١٢٣", '"\\U0001f600"',
]


def gen_text(r: random.Random, depth: int = 0) -> str:
    x = r.random()
    if depth > 4 or x < 0.30:
        return r.choice(["null", "true", "false", str(r.randrange(-10 ** 6, 10 ** 6)), str(r.random() * r.choice([1, 1e10, 1e-10, 1e30])), str(r.randrange(10 ** 18, 10 ** 30)),
                         json.dumps("".join(chr(r.choice([65, 97, 0xe9, 0x3b1, 0x1f600, 0x7f, 0x2028, 0xd7ff, 0xe000])) for _ in range(r.randrange(0, 6)))),
                         json.dumps("".join(r.choice(["\\", '"', "/", "\n", "\t", "\x00", "\x1f", " "]) for _ in range(r.randrange(0, 5)))),
                         '"\\ud800"', '"\\udc00x"', '"\\ud83d\\ude00"', "-0", "0", "1e5", "NaN"])
    if x < 0.65:
        return "[" + ",".join(gen_text(r, depth + 1) for _ in range(r.randrange(0, 4))) + "]"
    keys = [r.choice(["a", "b", "command", "xé", "a", "k"]) for _ in range(r.randrange(0, 4))]
    return "{" + ",".join(json.dumps(k) + ":" + gen_text(r, depth + 1) for k in keys) + "}"


def mutate(r: random.Random, s: str) -> str:
    if not s:
        return s
    i = r.randrange(len(s))
    x = r.random()
    if x < 0.3:
        return s[:i] + s[i + 1:]
    if x < 0.6:
        return s[:i] + r.choice(['"', "\\", ",", ":", "]", "}", "[", "{", " ", "\n", "\x00", "\ud800", "é", "e", ".", "-", "+", "0"]) + s[i:]
    if x < 0.8:
        return s[:i]
    return s + r.choice(["", " ", "\n", ",", "x", "0"])


def expect(text: str):
    try:
        return json.dumps(json.loads(text))
    except Exception:  # noqa: BLE001 - any failure of loads is "ERR"
        return "ERR"


def main(seed: int = 1, n: int = 6000) -> None:
    r = random.Random(seed)
    texts = list(EDGE)
    for d in (10, 100, 500, 900):
        texts.append("[" * d + "1" + "]" * d)
        texts.append('{"a":' * d + "1" + "}" * d)
    for _ in range(n):
        t = gen_text(r)
        if r.random() < 0.35:
            t = mutate(r, t)
        texts.append(t)
    rows = []
    for t in texts:
        try:
            t.encode("utf-8")
        except UnicodeEncodeError:
            continue  # lone surrogate in the text itself cannot be written as UTF-8; escapes are covered above
        rows.append({"fn": "json_roundtrip", "a": [t], "e": expect(t)})
    k = write_jsonl(CORPUS / "json.jsonl", rows)
    errs = sum(1 for x in rows if x["e"] == "ERR")
    print(f"json.jsonl: {k} rows ({errs} expected errors)")


if __name__ == "__main__":
    main()
