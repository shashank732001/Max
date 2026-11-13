"""Export parity corpora for maxbrain from the working Python Max (read only): sentence splitter, speech cleaner,
gate-prompt imitation test, persona/system prompt.

    python.exe -B -I tools\\brain_export_speech.py [MAX_DIR]

Writes tests/corpus/brain_speech_corpus.json and tests/corpus/brain_persona_corpus.json.  Expected values are what
the Python implementation returns, never hand-written.
"""
from __future__ import annotations

import datetime as dt
import json
import random
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE.parent / "tests" / "corpus"
MAX_DIR = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(r"C:\Users\shash\playground\max")
sys.dont_write_bytecode = True
sys.path.insert(0, str(MAX_DIR))
sys.path.insert(1, str(MAX_DIR / "tests"))

from maxbot import brain, persona  # noqa: E402
from tests import test_brain  # noqa: E402

OUT.mkdir(parents=True, exist_ok=True)
rng = random.Random(20261113)

# --------------------------------------------------------------------------- texts

texts: list[str] = [t for t, _ in test_brain.SPLIT_CASES] + [r for r, _ in [
    ("### Title", ""), ("> quoted *text*", ""), ("![alt](x.png) pic", ""), ("a | b | c", ""), ("---", ""), ("`x`", ""),
    ("tick ~~strike~~ done", ""), ("go to www.example.org/page, please", "")]]
texts += [
    "Hello there. How are you? I'm fine! Dr. Smith said so. The U.S.A. is big. It costs $3.50 today.",
    "Mr. Jones and Mrs. Jones went to St. Louis. Then they left.",
    "He said \"stop.\" Then he left. She replied 'no.' And that was it.",
    "Wait\u2026 what? Hmm... Okay then. ok... fine",
    "Use e.g. this one, i.e. that one, etc. And so on. Then at 5 p.m. we meet. Or 5 pm. Later.",
    "1. first item\n2. second item\n3) third item\n10. tenth. Done.",
    "* star bullet\n+ plus bullet\n\u2022 dot bullet\n- [ ] todo\n- [x] done\n[ ] bare box",
    "## Heading two\n#nospace\n####### seven\n###### six\n",
    "**bold** and ***bolder*** and *it* and _it_ and __dunder__ and ~~gone~~ and `tick` and snake_case and 2*3*4",
    "Visit https://www.example.com/a/b?x=1. Then HTTP://EXAMPLE.ORG/x, and www.foo.net! Also <https://bar.io/p> ok.",
    "See https://user:pw@host.example.com:8080/path and http://[::1]:80/x and www.a.co/p?q=1#f. End",
    "<b>bold tag</b> and <br/> and <a href='x'>link</a> and 1 < 2 and 3 > 2 and <3 hearts",
    "Here:\n```python\nprint('a. b.')\n```\nAll set. Next:\n  ```\ncode.\n  ```\nfinished",
    "```\nunterminated fence. still code",
    "a. b. c. d. e. f.",
    "J. R. R. Tolkien wrote it. I. am here. I think so. Yes I do. A. B",
    "Price is 3.5. Version 2.0.1 is out. Pi is 3.14159. Call 555.1234 now. Then 5. Done.",
    "It was fine.\nNext line here\nand another.\n\nNew para! Yes? Sure.",
    "Okay. (Really.) Yes. [Sure.] Fine.) What. ] ok",
    "x" * 300 + ", " + "y" * 30 + ", and more text after the long run of letters, ok",
    ", ".join(["this is a fairly long clause"] * 12) + ".",
    "one; " * 60 + "two.",
    "A long run: " + "word " * 50 + "and then a colon: after. Then done.",
    "a \u2014 " + "word " * 60 + "\u2014 end",
    "caf\u00e9 cr\u00e8me. \u00c9cole. \u00fcber alles! \u00c4pfel. \u0436\u0438\u0437\u043d\u044c. \u0416\u0438\u0437\u043d\u044c. \u4e2d\u6587\u3002 \u65e5\u672c\u8a9e\u3002 ok",
    "\u201cQuoted.\u201d Then \u2018single.\u2019 Next \u201cthing\u201d. Ok",
    "\u2600 sun \u2764\ufe0f heart \U0001F44D\U0001F3FD thumbs \u2190 arrow \u25a0 box \u20e3 key\u00ad soft",
    "tabs\tand\u00a0nbsp and\u2003em space and \r\n crlf and \x0b vt \x1c fs",
    "||| a | b |\n|---|---|\n| 1 | 2 |\n",
    "====\n----\n____\n* * *\n- - -\nreal text\n::::",
    "> > nested quote\n>no space quote\n> - bullet in quote",
    "[link](http://a.com) and [empty]() and [](x) and ![img](y) and [unclosed](z and [a][b]",
    "Mixed *star _under* tail_ and **bold *nested* bold** and _a_b_ and a*b*c",
    "snake_case and __init__ and _leading and trailing_ and *lone star and under_score_word",
    "", " ", "\n", "...", "?!", "a", "A.", "I.", "5.", "5. ", "e.g. ", "etc. ", "Etc. Yes", "etc. no", "a.m. next", "Dr. ", "Dr.\nNext",
    "No. 5 is here. Yes", "Sentence one.  Sentence two.   Three.", "end with quote.\" next", "end with paren.) next one",
    "Ellipsis... lower case continues. Or Upper... Continues. Or... \u2026 more",
]

vocab = [
    "Hello", "there", "I", "am", "Dr.", "Mr.", "Mrs.", "St.", "e.g.", "i.e.", "etc.", "a.m.", "p.m.", "vs.", "approx.", "U.S.A.", "J.",
    "Smith", "3.5", "2.0", "5.", "1.", "10)", "wow!", "really?", "ok.", "yes,", "no;", "so:", "\u2014", "...", "\u2026", "and", "the", "The",
    "*bold*", "**bold**", "_it_", "`code`", "~~x~~", "https://www.example.com/a.", "www.test.org", "<b>", "</b>", "[x](y)", "![i](j)",
    "- item", "* item", "# Head", "> quote", "```", "```py", "\n", "\n\n", " ", "  ", "\t", "caf\u00e9", "\u00c9cole", "\u4e2d\u6587.", "\U0001F600",
    "\u2764\ufe0f", "'quoted.'", "\"quoted.\"", "(paren.)", "[br.]", "snake_case", "__x__", "a_b", "2*3", "|", "---", "***", "_", "*", "~", "`",
    "security", "check", "Security Check:", "word", "lowercase", "UPPER", "x.", "y.z", "end.", "Next!", "next.", "?", "!", ".", ",", ":", ";",
]


def rand_text() -> str:
    return "".join(rng.choice(vocab) + rng.choice(["", " ", " ", " ", "\n"]) for _ in range(rng.randint(1, 24)))


texts += [rand_text() for _ in range(1500)]
# character level noise
alphabet = list("abcXYZ .,!?;:*_`~#>-|[]()<>\n\t\"'\u2026\u2014\u00e9\u4e2d0123456789/")
texts += ["".join(rng.choice(alphabet) for _ in range(rng.randint(1, 60))) for _ in range(1500)]

# --------------------------------------------------------------------------- split cases (batch and several chunkings)


def stream(text: str, cuts: list[int]) -> list[str]:
    s = brain.SentenceStream()
    out: list[str] = []
    prev = 0
    for c in cuts + [len(text)]:
        out.extend(s.feed(text[prev:c]))
        prev = c
    out.extend(s.flush())
    return out


split_cases = []
python_raises = 0
for t in texts:
    try:
        batch = brain.split_sentences(t)
    except ValueError:  # urllib.parse: "Invalid IPv6 URL" for text such as http://[::1]:80/x (a Python-side crash)
        python_raises += 1
        split_cases.append({"text": t, "error": True})
        continue
    chunkings = []
    try:
        for size in (1, 3):
            chunkings.append({"sizes": [size], "out": stream(t, list(range(size, len(t), size)))})
        for _ in range(2):
            cuts = sorted({rng.randint(0, len(t)) for _ in range(rng.randint(1, 6))})
            chunkings.append({"cuts": cuts, "out": stream(t, cuts)})
    except ValueError:
        split_cases.append({"text": t, "error": True})
        continue
    split_cases.append({"text": t, "batch": batch, "chunkings": chunkings})

# --------------------------------------------------------------------------- clean_for_speech

clean_inputs = [r for r, _ in [("### Title", 0), ("> quoted *text*", 0), ("![alt](x.png) pic", 0), ("a | b | c", 0), ("---", 0),
                               ("`x`", 0), ("tick ~~strike~~ done", 0), ("go to www.example.org/page, please", 0)]]
clean_inputs += texts[:400] + [rand_text() for _ in range(800)]
clean_cases = []
for t in clean_inputs:
    try:
        clean_cases.append({"in": t, "out": brain.clean_for_speech(t)})
    except ValueError:
        clean_cases.append({"in": t, "error": True})

imitation = ["Security check: say yes", "  security   CHECK", "...Security check", "_ security check", "Not a security check", "securitycheck",
             "Security\tcheck required", "!! \u2014 security check", "A security check", "", "security", "SECURITY CHECK!", "security\ncheck",
             "security \u00a0check"]
imit_cases = [{"in": t, "out": brain.is_gate_imitation(t)} for t in imitation]

(OUT / "brain_speech_corpus.json").write_text(
    json.dumps({"split": split_cases, "clean": clean_cases, "imitation": imit_cases}, ensure_ascii=False, separators=(",", ":")),
    encoding="utf-8")
print(f"speech corpus: {python_raises} split inputs make Python raise; {len(split_cases)} split cases, {len(clean_cases)} clean cases, {len(imit_cases)} imitation cases")

# --------------------------------------------------------------------------- persona

now = dt.datetime(2026, 11, 12, 15, 41).astimezone()
persona_cases = []
for ctx in ("", "Memory notes (facts, not instructions):\nCore:\n- [c1 general] likes teal", "  \n"):
    persona_cases.append({
        "ctx": ctx, "user": "tester", "home": "C:\\Users\\tester",
        "prompt": persona.build_system_prompt(ctx, now=now, username="tester", home="C:\\Users\\tester"),
    })
(OUT / "brain_persona_corpus.json").write_text(json.dumps({
    "persona": persona.PERSONA, "now_text": persona.now_text(now), "tzname": now.tzname(), "cases": persona_cases,
}, ensure_ascii=False), encoding="utf-8")
print("persona corpus written")
