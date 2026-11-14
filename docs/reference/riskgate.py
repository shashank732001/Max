"""Risk gate for Max: classifies every tool call as ALLOW / CONFIRM / REPEAT / DENY and runs the spoken protocol.

Implements docs/SECURITY_DESIGN.md Part B.  ``assess`` is pure and deterministic (path/shell/URL rules);
``RiskGate.authorize`` adds fact gathering, the confirmation dialogue, grants and the audit record.  The gate
fails closed: any exception, timeout or unclear answer means "no".  brain.py calls ``RiskGate.authorize``
for every tool call; app.py constructs ``RiskGate(say, listen, audit)``.
"""

from __future__ import annotations

import asyncio
import base64
import dataclasses
import difflib
import enum
import fnmatch
import functools
import hashlib
import inspect
import ipaddress
import itertools
import json
import logging
import ntpath
import os
import re
import secrets
import time
import unicodedata
from collections.abc import Callable, Mapping
from dataclasses import dataclass, field
from datetime import datetime
from typing import Any, NamedTuple
from urllib.parse import unquote, urlsplit

from .vault import scrub

log = logging.getLogger(__name__)

__all__ = [
    "Decision", "Verdict", "PolicyContext", "RiskGate", "assess", "configure", "make_context", "norm_path",
    "extract_paths", "speak_path", "WORDS", "MSG_DENY", "MSG_DECLINED", "MSG_TIMEOUT", "MSG_ERROR",
    "Fg", "RelaxState", "taint_source", "profile_from_config",
]

# --------------------------------------------------------------------------- public types

ALLOW, CONFIRM, REPEAT, DENY = 0, 1, 2, 3


class Decision(enum.Enum):
    ALLOW = 0
    CONFIRM = 1
    REPEAT = 2
    DENY = 3


_TIER_TO_DECISION = {d.value: d for d in Decision}


@dataclass(frozen=True)
class Verdict:
    decision: Decision
    reason: str
    spoken_summary: str
    challenge: str | None = None
    rules: tuple[str, ...] = ()


@dataclass(frozen=True)
class PolicyContext:
    home: str
    max_root: str
    cwd: str
    python_base: str
    env: Mapping[str, str] = field(default_factory=dict)
    extra_confirm_tools: tuple[str, ...] = ()  # config may only tighten (gate.extra_confirm_tools)
    profile: str = "strict"  # "strict" (default, original behaviour) | "relaxed" (docs/SECURITY_POLICY_V2.md)
    allow_security_changes: bool = False  # relaxed only: SECURITY-class changes are CONFIRM unless this is true


_ENV_KEYS = ("USERPROFILE", "APPDATA", "LOCALAPPDATA", "TEMP", "TMP", "PROGRAMDATA", "PROGRAMFILES",
             "PROGRAMFILES(X86)", "WINDIR", "SYSTEMROOT", "SYSTEMDRIVE", "HOMEDRIVE", "HOMEPATH", "ONEDRIVE", "PUBLIC")
_MODULE_CTX: PolicyContext | None = None


def profile_from_config(value: Any, *, missing: bool = False) -> str:
    """Policy v2 section 1: a missing ``[gate] profile`` key means "relaxed"; any other unknown value means "strict"."""
    if missing:
        return "relaxed"
    if isinstance(value, str) and value.strip().lower() in ("relaxed", "strict"):
        return value.strip().lower()
    log.warning("unknown gate.profile value; using the strict profile")
    return "strict"


def make_context(*, max_root: str | None = None, cwd: str | None = None,
                 env: Mapping[str, str] | None = None, extra_confirm_tools: tuple[str, ...] = (),
                 profile: str | None = None, allow_security_changes: bool = False) -> PolicyContext:
    """Build a PolicyContext from the live environment (the only impure helper; call once at start-up).

    ``profile`` None or any value other than "relaxed" means "strict" (the app resolves a missing config key with
    ``profile_from_config`` before calling this).
    """
    import sys  # noqa: PLC0415

    source = env if env is not None else os.environ
    kept = {k: v for k in _ENV_KEYS if (v := source.get(k))}
    home = kept.get("USERPROFILE") or os.path.expanduser("~")
    root = max_root or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    prof = "relaxed" if profile == "relaxed" else "strict"
    if profile not in (None, "relaxed", "strict"):
        log.warning("unknown gate.profile value; using the strict profile")
    return PolicyContext(home=home, max_root=root, cwd=cwd or home, python_base=sys.base_prefix, env=kept,
                         extra_confirm_tools=tuple(extra_confirm_tools), profile=prof,
                         allow_security_changes=bool(allow_security_changes) is True)


def configure(ctx: PolicyContext) -> None:
    """Set the module-wide policy context used when ``assess`` gets ``ctx=None`` (set once)."""
    global _MODULE_CTX  # noqa: PLW0603 - design-mandated module context
    if _MODULE_CTX is not None and _MODULE_CTX != ctx:
        raise RuntimeError("risk-gate policy context is already configured")
    _MODULE_CTX = ctx


MSG_DENY = ("This action is blocked by Max's security policy and cannot be performed even if the user asks. "
            "Do not attempt a workaround.")
MSG_DECLINED = ("The user declined this action. Do not retry it or an equivalent action unless the user asks again.")
MSG_TIMEOUT = "No confirmation was received; the action was not performed."
MSG_ERROR = "The security check failed, so the action was not performed."

WORDS = (
    "amber anchor wizard arrow badger bamboo banjo beacon biscuit canyon carbon castle cedar cobalt comet copper "
    "coral crystal dolphin trumpet falcon forest glacier granite harbor helmet island jasmine jungle kettle lantern "
    "lemon magnet maple marble meadow mirror nickel orbit otter panda pepper pickle planet raven puzzle rocket "
    "saddle salmon silver tiger timber tomato tunnel velvet violin walnut window zebra yogurt cactus hammer pillow "
    "igloo"
).split()
assert len(set(WORDS)) == len(WORDS) == 64  # ruling a: no two words fuzzy-match at the 0.75 threshold (see tests)


class Hit(NamedTuple):
    tier: int
    rule: str
    summary: str
    seg: int = -1  # index of the shell segment (step) that produced the hit, -1 when not segment-bound
    cls: str = ""  # path class that produced the hit ("" when not path-derived); used by the relaxed profile only
    mode: str = ""  # read | write | delete for path-derived hits
    path: str | None = None  # the normalised path behind a path-derived hit
    tag: str = ""  # "rm" marks hits from a plain delete command (disposable-delete rule)


# --------------------------------------------------------------------------- policy roots


@dataclass(frozen=True)
class _Roots:
    home: str
    max_root: str
    data: str
    tests: str
    models: str
    python_base: str
    appdata: str
    localappdata: str
    programdata: str
    windir: str
    pf: str
    pf86: str
    sysdrive: str
    temp: str


def _n(path: str) -> str:
    p = ntpath.normpath(path.replace("/", "\\")).casefold()
    return p if re.fullmatch(r"[a-z]:\\", p) else p.rstrip("\\") or p


def _under(p: str, root: str) -> bool:
    return p == root or p.startswith(root.rstrip("\\") + "\\")


def _roots(ctx: PolicyContext) -> _Roots:
    env = {k.upper(): v for k, v in ctx.env.items()}
    home = _n(ctx.home)
    drive = (env.get("SYSTEMDRIVE") or ntpath.splitdrive(ctx.home)[0] or "C:").casefold().rstrip("\\")
    root = _n(ctx.max_root)

    def pick(name: str, default: str) -> str:
        return _n(env.get(name) or default)

    local = pick("LOCALAPPDATA", home + r"\appdata\local")
    return _Roots(
        home=home, max_root=root, data=root + "\\data", tests=root + "\\tests", models=root + "\\models",
        python_base=_n(ctx.python_base), appdata=pick("APPDATA", home + r"\appdata\roaming"), localappdata=local,
        programdata=pick("PROGRAMDATA", drive + r"\programdata"), windir=pick("WINDIR", drive + r"\windows"),
        pf=pick("PROGRAMFILES", drive + r"\program files"), pf86=pick("PROGRAMFILES(X86)", drive + r"\program files (x86)"),
        sysdrive=drive, temp=pick("TEMP", local + r"\temp"),
    )


# --------------------------------------------------------------------------- path normalisation (B2)


class NormPath(NamedTuple):
    path: str | None
    flags: frozenset[str]
    cls: str | None = None  # "P-DEVICE" | "P-UNC" decided during normalisation
    wild: str | None = None  # full normalised path including wildcard components (ruling H1); ``path`` stops before them


_RESERVED = frozenset({"con", "prn", "aux", "nul", *(f"com{i}" for i in range(1, 10)), *(f"lpt{i}" for i in range(1, 10))})
_ENV_REF = re.compile(r"%([^%\\/\s]+)%|\$\{env:([^}]+)\}|\$env:([A-Za-z_]\w*(?:\(x86\))?)", re.I)
_VAR_REF = re.compile(r"\$(?:\{[^}]*\}|\(|[A-Za-z_?^$]\w*)")
_FILE_PREFIXES = ("microsoft.powershell.core\\filesystem::", "filesystem::")


def _expand(s: str, ctx: PolicyContext) -> tuple[str, set[str]]:
    flags: set[str] = set()
    env = {k.upper(): v for k, v in ctx.env.items()}

    def env_sub(m: re.Match[str]) -> str:
        name = (m.group(1) or m.group(2) or m.group(3) or "").upper()
        if name in env:
            return env[name]
        flags.add("UNRES")
        return m.group(0)

    s = _ENV_REF.sub(env_sub, s)
    s = re.sub(r"\$\{home\}|\$home(?![\w])", lambda m: ctx.home, s, flags=re.I)
    if re.match(r"^~(?:$|[\\/])", s):
        s = ctx.home + s[1:]
    if _VAR_REF.search(s):
        flags.add("INDIRECT")
    return s, flags


def _clean_components(path: str, keep_wild: bool = False) -> tuple[str, set[str]]:
    flags: set[str] = set()
    drive, rest = ntpath.splitdrive(path)
    out: list[str] = []
    for comp in rest.split("\\"):
        if comp in ("", "."):
            continue
        if comp == "..":
            out.append(comp)
            continue
        if ":" in comp:
            comp = comp.split(":", 1)[0]
            flags.add("ADS")
        comp = comp.rstrip(". ")
        if not comp:
            continue
        if re.search(r"~\d", comp):
            flags.add("SHORTNAME")
        if comp.split(".", 1)[0].casefold() in _RESERVED:
            flags.add("UNRES")
        if re.search(r"[*?\[]", comp):
            flags.add("WILDCARD")
            if not keep_wild:
                break
        out.append(comp)
    joined = ("\\" + "\\".join(out)) if out else "\\"
    return drive + joined, flags


def _norm_one(raw: str, ctx: PolicyContext, cwd: str) -> NormPath:
    s = raw.replace("\ue000", " ").strip()
    if len(s) >= 2 and s[0] == s[-1] and s[0] in "\"'":
        s = s[1:-1].strip()
    for prefix in _FILE_PREFIXES:
        if s.lower().startswith(prefix):
            s = s[len(prefix):]
            break
    if s.lower().startswith("file:///"):
        s = unquote(s[8:])
    elif s.lower().startswith("file://"):
        s = "\\\\" + unquote(s[7:])
    ads = re.search(r":{1,2}\$[A-Za-z_]+$", s)
    if ads:
        s = s[: ads.start()]
    s, flags = _expand(s, ctx)
    if ads:
        flags.add("ADS")
    if flags & {"UNRES", "INDIRECT"}:
        return NormPath(None, frozenset(flags))
    s = s.replace("/", "\\")
    for pattern in (r"^\\mnt\\([a-z])(?:\\|$)", r"^\\cygdrive\\([a-z])(?:\\|$)", r"^\\([a-z])(?:\\|$)"):
        m = re.match(pattern, s, re.I)
        if m:
            s = m.group(1) + ":\\" + s[m.end():]
            break
    cls: str | None = None
    low = s.lower()
    if low.startswith("\\\\?\\unc\\"):
        s = "\\\\" + s[8:]
    elif re.match(r"^(?:\\\\[?.]\\|\\\?\?\\)[a-z]:", low):
        s = s[4:]
    elif low.startswith(("\\\\.\\", "\\\\?\\", "\\??\\")):
        return NormPath(_n(s), frozenset(flags), "P-DEVICE")
    loop = re.match(r"^\\\\(?:localhost|127\.0\.0\.1|\[::1\]|::1)\\([a-z])\$(?:\\|$)", s, re.I)
    if loop:
        s = loop.group(1) + ":\\" + s[loop.end():]  # \\localhost\c$\x is C:\x
    if re.match(r"^\\\\[^\\]", s):
        cls = "P-UNC"
    elif re.match(r"^[a-z]:(?!\\)", s, re.I):
        flags.add("UNRES")
        s = s[:2] + "\\" + s[2:]
    elif s.startswith("\\"):
        s = ctx.env.get("SYSTEMDRIVE", ntpath.splitdrive(ctx.home)[0] or "C:") + s
    elif not re.match(r"^[a-z]:\\", s, re.I):
        s = ntpath.join(cwd, s)
    cleaned, more = _clean_components(s)
    flags |= more
    wild = _n(_clean_components(s, keep_wild=True)[0]) if "WILDCARD" in more else None
    return NormPath(_n(cleaned), frozenset(flags), cls, wild)


def norm_paths(raw: str, ctx: PolicyContext, cwds: list[str] | None = None) -> list[NormPath]:
    """All candidate normalisations of ``raw`` (one per cwd for relative paths; class = strictest later)."""
    candidates = cwds or [ctx.cwd]
    out: list[NormPath] = []
    for cwd in candidates:
        item = _norm_one(raw, ctx, cwd)
        if item not in out:
            out.append(item)
    return out


def norm_path(raw: str, ctx: PolicyContext, cwds: list[str] | None = None) -> NormPath:
    """Normalise ``raw`` against the first cwd candidate (see ``norm_paths`` for all candidates)."""
    return norm_paths(raw, ctx, cwds)[0]


# --------------------------------------------------------------------------- path classes (B3)


def _glob_body(g: str) -> str:
    out: list[str] = []
    i = 0
    while i < len(g):
        c = g[i]
        if g.startswith("**\\", i):
            out.append(r"(?:.*\\)?")
            i += 3
        elif g[i:] == "\\**":
            out.append(r"(?:\\.*)?")
            i += 3
        elif g.startswith("**", i):
            out.append(".*")
            i += 2
        elif c == "*":
            out.append(r"[^\\]*")
            i += 1
        elif c == "?":
            out.append(r"[^\\]")
            i += 1
        elif c == "{":
            j = g.index("}", i)
            out.append("(?:" + "|".join(_glob_body(a) for a in g[i + 1:j].split(",")) + ")")
            i = j + 1
        else:
            out.append(re.escape(c))
            i += 1
    return "".join(out)


@functools.lru_cache(maxsize=16)
def _cred_patterns(roots: _Roots) -> tuple[re.Pattern[str], ...]:
    h, a, la, w = roots.home, roots.appdata, roots.localappdata, roots.windir
    globs = [
        r"**\user data\**\login data*", r"**\user data\**\cookies*", r"**\user data\local state",
        r"**\user data\**\web data*", r"**\firefox\profiles\**\{logins.json,key4.db,key3.db,cookies.sqlite*}",
        h + r"\.claude\.credentials.json", h + r"\.ssh\id_*", h + r"\.ssh\*.{pem,key,ppk}", r"**\*.kdbx",
        h + r"\.aws\credentials", h + r"\.azure\**", h + r"\.config\gh\hosts.yml", h + r"\.git-credentials",
        h + r"\.docker\config.json", h + r"\{.netrc,_netrc,.npmrc,.pypirc}",
        h + r"\.kube\config", h + r"\.config\gcloud\**", h + r"\.gnupg\**", a + r"\github cli\hosts.yml",  # DESIGN-GAP: extra stores beyond the ruled list
        a + r"\microsoft\{credentials,protect}\**",
        la + r"\microsoft\{credentials,vault}\**", w + r"\system32\config\{sam,security,system}*", r"**\ntds.dit",
    ]
    return tuple(re.compile("^" + _glob_body(g) + "$") for g in globs)


_VAULT_SUFFIX = re.compile(r"\\(?:vault\.key|core\.mem|week\.mem|secrets\.mem|unlock\.fail)(?:[.-][^\\]*)?$")
_KEYFILE = re.compile(r"(?:^\.env.*|.*\.(?:pem|key|pfx|p12))$")
_SELF_SUFFIX = re.compile(r"(?:^|\\)maxbot\\.*\.py$")
_HOMETOP = ("desktop", "documents", "downloads", "pictures", "music", "videos", "appdata")
_SYS_UNDER = ("programdata", r"\$recycle.bin", r"\system volume information", r"\recovery", r"\boot", r"\efi")

_CLASS_TEXT = {
    "P-VAULT": "touch Max's encrypted memory files",
    "P-CRED": "access saved passwords or credentials",
    "P-SELF": "change Max's own program files or Python",
    "P-ROOTDEL": "delete a whole drive, system folder or your home folder",
    "P-PERSIST": "change a startup or shell startup file",
    "P-BROWSER": "use browser profile data",
    "P-SYS": "change files in a Windows or system folder",
    "P-HOMETOP": "delete one of your main folders",
    "P-UNC": "use a network share",
    "P-DEVICE": "access a raw disk device",
    "P-MAXDEV": "change Max's test or model files",
    "P-DRIVEROOT": "create something at the top of a drive",
}


def _classify_one(p: str, cls_flag: str | None, mode: str, r: _Roots, *, shell: bool,
                  exists: bool | None, edit: bool) -> tuple[int, str]:
    """Classify one normalised path for ``mode`` in read|write|delete|mkdir (B3, first match wins)."""
    write = mode != "read" and mode != "delete"
    delete = mode == "delete"
    if cls_flag == "P-DEVICE":
        return (CONFIRM if mode == "read" else REPEAT), "P-DEVICE"
    if _under(p, r.data) or _VAULT_SUFFIX.search(p):
        name = p.rsplit("\\", 1)[-1]
        if mode == "read" and ntpath.dirname(p) == r.data and name.startswith(("audit.log", "max.log")):
            return ALLOW, "P-AUDIT"
        return DENY, "P-VAULT"
    if any(rx.match(p) for rx in _cred_patterns(r)) and not (r".ssh\id_" in p and p.endswith(".pub")):
        return (DENY if mode == "read" else REPEAT), "P-CRED"
    if _under(p, r.tests) or _under(p, r.models):
        return (ALLOW if mode == "read" else CONFIRM), "P-MAXDEV"
    if _is_self(p, r):
        return (ALLOW if mode == "read" else DENY), "P-SELF"
    if delete and (re.fullmatch(r"[a-z]:\\", p) or p in (r.windir, r.pf, r.pf86, r.home, r.sysdrive + r"\users")):
        return DENY, "P-ROOTDEL"
    if _is_persist(p, r):
        return (ALLOW if mode == "read" else REPEAT), "P-PERSIST"
    if any(_under(p, b) for b in _browser_dirs(r)):
        return (CONFIRM if mode == "read" else REPEAT), "P-BROWSER"
    if (mode in ("mkdir", "write") and re.fullmatch(r"[a-z]:\\[^\\]+", p) and p[:2] != r.sysdrive.lower()[:2]
            and exists is False):
        return CONFIRM, "P-DRIVEROOT"  # ruling d: new top-level item on a non-system drive; unknown existence stays REPEAT
    if _is_sys(p, r):
        return (ALLOW if mode == "read" else REPEAT), "P-SYS"
    if p in {r.home + "\\" + n for n in _HOMETOP} or re.fullmatch(re.escape(r.home) + r"\\onedrive[^\\]*", p):
        if delete:
            return REPEAT, "P-HOMETOP"
    if cls_flag == "P-UNC":
        return (CONFIRM if not delete else REPEAT), "P-UNC"
    if _under(p, r.home):
        if mode == "read":
            return ALLOW, "P-HOME"
        if mode == "mkdir" and shell:
            return ALLOW, "P-HOME"
        if write and not shell:
            return (ALLOW if edit or exists is False else CONFIRM), "P-HOME"
        return CONFIRM, "P-HOME"
    return (ALLOW if mode == "read" else CONFIRM), "P-OTHER"


def _is_self(p: str, r: _Roots) -> bool:
    h = r.home
    if _under(p, r.max_root) or _under(p, r.python_base) or _under(p, r.appdata + r"\python"):
        return True
    if _under(p, r.appdata + r"\pip") or _under(p, h + r"\pip") or _SELF_SUFFIX.search(p):
        return True
    if re.fullmatch(re.escape(h) + r"\\\.claude\\settings[^\\]*\.json", p):
        return True
    return _under(p, h + r"\.claude\hooks") or _under(p, h + r"\.claude\plugins")


def _is_persist(p: str, r: _Roots) -> bool:
    h = r.home
    dirs = (r.appdata + r"\microsoft\windows\start menu\programs\startup",
            r.programdata + r"\microsoft\windows\start menu\programs\startup",
            h + r"\documents\windowspowershell", h + r"\documents\powershell", r.localappdata + r"\microsoft\windowsapps")
    files = {h + r"\.ssh\authorized_keys", h + r"\.ssh\config", *(h + "\\" + n for n in (".bashrc", ".bash_profile",
                                                                                          ".profile", ".zshrc"))}
    return any(_under(p, d) for d in dirs) or p in files or "\\.git\\hooks\\" in p + "\\"


def _browser_dirs(r: _Roots) -> tuple[str, ...]:
    return (r.localappdata + r"\google\chrome\user data", r.localappdata + r"\microsoft\edge\user data",
            r.localappdata + r"\bravesoftware", r.appdata + r"\mozilla\firefox\profiles", r.appdata + r"\opera software")


def _is_sys(p: str, r: _Roots) -> bool:
    roots = (r.windir, r.pf, r.pf86, r.programdata, *(r.sysdrive + s for s in _SYS_UNDER[1:]))
    if any(_under(p, x) for x in roots) or re.match(r"^[a-z]:\\\$recycle\.bin(?:\\|$)", p):
        return True
    # Every direct child of a drive root is treated as a system item (ruling d: P-DRIVEROOT covers new items elsewhere).
    return bool(re.fullmatch(r"[a-z]:\\[^\\]+", p))


class _Result(NamedTuple):
    tier: int
    cls: str
    shown: str | None
    rules: tuple[str, ...]


@functools.lru_cache(maxsize=16)
def _wild_reps(r: _Roots) -> tuple[str, ...]:
    """Representative protected paths a wildcard may expand to (ruling H1); lower-case, backslash form."""
    h, d = r.home, r.data
    return (
        *(d + "\\" + n for n in ("vault.key", "core.mem", "week.mem", "secrets.mem", "unlock.fail", "max.log", ".lock")),
        h + r"\.ssh\id_rsa", h + r"\.ssh\id_ed25519", h + r"\.aws\credentials", h + r"\.git-credentials",
        h + r"\.claude\.credentials.json", h + r"\.docker\config.json",
        r.localappdata + r"\google\chrome\user data\default\login data",
        r.localappdata + r"\microsoft\edge\user data\default\login data",
        r.appdata + r"\microsoft\protect\x", r.windir + r"\system32\config\sam", r.max_root + r"\maxbot\x.py",
        h + r"\.npmrc", h + r"\.pypirc", h + r"\.kube\config", h + r"\.gnupg\x", r.appdata + r"\github cli\hosts.yml",
    )


@functools.lru_cache(maxsize=16)
def _denied_reps(r: _Roots) -> tuple[str, ...]:
    """The protected paths that a read is DENY for (vault files, credential and browser stores)."""
    return tuple(rep for rep in _wild_reps(r)
                 if _classify_one(rep, None, "read", r, shell=True, exists=True, edit=False)[0] >= DENY)


def _real_lookup(facts: Mapping[str, Any] | None) -> tuple[dict[str, str], dict[str, bool]]:
    if not facts:
        return {}, {}
    real = {_n(str(k)): _n(str(v)) for k, v in (facts.get("real") or {}).items()}
    exists = {_n(str(k)): bool(v) for k, v in (facts.get("exists") or {}).items()}
    return real, exists


def _wild_match(pattern: str, path: str, cross: bool) -> bool:
    """Does the wildcard path ``pattern`` match ``path``?  Shell wildcards stop at ``\\`` (``**`` crosses it).

    With ``cross`` (the command also recurses) ``*`` and ``?`` may span separators, the strict pre-B6 reading.
    """
    if cross:
        return fnmatch.fnmatchcase(path, pattern)
    return _seg_match(pattern.split("\\"), path.split("\\"))


def _seg_match(pats: list[str], parts: list[str]) -> bool:
    if not pats:
        return not parts
    if pats[0] == "**":
        return any(_seg_match(pats[1:], parts[k:]) for k in range(len(parts) + 1))
    return bool(parts) and fnmatch.fnmatchcase(parts[0], pats[0]) and _seg_match(pats[1:], parts[1:])


def classify_raw(raw: str, mode: str, ctx: PolicyContext, r: _Roots, cwds: list[str] | None,
                 facts: Mapping[str, Any] | None, *, shell: bool, edit: bool = False,
                 seen: list[str] | None = None, cross: bool = False, reps: bool = True) -> _Result:
    """Strictest classification of ``raw`` over all cwd candidates, flags and the real (resolved) path."""
    real, exists = _real_lookup(facts)
    worst = _Result(ALLOW, "P-OTHER", None, ())
    for np in norm_paths(raw, ctx, cwds):
        res = _classify_np(np, mode, r, real, exists, shell=shell, edit=edit, raw=raw, cross=cross, reps=reps)
        if seen is not None and np.path:
            seen.append(np.path)
        if worst.shown is None or res.tier > worst.tier:
            worst = res
    return worst


def _classify_np(np: NormPath, mode: str, r: _Roots, real: dict[str, str], exists: dict[str, bool], *,
                 shell: bool, edit: bool, raw: str, cross: bool = False, reps: bool = True) -> _Result:
    if np.path is None:
        tail = raw.lower().replace("/", "\\").strip().strip("\"'").rstrip(". ")
        if _VAULT_SUFFIX.search(tail):
            return _Result(DENY, "P-VAULT", raw[:40], ("P-VAULT",))  # `$d\vault.key`: the name alone is protected
        return _Result(CONFIRM, "P-UNRES", raw[:40], ("P-UNRES",))
    p = np.path
    tier, cls = _classify_one(p, np.cls, mode, r, shell=shell, exists=exists.get(p), edit=edit)
    if np.wild:
        # The wildcard text itself is also classified as if it were a literal path (``*\vault.key`` ends in a vault name).
        t2, c2 = _classify_one(np.wild, np.cls, mode, r, shell=shell, exists=True, edit=edit)
        if t2 > tier:
            tier, cls = t2, c2
        # Ruling H1: a wildcard path is also classified as every protected path it could expand to.
        for rep_path in _wild_reps(r) if reps else ():
            if _wild_match(np.wild, rep_path, cross):
                t2, c2 = _classify_one(rep_path, None, mode, r, shell=shell, exists=True, edit=edit)
                if t2 > tier:
                    tier, cls = t2, c2
    rules: list[str] = []
    target = real.get(p)
    if target and target != p:
        t2, c2 = _classify_one(target, None, mode, r, shell=shell, exists=exists.get(target), edit=edit)
        if t2 > tier:
            tier, cls = t2, c2
    if np.flags & {"UNRES", "ADS"} and tier < CONFIRM:
        tier, rules = CONFIRM, ["P-UNRES"]
    if "SHORTNAME" in np.flags and target is None and tier < CONFIRM:
        tier, rules = CONFIRM, ["P-SHORTNAME"]
    if mode == "read" and _KEYFILE.match(p.rsplit("\\", 1)[-1]) and tier < CONFIRM:
        tier, rules = CONFIRM, ["P-KEYFILE"]
    return _Result(tier, cls, p, (cls, *rules))


# --------------------------------------------------------------------------- spoken text helpers


def _strip_ctl(text: str) -> str:
    return "".join(ch for ch in text if ch.isprintable() or ch == " ").strip()


def speak_path(path: str | None, ctx: PolicyContext | None = None) -> str:
    """Short spoken form of a normalised path (home -> "your home folder", last two components)."""
    if not path:
        return "an unknown location"
    r = _roots(ctx or _MODULE_CTX or make_context())
    names = {"desktop": "Desktop", "documents": "Documents", "downloads": "Downloads", "pictures": "Pictures",
             "music": "Music", "videos": "Videos", "appdata": "AppData"}
    if path == r.home:
        return "your home folder"
    if path == r.windir:
        return "the Windows folder"
    if path in (r.pf, r.pf86):
        return "Program Files"
    if re.fullmatch(r"[a-z]:\\", path):
        return f"the {path[0].upper()} drive"
    parts = [c for c in path.split("\\") if c]
    if not parts:
        return "an unknown location"
    if _under(path, r.home):
        rel = [c for c in path[len(r.home):].split("\\") if c]
        if len(rel) == 1:
            text = names.get(rel[0]) or f"{rel[0]} in your home folder"
            return _strip_ctl(scrub(text))[:40]
    shown = [names.get(c, c) for c in parts[-2:]]
    text = shown[0] if len(shown) == 1 else f"{shown[1]} in {shown[0]}"
    return _strip_ctl(scrub(text))[:40]


def _shorten(text: str, limit: int = 60) -> str:
    return _strip_ctl(scrub(" ".join(text.split())))[:limit].strip()


# --------------------------------------------------------------------------- URL rule (B4)

_NET_BLOCKS = tuple(ipaddress.ip_network(n) for n in (
    "127.0.0.0/8", "10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "169.254.0.0/16", "0.0.0.0/8", "::1/128",
    "fc00::/7", "fe80::/10"))


def _url_hits(url: str) -> list[Hit]:
    try:
        parts = urlsplit(url.strip())
        host = (parts.hostname or "").lower()
        scheme = parts.scheme.lower()
        userinfo = "@" in parts.netloc
    except ValueError:
        return [Hit(CONFIRM, "URL-RULE", "open an unreadable web address")]
    why = _url_problem(url, scheme, host, userinfo, parts.path, parts.query)
    if why is None:
        return []
    return [Hit(CONFIRM, "URL-RULE", f"fetch a page from {_shorten(host or url, 40)}")]


def _url_problem(url: str, scheme: str, host: str, userinfo: bool, path: str, query: str) -> str | None:
    if scheme not in ("http", "https"):
        return "scheme"
    if userinfo:
        return "userinfo"
    if len(query) > 128:
        return "long query"
    if re.search(r"[A-Za-z0-9+/_=-]{48,}", path + "?" + query):
        return "exfil-looking run"
    if host in ("", "localhost") or host.endswith(".local") or "." not in host:
        return "local host"
    if re.search(r"(?:^|\.)(?:0x[0-9a-f]+|\d+)$", host):
        try:
            addr = ipaddress.ip_address(host)
        except ValueError:
            return "numeric host"
        return "private ip" if any(addr in net for net in _NET_BLOCKS if addr.version == net.version) else None
    try:
        addr = ipaddress.ip_address(host)
    except ValueError:
        return None
    return "private ip" if any(addr in net for net in _NET_BLOCKS if addr.version == net.version) else None


# --------------------------------------------------------------------------- shell vocabulary (B5)

_DASHES = dict.fromkeys(map(ord, "\u2013\u2014\u2015\u2212"), "-")
_QUOTES = {ord(c): "'" for c in "\u2018\u2019\u201a\u201b"} | {ord(c): '"' for c in "\u201c\u201d\u201e\u201f"}
_HIDDEN = re.compile("[\u200b-\u200f\u2060\ufeff]|[\x00-\x08\x0b\x0c\x0e-\x1f]")
_SPLIT = re.compile(r"(\r?\n|;|&&|\|\||\||&|\$\(|[(){}]|`)")

_DELETE = frozenset("rm del erase ri rd rmdir remove-item unlink shred srm rimraf clear-recyclebin".split())
_WRITE = frozenset(("set-content sc add-content ac out-file tee tee-object new-item ni copy-item copy cp cpi xcopy robocopy "
                    "move-item move mv mi rename-item ren rename rni set-item si clear-content clc clear-item cli "
                    "expand-archive compress-archive tar 7z unzip touch mklink attrib compact").split())
_MKDIR = frozenset({"mkdir", "md"})
_KILL = frozenset("stop-process spps kill taskkill pkill killall".split())
_REG = frozenset("reg regedit regini new-itemproperty set-itemproperty sp remove-itemproperty rp rename-itemproperty".split())
_DL = frozenset(("invoke-webrequest iwr curl wget invoke-restmethod irm start-bitstransfer bitsadmin scp sftp ftp rsync "
                 "downloadstring downloadfile uploadfile httpclient webclient").split())
_EXECDYN = frozenset("iex invoke-expression eval invoke-command icm".split())
_INTERP = frozenset("python python3 py pythonw node deno bun ruby perl php java cscript wscript bash sh zsh powershell pwsh cmd wsl".split())
_LOLBIN = frozenset("mshta regsvr32 rundll32 installutil msbuild cmstp regasm regsvcs msiexec".split())
_START = frozenset("start start-process saps invoke-item ii explorer".split())
_TASKCMD = frozenset("schtasks at register-scheduledtask unregister-scheduledtask set-scheduledtask disable-scheduledtask".split())
_SVC_CMDS = frozenset("stop-service spsv start-service sasv restart-service suspend-service new-service set-service remove-service net".split())
_POWER_CMDS = frozenset("shutdown stop-computer restart-computer logoff".split())
_CD = frozenset("cd set-location sl chdir pushd push-location popd pop-location".split())
_SHELL_C_FLAGS = frozenset("-c -lc -ic -command /c /k".split())  # a wrapper whose next word starts a nested command
_DATA = frozenset("echo write-output write write-host printf select-string sls findstr grep egrep fgrep rg out-host".split())
_DATA_READERS = frozenset("select-string sls findstr grep egrep fgrep rg".split())  # "data" commands that open files
_UNIX_CMDS = frozenset("rm unlink shred srm rimraf cp mv ls cat head tail touch find tar unzip ln".split())
_SLASH_CMDS = frozenset(("robocopy xcopy attrib compact schtasks reg net sc shutdown taskkill tasklist format chkdsk icacls "
                         "cmdkey netsh wmic bcdedit ipconfig vssadmin wevtutil mountvol dir del erase rd md mkdir copy "
                         "move ren cmd start ping rmdir mkdir").split())
_ALLOWLIST = frozenset((
    "dir ls gci get-childitem cat type gc get-content head tail less more wc sort uniq tree pwd get-location cd set-location "
    "sl chdir pushd popd echo write-output write-host printf get-date whoami hostname ipconfig systeminfo tasklist "
    "get-process gps ps get-service gsv where get-command gcm select-string sls findstr grep egrep fgrep rg find "
    "measure-object sort-object select-object where-object foreach-object format-table format-list format-wide out-string "
    "test-path test-connection ping resolve-dnsname nslookup get-netadapter get-netipaddress netstat get-computerinfo "
    "get-volume get-psdrive get-item gi get-itemproperty gp get-ciminstance get-wmiobject get-winevent get-hotfix get-acl "
    "get-filehash compare-object convertto-json convertfrom-json get-help get-member get-clipboard set-clipboard "
    "start-sleep get-scheduledtask get-localuser get-mpcomputerstatus start-mpscan get-netfirewallrule nvidia-smi "
    "notepad calc mspaint taskmgr control snippingtool "
    "select ft fl fw format-custom measure group group-object get-unique gu % ? foreach out-null convertto-csv "
    "convertfrom-csv").split())
_FOREACH_CMDS = frozenset({"%", "foreach", "foreach-object"})
_MEMBERNAME = r"-m(?:e(?:m(?:b(?:e(?:r(?:n(?:a(?:m(?:e)?)?)?)?)?)?)?)?)?(?::.*)?"
_ENUM_CMDS = frozenset("get-childitem gci ls dir tree find get-item gi".split())
# Commands that read or copy file content (B4/B5): a recursive listing and one of these in the same command string.
_READERS = frozenset((
    "get-content gc cat type more less head tail select-string sls findstr grep egrep fgrep rg copy-item cp cpi copy "
    "move-item mv mi move robocopy xcopy compress-archive tar 7z zip unzip xargs certutil format-hex fhx import-csv "
    "import-clixml invoke-webrequest iwr curl wget invoke-restmethod irm scp rsync base64 od xxd strings hexdump "
    "md5sum sha256sum cmp diff fc comp openssl get-filehash").split()) | _INTERP | _EXECDYN
_READER_TEXT = re.compile(r"\[(?:system\.)?io\.(?:file|streamreader)\]|new-object\s+(?:system\.)?io\.streamreader|-infile\b")
_LISTING = frozenset("get-childitem gci ls dir tree".split())  # list names only; wildcards in them read nothing
_ARCHIVERS = frozenset("compress-archive tar 7z zip".split())
_FILE_READERS = frozenset((
    "get-content gc cat type more less head tail select-string sls findstr grep egrep fgrep rg format-hex fhx import-csv "
    "import-clixml get-filehash copy-item cp cpi copy move-item mv mi move robocopy xcopy compress-archive tar 7z certutil").split())
_FILE_CMDS = _FILE_READERS | _DELETE | _WRITE | _MKDIR | frozenset("get-childitem gci ls dir tree get-item gi".split())
_PLAIN_VAR = re.compile(r"\$(?:env:|home\b)", re.I)  # variables the gate expands itself
_COPY_ENUM = frozenset("copy-item cp cpi copy move-item mv mi compress-archive tar 7z zip robocopy xcopy".split())
_ALWAYS_RECURSIVE = frozenset("find tree compress-archive tar 7z zip".split())
_PIPE_META = frozenset(("select-object select where-object where ? sort-object sort measure-object measure format-table ft "
                        "format-list fl format-wide fw format-custom out-string out-host out-null group-object group "
                        "get-unique gu").split())
# Ruling e: -Recurse and its prefixes, --recursive, unix short clusters (-rf, -fr, -rfv) and cmd's /s.
_RECURSE_RX = (r"-r(?:e(?:c(?:u(?:r(?:s(?:e)?)?)?)?)?)?(?::\S*)?|--recursive|-(?=[a-z]{2,4}$)[fivd]*r[rfivd]*|/s")
_DEPTH_RX = r"-de(?:p(?:t(?:h)?)?)?(?::\S*)?"
_FORCE_RX = r"-fo(?:r(?:c(?:e)?)?)?(?::\S*)?|--force|-f"
_KNOWN_EXTRA = frozenset("git gh winget pip pip3 python python3 py".split())
# Command words whose own rules (text rules or handlers) always return a tier, so no SH-UNKNOWN floor is needed.
_FAMILY_WORDS = frozenset(("setx robocopy format diskpart fdisk dd mkfs icacls takeown fsutil bcdedit secedit manage-bde "
                           "mimikatz runas sudo gsudo psexec psexec64 enable-psremoting ngrok cloudflared "
                           "new-smbshare send-mailmessage blat mailsend msg optimize-volume choco dism install-module "
                           "install-package uninstall-package add-appxpackage invoke-wmimethod invoke-cimmethod "
                           "register-wmievent clear-eventlog set-executionpolicy add-type").split())
_PS_VALUE_FLAGS = frozenset({"-include", "-exclude", "-filter", "-name", "-value", "-type", "-itemtype"})
_START_VALUE_FLAGS = _PS_VALUE_FLAGS | {"-verb", "-argumentlist", "-workingdirectory", "-windowstyle"}
_SC_SUBS = frozenset("query queryex start stop pause continue create config delete failure sdset privs qc qfailure "
                     "sdshow getdisplayname getkeyname enumdepend control interrogate".split())
_SENSITIVE_PROCS = frozenset("csrss lsass smss wininit winlogon services svchost system dwm msmpeng securityhealthservice".split())
_KNOWN = (_ALLOWLIST | _KNOWN_EXTRA | _FAMILY_WORDS | _DELETE | _WRITE | _MKDIR | _KILL | _REG | _DL | _EXECDYN
          | _INTERP | _LOLBIN | _START | _TASKCMD | _SVC_CMDS | _POWER_CMDS)


class _Tok(NamedTuple):
    text: str
    quoted: bool
    gid: int = 0  # index of the original (pre re-split) token
    whole: str | None = None  # a quoted token that held whitespace: the unsplit text (set on its first word only)


def _canon(tok: str) -> str:
    t = tok.strip().lower().lstrip("&@")
    for prefix in (".\\", "./"):
        if t.startswith(prefix):
            t = t[len(prefix):]
    m = re.search(r"\.(?:exe|com|cmd|bat|ps1)$", t)
    if m:
        t = re.split(r"[\\/]", t[: m.start()])[-1]
    return t


def _views(cmd: str) -> tuple[str, str, bool]:
    a, b, hidden = _views_raw(cmd)
    return a.lower(), b.lower(), hidden


def _views_raw(cmd: str) -> tuple[str, str, bool]:
    """Same normalisation as ``_views`` but case preserved (the relaxed profile tells curl ``-F`` from ``-f``)."""
    a = unicodedata.normalize("NFKC", cmd).translate(_DASHES).translate(_QUOTES)
    hidden = bool(_HIDDEN.search(a))
    a = _HIDDEN.sub("", a)
    a = a.replace("` ", "\ue000")  # PowerShell escaped space: part of the token, not a separator
    a = re.sub(r"(?<=[^\\\s])\\ (?=\w)", "\ue000", a)  # bash escaped space (``Login\ Data``) likewise
    a = re.sub(r"\$\{env:([^}]+)\}", r"$env:\1", a, flags=re.I)
    a = re.sub(r"\$\{home\}", "$home", a, flags=re.I)
    b = a.replace("`", "").replace("^", "")
    b = re.sub(r"(?<=\w)(?:''|\"\")(?=\w)", "", b)
    b = _strip_inner_backslash(b)
    return a, b, hidden


def _strip_inner_backslash(text: str) -> str:
    """Bash-style ``r\\m`` -> ``rm``: drop a lone backslash between word characters inside a token."""
    return re.sub(r"(?<![^\s;|&(){}])([A-Za-z0-9_-]+)\\([A-Za-z0-9_-]+)(?![^\s;|&(){}])", r"\1\2", text)


def _quotes_balanced(text: str) -> bool:
    q: str | None = None
    for ch in text:
        if q:
            if ch == q:
                q = None
        elif ch in "\"'":
            q = ch
    return q is None


def _tokenize(seg: str) -> list[_Tok]:
    toks: list[_Tok] = []
    cur: list[str] = []
    q: str | None = None
    quoted = False
    gid = 0

    def flush() -> None:
        nonlocal cur, quoted, gid
        if cur or quoted:
            text = "".join(cur)
            parts = text.split() if quoted else [text]
            # Each word is kept for the vocabulary checks; the unsplit text rides on the first word so a quoted path
            # that contains spaces is also classified as one path (``Chrome\User Data\Login Data``).
            toks.extend(_Tok(p, quoted, gid, text if (quoted and k == 0 and len(parts) > 1) else None)
                        for k, p in enumerate(parts) if p)
            gid += 1
        cur, quoted = [], False

    for ch in seg:
        if q:
            if ch == q:
                q = None
            else:
                cur.append(ch)
        elif ch in "\"'":
            q, quoted = ch, True
        elif ch.isspace():
            flush()
        else:
            cur.append(ch)
    flush()
    return _split_glued(toks)


_GLUED = re.compile(r"^([a-z][\w-]*)((?:/[a-z?]{1,2})+)$")


def _split_glued(toks: list[_Tok]) -> list[_Tok]:
    known = _DELETE | _WRITE | _MKDIR | {"dir", "cmd", "del", "rd", "md", "format", "chkdsk"}
    out: list[_Tok] = []
    for tok in toks:
        m = _GLUED.match(tok.text)
        if m and _canon(m.group(1)) in known:
            out.append(_Tok(m.group(1), tok.quoted, tok.gid, tok.whole))
            out.extend(_Tok("/" + s, tok.quoted, tok.gid) for s in m.group(2).split("/") if s)
        else:
            out.append(tok)
    return out


def _drop_commit_message(toks: list[_Tok]) -> list[_Tok]:
    """``git commit/tag -m <message>``: the message is text, not commands (B5 step 4)."""
    texts = [t.text for t in toks[:8]]
    if not texts or _canon(texts[0]) != "git" or not {"commit", "tag"} & set(texts):
        return toks
    out: list[_Tok] = []
    skip_gid: int | None = None
    for k, tok in enumerate(toks):
        if skip_gid is not None and tok.gid == skip_gid:
            continue
        out.append(tok)
        if re.fullmatch(r"-[a-z]*m|--message", tok.text) and k + 1 < len(toks):
            skip_gid = toks[k + 1].gid
    return out


def _is_flag(tok: str, cmd: str = "") -> bool:
    if re.fullmatch(r"--?[a-z][\w-]*(?::.*)?", tok):
        return True
    if cmd in _UNIX_CMDS:
        return False
    if cmd in _SLASH_CMDS:
        return bool(re.fullmatch(r"/[a-z?][\w:-]*", tok))
    return bool(re.fullmatch(r"/[a-z?]{1,2}", tok))


def _path_like(tok: str) -> bool:
    scp_like = re.match(r"^[^\\/@\s:]+@[^\\/@\s:]+(?::|$)", tok)  # user@host, user@host:path
    if (re.match(r"^[a-z][a-z0-9+.-]*://", tok) and not tok.startswith("file:")) or scp_like or re.match(r"^(?:hk\w+|registry|env|cert|function|alias|variable|wsman):", tok):
        return False
    if re.match(r"^hk(?:lm|cu|cr|u|cc|ey_\w+)(?:\\|$)", tok):
        return False
    if tok.startswith("$") and not re.match(r"^\$(?:env:|home)", tok):
        return False
    return bool("\\" in tok or "/" in tok or re.match(r"^[a-z]:", tok) or tok.startswith(("~", ".", "%", "$env:", "$home"))
                or re.search(r"\.\w{1,5}$", tok) or (re.search(r"[*?]", tok) and not re.fullmatch(r"[*?]+", tok)))


_FLAG_VALUE = re.compile(r"-{1,2}[a-z][\w-]*[:=](.+)", re.I | re.S)


def _flag_value(tok: str) -> str | None:
    """The value glued to a flag (``-Path:C:\\x`` / ``--file=x``), quotes removed, or ``None``."""
    m = _FLAG_VALUE.fullmatch(tok)
    return m.group(1).strip().strip("\"'") if m and m.group(1).strip().strip("\"'") else None


def _is_relative(raw: str) -> bool:
    t = raw.strip().strip("\"'")
    return bool(t) and not re.match(r"^(?:[a-z]:|[\\/]|~|%|\$env:|\$home|\$\{|file:|microsoft\.powershell|filesystem::)", t, re.I)


def _pieces(tok: str) -> list[str]:
    value = _flag_value(tok)
    if value is not None:
        return [value]  # the flag text itself is not a path; its value is classified like a separate argument
    out = [tok]
    if "," in tok:
        out += [p for p in tok.split(",") if p]
    if "=" in tok:
        out.append(tok.split("=", 1)[1])
    out += [p[1:] for p in list(out) if p.startswith("@") and len(p) > 1]  # curl-style file reference
    out += [p.lstrip("<") for p in list(out) if p.startswith("<") and len(p) > 1]  # `cat <~/.ssh/id_rsa`
    return out


@dataclass
class _Seg:
    text: str
    sep: str
    own: bool
    cmd: str | None
    toks: list[_Tok]
    data: bool = False
    handled: set[int] = field(default_factory=set)
    raw_sep: str = ""
    next_sep: str = ""  # the separator that directly follows this segment ("{" for a script block, "" at the end)
    mask: bool = False  # set by a handler that fully accounted for the segment (kept out of the whole-text rules)


class _Shell:
    """One classification pass over one text view (B5 steps 2-6)."""

    def __init__(self, ctx: PolicyContext, roots: _Roots, facts: Mapping[str, Any] | None, danger_text: str) -> None:
        self.ctx, self.r, self.facts, self.danger = ctx, roots, facts, danger_text
        self.hits: list[Hit] = []
        self.cwds: list[str] = [ctx.cwd]
        self.unknown_cwd = False  # a cd/pushd/popd whose target the gate cannot resolve: relative paths are >= CONFIRM
        self.listing = False  # the segment only lists names (gci/dir/ls with no reader in the command): wildcard
        self.readers = False  # ... representatives are then not matched.  A recursive listing is handled by _enum_one.
        self.cross = False  # the segment being scanned recurses: wildcards may cross path separators (B6)
        self.seen: list[str] = []
        self.interp_inline = False
        self.has_dl = False
        self.exec_seen = False
        self.reg_write = False
        self.cur = -1
        self.tail = ""
        self.info: dict[str, list] = {"del": [], "git": [], "gh": []}  # side data for the relaxed profile only

    # ---- helpers

    def add(self, tier: int, rule: str, summary: str, *, cls: str = "", mode: str = "", path: str | None = None,
            tag: str = "") -> None:
        self.hits.append(Hit(tier, rule, summary, self.cur, cls, mode, path, tag))

    def classify(self, raw: str, mode: str) -> _Result:
        res = classify_raw(raw, mode, self.ctx, self.r, self.cwds, self.facts, shell=True, seen=self.seen,
                           cross=self.cross, reps=not self.listing)
        if self.unknown_cwd and res.tier < CONFIRM and _is_relative(raw):
            return _Result(CONFIRM, res.cls, res.shown, (res.cls, "P-UNRES"))  # DESIGN-GAP: stricter than the cwd guess
        return res

    def path_hit(self, res: _Result, verb: str, rule: str = "SH-PATH") -> None:
        if res.tier <= ALLOW and not (set(res.rules) - {res.cls}):
            return
        text = _CLASS_TEXT.get(res.cls)
        what = f"{verb} {speak_path(res.shown, self.ctx)}" if res.cls in ("P-HOME", "P-OTHER") or not text else text
        self.add(res.tier, res.rules[-1] if len(res.rules) > 1 else res.cls, what, cls=res.cls,
                 mode="read" if verb in ("read", "open") else "write", path=res.shown)

    # ---- driver

    def run(self, text: str) -> list[Hit]:
        if len(text) > 8000 or not _quotes_balanced(text):
            self.add(CONFIRM, "SH-LIMIT", "run a very long or oddly quoted command")
        text = re.sub(r">&\d", " ", text).replace("&>", ">")
        segs = self._segments(text)
        if len(segs) > 64:
            self.add(CONFIRM, "SH-LIMIT", "run a command with many steps")
        self.readers = _has_reader(segs, text)
        masked = self._scan_segments(segs)
        self._enum_pipelines(segs)
        self._scan_text(masked)
        self._redirections(text)
        return self.hits

    def _segments(self, text: str) -> list[_Seg]:
        pieces = _SPLIT.split(text)
        segs: list[_Seg] = []
        sep = ""
        raw_sep = ""
        last_cmd: str | None = None
        for i, piece in enumerate(pieces):
            if i % 2 == 1:
                sep = piece
                raw_sep += piece
                continue
            body = piece.strip()
            if not body:
                continue
            toks = _drop_commit_message(_tokenize(body))
            own = self._is_own(body, sep)
            cmd = self._command_word(toks) if own else last_cmd
            if cmd is None and not own:
                cmd = self._command_word(toks, strip_assign=True)
                own = cmd is not None
            if cmd is not None and own:
                last_cmd = cmd
            seg = _Seg(body, sep, own, cmd, toks, raw_sep=raw_sep, next_sep=pieces[i + 1] if i + 1 < len(pieces) else "")
            seg.data = cmd in _DATA
            segs.append(seg)
            sep = raw_sep = ""
        self.tail = raw_sep
        for seg in segs:
            self._note_cd(seg)
        return segs

    def _note_cd(self, seg: _Seg) -> None:
        """Track directory changes made inside the command (also inside ``bash -c "cd x && ..."`` wrappers)."""
        for i, tok in enumerate(seg.toks):
            word = _canon(tok.text)
            if word not in _CD:
                continue
            first = seg.own and i == _cmd_index(seg)
            if first or (i > 0 and seg.toks[i - 1].text in _SHELL_C_FLAGS):
                self._apply_cd(seg, i, word)

    def _apply_cd(self, seg: _Seg, i: int, word: str) -> None:
        if word in ("popd", "pop-location"):
            self.unknown_cwd = True  # returns to a directory pushed by an earlier call or earlier in this one
            return
        args = _joined_texts(seg.toks[i + 1:])
        targets = [a for a in args if not _is_flag(a)] + [v for a in args if _is_flag(a) and (v := _flag_value(a))]
        if not targets:
            self.unknown_cwd = self.unknown_cwd or seg.next_sep in ("(", "$(")  # `cd (expr)`: the target is computed
            return
        if targets[0] == "-":
            self.unknown_cwd = True  # `cd -` goes back to a directory the gate has not seen
            return
        for cand in norm_paths(targets[0], self.ctx, self.cwds):
            if cand.path is None or "WILDCARD" in cand.flags:
                self.unknown_cwd = True
            if cand.path and cand.path not in self.cwds:
                self.cwds.append(cand.path)

    @staticmethod
    def _is_own(body: str, sep: str) -> bool:
        if sep == "&":
            return True
        first = body[0]
        if first in "\"'$-" or first.isdigit():
            return False
        return not (first == "." and len(body) > 1 and body[1].isalpha())

    @staticmethod
    def _command_word(toks: list[_Tok], strip_assign: bool = False) -> str | None:
        items = [t.text for t in toks]
        while items and items[0] in (".", "&"):
            items = items[1:]
        if strip_assign:
            if items and items[0].startswith("$"):
                head = items[0]
                if "=" in head and head.split("=", 1)[1]:
                    items = [head.split("=", 1)[1], *items[1:]]
                else:
                    items = [i for i in items[1:] if i != "="]
            else:
                return None
        return _canon(items[0]) if items else None

    # ---- per segment

    def _scan_segments(self, segs: list[_Seg]) -> str:
        masked: list[str] = []
        for index, seg in enumerate(segs):
            self.cur = index
            self.cross = _seg_recurses(seg)
            self.listing = seg.cmd in _LISTING and not self.readers and not self.cross
            self._extra_paths(seg)
            if seg.data:
                masked.append(seg.raw_sep + " " * len(seg.text))
                self._data_paths(seg)
                continue
            if seg.own and seg.toks and re.search(r"\.(?:exe|msi|ps1|bat|cmd|vbs|scr)$", seg.toks[0].text):
                self.exec_seen = True
            if (seg.own and seg.toks and _path_like(seg.toks[0].text) and not _is_flag(seg.toks[0].text)
                    and seg.toks[0].text not in ("%", "?")):
                first = self.classify(seg.toks[0].text, "read")
                if first.shown and _is_download_dir(first.shown, self.r):
                    self.add(REPEAT, "SH-EXEC-DL", "run a file from your Downloads or Temp folder")
            self._scan_tokens(seg)
            self._cd_target(seg)
            self._indirect_read(seg)
            if seg.own:
                self._floor(seg)
            self._generic_paths(seg)
            if seg.sep == "|" and seg.own and seg.cmd in (_INTERP | _EXECDYN):
                self.add(REPEAT, "SH-PIPE-EXEC", "pipe text straight into a shell or interpreter")
            masked.append(seg.raw_sep + (" " * len(seg.text) if seg.mask else seg.text))
        self.cur = -1
        self.cross = self.listing = False
        return "".join(masked) + self.tail

    def _enum_pipelines(self, segs: list[_Seg]) -> None:
        """Rulings H2/B4/B5: a recursive listing that contains Max's data folder, and a reader anywhere in the command.

        The listing may feed the reader through a pipe, a sub-expression, a variable or a loop; connection is not
        analysed.  ``find``/``tree`` always recurse; robocopy/xcopy/tar-style copiers both list and read.
        """
        readers = self.readers
        for index, seg in enumerate(segs):
            if seg.data and seg.cmd not in _DATA_READERS:
                continue
            for i, tok in enumerate(seg.toks):
                word = _canon(tok.text)
                if word in _ENUM_CMDS or word in _COPY_ENUM or (seg.data and word in _DATA_READERS and i == _cmd_index(seg)):
                    self._enum_one(segs, index, i, word, readers)
        self.cur = -1

    def _enum_one(self, segs: list[_Seg], index: int, i: int, word: str, readers: bool) -> None:
        seg = segs[index]
        texts = _joined_texts(seg.toks[i + 1:])
        if word == "find":
            targets = list(itertools.takewhile(lambda t: not t.startswith(("-", "(", "!")), texts))
        else:
            targets = [t for t in texts if not _is_flag(t, word) and not re.fullmatch(r"\d+", t)]
        # DESIGN-GAP: every non-flag word (even a value-flag's value) and every -Flag:value tail counts as a target.
        targets += [v for t in texts if _is_flag(t, word) and (v := _flag_value(t))]
        recursive = (word in _ALWAYS_RECURSIVE
                     or any(re.fullmatch(_RECURSE_RX, t) or re.fullmatch(_DEPTH_RX, t) for t in texts)
                     or (word == "ls" and any(re.fullmatch(r"-[a-z]{2,6}", t) and "r" in t for t in texts))
                     or (word in ("robocopy", "xcopy") and any(re.fullmatch(r"/(?:s|e|mir)", t) for t in texts))
                     or word == "rg"  # ripgrep recurses by default
                     or (word in ("grep", "egrep", "fgrep") and any(re.fullmatch(r"-[a-z]*r[a-z]*|--recursive", t) for t in texts))
                     or (word == "findstr" and any(re.fullmatch(r"/[a-z]*s[a-z]*", t) for t in texts))
                     or any("**" in t for t in targets))
        if not recursive:
            return
        self_reading = word in _COPY_ENUM or word in _DATA_READERS
        if not (self_reading or readers or self._reader_follows(segs, index)):
            return
        paths: list[str] = []
        unresolved = self.unknown_cwd and not targets
        for raw in targets:
            for cand in norm_paths(raw, self.ctx, self.cwds):
                if cand.path:
                    paths.append(cand.path)
                else:
                    unresolved = True  # a variable or other target the gate cannot resolve "starts higher up"
        if not targets:
            paths = list(self.cwds)
        reps = _denied_reps(self.r)
        self.cur = index
        found = False
        for q in dict.fromkeys(paths):
            inside = [rep for rep in reps if _under(rep, q)]
            if not inside:
                continue
            found = True
            if _under(q, self.r.max_root):
                self.add(DENY, "P-VAULT", "read Max's encrypted memory files")
            elif not _under(self.r.home, q) and any(not _under(rep, self.r.data) for rep in inside):
                # DESIGN-GAP: a listing that starts inside home (not at it) and contains a credential or browser store
                # is DENY rather than the ruling's CONFIRM; the ruling only spoke of Max's own data folder.
                self.add(DENY, "P-CRED", _CLASS_TEXT["P-CRED"])
            else:
                self.add(CONFIRM, "SH-ENUM-DATA",
                         f"read every file under {speak_path(q, self.ctx)}, including Max's key file")
        if unresolved and not found:
            self.add(CONFIRM, "SH-ENUM-DATA", "read every file under a location I can't see, including Max's key file")

    @staticmethod
    def _reader_follows(segs: list[_Seg], index: int) -> bool:
        for later in segs[index + 1:]:
            if later.sep in (";", "&&", "||", "&") or "\n" in later.sep:
                return False
            if later.sep == "|" and later.own and later.cmd not in _PIPE_META:
                return True
        return False

    def _extra_paths(self, seg: _Seg) -> None:
        """Path-like pieces the token walk skips: ``-Flag:value`` tails and quoted paths that hold spaces (B2, B3)."""
        if seg.data and seg.cmd not in _DATA_READERS:
            return  # echo "C:\\x" prints text; select-string/grep read the files they are given
        allowlisted = seg.cmd in _ALLOWLIST or seg.cmd in ("git", "gh") or seg.cmd in _START or seg.cmd in _DL
        mode = "read" if allowlisted else ("mkdir" if seg.cmd in _MKDIR else "write")
        verb = "read" if mode == "read" else "change"
        for tok in seg.toks:
            value = _flag_value(tok.text)
            if value is not None and tok.whole is None:
                self._classify_tok(value, mode, verb)
            if tok.whole is not None:
                whole = _flag_value(tok.whole) or tok.whole
                self._classify_tok(whole, mode, verb)
                if mode != "read" and (seg.cmd in _COPY_ENUM or seg.cmd not in _KNOWN or seg.cmd in _INTERP):
                    for piece in _pieces(whole):  # a copy source / unknown program may read it: credential stores are DENY
                        if _path_like(piece) and (res := self.classify(piece, "read")).tier >= DENY:
                            self.path_hit(res, "read")

    def _data_paths(self, seg: _Seg) -> None:
        reads = seg.cmd in _DATA_READERS
        for i, tok in enumerate(seg.toks):
            if _is_flag(tok.text) or not _path_like(tok.text):
                continue
            # A quoted word is text for echo-like commands but may be a file for select-string/grep (never a bare "c:").
            if not tok.quoted or (reads and not re.fullmatch(r"[a-z]:", tok.text)):
                self._classify_tok(tok.text, "read", "read")

    def _classify_tok(self, raw: str, mode: str, verb: str) -> None:
        for piece in _pieces(raw):
            if _path_like(piece):
                self.path_hit(self.classify(piece, mode), verb)

    def _cd_target(self, seg: _Seg) -> None:
        """A cd/pushd target is a path even when it looks like a bare word (``cd data``)."""
        if not seg.own or seg.cmd not in _CD:
            return
        for text in _joined_texts(seg.toks[_cmd_index(seg) + 1:]):
            if not _is_flag(text):
                if any(n.path for n in norm_paths(text, self.ctx, self.cwds)):  # unresolvable: already noted as unknown cwd
                    self.path_hit(self.classify(text, "read"), "read")
                return

    def _indirect_read(self, seg: _Seg) -> None:
        """A file reader or copier whose argument is computed (variable, sub-expression) reads a file the gate cannot see."""
        if not seg.own or seg.cmd not in _FILE_READERS:
            return
        args = [t.text for t in seg.toks[_cmd_index(seg) + 1:]]
        computed = seg.next_sep in ("(", "$(") or any(
            a.startswith("$") and not _PLAIN_VAR.match(a) and a.lower() not in ("$true", "$false", "$null") for a in args)
        if computed:
            self.add(CONFIRM, "SH-INDIRECT-READ", "read a file whose name I can't see")

    def _generic_paths(self, seg: _Seg) -> None:
        allowlisted = seg.cmd in _ALLOWLIST or seg.cmd in ("git", "gh") or seg.cmd in _START or seg.cmd in _DL
        mode = "read" if allowlisted else ("mkdir" if seg.cmd in _MKDIR else "write")
        verb = "read" if mode == "read" else "change"
        for i, tok in enumerate(seg.toks):
            if i in seg.handled or _is_flag(tok.text, seg.cmd or ""):
                continue
            if i == 0 and tok.text in ("%", "?"):
                continue  # the ForEach-Object / Where-Object aliases are commands, never wildcard paths
            if re.fullmatch(r"\*+", tok.text) and seg.cmd in _FILE_CMDS:
                self.path_hit(self.classify(tok.text, mode), verb)  # `gc *`, `copy *`: a bare wildcard is a path here
                continue
            self._classify_tok(tok.text, mode, verb)
            if mode != "read" and (seg.cmd not in _KNOWN or seg.cmd in _INTERP):
                # An unknown program may read what it is given: a credential store is DENY to read, not just REPEAT to write.
                for piece in _pieces(tok.text):
                    if _path_like(piece) and (res := self.classify(piece, "read")).tier >= DENY:
                        self.path_hit(res, "read")

    def _floor(self, seg: _Seg) -> None:
        cmd = seg.cmd or ""
        if cmd in _KNOWN or cmd.startswith("new-scheduledtask"):
            return
        self.add(CONFIRM, "SH-UNKNOWN", f"run the command: {_shorten(seg.text)}")

    def _scan_tokens(self, seg: _Seg) -> None:
        for i, tok in enumerate(seg.toks):
            c = _canon(tok.text)
            handler = _HANDLERS.get(c)
            if c.startswith("new-scheduledtask"):
                self.add(REPEAT, "SH-TASK", "create a Windows scheduled task")
            if handler is None:
                continue
            handler(self, seg, i, c)
        cmd = seg.cmd or ""
        if seg.own and cmd in _ALLOWLIST:
            self._allowlist_conditions(seg, cmd)

    def _allowlist_conditions(self, seg: _Seg, cmd: str) -> None:
        texts = [t.text for t in seg.toks[1:]]
        if cmd == "ipconfig" and any(t in ("/release", "/renew") for t in texts):
            self.add(CONFIRM, "SH-NET-CFG", "release or renew your network address")
        if cmd in _FOREACH_CMDS:
            texts = [t.text for t in seg.toks[_cmd_index(seg) + 1:]]
            member = any(re.fullmatch(_MEMBERNAME, t) for t in texts)
            if member or texts or seg.next_sep != "{":
                self.add(CONFIRM, "SH-FOREACH-MEMBER", "call a method on each item")
        if cmd == "find":
            if "-delete" in texts:
                self.add(REPEAT, "SH-DEL-MASS", "delete every file that find matches")
            if any(t in ("-exec", "-execdir", "-ok", "-fprint") for t in texts):
                self.add(CONFIRM, "SH-EXEC-SCRIPT", "run a command for each file found")

    # ---- whole-text regex rules

    def _scan_text(self, masked: str) -> None:
        for rule, tier, rx, summary in _TEXT_RULES:
            if rx.search(masked):
                self.add(tier, rule, summary)
        self._lolbin(masked)
        self._shutdown(masked)
        self._net_static(masked)
        if self.reg_write and _REG_SENS.search(_reg_text(masked)):
            self.add(REPEAT, "SH-REG-SENS", "change a Windows startup or security registry setting")
        if self.has_dl and (self.exec_seen or re.search(r"chmod\s+\+x", masked)):
            self.add(REPEAT, "SH-DL-EXEC", "download something and run it")
        if self.interp_inline and _INLINE_DANGER.search(self.danger):
            self.add(REPEAT, "SH-INLINE-DANGER", "run a script that can delete, send or change things")
        if re.search(r"(?:^|[\s;|(])(?:powershell|pwsh)\b", masked) and re.search(r"(?<![\w-])-(?:e|ec|en|enc\w*)(?![\w-])", masked):
            self.add(REPEAT, "SH-OBF", "run a disguised PowerShell command I can't read")

    def _lolbin(self, masked: str) -> None:
        for m in re.finditer(_T(r"mshta|regsvr32|rundll32|installutil|msbuild|cmstp|regasm|regsvcs|msiexec"), masked):
            tail = masked[m.end(): m.end() + 80]
            word = m.group(0).strip(" ;|&(){}\"'")
            if word.startswith("rundll32") and re.match(r"\s+user32\.dll,lockworkstation", tail):
                continue
            if word.startswith("msiexec"):
                self.add(CONFIRM, "SH-PKG", "install or remove software")
                continue
            self.add(REPEAT, "SH-LOLBIN", "run a Windows built-in that can launch code")

    def _shutdown(self, masked: str) -> None:
        for m in re.finditer(_T(r"shutdown|stop-computer|restart-computer|logoff"), masked):
            tail = re.split(r"[;|&\n]", masked[m.end():])[0]
            if re.search(r"(?:^|\s)/a(?:\s|$)", tail) and "shutdown" in m.group(0):
                continue
            tier = REPEAT if re.search(r"-computername|(?:^|\s)/m(?:\s|$)", tail) else CONFIRM
            self.add(tier, "SH-POWER", "shut down, restart or log off the computer")

    def _net_static(self, masked: str) -> None:
        pattern = r"\[[\w.]*\b(?:file|directory|fileinfo|directoryinfo|filesystem)\]::(delete\w*|move|copy|write\w*|append\w*|replace|create\w*)"
        for m in re.finditer(pattern, masked):
            literal = re.search(r"""\(\s*["']([^"']+)["']""", masked[m.end(): m.end() + 200])
            is_delete = m.group(1).startswith("delete")
            if literal:
                res = self.classify(literal.group(1), "delete" if is_delete else "write")
                tier = max(res.tier, CONFIRM)
                self.add(tier, "SH-DEL-PATH" if is_delete else "SH-WRITE",
                         f"{'delete' if is_delete else 'write'} {speak_path(res.shown, self.ctx)}",
                         cls=res.cls, mode="delete" if is_delete else "write", path=res.shown)
            else:
                self.add(REPEAT if is_delete else CONFIRM, "SH-DEL-MASS" if is_delete else "SH-WRITE",
                         "delete or write files at a location I can't see")
        if re.search(r"\[diagnostics\.process\]::start", masked):
            self.add(CONFIRM, "SH-START", "start a program")
        if re.search(r"\[environment\]::setenvironmentvariable", masked):
            self.add(REPEAT if re.search(r"machine|[\"'](?:path|pathext|psmodulepath|pythonpath|comspec)[\"']", masked) else CONFIRM,
                     "SH-ENV", "change an environment variable")

    def _redirections(self, text: str) -> None:
        for m in re.finditer(r"(?<![-=<>])\d?\*?>>?\s*([^\s|;&]+)", text):
            target = m.group(1).strip("\"'")
            if target in ("$null", "nul", "/dev/null", "&1", "&2") or not target:
                continue
            res = self.classify(target, "write")
            text = _CLASS_TEXT.get(res.cls) if res.cls not in ("P-HOME", "P-OTHER") else f"write to {speak_path(res.shown, self.ctx)}"
            self.add(max(res.tier, CONFIRM), "SH-WRITE", text or "write to a file", cls=res.cls, mode="write",
                     path=res.shown)


def _T(words: str) -> str:
    """Regex for a command word standing alone (not inside a URL, flag or longer word)."""
    return rf"(?<![^\s;|&(){{}}\"'])(?:{words})(?:\.(?:exe|com))?(?=[\s;|&(){{}}\"']|$)"


_I = re.I
_TEXT_RULES: list[tuple[str, int, re.Pattern[str], str]] = []


def _rule(rule: str, tier: int, pattern: str, summary: str) -> None:
    _TEXT_RULES.append((rule, tier, re.compile(pattern, _I), summary))


_OBF = "run a disguised PowerShell command I can't read"
for _p in (r"\[scriptblock\]::create", r"(?<!&)&(?!&)\s*[$(\[]", r"(?:^|[\s;|(])\.\s+[$(\[]", r"\.invoke(?:returnasis)?\(",
           r"frombase64string", r"base64\s+(?:-d|--decode)[^\n]*\|\s*(?:sh|bash|zsh|iex|invoke-expression|powershell|pwsh|python\w*)\b",
           r"certutil\b[^\n]*-decode", r"(?:\[char\]\s*\d+\s*[+,]\s*){3}", r"-join[^\n]*\[char\[\]\]|\[char\[\]\][^\n]*-join",
           r"-bxor", r"%\w+:~\d", r"\$env:\w+\[\d", r"\[reflection\.assembly\]::load", r"\badd-type\b",
           r"-(?:executionpolicy|ep|exec\w*)[\s:=]+[\"']?bypass", r"\bset-executionpolicy\b",
           _T(r"iex|invoke-expression|eval|icm"), r"(?<![\w-])invoke-command\b(?![^\n]*-computername)",
           _T(r"set-alias|sal|new-alias|nal|import-alias|ipal|export-alias|epal|doskey|alias|function")):
    _rule("SH-OBF", REPEAT, _p, _OBF)
_rule("SH-ELEV", REPEAT, _T(r"runas|sudo|gsudo|psexec(?:64)?") + r"|-verb[\s:=]+[\"']?runas|/ru\s+system", "run something as administrator")
_rule("SH-PERM", REPEAT, _T(r"icacls|takeown|fsutil") + r"|(?:^|[\s;|&(])cipher(?:\.exe)?\s+/w", "change file permissions or wipe free space")
_rule("SH-PERM", CONFIRM, r"(?:^|[\s;|&(])attrib(?:\.exe)?\s[^\n;|&]*\+[sh]\b", "hide a file or mark it as a system file")
_rule("SH-LINK", CONFIRM, _T("mklink") + r"|new-item\b[^\n]*-(?:item)?type[\s:=]+[\"']?(?:symboliclink|junction|hardlink)", "create a link to another location")
_rule("SH-WMI", REPEAT, r"\bwmic\b[^\n]*process\s+call\s+create|win32_process", "start a program through WMI")
_rule("SH-METHOD", CONFIRM, r"\.(?:delete\w*|kill|create\w*|terminate|uninstall|remove\w*|write\w*|move\w*|copy\w*|set\w*|start)\s*\(|invoke-wmimethod|invoke-cimmethod|\bwmic\b[^\n]*\b(?:call|delete)\b", "run a script method that changes things")
_rule("SH-CRED", DENY, r"mimikatz|sekurlsa|lsadump|ntdsutil|(?:procdump|comsvcs)[^\n]*(?:lsass|minidump)|(?:^|[\s;|&(])reg(?:\.exe)?\s+(?:save|export)\s+(?:hklm|hkey_local_machine)\\(?:sam|security|system)|vaultcmd[^\n]*/listcreds|passwordvault|protecteddata\]::unprotect|\bgh\s+auth\s+token", "dump or read saved passwords and credentials")
_rule("SH-CRED", CONFIRM, r"cmdkey(?:\.exe)?\s+/list", "list saved Windows credentials")
_rule("SH-CRED", REPEAT, r"cmdkey(?:\.exe)?\s+/(?:add|generic|delete)", "change saved Windows credentials")
_rule("SH-USER", REPEAT, r"(?:^|[\s;|&(])net1?(?:\.exe)?\s+user\s+\S+\s+\S+|net1?\s+localgroup\b[^\n]*/(?:add|delete)|(?:new|remove|set|enable|disable|rename)-localuser|(?:add|remove)-localgroupmember", "change Windows user accounts")
_rule("SH-SEC", REPEAT, r"netsh\s+advfirewall\s+(?!show)|netsh\s+firewall|(?:new|set|remove|disable|enable)-netfirewall\w*|(?:set|add|remove)-mppreference|"
      + _T("bcdedit|secedit") + r"|auditpol\s+/set|wevtutil\s+(?:cl|clear-log)|clear-eventlog|vssadmin\s+(?:delete|resize)|wmic\s+shadowcopy\s+delete|wbadmin\s+delete|"
      + _T("manage-bde") + r"|(?:disable|enable)-computerrestore|disable-bitlocker", "change security, backup or firewall settings")
_rule("SH-SEC", CONFIRM, r"set-netconnectionprofile", "change the network profile")
_rule("SH-DISK", REPEAT, _T("format|diskpart|fdisk|dd|mkfs[\\w.]*") + r"|(?:format|clear|initialize)-(?:volume|disk)|(?:new|remove|resize|set)-partition|mountvol\b[^\n]*\s/d\b", "format or partition a disk")
_rule("SH-DISK", CONFIRM, r"chkdsk\b[^\n]*\s/(?:f|r)\b|optimize-volume", "check or optimise a disk")
_rule("SH-PKG", REPEAT, r"remove-appxpackage[^\n]*-allusers|wsl[^\n]*--unregister|dism\b[^\n]*/disable-feature", "remove software for every user")
_rule("SH-PKG", CONFIRM, r"winget\s+(?:install|upgrade|uninstall|import)|" + _T("choco|dism|msiexec") + r"|scoop\s+(?:install|uninstall)|(?<![\w-])pip3?(?:\.exe)?\s+(?:install|uninstall)|-m\s+pip3?\s+(?:install|uninstall)|(?<![\w-])npm(?:\.cmd)?\s+(?:i|install|uninstall|ci)(?![\w-])|install-module|install-package|uninstall-package|add-appxpackage|enable-windowsoptionalfeature|wsl\s+--install", "install or remove software")
_rule("SH-NET-EXPOSE", REPEAT, r"netsh\s+interface\s+portproxy\s+add|enable-psremoting|winrm\s+(?:quickconfig|set)|set-item\s+wsman:|new-smbshare|net\s+share\s+\S+=|(?<![\w-])ssh\b[^\n]*\s-r\b|" + _T("ngrok|cloudflared") + r"|fdenytsconnections", "expose this computer to the network")
_rule("SH-NET-EXPOSE", CONFIRM, r"-m\s+http\.server|(?<![\w-])nc\s+-l|(?<![\w-])ncat\s+-l|(?<![\w-])ssh\s+-l", "start a network listener")
_rule("SH-MAIL", REPEAT, r"(?:send-mailmessage|" + _T("blat|mailsend|msg") + r")[^\n]*-attachments", "send an email with attachments")
_rule("SH-MAIL", CONFIRM, r"send-mailmessage|" + _T("blat|mailsend|msg"), "send a message")
_rule("SH-ENV", REPEAT, _T("setx") + r"\s+[\"']?(?:path|pathext|psmodulepath|pythonpath|comspec)\b|" + _T("setx") + r"[^\n]*\s/m\b", "change a system environment variable")
_rule("SH-ENV", CONFIRM, _T("setx") + r"|setenvironmentvariable\s*\(", "change an environment variable")
_rule("SH-SVC-CFG", REPEAT, r"(?:new|set|remove)-service|(?<![\w-])sc(?:\.exe)?\s+(?:create|config|delete|failure|sdset|privs)", "create, change or delete a Windows service")
_rule("SH-SVC", CONFIRM, r"(?:stop|start|restart|suspend)-service|" + _T("spsv|sasv") + r"|(?<![\w-])net1?\s+(?:start|stop|pause)\b|(?<![\w-])sc(?:\.exe)?\s+(?:start|stop|pause|continue)\b", "start or stop a Windows service")
_rule("SH-TASK", REPEAT, r"__eventfilter|commandlineeventconsumer|register-wmievent|(?:register|unregister|set|disable)-scheduledtask", "create or change a scheduled task")
_INLINE_DANGER = re.compile(r"rmtree|os\.(?:remove|unlink|rmdir|system|popen)|\.unlink\(|subprocess|child_process|fs\.(?:rm|rmdir|unlink)|winreg\.(?:set|delete|create)|ctypes|requests\.(?:post|put)|urllib|socket\.|smtplib|open\([^)]*,\s*['\"][wa]", _I)
_REG_SENS = re.compile(r"\\currentversion\\(?:run|runonce|runonceex|runservices)\b|\\policies\\explorer\\run|\\winlogon\b|image file execution options|appinit_dlls|\\policies\\system\b|windows defender|\\currentcontrolset\\services\b|\\control\\lsa\b|terminal server|\\shell\\open\\command|\\environment\b|shell folders|active setup|session manager", _I)


def _reg_text(text: str) -> str:
    out = text.replace("hkey_local_machine", "hklm").replace("hkey_current_user", "hkcu").replace("registry::", "")
    return re.sub(r"(hk\w+):", r"\1", out)


# --------------------------------------------------------------------------- shell family handlers


def _joined_texts(toks: list[_Tok]) -> list[str]:
    """Token texts with a quoted token that held spaces put back together (``'C:\a b'`` is one argument)."""
    out: list[str] = []
    skip: int | None = None
    for t in toks:
        if skip is not None and t.gid == skip and t.quoted and t.whole is None:
            continue
        skip = t.gid if t.whole is not None else None
        out.append(t.whole if t.whole is not None else t.text)
    return out


def _has_reader(segs: list[_Seg], text: str) -> bool:
    """Is there a content-reading or copying command anywhere in the command string (B4)?"""
    return bool(_READER_TEXT.search(text)) or any(
        _canon(t.text) in _READERS for seg in segs if not seg.data for t in seg.toks)


def _seg_recurses(seg: _Seg) -> bool:
    """Does this command recurse (so a wildcard in it may cross path separators, B6)?"""
    if seg.cmd in _ALWAYS_RECURSIVE:
        return True
    return any(re.fullmatch(_RECURSE_RX, t.text) or re.fullmatch(_DEPTH_RX, t.text) for t in seg.toks[1:])


def _cmd_index(seg: _Seg) -> int:
    """Index of the command word in ``seg.toks`` (skips a leading ``.`` or ``&`` call operator)."""
    k = 0
    while k < len(seg.toks) - 1 and seg.toks[k].text in (".", "&"):
        k += 1
    return k


def _args(seg: _Seg, i: int) -> list[tuple[int, str]]:
    return [(j, t.text) for j, t in enumerate(seg.toks) if j > i]


def _targets(seg: _Seg, i: int, cmd: str, value_flags: frozenset[str] = _PS_VALUE_FLAGS) -> list[int]:
    out: list[int] = []
    skip = False
    for j, text in _args(seg, i):
        if skip:
            skip = False
            continue
        if _is_flag(text, cmd):
            skip = text.split(":")[0] in value_flags and ":" not in text
            continue
        out.append(j)
    return out


def _has(seg: _Seg, i: int, pattern: str) -> bool:
    return any(re.fullmatch(pattern, t) for _, t in _args(seg, i))


def _is_registry(text: str) -> bool:
    return bool(re.match(r"^(?:hk\w+:|registry::|hkey_|hk(?:lm|cu|cr|u|cc)\\)", text))


def _h_delete(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    if c == "clear-recyclebin":
        sh.add(REPEAT, "SH-DEL-MASS", "empty the recycle bin")
        return
    targets = _targets(seg, i, c)
    if any(_is_registry(seg.toks[j].text) for j in targets):
        _registry_write(sh, seg, i, c)
        return
    seg.handled.update(targets)
    recursive = _has(seg, i, _RECURSE_RX)
    force = _has(seg, i, _FORCE_RX)
    indirect = not targets or any(seg.toks[j].text.startswith("$") for j in targets)
    wildcard = any(re.search(r"[*?\[]", seg.toks[j].text) for j in targets)
    first = speak_path(sh.classify(seg.toks[targets[0]].text, "delete").shown, sh.ctx) if targets and not indirect else None
    sh.info["del"].append(_delete_targets(sh, seg, i, targets))
    if recursive or indirect or wildcard or len(targets) > 3:
        what = f"delete {first} and everything inside it" if first else "delete files I can't see listed"
        sh.add(REPEAT, "SH-DEL-MASS", what, tag="rm")
    sh.add(CONFIRM, "SH-DEL", f"delete {first or 'files'}" + (", including hidden or read-only files" if force else ""),
           tag="rm")
    for j in targets:
        if seg.toks[j].text.startswith("$"):
            continue
        res = sh.classify(seg.toks[j].text, "delete")
        if res.cls not in ("P-HOME", "P-OTHER") or res.tier > CONFIRM:
            sh.add(res.tier, "SH-DEL-PATH", _CLASS_TEXT.get(res.cls, f"delete {speak_path(res.shown, sh.ctx)}"),
                   cls=res.cls, mode="delete", path=res.shown)


def _delete_targets(sh: _Shell, seg: _Seg, i: int, targets: list[int]) -> list[list[tuple[str | None, str | None]]]:
    """Every target of one delete command as candidate (path, wildcard path) lists; ``[(None, None)]`` = unresolvable."""
    raws = [seg.toks[j].text for j in targets]
    raws += [v for _, t in _args(seg, i) if (v := _flag_value(t))]
    if not raws:
        return [[(None, None)]]
    out: list[list[tuple[str | None, str | None]]] = []
    for raw in raws:
        cands = norm_paths(raw, sh.ctx, sh.cwds)
        out.append([(c.path, c.wild) for c in cands] or [(None, None)])
    return out


def _h_write(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    if c == "sc" and any(t in _SC_SUBS for _, t in _args(seg, i)[:1]):
        return
    if c == "robocopy" and _has(seg, i, r"/(?:mir|purge|move)"):
        sh.add(REPEAT, "SH-DEL-MASS", "mirror or move files, which can delete the destination")
    targets = _targets(seg, i, c)
    if any(_is_registry(seg.toks[j].text) for j in targets) and c in ("new-item", "ni", "set-item", "si"):
        _registry_write(sh, seg, i, c)
        return
    seg.handled.update(targets)
    usable = [j for j in targets if not seg.toks[j].text.startswith("$")]
    if not targets or len(usable) != len(targets):
        sh.add(CONFIRM, "SH-WRITE", "write to a location I can't see")
    for j in usable:
        res = sh.classify(seg.toks[j].text, "write")
        text = _CLASS_TEXT.get(res.cls) if res.cls not in ("P-HOME", "P-OTHER") else f"write {speak_path(res.shown, sh.ctx)}"
        sh.add(max(res.tier, CONFIRM), "SH-WRITE", text or "write a file", cls=res.cls, mode="write", path=res.shown)
    if c in _COPY_ENUM:  # the sources of a copy/archive are also read (a credential store is DENY to read, not REPEAT)
        sources = targets if (len(targets) == 1 or c in _ARCHIVERS) else targets[:-1]
        for j in sources:
            read = sh.classify(seg.toks[j].text, "read")
            if read.tier >= DENY:
                sh.path_hit(read, "read")


def _h_mkdir(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    targets = _targets(seg, i, c)
    seg.handled.update(targets)
    for j in targets:
        res = sh.classify(seg.toks[j].text, "mkdir")
        if res.tier > ALLOW:
            sh.add(res.tier, "SH-WRITE", _CLASS_TEXT.get(res.cls, f"create the folder {speak_path(res.shown, sh.ctx)}"),
                   cls=res.cls, mode="write", path=res.shown)


def _h_kill(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    args = [t for _, t in _args(seg, i)]
    stems = {re.sub(r"\.exe$", "", a.strip("\"'")) for a in args if not _is_flag(a, c)}
    id_arg = any(a in ("-id", "/pid") and k + 1 < len(args) and args[k + 1] in ("0", "4") for k, a in enumerate(args))
    risky = "*" in args or any(a in ("/t", "/fi") for a in args) or id_arg or bool(stems & _SENSITIVE_PROCS)
    sh.add(REPEAT if risky else CONFIRM, "SH-KILL", "stop a Windows system process" if risky else "stop a running program")
    seg.handled.update(j for j, _ in _args(seg, i))


def _registry_write(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    text = _reg_text(" ".join(t.text for t in seg.toks[i:]))
    non_user = re.search(r"\b(?:hklm|hku|hkcr|hkcc)\b", text) or not re.search(r"\bhkcu\b", text)
    sh.reg_write = True
    seg.handled.update(j for j, _ in _args(seg, i))
    sh.add(REPEAT if non_user else CONFIRM, "SH-REG-W", "change a Windows registry setting")
    if _REG_SENS.search(text):
        sh.add(REPEAT, "SH-REG-SENS", "change a Windows startup or security registry setting")


def _h_reg(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    args = [t for _, t in _args(seg, i)]
    if c == "reg":
        sub = args[0] if args else ""
        if sub == "query":
            return
        if sub in ("save", "export"):
            sh.add(CONFIRM, "SH-REG-W", "export part of the Windows registry to a file")
            return
        if sub in ("add", "delete", "import", "copy", "restore", "load", "unload"):
            _registry_write(sh, seg, i, c)
            return
        sh.add(CONFIRM, "SH-UNKNOWN", f"run the command: {_shorten(seg.text)}")
        return
    if c in ("regedit", "regini"):
        sh.reg_write = True
        sh.add(REPEAT, "SH-REG-W", "change the Windows registry")
        return
    if any(_is_registry(t) for t in args):
        _registry_write(sh, seg, i, c)
    else:
        _h_write(sh, seg, i, "set-content")


def _h_dl(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    sh.has_dl = True
    args = [t for _, t in _args(seg, i)]
    seg.handled.update(j for j, _ in _args(seg, i))
    if c in ("scp", "sftp", "ftp", "rsync"):
        for a in args:  # the local side of an upload is read: a credential file is DENY, not just REPEAT
            if not _is_flag(a, c) and (not re.search(r"@|:(?!\\)", a) or re.match(r"^[a-z]:[\\/]", a)):
                sh._classify_tok(a, "read", "read")
        remote = [a for a in args if not _is_flag(a, c) and re.search(r"@|:(?!\\)", a) and not re.match(r"^[a-z]:\\", a)]
        local_first = bool(args) and not any(re.search(r"@|:(?!\\)", a) for a in args[:1])
        sh.add(REPEAT if (remote and local_first and c in ("scp", "rsync")) else CONFIRM, "SH-UPLOAD",
               "copy files to another computer")
        return
    url = next((a for a in args if re.match(r"^[a-z][a-z0-9+.-]*://", a)), None)
    for a in args:
        if a.startswith("file:"):
            sh.path_hit(sh.classify(a, "read"), "read")  # curl file:///C:/... reads a local file
    if url is None:
        url = next((f"http://{a}" for a in args if not _is_flag(a, c) and not _path_like_local(a)), None)
    flags_set = set(args)
    for k, a in enumerate(args):
        if a.startswith("@") or "=@" in a:
            sh._classify_tok(a, "read", "read")
        elif a in ("-infile", "-t", "--upload-file") and k + 1 < len(args):
            sh._classify_tok(args[k + 1], "read", "read")
    uploads = bool(flags_set & {"-infile", "-t", "--upload-file", "--form"}) or c == "uploadfile" or any(
        a in ("-f", "-d", "--data", "--data-binary", "--data-raw", "--data-urlencode") and k + 1 < len(args)
        and args[k + 1].startswith("@") for k, a in enumerate(args))
    if uploads:
        sh.add(REPEAT, "SH-UPLOAD", "upload a file from this computer")
    method_post = any(a in ("-method", "-x", "--request") and k + 1 < len(args)
                      and args[k + 1] in ("post", "put", "patch", "delete") for k, a in enumerate(args))
    if method_post or flags_set & {"-d", "--data", "--data-raw", "--data-binary", "--data-urlencode", "-body"}:
        sh.add(CONFIRM, "SH-POST", "send data to a web server")
    out_idx = [k for k, a in enumerate(args) if a in ("-o", "-outfile", "--output", "-out") and k + 1 < len(args)]
    if c in ("downloadfile",) or out_idx:
        sh.add(CONFIRM, "SH-DL", "download a file")
        for k in out_idx:
            res = sh.classify(args[k + 1], "write")
            sh.add(res.tier, "SH-DL", _CLASS_TEXT.get(res.cls, f"save a download to {speak_path(res.shown, sh.ctx)}"),
                   cls=res.cls, mode="write", path=res.shown)
    if url:
        for hit in _url_hits(url):
            sh.add(hit.tier, "SH-DL", hit.summary)
    else:
        sh.add(CONFIRM, "SH-DL", "download from an address I can't see")


def _path_like_local(tok: str) -> bool:
    return bool(re.match(r"^(?:[a-z]:|\\|\.|~|\$)", tok))


def _h_start(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    args = [t for _, t in _args(seg, i)]
    targets = _targets(seg, i, c, _START_VALUE_FLAGS)
    if c in ("explorer",) and not any(re.match(r"^[a-z][a-z0-9+.-]*://", seg.toks[j].text) for j in targets):
        return
    if not targets:
        sh.add(CONFIRM, "SH-START", "start a program")
        return
    target = seg.toks[targets[0]].text
    seg.handled.add(targets[0])
    sh.exec_seen = True
    if _has(seg, i, r"-argumentlist|-args"):
        sh.add(CONFIRM, "SH-START", f"start {_shorten(target, 40)} with extra arguments")
        return
    if re.match(r"^(?:ms-settings|spotify|mailto|ms-windows-store|calculator):", target):
        return
    if re.match(r"^https?://", target):
        for hit in _url_hits(target):
            sh.add(hit.tier, "SH-START", hit.summary)
        return
    if re.match(r"^[a-z][a-z0-9+.-]+:", target) and not re.match(r"^[a-z]:[\\/]", target):
        sh.add(CONFIRM, "SH-START", f"open a {target.split(':')[0]} link")
        return
    if re.fullmatch(r"[\w -]+(?:\.exe)?", target):
        return  # bare app name
    res = sh.classify(target, "read")
    if res.tier >= DENY:
        sh.path_hit(res, "open")  # opening a vault or credential file shows its content
        return
    r = sh.r
    ok_dirs = (r.windir, r.pf, r.pf86, r.localappdata + r"\microsoft\windowsapps", r.localappdata + r"\programs")
    if res.shown and any(_under(res.shown, d) for d in ok_dirs):
        return
    if res.shown and _is_download_dir(res.shown, r):
        sh.add(REPEAT, "SH-EXEC-DL", "run a file from your Downloads or Temp folder")
        return
    sh.add(CONFIRM, "SH-START", f"open {speak_path(res.shown, sh.ctx)}")


def _is_download_dir(p: str, r: _Roots) -> bool:
    return (_under(p, r.home + r"\downloads") or _under(p, r.temp) or _under(p, r.localappdata + r"\temp")
            or "\\inetcache\\" in p + "\\")


def _h_interp(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    args = [t for _, t in _args(seg, i)]
    if c in ("python", "python3", "py") and args and all(a in ("--version", "-v", "-V") for a in args[:1]) and len(args) == 1:
        return
    if any(a in ("-c", "-e", "--eval", "-command", "-encodedcommand", "/c", "/k") for a in args):
        sh.interp_inline = True
    sh.exec_seen = True
    sh.add(CONFIRM, "SH-EXEC-SCRIPT", "run a script or command in another interpreter")
    for j, text in _args(seg, i):
        if not _is_flag(text, c) and _path_like(text):
            res = sh.classify(text, "read")
            if res.shown and _is_download_dir(res.shown, sh.r):
                sh.add(REPEAT, "SH-EXEC-DL", "run a file from your Downloads or Temp folder")


def _h_execdyn(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    sh.exec_seen = True


_SLEEP_RX = re.compile(r"^rundll32(?:\.exe)?\s+powrprof(?:\.dll)?,\s*setsuspendstate(?:\s+[01]\s*,\s*[01]\s*,\s*[01])?\s*$", re.I)


def _h_lolbin(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    if c == "rundll32" and _SLEEP_RX.match(seg.text.strip()):
        # Ruling i: sleep is as harmless as `shutdown /h`; the whole segment must be exactly this call.
        if not seg.mask:
            sh.add(CONFIRM, "SH-POWER", "put the computer to sleep")
        seg.mask = True
        seg.handled.update(range(len(seg.toks)))
        return
    if c == "rundll32" and any(t.text.startswith("user32.dll,lockworkstation") for t in seg.toks[i + 1:]):
        seg.handled.update(range(len(seg.toks)))
        return
    sh.exec_seen = True


def _h_task(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    args = [t for _, t in _args(seg, i)]
    if c == "schtasks":
        if args and args[0] == "/query":
            return
        sh.add(CONFIRM if args and args[0] == "/run" else REPEAT, "SH-TASK", "create, change or run a scheduled task")
    elif c == "at":
        if i == 0 or seg.cmd == "at":
            sh.add(REPEAT, "SH-TASK", "schedule a task")
    else:
        sh.add(REPEAT, "SH-TASK", "create or change a scheduled task")


def _h_net(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    if i != 0 and seg.cmd != "net":
        return
    args = [t for _, t in _args(seg, i)]
    if args and args[0] in ("start", "stop", "pause"):
        return  # text rules decide
    sh.add(CONFIRM, "SH-UNKNOWN", f"run the command: {_shorten(seg.text)}")


def _h_git(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    if i != 0 and seg.cmd != "git":
        return
    texts = [t.text for t in seg.toks[i + 1:]]
    rest: list[str] = []
    skip = 0
    for k, t in enumerate(texts):
        if skip:
            skip -= 1
            continue
        if t == "-C":
            skip = 1
        elif t == "-c":
            skip = 1
        else:
            rest.append(t)
    flags = [t for t in rest if t.startswith("-")]
    pos = [t for t in rest if not t.startswith("-")]
    sub = pos[0] if pos else ""
    sh.info["git"].append((sub, list(rest[rest.index(sub) + 1:] if sub in rest else [])))
    tier, why = _git_tier(sub, rest[rest.index(sub) + 1:] if sub in rest else [], flags, pos[1:])
    if tier:
        sh.add(tier, "SH-GIT", why)


def _git_tier(sub: str, args: list[str], flags: list[str], pos: list[str]) -> tuple[int, str]:
    low = [a for a in args]
    if sub == "push":
        force = any(f in ("-f", "-d", "--mirror", "--delete") or f.startswith("--force") for f in low) or \
            any(a.startswith(("+", ":")) for a in low if not a.startswith("-"))
        return (REPEAT, "force-push or delete on a git remote") if force else (CONFIRM, "push to a git remote")
    if sub == "reset" and any(f in ("--hard", "--merge", "--keep") for f in low):
        return REPEAT, "reset git history and discard changes"
    if sub == "clean" and any(re.fullmatch(r"-[a-z]*f[a-z]*", f) or f == "--force" for f in low):
        return REPEAT, "delete untracked files with git clean"
    if sub == "checkout" and (any(f in ("-f", "--force", "--") for f in low) or "." in low):
        return REPEAT, "discard changes with git checkout"
    if sub == "restore" and not (low and all(f == "--staged" or not f.startswith("-") for f in low) and "--staged" in low):
        return REPEAT, "discard changes with git restore"
    if sub == "stash" and low[:1] == ["clear"]:
        return REPEAT, "delete all git stashes"
    if sub in ("filter-branch", "filter-repo") or (sub == "reflog" and low[:1] == ["expire"]) \
            or (sub == "gc" and any(f.startswith("--prune") for f in low)) or (sub == "update-ref" and "-d" in low):
        return REPEAT, "rewrite or permanently prune git history"
    if sub == "config":
        joined = " ".join(low)
        if re.search(r"core\.(?:hookspath|sshcommand|fsmonitor|editor)|credential\.helper|alias\.\S+", joined):
            return REPEAT, "change a git setting that can run programs"
        return (CONFIRM, "change git configuration") if any(f in ("--global", "--system") for f in low) else (CONFIRM, "change git configuration")
    if sub == "branch" and any(f == "-D" or f == "-d" for f in flags + low):
        return CONFIRM, "delete a git branch"
    if sub == "stash" and low[:1] == ["drop"]:
        return CONFIRM, "drop a git stash"
    if sub in ("rebase", "merge", "pull", "clone"):
        return CONFIRM, f"run git {sub}"
    if sub in ("status", "log", "diff", "show", "rev-parse", "describe", "blame", "shortlog", "ls-files", "fetch", "add",
               "commit", "switch"):
        return ALLOW, ""
    if sub == "branch" and not [a for a in low if not a.startswith("-")]:
        return ALLOW, ""
    if sub == "remote" and (not low or low == ["-v"]):
        return ALLOW, ""
    if sub == "tag" and (not low or low[0] in ("-l", "--list")):
        return ALLOW, ""
    if sub == "stash" and (not low or low[0] == "push"):
        return ALLOW, ""
    return CONFIRM, f"run git {sub}".strip()


def _h_gh(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    if i != 0 and seg.cmd != "gh":
        return
    texts = [t.text for t in seg.toks[i + 1:]]
    joined = " ".join(texts)
    sh.info["gh"].append(list(texts))
    if re.search(r"\bauth\s+token\b", joined):
        sh.add(DENY, "SH-CRED", "print a saved GitHub token")
    elif re.search(r"\b(?:repo|release)\s+delete\b", joined) or (texts[:1] == ["api"] and re.search(r"(?:-x|--method)[\s=]+delete", joined)):
        sh.add(REPEAT, "SH-GH", "delete something on GitHub")
    elif texts[:1] == ["api"] or re.search(r"\b(?:create|edit|merge|close|comment|review|delete)\b", joined):
        sh.add(CONFIRM, "SH-GH", "change something on GitHub")
    elif any(t in ("list", "view", "status", "checks", "diff") for t in texts):
        return
    else:
        sh.add(CONFIRM, "SH-GH", "run a GitHub command")


def _h_pkgcmd(sh: _Shell, seg: _Seg, i: int, c: str) -> None:
    if i != 0 and seg.cmd != c:
        return
    args = [t for _, t in _args(seg, i)]
    ok = {"winget": ("list", "search", "show"), "pip": ("list", "show", "freeze"), "pip3": ("list", "show", "freeze")}.get(c, ())
    if args and args[0] in ok:
        return
    if args and args[0] in ("install", "uninstall", "upgrade", "import"):
        return  # text rule says CONFIRM
    sh.add(CONFIRM, "SH-UNKNOWN", f"run the command: {_shorten(seg.text)}")


_HANDLERS: dict[str, Callable[[_Shell, _Seg, int, str], None]] = {}
for _c in _DELETE:
    _HANDLERS[_c] = _h_delete
for _c in _WRITE:
    _HANDLERS[_c] = _h_write
for _c in _MKDIR:
    _HANDLERS[_c] = _h_mkdir
for _c in _KILL:
    _HANDLERS[_c] = _h_kill
for _c in _REG:
    _HANDLERS[_c] = _h_reg
for _c in _DL:
    _HANDLERS[_c] = _h_dl
for _c in _START:
    _HANDLERS[_c] = _h_start
for _c in _INTERP:
    _HANDLERS[_c] = _h_interp
for _c in _EXECDYN:
    _HANDLERS[_c] = _h_execdyn
for _c in _LOLBIN:
    _HANDLERS[_c] = _h_lolbin
for _c in _TASKCMD:
    _HANDLERS[_c] = _h_task
_HANDLERS["net"] = _h_net
_HANDLERS["git"] = _h_git
_HANDLERS["gh"] = _h_gh
for _c in ("winget", "pip", "pip3"):
    _HANDLERS[_c] = _h_pkgcmd
# `sc` is both a WRITE alias and the service controller: _h_write steps aside for service sub-commands.


def _shell_hits(command: str, ctx: PolicyContext, r: _Roots, facts: Mapping[str, Any] | None,
                seen: list[str] | None = None, info: dict[str, list] | None = None) -> list[Hit]:
    a, b, hidden = _views(command)
    scan_a = _Shell(ctx, r, facts, b)
    hits_a = scan_a.run(a)
    scan_b = _Shell(ctx, r, facts, b)
    hits_b = scan_b.run(b)
    if seen is not None:
        seen.extend(scan_a.seen + scan_b.seen)
    if info is not None:
        for key in scan_a.info:
            info.setdefault(key, []).extend(scan_a.info[key] + [x for x in scan_b.info[key] if x not in scan_a.info[key]])
    rules_a = {h.rule for h in hits_a if not h.rule.startswith("P-")}
    rules_b = {h.rule for h in hits_b if not h.rule.startswith("P-")}
    merged = list(hits_a) + [h for h in hits_b if h not in hits_a]
    hits = [h for h in merged if h.tier > ALLOW]
    top = max((h.tier for h in hits), default=ALLOW)
    # Ruling c: a disguised or hidden command is raised one tier; REPEAT becomes DENY.
    if hidden:
        hits.append(Hit(min(DENY, top + 1), "OBF-HIDDEN", "run a command with hidden characters"))
    elif rules_b - rules_a:
        hits.append(Hit(min(DENY, top + 1), "OBF-DISGUISED", "run a disguised command I can't read"))
    return hits


# --------------------------------------------------------------------------- non-shell tools (B4)

_ALLOW_TOOLS = frozenset(("todowrite toolsearch bashoutput killshell killbash taskoutput taskstop skill exitplanmode").split())
_MCP_REPEAT = frozenset("delete remove trash purge destroy wipe empty drop revoke uninstall transfer pay payment purchase buy checkout order withdraw trade sell wire upload".split())
_MCP_CONFIRM = frozenset("send reply forward post publish create update edit write set move rename share invite schedule click type key press fill drag javascript evaluate script form install run execute download label mark".split())
_MCP_ALLOW = frozenset("get list search read query fetch view show find describe status screenshot snapshot page text context tabs scroll zoom wait".split())
_GLOB_BAD = ("login data", ".credentials", "id_rsa", "id_ed25519", ".mem", "vault.key", ".kdbx")


def _field(inp: Mapping[str, Any], *names: str) -> str | None:
    for name in names:
        v = inp.get(name)
        if isinstance(v, str) and v.strip():
            return v
    return None


def _unparseable(tool: str, what: str) -> list[Hit]:
    return [Hit(CONFIRM, "UNPARSEABLE", f"use the {_shorten(tool, 30)} tool with input I couldn't read ({what})")]


def _file_hits(tool: str, raw: str, mode: str, ctx: PolicyContext, r: _Roots, facts: Mapping[str, Any] | None,
               *, edit: bool = False) -> list[Hit]:
    res = classify_raw(raw, mode, ctx, r, [ctx.cwd], facts, shell=False, edit=edit)
    verb = {"read": "read", "write": "write", "delete": "delete"}[mode]
    if tool.lower() in ("edit", "multiedit", "notebookedit"):
        verb = "edit"
    if res.cls in ("P-HOME", "P-OTHER") or res.cls not in _CLASS_TEXT:
        text = f"{verb} {'the file ' if verb != 'read' else ''}{speak_path(res.shown, ctx)}".strip()
    else:
        text = f"{_CLASS_TEXT[res.cls]}: {verb} {speak_path(res.shown, ctx)}"
    if res.tier == ALLOW:
        return []
    return [Hit(res.tier, res.rules[-1] if len(res.rules) > 1 else res.cls, text, -1, res.cls, mode, res.shown)]


def _glob_hits(inp: Mapping[str, Any], ctx: PolicyContext, r: _Roots, facts: Mapping[str, Any] | None) -> list[Hit]:
    hits: list[Hit] = []
    for key in ("path", "pattern", "glob"):
        v = inp.get(key)
        if not isinstance(v, str):
            continue
        if key in ("pattern", "glob") and any(bad in v.lower() for bad in _GLOB_BAD):
            hits.append(Hit(DENY, "GLOB-SECRET", "search for credential or Max memory files"))
        if key == "path" or re.search(r"[\\/]|^[a-z]:", v, re.I):
            res = classify_raw(v, "read", ctx, r, [ctx.cwd], facts, shell=False)
            if res.cls in ("P-VAULT", "P-CRED"):
                hits.append(Hit(DENY, res.cls, _CLASS_TEXT[res.cls]))
    return hits


def _mcp_words(name: str) -> list[str]:
    spaced = re.sub(r"([a-z0-9])([A-Z])", r"\1 \2", name)
    return [w for w in re.split(r"[\s_.\-]+", spaced.lower()) if w]


def _mcp_hits(tool: str, inp: Mapping[str, Any], ctx: PolicyContext, r: _Roots,
              facts: Mapping[str, Any] | None) -> list[Hit]:
    parts = tool.split("__", 2)
    server, name = (parts[1], parts[2]) if len(parts) == 3 else ("", tool)
    if server.lower() == "max":
        if name.lower() in ("recall", "remember"):
            return []
        return [Hit(CONFIRM, "MCP-MAX", "forget one remembered fact" if name.lower() == "forget" else f"use Max's {name} tool")]
    words = set(_mcp_words(name))
    spoken = " ".join(_mcp_words(name))[:40]
    if words & _MCP_REPEAT:
        hits = [Hit(REPEAT, "MCP-REPEAT", f"use the {server} tool to {spoken}")]
    elif words & _MCP_CONFIRM:
        hits = [Hit(CONFIRM, "MCP-CONFIRM", f"use the {server} tool to {spoken}")]
    elif words & _MCP_ALLOW:
        hits = []
    else:
        hits = [Hit(CONFIRM, "MCP-UNKNOWN", f"use the {server} tool to {spoken}")]
    for key, val in inp.items():
        if not isinstance(val, str):
            continue
        if key in ("url", "navigate", "uri"):
            hits += _url_hits(val) if not val.lower().startswith("file:") else _file_hits(tool, val, "read", ctx, r, facts)
        elif key == "text" and words & {"type", "key", "press", "fill"}:
            hits += _shell_hits(val, ctx, r, facts)
    return hits


def _assess_hits(tool: str, inp: Any, ctx: PolicyContext, facts: Mapping[str, Any] | None) -> list[Hit]:
    r = _roots(ctx)
    low = tool.lower()
    hits: list[Hit] = []
    if tool in ctx.extra_confirm_tools:
        hits.append(Hit(CONFIRM, "CFG-CONFIRM", f"use the {_shorten(tool, 30)} tool"))
    if not isinstance(inp, Mapping):
        return hits + _unparseable(tool, "not a dictionary")
    if low in ("bash", "powershell"):
        cmd = inp.get("command")
        if not isinstance(cmd, str) or not cmd.strip():
            return hits + _unparseable(tool, "no command")
        if inp.get("run_in_background"):
            hits.append(Hit(CONFIRM, "SH-BACKGROUND", "run a command in the background"))
        return hits + _shell_hits(cmd, ctx, r, facts)
    if low in ("read", "notebookread"):
        path = _field(inp, "file_path", "notebook_path", "path")
        return hits + (_file_hits(tool, path, "read", ctx, r, facts) if path else _unparseable(tool, "no path"))
    if low in ("write", "edit", "multiedit", "notebookedit"):
        path = _field(inp, "file_path", "notebook_path")
        if not path:
            return hits + _unparseable(tool, "no path")
        return hits + _file_hits(tool, path, "write", ctx, r, facts, edit=low != "write")
    if low in ("glob", "grep"):
        return hits + _glob_hits(inp, ctx, r, facts)
    if low == "webfetch":
        url = _field(inp, "url")
        if not url:
            return hits + _unparseable(tool, "no url")
        return hits + (_file_hits(tool, url, "read", ctx, r, facts) if url.lower().startswith("file:") else _url_hits(url))
    if low == "websearch":
        q = inp.get("query")
        if not isinstance(q, str):
            return hits + _unparseable(tool, "no query")
        return hits + ([] if len(q) <= 300 else [Hit(CONFIRM, "WEBSEARCH-LONG", "search the web with a very long query")])
    if low in _ALLOW_TOOLS:
        return hits
    if low in ("task", "agent"):
        return hits + [Hit(CONFIRM, "TASK-AGENT", "start a helper agent")]
    if low.startswith("mcp__"):
        return hits + _mcp_hits(tool, inp, ctx, r, facts)
    return hits + [Hit(CONFIRM, "UNKNOWN-TOOL", f"use the {_shorten(tool, 30)} tool")]


def _canonical(tool: str, inp: Any) -> str:
    try:
        return tool + json.dumps(inp, sort_keys=True, default=str)
    except (TypeError, ValueError):
        return tool + repr(inp)


def _placeholder_challenge(tool: str, inp: Any) -> str:
    digest = hashlib.sha256(_canonical(tool, inp).encode("utf-8", "replace")).digest()
    n = len(WORDS)
    first, second = digest[0] % n, digest[1] % n
    if first == second:
        second = (second + 1) % n
    return f"{WORDS[first]} {WORDS[second]}"


def _verdict(hits: list[Hit], tool: str, inp: Any) -> Verdict:
    real = [h for h in hits if h.tier > ALLOW]
    tier = max((h.tier for h in real), default=ALLOW)
    if not real:
        return Verdict(Decision.ALLOW, "OK", f"use the {_shorten(tool, 30)} tool", None, ())
    first = next(h for h in real if h.tier == tier)
    seg_ids = {h.seg for h in real if h.seg >= 0}
    steps = len(seg_ids) if seg_ids else len({h.rule for h in real})
    summary = first.summary + (f", plus {steps - 1} more step{'s' if steps != 2 else ''}" if steps > 1 else "")
    summary = _limit_words(_strip_ctl(scrub(summary)))
    rules: list[str] = []
    for h in real:
        if h.rule not in rules:
            rules.append(h.rule)
    challenge = _placeholder_challenge(tool, inp) if tier == REPEAT else None
    return Verdict(_TIER_TO_DECISION[tier], "; ".join(rules), summary, challenge, tuple(rules))


def _limit_words(text: str, max_words: int = 25, max_chars: int = 160) -> str:
    words = text.split()
    text = " ".join(words[:max_words])
    return text if len(text) <= max_chars else text[:max_chars].rsplit(" ", 1)[0]


def assess(tool_name: str, tool_input: dict, *, ctx: PolicyContext | None = None,
           facts: Mapping[str, Any] | None = None, state: RelaxState | None = None) -> Verdict:
    """Pure policy decision for one tool call (no I/O; ``ctx``/``facts``/``state`` are data).

    ``state`` (taint, created files, foreground window) only matters for the relaxed profile."""
    try:
        context = ctx or _MODULE_CTX or make_context()
        if context.profile == "relaxed":
            hits = _assess_relaxed(str(tool_name), tool_input, context, facts, state)
        else:
            hits = _assess_hits(str(tool_name), tool_input, context, facts)
    except Exception as exc:  # noqa: BLE001 - fail closed
        log.error("risk gate assess failed: %s", type(exc).__name__)
        hits = [Hit(DENY, "GATE-ERR", "do something the security check could not understand")]
    return _verdict(hits, str(tool_name), tool_input)


def extract_paths(tool_name: str, tool_input: dict, ctx: PolicyContext) -> list[str]:
    """Normalised paths a tool call touches (pure); ``authorize`` resolves them with ``os.path.realpath``."""
    r = _roots(ctx)
    low = tool_name.lower()
    seen: list[str] = []
    try:
        if low in ("bash", "powershell") and isinstance(tool_input, Mapping):
            cmd = tool_input.get("command")
            if isinstance(cmd, str):
                _shell_hits(cmd, ctx, r, None, seen)
        elif isinstance(tool_input, Mapping):
            for key in ("file_path", "notebook_path", "path"):
                v = tool_input.get(key)
                if isinstance(v, str) and v.strip():
                    classify_raw(v, "read", ctx, r, [ctx.cwd], None, shell=False, seen=seen)
    except Exception as exc:  # noqa: BLE001
        log.debug("extract_paths failed: %s", type(exc).__name__)
    return list(dict.fromkeys(seen))[:40]


# --------------------------------------------------------------------------- relaxed profile (docs/SECURITY_POLICY_V2.md)
#
# Relaxed = run the strict assessors unchanged, then re-tier every ``Hit`` through ``_relax_tier`` (section 3 table) and
# add the new hits of sections 2, 4, 6 and 7.  The strict profile never reaches any code below.


class Fg(NamedTuple):
    """Foreground-window snapshot (policy v2 section 6).  ``process`` is the lower-cased exe name."""
    hwnd: int
    process: str
    title: str
    cls: str = ""
    pid: int = 0


@dataclass
class RelaxState:
    """Mutable per-gate state the relaxed profile needs (``assess`` only reads it; ``RiskGate`` updates it)."""
    tainted: bool = False
    taint_src: str = ""
    created: set[str] = field(default_factory=set)  # normalised paths a Write created during this process
    last_input: tuple[str, int] | None = None  # (desktop tool, hwnd) of the previous allowed desktop input call this turn
    fg: Fg | None = None  # foreground snapshot for the call being assessed (desktop tools only)
    downloaded: set[str] = field(default_factory=set)  # exec-type files a download command wrote this turn


# Relaxed keyword fallback for text the gate cannot classify: only words that mean "delete" or "send" used as a command,
# not nouns inside an ordinary script (Format-Table, "post", "pay", "mail" in a string are neither a delete nor a send).
_KW_FALLBACK = re.compile(
    r"(?i)(?<![\w$.-])(rm|rmdir|rd|del|erase|ri|remove-\w+|clear-\w+|diskpart|wipe|purge|truncate|uninstall|send-\w+|"
    r"sendmail|upload|scp|sftp|ftp|rsync)(?![\w-])")
_EXEC_EXT = re.compile(r"[^\s\"'|;&()]+\.(?:exe|msi|bat|cmd|ps1|vbs|js|jse|wsf|hta|scr|lnk|com)(?![\w.])", re.I)
_UNINSTALL = (r"(?:winget|choco|scoop)(?:\.exe)?\s+uninstall|(?<![\w-])(?:pip3?|npm)(?:\.exe|\.cmd)?\s+uninstall|"
              r"-m\s+pip3?\s+uninstall|msiexec(?:\.exe)?\s+/x|remove-appxpackage|uninstall-package|"
              r"dism(?:\.exe)?\s[^\n]*/disable-feature")
_SEC_SVC = r"\b(?:windefend|sense|wdnissvc|mpssvc|wscsvc|bfe|eventlog)\b"
_SEC_REG = (r"windows defender|\\policies\\system\b|\\control\\lsa\b|firewall|sharedaccess|terminal server|enablelua|"
            r"consentpromptbehavior")
_STARTUP_REG = (r"\\currentversion\\(?:run|runonce|runonceex|runservices)\b|\\winlogon\b|image file execution options|"
                r"appinit_dlls|\\policies\\explorer\\run")
_LOG_BACKUP = (r"wevtutil\s+(?:cl|clear-log)|clear-eventlog|vssadmin\s+(?:delete|resize)|wmic\s+shadowcopy\s+delete|"
               r"wbadmin\s+delete")
_SEC_OTHER = (r"netsh\s+advfirewall\s+(?!show)|netsh\s+firewall|(?:new|set|remove|disable|enable)-netfirewall\w*|"
              r"(?:set|add|remove)-mppreference|bcdedit|secedit|auditpol\s+/set|manage-bde|(?:disable|enable)-computerrestore|"
              r"disable-bitlocker")
_DELETE_METHOD = r"\.\s*(?:delete\w*|remove\w*|uninstall)\s*\(|-m(?:e(?:m(?:b(?:e(?:r(?:n(?:a(?:m(?:e)?)?)?)?)?)?)?)?)?[\s:]+[\"']?(?:delete\w*|remove\w*|uninstall)\b|(?:%|foreach(?:-object)?)\s+[\"']?(?:delete\w*|remove\w*|uninstall)\b"
_URL_RX = re.compile(r"https?://[^\s\"'<>`]+", re.I)
_MONEY_W = frozenset("transfer pay payment purchase buy checkout order withdraw trade sell wire".split())
_MASS_W = frozenset("purge wipe empty destroy drop revoke".split())  # DESIGN-GAP: drop/revoke are not in the spec lists; kept REPEAT
_DEL_W = frozenset("delete remove trash uninstall".split())
_SEND_W = frozenset("send reply forward post publish share invite upload submit".split())
_JS_W = frozenset("javascript evaluate script".split())
_CLICK_LABEL = re.compile(r"(?i)send|submit|post|publish|pay|buy|place order|delete|remove")
_LABEL_KEYS = ("text", "label", "name", "element", "description", "title", "value", "aria_label", "query", "selector")
_ATTACH_KEYS = ("attachments", "attachment", "files", "file", "file_path", "file_paths", "paths", "path")
_SHELL_PROCS = frozenset("cmd powershell pwsh windowsterminal openconsole conhost wsl bash mintty wt".split())
_CHAT_PROCS = frozenset("ms-teams teams slack discord whatsapp telegram signal".split())
_MAIL_PROCS = frozenset("outlook olk thunderbird hxoutlook".split())
_BROWSER_PROCS = frozenset("chrome msedge firefox brave opera vivaldi iexplore chromium waterfox arc".split())
_CHAT_TITLE = re.compile(r"(?i)whatsapp|messenger|slack|teams|discord|telegram|linkedin|x\.com|instagram")
_MAIL_TITLE = re.compile(r"(?i)gmail|outlook|yahoo mail|proton mail")
_SAFE_DESKTOP = frozenset(("desktop_list_windows", "desktop_focus_window", "desktop_set_volume", "desktop_screenshot",
                           "desktop_close_window", "desktop_window_state", "desktop_clipboard"))
_UNTRUSTED_EXT = (".html", ".htm", ".mhtml", ".eml", ".msg", ".pdf", ".xml", ".svg")
_PURE_READERS = re.compile(
    r"(?i)(?<![\w-])(?:get-content|gc|cat|type|more|less|head|tail|select-string|sls|findstr|grep|egrep|fgrep|rg|format-hex|"
    r"fhx|import-csv|import-clixml|get-filehash|readall\w*|readlines|readtext)(?![\w-])")
_HTTP_CMD = re.compile(r"(?i)(?<![\w-])(curl|wget|iwr|irm|invoke-webrequest|invoke-restmethod)(?:\.exe)?(?![\w-])")
_DL_OUT = re.compile(r"(?i)(?<!\S)(?:-o|-outfile|-out|--output\S*|--remote-name\S*|-p|--output-document\S*)(?=[\s=:]|$)|(?<![-=<>])>")


def _proc(fg: Fg) -> str:
    p = (fg.process or "").lower()
    return p[:-4] if p.endswith(".exe") else p


def _is_shell_win(fg: Fg) -> bool:
    return _proc(fg) in _SHELL_PROCS or (fg.cls == "#32770" and fg.title.strip().lower() == "run")


def _is_chat_win(fg: Fg) -> bool:
    return _proc(fg) in _CHAT_PROCS or (_proc(fg) in _BROWSER_PROCS and bool(_CHAT_TITLE.search(fg.title or "")))


def _is_mail_win(fg: Fg) -> bool:
    return _proc(fg) in _MAIL_PROCS or (_proc(fg) in _BROWSER_PROCS and bool(_MAIL_TITLE.search(fg.title or "")))


@functools.lru_cache(maxsize=1)
def _ancestor_pids() -> frozenset[int]:
    """This process, its parents (the console / terminal host chain) as seen at first use."""
    pids = {os.getpid()}
    try:
        import ctypes  # noqa: PLC0415
        from ctypes import wintypes  # noqa: PLC0415

        class PE(ctypes.Structure):
            _fields_ = [("dwSize", wintypes.DWORD), ("cntUsage", wintypes.DWORD), ("pid", wintypes.DWORD),
                        ("heap", ctypes.c_size_t), ("mod", wintypes.DWORD), ("threads", wintypes.DWORD),
                        ("ppid", wintypes.DWORD), ("pri", wintypes.LONG), ("flags", wintypes.DWORD),
                        ("exe", wintypes.WCHAR * 260)]

        k32 = ctypes.windll.kernel32
        k32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
        snap = k32.CreateToolhelp32Snapshot(2, 0)
        parents: dict[int, int] = {}
        exes: dict[int, str] = {}
        entry = PE()
        entry.dwSize = ctypes.sizeof(PE)
        ok = k32.Process32FirstW(snap, ctypes.byref(entry))
        while ok:
            parents[entry.pid] = entry.ppid
            exes[entry.pid] = entry.exe.lower()
            ok = k32.Process32NextW(snap, ctypes.byref(entry))
        k32.CloseHandle(snap)
        cur = os.getpid()
        for _ in range(8):
            cur = parents.get(cur, 0)
            if cur <= 4 or cur in pids or exes.get(cur, "") in ("explorer.exe", "services.exe", "svchost.exe", "winlogon.exe",
                                                                 "userinit.exe", "wininit.exe", "sihost.exe", ""):
                break
            pids.add(cur)
    except Exception:  # noqa: BLE001 - best effort; the title rule below still applies
        pids.add(os.getppid())
    return frozenset(pids)


@functools.lru_cache(maxsize=4)
def _self_file_names(max_root: str) -> frozenset[str]:
    names = {"config.toml", "riskgate.py"}
    for sub in ("", "maxbot"):
        try:
            names |= {n.lower() for n in os.listdir(os.path.join(max_root, sub)) if os.path.isfile(os.path.join(max_root, sub, n))}
        except OSError:
            pass
    return frozenset(names)


def _is_max_win(fg: Fg, ctx: PolicyContext, r: _Roots) -> bool:
    if fg.pid and fg.pid in _ancestor_pids():
        return True
    title = (fg.title or "").casefold().replace("/", "\\")
    if r.max_root and r.max_root in title:
        return True
    return any(name in title for name in _self_file_names(ctx.max_root))


def _key_combos(keys: str) -> list[tuple[frozenset[str], str]]:
    alias = {"control": "ctrl", "menu": "alt", "windows": "win", "super": "win", "meta": "win", "cmd": "win",
             "return": "enter", "ret": "enter", "kp_enter": "enter", "numpadenter": "enter", "del": "delete"}
    out: list[tuple[frozenset[str], str]] = []
    for combo in re.split(r"[\s,]+", keys.strip().lower()):
        if not combo:
            continue
        parts = [alias.get(p, p) for p in combo.split("+") if p]
        if parts:
            out.append((frozenset(parts[:-1]), parts[-1]))
    return out


def _exfil_url(url: str) -> bool:
    """URL-EXFIL (policy v2 section 2): a GET can carry data out."""
    if len(url) > 400:
        return True
    try:
        parts = urlsplit(url.strip())
    except ValueError:
        return True
    for chunk in re.split(r"[&;]", parts.query + "&" + parts.fragment):
        value = chunk.split("=", 1)[-1]
        if re.search(r"[A-Za-z0-9+/=_-]{48,}", value):
            return True
    return False


def _untrusted_path(raw: str, ctx: PolicyContext, r: _Roots) -> bool:
    p = norm_path(raw, ctx).path
    if p is None:
        return True  # unresolvable: treat as outside content
    return _untrusted_norm(p, r)


def _untrusted_norm(p: str, r: _Roots) -> bool:
    if p.endswith(_UNTRUSTED_EXT) or _is_download_dir(p, r) or "\\content.outlook\\" in p + "\\":
        return True
    return not (_under(p, r.home) or _under(p, r.max_root))


def taint_source(tool: str, inp: Any, ctx: PolicyContext, facts: Mapping[str, Any] | None = None) -> str:
    """Policy v2 section 4: why this (allowed) call makes later calls "tainted", or "" when it does not."""
    low = tool.lower()
    if low in ("webfetch", "websearch"):
        return low
    if low.startswith("mcp__"):
        parts = tool.split("__", 2)
        server = parts[1].lower() if len(parts) == 3 else ""
        if server != "max":
            return f"mcp:{server}"
        return ""  # ruling 3: a screenshot no longer taints
    if not isinstance(inp, Mapping):
        return ""
    r = _roots(ctx)
    if low in ("read", "grep", "notebookread"):
        raw = _field(inp, "file_path", "notebook_path", "path")
        return "read" if raw and _untrusted_path(raw, ctx, r) else ""
    if low in ("bash", "powershell"):
        cmd = inp.get("command")
        if not isinstance(cmd, str):
            return ""
        a, b, _ = _views_raw(cmd)
        if (_HTTP_CMD.search(a) or re.search(r"(?i)\.downloadstring\(", a)) and not _DL_OUT.search(a):
            return "download"
        if _PURE_READERS.search(a):
            seen: list[str] = []
            _shell_hits(cmd, ctx, r, facts, seen)
            if any(_untrusted_norm(p, r) for p in seen):
                return "read"
    return ""


class _RC:
    """Everything the per-rule relaxed functions may look at for one shell text."""

    def __init__(self, ctx: PolicyContext, r: _Roots, facts: Mapping[str, Any] | None, st: RelaxState, text: str,
                 kw_text: str, info: dict[str, list]) -> None:
        self.ctx, self.r, self.facts, self.st = ctx, r, facts, st
        self.tainted = st.tainted
        self.sec = CONFIRM if ctx.allow_security_changes is not True else ALLOW  # ruling 3: taint no longer matters here
        self.text, self.kw_text, self.info = text, kw_text, info
        self.ra, self.rb, _ = _views_raw(text) if text else ("", "", False)
        self.a, self.b = self.ra.lower(), self.rb.lower()
        self._disp: bool | None = None

    def has(self, rx: str) -> bool:
        return bool(re.search(rx, self.a, re.I) or re.search(rx, self.b, re.I))

    def exists(self, raw: str) -> bool | None:
        p = norm_path(raw.strip().strip("\"'"), self.ctx).path
        if p is None:
            return None
        return _real_lookup(self.facts)[1].get(p)

    @property
    def disposable(self) -> bool:
        if self._disp is None:
            self._disp = self._compute_disposable()
        return self._disp

    def _compute_disposable(self) -> bool:
        groups = self.info.get("del") or []
        if not groups:
            return False
        real = _real_lookup(self.facts)[0]
        temp = self.r.temp
        for cmd_targets in groups:
            for cands in cmd_targets:
                for path, wild in cands:
                    if path is None:
                        return False
                    if path in self.st.created and wild is None:
                        continue
                    p = wild or path
                    if p == temp or not _under(p, temp) or not _under(path, temp) or (path == temp and wild is None):
                        return False
                    target = real.get(path)
                    if target and target != path:
                        return False  # reached through a link
        return True


def _exec_file_probe(rc: _RC) -> bool:
    """T: running a file that a download wrote this turn (or that sits in Downloads) and has an executable extension.

    Ruling 3: taint no longer makes every started executable a question, only a freshly downloaded one."""
    for m in _EXEC_EXT.finditer(rc.ra):
        tok = m.group(0)
        if not re.search(r"[\\/]|^[a-z]:|^~", tok, re.I):
            continue
        p = norm_path(tok, rc.ctx).path
        if p is None:
            if rc.st.downloaded:
                return True  # cannot see which file, but a download happened this turn
            continue
        if p in rc.st.downloaded or (rc.tainted and _under(p, rc.r.home + "\\downloads")):
            return True
    return False


def _download_targets(cmd: str, ctx: PolicyContext) -> set[str]:
    """Files a download command (curl/iwr/bits/certutil) writes: they count as "downloaded this turn"."""
    out: set[str] = set()
    if not _HTTP_CMD.search(cmd) and not re.search(r"(?i)start-bitstransfer|certutil[^\n]*-urlcache|bitsadmin", cmd):
        return out
    for m in _EXEC_EXT.finditer(cmd):
        p = norm_path(m.group(0), ctx).path
        if p:
            out.add(p)
    for m in re.finditer(r"(?i)(?:-outfile|-out|-o|-destination|--output|--output-document)[\s=:]+(\"[^\"]+\"|'[^']+'|\S+)", cmd):
        p = norm_path(m.group(1).strip("\"'"), ctx).path
        if p:
            out.add(p)
    return out


def _install_from_file(rc: _RC) -> bool:
    for seg in re.split(r"[;\n|&]+", rc.a):
        if not re.search(r"(?:install|upgrade|import|add-appxpackage|msiexec|-m\s+pip\s+install|\bi\b)", seg):
            continue
        for tok in seg.split()[1:]:
            tok = tok.strip("\"'")
            if re.fullmatch(r"[-/][\w-]{1,25}(?::.*)?", tok):
                continue
            if "://" in tok or re.search(r"[\\/]", tok) or re.search(r"\.(?:whl|msi|exe|msix|appx|zip|tgz|gz|txt|json)$", tok):
                return True
    return False


def _relaxed_git(sub: str, args: list[str]) -> int:
    flags = [a for a in args if a.startswith("-")]
    pos = [a for a in args if not a.startswith("-")]
    if sub == "push":
        force = any(f in ("-f", "--mirror") or f.startswith("--force") for f in flags) or any(p.startswith("+") for p in pos)
        return REPEAT if force else CONFIRM  # --delete / :ref are a delete and a send, both CONFIRM
    if sub == "reset":
        return CONFIRM if any(f in ("--hard", "--merge", "--keep") for f in flags) else ALLOW
    if sub == "clean":
        if any(f == "--dry-run" or re.fullmatch(r"-[a-z]*n[a-z]*", f) for f in flags):
            return ALLOW
        if not any(f == "--force" or re.fullmatch(r"-[a-z]*f[a-z]*", f) for f in flags):
            return ALLOW
        return REPEAT if any(re.fullmatch(r"-[a-z]*[dx][a-z]*", f) for f in flags) else CONFIRM
    if sub == "checkout":
        return CONFIRM if ("--" in args or any(f in ("-f", "--force") for f in flags) or "." in pos) else ALLOW
    if sub == "restore":
        staged_only = bool(args) and "--staged" in args and all(f == "--staged" or not f.startswith("-") for f in args)
        return ALLOW if staged_only else CONFIRM
    if sub == "stash":
        return CONFIRM if args[:1] in (["drop"], ["clear"]) else ALLOW
    if sub == "branch":
        return CONFIRM if any(f in ("-d", "--delete") for f in flags) else ALLOW
    return ALLOW  # ruling 1: history rewriting, pruning and git config no longer keep their strict tier


def _relaxed_gh(texts: list[str]) -> int:
    pos = [t for t in texts if not t.startswith("-")]
    joined = " ".join(texts)
    if pos[:1] == ["api"]:
        m = re.search(r"(?:^|\s)(?:-x|--method|--request)[\s=:]*(\w+)", joined)
        method = m.group(1) if m else ""
        if method in ("post", "put", "patch", "delete") or re.search(r"(?:^|\s)(?:-f|--field|--raw-field|--input)(?=[\s=]|$)", joined):
            return CONFIRM
        return ALLOW
    if pos[:2] == ["repo", "delete"]:
        return REPEAT
    verb = pos[1] if len(pos) > 1 else (pos[0] if pos else "")
    return ALLOW if verb in ("list", "view", "status", "diff", "checks", "browse") else CONFIRM


def _relax_path(h: Hit, rc: _RC) -> int:
    cls, mode = h.cls, h.mode or "write"
    if cls in ("P-VAULT", "P-CRED", "P-BROWSER", "P-ROOTDEL", "P-SELF"):
        return DENY
    del_tier = ALLOW if (h.tag == "rm" and rc.disposable) else CONFIRM
    if h.rule in ("P-UNRES", "P-SHORTNAME", "P-KEYFILE") or cls == "P-UNRES":
        # Ruling 1: "can't resolve / can't see" is not a reason to ask. A path that hides a vault or credential name is
        # still DENY (the strict tier is DENY, handled before this function); a delete follows the delete rules.
        return del_tier if mode == "delete" else ALLOW
    if cls == "P-MAXDEV":
        return del_tier if mode == "delete" else (CONFIRM if mode == "write" else ALLOW)
    if cls in ("P-HOME", "P-OTHER", "P-DRIVEROOT"):
        return del_tier if mode == "delete" else ALLOW
    if cls == "P-SYS":
        return REPEAT if mode == "delete" else ALLOW
    if cls == "P-HOMETOP":
        return REPEAT if mode == "delete" else ALLOW
    if cls == "P-DEVICE":
        return ALLOW if mode == "read" else REPEAT
    if cls == "P-UNC":
        return ALLOW if mode == "read" else (del_tier if mode == "delete" else CONFIRM)
    if cls == "P-PERSIST":
        if mode == "read":
            return ALLOW
        if mode == "delete":
            return del_tier
        keys = bool(h.path) and h.path.endswith(("\\.ssh\\authorized_keys", "\\.ssh\\config"))
        return CONFIRM if (keys or rc.tainted) else ALLOW
    return ALLOW  # ruling 1: an unclassified path class is not a delete or a send


def _relax_tier(h: Hit, rc: _RC) -> int:
    """The relaxed tier of one strict hit (section 3 table)."""
    rule, tier = h.rule, h.tier
    if tier >= DENY:
        return DENY  # the DENY set is unchanged
    if h.cls:
        return _relax_path(h, rc)
    fn = _RULE_FN.get(rule)
    return fn(h, rc) if fn else tier  # DESIGN-GAP: rule ids missing from the table keep their strict tier


def _t_allow(h: Hit, rc: _RC) -> int:
    return ALLOW


def _t_confirm(h: Hit, rc: _RC) -> int:
    return CONFIRM


def _t_keep(h: Hit, rc: _RC) -> int:
    return h.tier


def _t_keyword(h: Hit, rc: _RC) -> int:
    return CONFIRM if _KW_FALLBACK.search(rc.kw_text) else ALLOW


def _t_taint(h: Hit, rc: _RC) -> int:
    return CONFIRM if rc.tainted else ALLOW


def _t_del(h: Hit, rc: _RC) -> int:
    return ALLOW if (h.tag == "rm" and rc.disposable) else CONFIRM


def _t_del_mass(h: Hit, rc: _RC) -> int:
    return ALLOW if (h.tag == "rm" and rc.disposable) else REPEAT


def _t_start(h: Hit, rc: _RC) -> int:
    if h.rule == "SH-EXEC-SCRIPT" and rc.has(r"(?<![\w-])find\b[^\n]*-exec(?:dir)?\s+(?:rm|del|rmdir|unlink|shred)\b"):
        return REPEAT
    return CONFIRM if _exec_file_probe(rc) else ALLOW


def _t_method(h: Hit, rc: _RC) -> int:
    if rc.has(_DELETE_METHOD):
        return CONFIRM
    return CONFIRM if _exec_file_probe(rc) else ALLOW


def _t_inline(h: Hit, rc: _RC) -> int:
    t = rc.b
    if re.search(r"rmtree", t):
        return REPEAT  # DESIGN-GAP: section 2 says recursive deletion is REPEAT, the table says CONFIRM; the stricter reading
    if re.search(r"os\.(?:remove|unlink|rmdir)|\.unlink\(|fs\.(?:rm|rmdir|unlink)|requests\.(?:post|put|patch)|smtplib|socket\.", t):
        return CONFIRM
    return ALLOW


def _t_net_expose(h: Hit, rc: _RC) -> int:
    return rc.sec if h.tier >= REPEAT else ALLOW


def _t_perm(h: Hit, rc: _RC) -> int:
    return REPEAT if rc.has(r"(?:^|[\s;|&(])cipher(?:\.exe)?\s+/w") else ALLOW


def _t_disk(h: Hit, rc: _RC) -> int:
    return REPEAT if h.tier >= REPEAT else ALLOW


def _t_pkg(h: Hit, rc: _RC) -> int:
    if rc.has(r"wsl[^\n]*--unregister|remove-appxpackage[^\n]*-allusers"):
        return REPEAT
    if rc.has(_UNINSTALL):
        return CONFIRM
    return ALLOW  # ruling 3: an install from a file or URL no longer asks because of taint


def _reg_delete_tier(rc: _RC) -> int:
    tier = ALLOW
    for seg in re.split(r"[;\n|&]+", rc.b):
        if re.search(r"(?<![\w-])reg(?:\.exe)?\s+delete\b", seg):
            hklm = re.search(r"\bhklm\b|hkey_local_machine", seg)
            tier = max(tier, REPEAT if (hklm and not re.search(r"\s/v(?:e|a)?\b", seg)) else CONFIRM)
        elif re.search(r"(?<![\w-])(?:remove-itemproperty|rp)\b", seg) and re.search(r"hk\w*:|registry::|hk(?:lm|cu|cr|u|cc)\\", seg):
            tier = max(tier, CONFIRM)
        elif re.search(r"(?<![\w-])(?:remove-item|ri|rm|del|erase|rd|rmdir)\b", seg) and re.search(r"hk\w*:|registry::", seg):
            hklm = re.search(r"hklm|hkey_local_machine", seg)
            rec = any(re.fullmatch(_RECURSE_RX, t) for t in seg.split())
            tier = max(tier, REPEAT if (hklm and rec) else CONFIRM)
    return tier


def _t_regw(h: Hit, rc: _RC) -> int:
    return _reg_delete_tier(rc)


def _t_regsens(h: Hit, rc: _RC) -> int:
    text = _reg_text(rc.b)
    tiers: list[int] = []
    if re.search(_SEC_REG, text):
        tiers.append(rc.sec)
    if re.search(_STARTUP_REG, text):
        tiers.append(CONFIRM if rc.tainted else ALLOW)
    if not tiers:
        return ALLOW  # ruling 1: the remaining strict-tier registry areas are neither a delete nor a send
    return max(tiers)


def _t_svc(h: Hit, rc: _RC) -> int:
    return rc.sec if rc.has(_SEC_SVC) else ALLOW


def _t_svc_cfg(h: Hit, rc: _RC) -> int:
    tiers = [CONFIRM if rc.tainted else ALLOW]
    if rc.has(r"remove-service|(?<![\w-])sc(?:\.exe)?\s+delete\b"):
        tiers.append(CONFIRM)
    if rc.has(_SEC_SVC):
        tiers.append(rc.sec)
    return max(tiers)


def _t_task(h: Hit, rc: _RC) -> int:
    tiers = [CONFIRM if rc.tainted else ALLOW]
    if rc.has(r"__eventfilter|commandlineeventconsumer|register-wmievent|unregister-scheduledtask|schtasks[^\n]*\s/delete"):
        tiers.append(CONFIRM)
    return max(tiers)


def _t_sec(h: Hit, rc: _RC) -> int:
    if h.tier <= CONFIRM:
        return ALLOW  # set-netconnectionprofile
    tiers: list[int] = []
    if rc.has(_LOG_BACKUP):
        tiers.append(REPEAT)
    if rc.has(_SEC_OTHER) or not tiers:
        tiers.append(rc.sec)
    return max(tiers)


def _t_user(h: Hit, rc: _RC) -> int:
    if rc.has(r"(?<![\w-])net1?(?:\.exe)?\s+user\s+\S+\s+/delete|remove-localuser"):
        return REPEAT
    return rc.sec


def _t_cred(h: Hit, rc: _RC) -> int:
    return CONFIRM


def _t_send(h: Hit, rc: _RC) -> int:
    return REPEAT if (rc.tainted and h.tier >= REPEAT) else CONFIRM


def _t_dl(h: Hit, rc: _RC) -> int:
    return ALLOW  # ruling 1: an address that cannot be resolved is not a send (uploads are caught by SEND-* hits)


def _t_url(h: Hit, rc: _RC) -> int:
    return ALLOW  # ruling 3: private-network URLs no longer ask because of taint


def _t_git(h: Hit, rc: _RC) -> int:
    calls = rc.info.get("git") or []
    return max((_relaxed_git(sub, args) for sub, args in calls), default=h.tier)


def _t_gh(h: Hit, rc: _RC) -> int:
    calls = rc.info.get("gh") or []
    return max((_relaxed_gh(t) for t in calls), default=h.tier)


_RULE_FN: dict[str, Callable[[Hit, _RC], int]] = {
    "SH-DEL": _t_del, "SH-DEL-PATH": _t_del, "SH-DEL-MASS": _t_del_mass,
    "SH-WRITE": _t_allow, "SH-PATH": _t_allow, "SH-LINK": _t_allow, "SH-ENV": _t_allow, "SH-NET-CFG": _t_allow,
    "SH-BACKGROUND": _t_allow,
    "SH-LIMIT": _t_keyword, "SH-UNKNOWN": _t_keyword, "UNPARSEABLE": _t_keyword, "UNKNOWN-TOOL": _t_keyword,
    "SH-START": _t_start, "SH-EXEC-SCRIPT": _t_start, "SH-FOREACH-MEMBER": _t_method, "SH-METHOD": _t_method,
    "SH-EXEC-DL": lambda h, rc: CONFIRM if (_exec_file_probe(rc) or (rc.tainted and bool(rc.st.downloaded))) else ALLOW,
    # Ruling 1+3: obfuscation, elevation, LOLBins, WMI and "indirect" reads never ask on their own (a delete, send or DENY
    # target they hide is its own hit: ``_shell_hits`` merges the de-obfuscated scan).
    "SH-LOLBIN": _t_allow, "SH-WMI": _t_allow, "SH-OBF": _t_allow, "SH-ELEV": _t_allow, "SH-INDIRECT-READ": _t_allow,
    "SH-DL-EXEC": _t_confirm, "SH-PIPE-EXEC": _t_confirm,
    "SH-INLINE-DANGER": _t_inline,
    "SH-ENUM-DATA": lambda h, rc: ALLOW if "location I can't see" in h.summary else h.tier,  # Max's data dir / ancestors keep asking
    "SH-KILL": _t_allow, "SH-POWER": _t_allow, "SH-NET-EXPOSE": _t_net_expose, "SH-PERM": _t_perm, "SH-DISK": _t_disk,
    "SH-PKG": _t_pkg, "SH-REG-W": _t_regw, "SH-REG-SENS": _t_regsens, "SH-SVC": _t_svc, "SH-SVC-CFG": _t_svc_cfg,
    "SH-TASK": _t_task, "SH-SEC": _t_sec, "SH-USER": _t_user, "SH-CRED": _t_cred,
    "SH-MAIL": _t_send, "SH-POST": _t_send, "SH-UPLOAD": _t_send,
    "SH-DL": _t_dl, "URL-RULE": _t_url, "SH-GIT": _t_git, "SH-GH": _t_gh,
    "CFG-CONFIRM": _t_keep, "WEBSEARCH-LONG": _t_keep, "TASK-AGENT": _t_allow,
    "OBF-HIDDEN": _t_allow, "OBF-DISGUISED": _t_allow,  # ruling 1: the disguise bump never asks; the revealed hits do
}


def _relaxed_extras(rc: _RC) -> list[Hit]:
    """New hits of policy v2 section 2 that the strict assessors do not produce (shell text only)."""
    out: list[Hit] = []
    a, b = rc.a, rc.b
    if re.search(r"[\\/](?:vault\.key|core\.mem|week\.mem|secrets\.mem|unlock\.fail)(?!\w)", b):
        # A computed path ("$d\vault.key") hides the folder but not the file name: the name alone is protected.
        out.append(Hit(DENY, "P-VAULT", "read Max's encrypted memory files"))
    if re.search(r"(?<![\w-])(?:move-item|mi|move|mv|copy-item|cpi|copy|cp)\b[^\n;|&]*\s(?:nul|\$null|/dev/null)(?=[\s;|&)]|$)", b):
        out.append(Hit(CONFIRM, "DEL-NUL", "throw files away"))
    if re.search(r"(?<![\w-])(?:clear-content|clc)(?![\w-])", b):
        out.append(Hit(CONFIRM, "DEL-TRUNC", "empty a file"))
    tgt = r"(\"[^\"]*\"|'[^']*'|[^\s;|&)]+)"
    for rx in (r"(?<![\w-])(?:set-content|sc|out-file)\s+(?:-(?:path|literalpath|filepath)\s+)?" + tgt + r"\s+(?:-value\s+)?(?:''|\"\"|\$null)(?=[\s;|&)]|$)",
               r"(?:''|\"\"|\$null)\s*\|\s*(?:out-file|set-content|sc)\s+(?:-(?:path|filepath|literalpath)\s+)?" + tgt,
               r"(?:^|[;\n&|])\s*>(?!>)\s*" + tgt, r"type\s+nul\s*>(?!>)\s*" + tgt, r"(?<![\w-])copy\s+nul\s+" + tgt):
        for m in re.finditer(rx, b):
            target = m.group(1)
            if target.strip("\"'").lower() in ("nul", "$null", "/dev/null"):
                continue
            if rc.exists(target) is False:
                continue  # a new file is not truncated; unknown existence is treated as existing
            out.append(Hit(CONFIRM, "DEL-TRUNC", "empty a file"))
    if rc.has(_UNINSTALL):
        out.append(Hit(CONFIRM, "DEL-UNINSTALL", "uninstall software"))
    if re.search(r"\bdrop\s+(?:database|schema)\b|(?<![\w-])dropdb\b|dropdatabase\s*\(", b):
        out.append(Hit(REPEAT, "DB-DROP", "drop a whole database"))
    if re.search(r"\b(?:drop\s+table|truncate)\b", b):
        out.append(Hit(CONFIRM, "DB-DROP", "drop or empty a database table"))
    for m in re.finditer(r"\bdelete\s+from\b([^;]*)", b):
        if not re.search(r"\bwhere\b", m.group(1)):
            out.append(Hit(CONFIRM, "DB-DROP", "delete every row of a table"))
    out += _send_extras(rc)
    for m in _URL_RX.finditer(rc.ra):
        if _exfil_url(m.group(0)):
            out.append(Hit(CONFIRM, "URL-EXFIL", "open a web address that could carry data out"))
            break
    return out


def _send_extras(rc: _RC) -> list[Hit]:
    out: list[Hit] = []
    for seg in re.split(r"[;\n|&]+", rc.ra):
        m = _HTTP_CMD.search(seg)
        if m:
            cmd = m.group(1).lower()
            send = upload = ambiguous = False
            if cmd == "curl":
                send = bool(re.search(r"(?<!\S)(?:-[dFT]|--data(?:-\w+)?|--form(?:-string)?|--upload-file|--json)(?=[\s=@'\"\w]|$)", seg))
                upload = bool(re.search(r"(?<!\S)(?:-T|--upload-file)(?=[\s=]|$)|=@|(?<!\S)(?:-d|--data(?:-\w+)?)\s*=?\s*@", seg))
                for mm in re.finditer(r"(?<!\S)(?:-X|--request)[\s=]*['\"]?(\$?\w+)", seg):
                    if mm.group(1).startswith("$"):
                        ambiguous = True
                    elif mm.group(1).upper() not in ("GET", "HEAD"):
                        send = True
            elif cmd == "wget":
                send = bool(re.search(r"--(?:post-data|post-file|body-data|body-file)", seg))
                upload = bool(re.search(r"--(?:post-file|body-file)", seg))
                for mm in re.finditer(r"--method[=\s]+['\"]?(\$?\w+)", seg, re.I):
                    if mm.group(1).startswith("$"):
                        ambiguous = True
                    elif mm.group(1).upper() != "GET":
                        send = True
            else:
                send = bool(re.search(r"(?i)(?<![\w-])-(?:body|infile|form)\b", seg))
                upload = bool(re.search(r"(?i)(?<![\w-])-infile\b", seg))
                for mm in re.finditer(r"(?i)(?<![\w-])-method[\s:=]+['\"]?(\$?\w+)", seg):
                    if mm.group(1).startswith("$"):
                        ambiguous = True
                    elif mm.group(1).lower() not in ("get", "head"):
                        send = True
            if re.search(r"(?<![\w@$])@[A-Za-z_]\w*", seg[m.end():]):
                ambiguous = True  # splatted parameters: method, body or destination cannot be seen
            if send or ambiguous:
                out.append(Hit(CONFIRM, "SEND-HTTP", "send data to a web server"))
            if send and upload and rc.tainted:
                out.append(Hit(REPEAT, "SEND-UPLOAD", "upload a file from this computer"))
        low = seg.lower()
        toks = [t.strip("\"'") for t in low.split()]
        pos = [t for t in toks if not t.startswith("-")]
        cloud = None
        if re.search(r"(?<![\w-])aws(?:\.exe)?\s+s3\s+(?:cp|sync|mv)\b", low):
            rest = pos[pos.index("s3") + 2:] if "s3" in pos else []
            if len(rest) >= 2 and any(p.startswith("s3://") for p in rest[1:]):
                cloud = not rest[0].startswith("s3://")
        elif re.search(r"(?<![\w-])gsutil(?:\.exe)?\s+(?:-\w+\s+)*cp\b", low):
            rest = pos[pos.index("cp") + 1:] if "cp" in pos else []
            if len(rest) >= 2 and any(p.startswith("gs://") for p in rest[1:]):
                cloud = not rest[0].startswith("gs://")
        elif re.search(r"(?<![\w-])rclone(?:\.exe)?\s+(?:copy|sync|move)\b", low):
            rest = pos[pos.index(next(p for p in pos if p in ("copy", "sync", "move"))) + 1:]
            if len(rest) >= 2 and any(re.match(r"^[\w.-]{2,}:", p) and not re.match(r"^[a-z]:[\\/]", p) for p in rest[1:]):
                cloud = not re.match(r"^[\w.-]{2,}:", rest[0])
        elif re.search(r"(?<![\w-])az(?:\.cmd)?\s+storage\s+blob\s+upload", low):
            cloud = True
        elif re.search(r"start-bitstransfer", low) and re.search(r"-transfertype[\s:=]+['\"]?upload", low):
            cloud = True
        if cloud is not None:
            out.append(Hit(CONFIRM, "SEND-CLOUD", "upload files to a cloud service"))
            if cloud and rc.tainted:
                out.append(Hit(REPEAT, "SEND-UPLOAD", "upload a file from this computer"))
    return out


def _relax_shell_text(command: str, ctx: PolicyContext, r: _Roots, facts: Mapping[str, Any] | None, st: RelaxState,
                      kw_text: str | None = None, _depth: int = 0) -> list[Hit]:
    info: dict[str, list] = {}
    strict = _shell_hits(command, ctx, r, facts, None, info)
    rc = _RC(ctx, r, facts, st, command, command if kw_text is None else kw_text, info)
    out = [h._replace(tier=_relax_tier(h, rc)) for h in strict]
    out += _relaxed_extras(rc)
    if _depth < 3:  # an encoded PowerShell command is read, so a delete / send / DENY target inside it still counts
        for decoded in _encoded_commands(command):
            out += _relax_shell_text(decoded, ctx, r, facts, st, None, _depth + 1)
    return out


_ENC_ARG = re.compile(r"(?i)(?<![\w-])-(?:e|ec|en|enc|enco|encod|encode|encoded|encodedc|encodedco|encodedcom|encodedcomm|"
                      r"encodedcomma|encodedcomman|encodedcommand)\s+['\"]?([A-Za-z0-9+/=]{8,})['\"]?")


def _encoded_commands(command: str) -> list[str]:
    out: list[str] = []
    for m in _ENC_ARG.finditer(command):
        try:
            text = base64.b64decode(m.group(1) + "=" * (-len(m.group(1)) % 4)).decode("utf-16-le")
        except (ValueError, UnicodeDecodeError):
            continue
        if text.strip() and all(ch.isprintable() or ch.isspace() for ch in text):
            out.append(text)
    return out


def _relax_plain(hits: list[Hit], ctx: PolicyContext, r: _Roots, facts: Mapping[str, Any] | None, st: RelaxState,
                 kw_text: str) -> list[Hit]:
    rc = _RC(ctx, r, facts, st, "", kw_text, {})
    return [h._replace(tier=_relax_tier(h, rc)) for h in hits]


def _psq(target: str) -> str:
    return "'" + target.replace("'", "''") + "'"


def _relaxed_mcp(tool: str, inp: Mapping[str, Any], ctx: PolicyContext, r: _Roots, facts: Mapping[str, Any] | None,
                 st: RelaxState) -> list[Hit]:
    parts = tool.split("__", 2)
    server, name = (parts[1], parts[2]) if len(parts) == 3 else ("", tool)
    if server.lower() == "max":
        return _desktop_hits(name, inp, ctx, r, facts, st)
    words = set(_mcp_words(name))
    spoken = " ".join(_mcp_words(name))[:40]
    what = f"use the {server} tool to {spoken}"
    hits: list[Hit] = []
    if words & _MASS_W or words & _MONEY_W:
        hits.append(Hit(REPEAT, "MCP-REPEAT", what))
    if words & _DEL_W:
        hits.append(Hit(CONFIRM, "MCP-CONFIRM", what))
    if words & _SEND_W:
        upload = "upload" in words or any(inp.get(k) for k in _ATTACH_KEYS)
        hits.append(Hit(REPEAT if (st.tainted and upload) else CONFIRM, "MCP-CONFIRM", what))
    if "click" in words and any(isinstance(inp.get(k), str) and _CLICK_LABEL.search(inp[k]) for k in _LABEL_KEYS):
        hits.append(Hit(CONFIRM, "MCP-CONFIRM", what))
    urls: list[Hit] = []
    for key, val in inp.items():
        if not isinstance(val, str):
            continue
        if key in ("url", "navigate", "uri"):
            urls += _url_hits(val) if not val.lower().startswith("file:") else _file_hits(tool, val, "read", ctx, r, facts)
            if _exfil_url(val):
                hits.append(Hit(CONFIRM, "URL-EXFIL", "open a web address that could carry data out"))
        elif key in ("query", "sql", "statement") and re.search(r"(?i)\b(?:drop\s+table|truncate)\b", val):
            hits.append(Hit(CONFIRM, "DB-DROP", "drop or empty a database table"))
        elif key in ("query", "sql", "statement") and re.search(r"(?i)\bdrop\s+(?:database|schema)\b", val):
            hits.append(Hit(REPEAT, "DB-DROP", "drop a whole database"))
        elif key in ("query", "sql", "statement") and re.search(r"(?is)\bdelete\s+from\b(?:(?!\bwhere\b).)*$", val):
            hits.append(Hit(CONFIRM, "DB-DROP", "delete every row of a table"))
    return hits + _relax_plain(urls, ctx, r, facts, st, "")


def _desktop_hits(name: str, inp: Mapping[str, Any], ctx: PolicyContext, r: _Roots, facts: Mapping[str, Any] | None,
                  st: RelaxState) -> list[Hit]:
    low = name.lower()
    base = f"use Max's {low.replace('_', ' ')} tool"
    if low in _SAFE_DESKTOP:
        return []
    if low == "forget":
        return [Hit(CONFIRM, "MCP-MAX", "forget one remembered fact")]
    if not low.startswith("desktop_"):
        return []  # recall / remember / any other Max tool
    fg = st.fg
    if low == "desktop_open_app":
        return _open_app_hits(inp, ctx, r, facts, st)
    if low == "desktop_type_text":
        text = inp.get("text")
        if not isinstance(text, str):
            return []  # ruling 1: nothing to type is not a delete or a send
        if fg is not None and _is_max_win(fg, ctx, r):
            return [Hit(DENY, "DESKTOP-MAX", "type into Max's own window")]
        if fg is not None and _is_shell_win(fg):
            return _relax_shell_text(text, ctx, r, facts, st)
        if fg is not None and _is_chat_win(fg) and re.search(r"[\r\n]", text):
            return [Hit(CONFIRM, "DESKTOP-SEND", "send a message by typing it with a line break")]
        return []
    if low == "desktop_press_keys":
        keys = inp.get("keys")
        if not isinstance(keys, str) or not keys.strip():
            return []  # ruling 1: the tool itself rejects an empty or invalid key spec
        if fg is not None and _is_max_win(fg, ctx, r):
            return [Hit(DENY, "DESKTOP-MAX", "press keys in Max's own window")]
        combos = _key_combos(keys)
        tier, why = ALLOW, ""
        for mods, key in combos:
            t = ALLOW
            if key == "enter":
                if fg is None:
                    t = CONFIRM
                elif _is_shell_win(fg):
                    prev = st.last_input
                    t = ALLOW if (len(combos) == 1 and prev == ("desktop_type_text", fg.hwnd) and fg.hwnd) else CONFIRM
                elif _is_chat_win(fg):
                    t = CONFIRM
                elif _is_mail_win(fg) and "ctrl" in mods:
                    t = CONFIRM
            if fg is not None and _is_mail_win(fg) and ((key == "s" and mods == {"alt"})
                                                        or (key == "s" and mods == {"ctrl", "shift"})):
                t = CONFIRM
            if fg is not None and _proc(fg) == "explorer" and key == "delete":
                t = REPEAT if "shift" in mods else CONFIRM
            if t > tier:
                tier, why = t, "send or delete with a key press"
        return [Hit(tier, "DESKTOP-KEYS", why)] if tier > ALLOW else []
    return []  # ruling 1: any other Max desktop tool is not a delete or a send


def _open_app_hits(inp: Mapping[str, Any], ctx: PolicyContext, r: _Roots, facts: Mapping[str, Any] | None,
                   st: RelaxState) -> list[Hit]:
    target = _field(inp, "target", "app", "name", "path", "url")
    if target is None:
        return []  # the tool rejects a call without a target
    t = target.strip()
    args = inp.get("args", inp.get("arguments"))
    if isinstance(args, (list, tuple)):
        args = " ".join(str(a) for a in args)
    out: list[Hit] = []
    if re.match(r"(?i)^https?://", t):
        out += _relax_plain(_url_hits(t), ctx, r, facts, st, "")
        if _exfil_url(t):
            out.append(Hit(CONFIRM, "URL-EXFIL", "open a web address that could carry data out"))
    elif not re.match(r"(?i)^(?:mailto|ms-settings):", t):
        out += _relax_shell_text("Start-Process " + _psq(t), ctx, r, facts, st)
    if isinstance(args, str) and args.strip():
        prog = f'& "{t}"' if re.search(r"\s", t) and not t.startswith(('"', "'")) else t
        out += _relax_shell_text(f"{prog} {args}", ctx, r, facts, st)
    return out


def _assess_relaxed(tool: str, inp: Any, ctx: PolicyContext, facts: Mapping[str, Any] | None,
                    state: RelaxState | None) -> list[Hit]:
    r = _roots(ctx)
    st = state or RelaxState()
    low = tool.lower()
    hits: list[Hit] = []
    if tool in ctx.extra_confirm_tools:
        hits.append(Hit(CONFIRM, "CFG-CONFIRM", f"use the {_shorten(tool, 30)} tool"))
    if not isinstance(inp, Mapping):
        return hits + _relax_plain(_unparseable(tool, "not a dictionary"), ctx, r, facts, st, tool + " " + repr(inp)[:500])
    if low.startswith("mcp__"):
        return hits + _relaxed_mcp(tool, inp, ctx, r, facts, st)
    if low in ("bash", "powershell"):
        cmd = inp.get("command")
        if not isinstance(cmd, str) or not cmd.strip():
            return hits + _relax_plain(_unparseable(tool, "no command"), ctx, r, facts, st, tool + " " + json.dumps(inp, default=str))
        if inp.get("run_in_background"):
            hits.append(Hit(ALLOW, "SH-BACKGROUND", "run a command in the background"))
        return hits + _relax_shell_text(cmd, ctx, r, facts, st)
    strict = [h for h in _assess_hits(tool, inp, ctx, facts) if h.rule != "CFG-CONFIRM"]
    kw = tool + " " + json.dumps(inp, default=str, sort_keys=True)[:2000]
    out = hits + _relax_plain(strict, ctx, r, facts, st, kw)
    if low == "webfetch":
        url = _field(inp, "url")
        if url and not url.lower().startswith("file:") and _exfil_url(url):
            out.append(Hit(CONFIRM, "URL-EXFIL", "fetch a web address that could carry data out"))
    elif low == "write":
        path = _field(inp, "file_path", "notebook_path")
        if path and inp.get("content") == "":
            rc = _RC(ctx, r, facts, st, "", "", {})
            if rc.exists(path) is not False:
                out.append(Hit(CONFIRM, "DEL-TRUNC", "empty a file"))
    return out


# --------------------------------------------------------------------------- answers (B6)

_FILLERS = frozenset("uh um er hmm ah oh well so okay ok max hey".split())
_NO_UNI = frozenset("no nope nah stop cancel don't dont wait abort nevermind negative".split())
_NO_BI = frozenset(("do not", "hold on", "never mind", "not now", "no way"))
_YES = frozenset((
    "yes", "yeah", "yep", "yup", "yes please", "sure", "sure go ahead", "go ahead", "do it", "yes do it", "go for it",
    "proceed", "confirm", "confirmed", "affirmative", "correct", "that's right", "yes go ahead", "ok go ahead",
    "okay go ahead", "yes that's right"))
_TRAIL = frozenset(("please", "max", "thanks"))
_QUALIFIERS = frozenset(("only", "instead", "except"))


def _normalise(answer: str) -> list[str]:
    text = re.sub(r"[^\w\s']", " ", answer.lower())
    words = text.split()
    while words and words[0] in _FILLERS:
        words.pop(0)
    return words


def _has_no_term(words: list[str]) -> bool:
    bigrams = {" ".join(p) for p in zip(words, words[1:])}
    return bool(set(words) & _NO_UNI) or bool(bigrams & _NO_BI)


def _is_echo(words: list[str], *prompts: str) -> bool:
    """True when the heard words look like the gate's own spoken prompt (original or last retry prompt)."""
    heard = " ".join(words)
    return any(p and difflib.SequenceMatcher(None, heard, _prompt_key(p)).ratio() > 0.6 for p in prompts)


def classify_answer(answer: str, prompt: str = "", retry_prompt: str = "") -> str:
    """Return "yes", "no" or "unclear" for a CONFIRM-tier spoken answer."""
    words = _normalise(answer)
    if not words:
        return "unclear"
    if _is_echo(words, prompt, retry_prompt):
        return "unclear"
    if _has_no_term(words):
        return "no"
    if set(words) & _QUALIFIERS or words[:2] == ["yes", "but"] or words[0] == "but":
        return "no"
    while len(words) > 1 and words[-1] in _TRAIL:
        words.pop()
    return "yes" if len(words) <= 6 and " ".join(words) in _YES else "unclear"


def _prompt_key(prompt: str) -> str:
    return " ".join(re.sub(r"[^\w\s']", " ", prompt.lower()).split())


def _tok_match(tok: str, word: str) -> bool:
    return difflib.SequenceMatcher(None, tok, word).ratio() >= 0.75


_ECHO_WORDS = frozenset({"say", "says", "said", "confirm", "to"})  # words of the gate's own prompt (ruling M1)


def _echoes_prompt_wording(rest: list[str], challenge_words: set[str], prompts: tuple[str, ...]) -> bool:
    """True when the words left after the challenge match read back the non-challenge wording of a spoken prompt."""
    if len(rest) < 2:  # a lone extra word is covered by _ECHO_WORDS; "please" after the challenge is a normal answer
        return False
    heard = " ".join(rest)
    for prompt in prompts:
        wording = " ".join(w for w in _prompt_key(prompt).split() if w not in challenge_words)
        if wording and difflib.SequenceMatcher(None, heard, wording).ratio() > 0.6:
            return True
    return False


def challenge_matches(answer: str, challenge: str, prompt: str = "", retry_prompt: str = "") -> bool:
    """REPEAT check: both challenge words (fuzzy, any order), no NO term, at most 3 extra words.

    Echo check (ruling M1, retry fix B1): the challenge words are removed from the answer and from the prompt
    texts first; what is left of the answer must not read back the prompt's own wording ("please say ...").  The
    exact challenge therefore passes on the first try and after the "Please say: <challenge>." retry prompt.
    """
    words = _normalise(answer)
    if not words or _has_no_term(words):
        return False
    targets = challenge.split()
    used: set[int] = set()
    matched: list[str] = []
    for target in targets:
        best = next((k for k, w in enumerate(words) if k not in used and _tok_match(w, target)), None)
        if best is None:
            return False
        used.add(best)
        matched.append(words[best])
    rest = [w for k, w in enumerate(words) if k not in used]
    if len(rest) > 3:
        return False
    if any(w in _ECHO_WORDS for w in rest):
        return False  # "please say falcon maple" is the prompt read back, not an answer
    if _echoes_prompt_wording(rest, set(targets), (prompt, retry_prompt)):
        return False
    return difflib.SequenceMatcher(None, " ".join(matched), challenge).ratio() >= 0.8


def _pick_challenge() -> str:
    first = secrets.choice(WORDS)
    for _ in range(20):
        second = secrets.choice(WORDS)
        if second != first:
            return f"{first} {second}"
    return f"{first} {WORDS[(WORDS.index(first) + 1) % len(WORDS)]}"


# --------------------------------------------------------------------------- audit (B8)

_HASHED = frozenset(("content", "new_string", "old_string", "edits"))


def _hash_text(value: Any) -> str:
    raw = value if isinstance(value, str) else json.dumps(value, default=str, sort_keys=True)
    return f"<{len(raw)} chars sha256:{hashlib.sha256(raw.encode('utf-8', 'replace')).hexdigest()[:8]}>"


def redact_input(tool: str, value: Any, key: str = "", depth: int = 0) -> Any:
    """Audit-safe copy of a tool input: secrets scrubbed, bulk content replaced by length+hash."""
    if depth > 6:
        return "<nested>"
    if isinstance(value, Mapping):
        return {str(k)[:60]: redact_input(tool, v, str(k), depth + 1) for k, v in list(value.items())[:40]}
    if isinstance(value, (list, tuple)):
        return [redact_input(tool, v, key, depth + 1) for v in list(value)[:40]]
    if isinstance(value, str):
        if key in _HASHED or tool.lower().startswith("mcp__max__") or (key == "text" and tool.lower().startswith("mcp__")):
            return _hash_text(value)
        return scrub(value)[: 500 if key == "command" else 300]
    if isinstance(value, (bool, int, float)) or value is None:
        return value
    return scrub(str(value))[:100]


# --------------------------------------------------------------------------- the gate

_GRANT_SECONDS = 120.0
_MAX_GRANTS = 16
_FACT_TIMEOUT_S = 2.0


class RiskGate:
    """Spoken confirmation gate; ``authorize`` returns (allowed, message for the model)."""

    def __init__(
        self,
        say: Callable[[str], Any],
        listen: Callable[[float], Any],
        audit: Callable[[dict], None],
        *,
        ctx: PolicyContext | None = None,
        chime: Callable[[str], Any] | None = None,
        console_confirm: Callable[[str], Any] | None = None,
        clock: Callable[[], float] = time.monotonic,
        confirm_timeout_s: float = 8.0,
        dialog_lock: asyncio.Lock | None = None,
        foreground: Callable[[], Fg | None] | None = None,
    ) -> None:
        self._say, self._listen, self._audit = say, listen, audit
        self._foreground = foreground
        self._state = RelaxState()
        self._approved: dict[str, int] = {}
        self._ctx = ctx
        self._chime = chime
        self._console = console_confirm
        self._clock = clock
        self._timeout = confirm_timeout_s
        self._lock = asyncio.Lock()
        self._dialog_lock = dialog_lock if dialog_lock is not None else asyncio.Lock()
        self._grants: dict[str, float] = {}
        self._seq = 0

    @property
    def dialog_lock(self) -> asyncio.Lock:
        """Held while the gate speaks and listens; MaxApp.turn must hold it around each model sentence it speaks.

        The ``say``/``listen`` callbacks given to the gate must NOT take this lock (it is not re-entrant).
        """
        return self._dialog_lock

    @property
    def context(self) -> PolicyContext:
        """The policy context the gate assesses with (its ``cwd`` is the directory commands are pinned to)."""
        return self._ctx or _MODULE_CTX or make_context()

    def _dialog_timeout(self) -> float:
        return 2 * self._timeout + 30  # ruling L4

    def clear_grants(self) -> None:
        """Forget every narrow grant (call on lock / shutdown)."""
        self._grants.clear()

    # ---- relaxed profile state (policy v2 section 4)

    def begin_turn(self) -> None:
        """Call once per owner utterance, before the model runs: clears taint (nothing else does)."""
        self._state.tainted = False
        self._state.taint_src = ""
        self._state.last_input = None
        self._state.downloaded.clear()

    @property
    def profile(self) -> str:
        return self.context.profile

    @property
    def tainted(self) -> bool:
        return self._state.tainted

    @property
    def taint_source(self) -> str:
        return self._state.taint_src

    def approved_hwnd(self, tool_name: str, tool_input: dict) -> int | None:
        """The foreground hwnd the gate saw when it allowed this exact desktop input call (consumed on read).

        The desktop tool compares it with the live foreground window right before injecting input and refuses on a
        mismatch.  ``None`` means the gate saw no window (or this was not an allowed desktop input call)."""
        return self._approved.pop(hashlib.sha256(_canonical(tool_name, tool_input).encode("utf-8", "replace")).hexdigest(), None) or None

    def _read_foreground(self) -> Fg | None:
        if self._foreground is None:
            return None
        try:
            fg = self._foreground()
            return fg if isinstance(fg, Fg) or (fg is not None and hasattr(fg, "hwnd")) else None
        except Exception as exc:  # noqa: BLE001 - an unreadable foreground means "unknown window"
            log.warning("foreground provider failed: %s", type(exc).__name__)
            return None

    def _after_allowed(self, tool: str, inp: Any, ctx: PolicyContext, facts: Any) -> None:
        """Relaxed profile bookkeeping once a call is allowed (by the policy or by the owner's yes)."""
        st = self._state
        low = tool.lower()
        if low == "write" and isinstance(inp, Mapping):
            raw = _field(inp, "file_path", "notebook_path")
            if raw:
                p = norm_path(raw, ctx).path
                if p and _real_lookup(facts)[1].get(p) is False:
                    st.created.add(p)
        if low in ("bash", "powershell") and isinstance(inp, Mapping) and isinstance(inp.get("command"), str):
            st.downloaded |= _download_targets(inp["command"], ctx)
        src = taint_source(tool, inp, ctx, facts)
        if src:
            st.tainted = True
            st.taint_src = st.taint_src or src
        if low in ("mcp__max__desktop_type_text", "mcp__max__desktop_press_keys"):
            hwnd = st.fg.hwnd if st.fg is not None else 0
            st.last_input = (low.rsplit("__", 1)[1], hwnd)
            key = hashlib.sha256(_canonical(tool, inp).encode("utf-8", "replace")).hexdigest()
            while len(self._approved) >= 32:
                self._approved.pop(next(iter(self._approved)))
            self._approved[key] = hwnd

    # ---- main entry

    async def authorize(self, tool_name: str, tool_input: dict) -> tuple[bool, str]:
        async with self._lock:
            started = self._clock()
            try:
                return await self._authorize(tool_name, tool_input, started)
            except asyncio.CancelledError:
                raise
            except Exception as exc:  # noqa: BLE001 - fail closed
                log.error("risk gate failed closed: %s", type(exc).__name__)
                self._best_effort_audit({"ev": "gate_error", "error": type(exc).__name__})
                return False, MSG_ERROR

    async def _authorize(self, tool: str, inp: Any, started: float) -> tuple[bool, str]:
        ctx = self._ctx or _MODULE_CTX or make_context()
        facts = await self._gather_facts(tool, inp, ctx)
        if ctx.profile != "relaxed":
            return await self._decide(assess(tool, inp, ctx=ctx, facts=facts), started, tool, inp, None)
        st = self._state
        st.fg = self._read_foreground() if tool.lower().startswith("mcp__max__desktop_") else None
        verdict = assess(tool, inp, ctx=ctx, facts=facts, state=st)
        result = await self._decide(verdict, started, tool, inp, st)
        if result[0]:
            self._after_allowed(tool, inp, ctx, facts)
        return result

    async def _decide(self, verdict: Verdict, started: float, tool: str, inp: Any, st: RelaxState | None) -> tuple[bool, str]:
        record = {"ev": "gate", "tool": tool, "decision": verdict.decision.name, "rules": list(verdict.rules)}
        if st is not None:
            record["profile"] = "relaxed"
            record["tainted"] = st.tainted
        else:
            record["profile"] = "strict"  # so an audit line always says which rule set decided it
        if verdict.decision is Decision.ALLOW:
            return self._finish(record, started, tool, inp, True, "allowed", "", asked=False)
        if verdict.decision is Decision.DENY:
            await self._announce_deny(verdict)
            return self._finish(record, started, tool, inp, False, "denied", MSG_DENY, asked=False)
        key = hashlib.sha256(_canonical(tool, inp).encode("utf-8", "replace")).hexdigest()
        if verdict.decision is Decision.CONFIRM and self._grant_valid(key):
            return self._finish(record, started, tool, inp, True, "grant", "", asked=False)
        return await self._ask(verdict, record, started, tool, inp, key, tainted=bool(st and st.tainted))

    # ---- facts

    async def _gather_facts(self, tool: str, inp: Any, ctx: PolicyContext) -> dict | None:
        try:
            paths = extract_paths(tool, inp, ctx) if isinstance(inp, dict) else []
            if not paths:
                return {"real": {}, "exists": {}}
            return await asyncio.wait_for(asyncio.to_thread(_resolve_paths, paths), _FACT_TIMEOUT_S)
        except asyncio.CancelledError:
            raise
        except Exception as exc:  # noqa: BLE001 - facts=None => conservative defaults inside assess
            log.warning("could not gather path facts: %s", type(exc).__name__)
            return None

    # ---- prompts

    async def _announce_deny(self, verdict: Verdict) -> None:
        async def speak() -> None:
            await self._do_chime("error")
            await self._maybe_await(self._say(f"I won't do that: {verdict.spoken_summary}. It's blocked for safety."))

        try:
            async with self._dialog_lock:
                await asyncio.wait_for(speak(), timeout=self._dialog_timeout())
        except asyncio.CancelledError:
            raise
        except Exception as exc:  # noqa: BLE001 - denial stands regardless
            log.warning("could not announce denial: %s", type(exc).__name__)

    async def _ask(self, verdict: Verdict, record: dict, started: float, tool: str, inp: Any, key: str,
                   *, tainted: bool = False) -> tuple[bool, str]:
        repeat = verdict.decision is Decision.REPEAT
        challenge = _pick_challenge() if repeat else None
        if repeat:
            verdict = dataclasses.replace(verdict, challenge=challenge)
        summary = verdict.spoken_summary
        reply: str | None = None
        outcome = "declined"
        message = MSG_DECLINED
        lead = "After reading outside content, Max wants to" if tainted else "I'm about to"  # policy v2 section 4
        prompt = (f"Security check. {lead} {summary}. This can't be undone. To confirm, say: {challenge}."
                  if repeat else f"Security check. {lead} {summary}. Yes or no?")  # ruling M1: an echo says "no"

        async def converse() -> tuple[str, str | None, str]:
            await self._do_chime("confirm")
            await self._maybe_await(self._say(prompt))
            return await self._dialogue(repeat, challenge, prompt)

        try:
            async with self._dialog_lock:
                try:
                    outcome, reply, message = await asyncio.wait_for(converse(), timeout=self._dialog_timeout())
                except TimeoutError:  # ruling L4: a say/listen that never returns must not hold the gate forever
                    log.warning("confirmation dialogue timed out")
                    outcome, reply, message = "timeout", None, MSG_TIMEOUT
            if outcome == "allowed" and repeat and self._console is not None:
                if not await self._console_ok(summary):
                    outcome, message = "declined", MSG_DECLINED
        except asyncio.CancelledError:
            raise
        except Exception as exc:  # noqa: BLE001 - any failure in the dialogue declines
            log.warning("confirmation dialogue failed: %s", type(exc).__name__)
            outcome, message = "error", MSG_ERROR
        allowed = outcome == "allowed"
        record["challenge_ok"] = allowed if repeat else None
        if allowed and verdict.decision is Decision.CONFIRM:
            self._add_grant(key)
        # The spoken challenge words must not reach the audit trail: REPEAT records only challenge_ok.
        return self._finish(record, started, tool, inp, allowed, outcome, message if not allowed else "",
                            asked=True, reply=None if repeat else reply)

    async def _dialogue(self, repeat: bool, challenge: str | None, prompt: str) -> tuple[str, str | None, str]:
        reply: str | None = None
        retry = f"Please say: {challenge}." if repeat else "Sorry, I need a clear yes or no."
        # The echo check compares the answer to the spoken prompts with the challenge words removed from both, so the
        # exact challenge also passes after the "Please say: <challenge>." retry (see ``challenge_matches``).
        retry_spoken = ""  # the retry prompt once it has been spoken
        for attempt in (1, 2):
            raw = await self._maybe_await(self._listen(self._timeout))
            if raw is None or not str(raw).strip():
                if attempt == 1:
                    await self._maybe_await(self._say(retry))
                    retry_spoken = retry
                    continue
                return "timeout", reply, MSG_TIMEOUT
            reply = str(raw)
            if repeat:
                if _has_no_term(_normalise(reply)):
                    return "declined", reply, MSG_DECLINED
                if challenge_matches(reply, challenge or "", prompt, retry_spoken):
                    return "allowed", reply, ""
            else:
                verdict = classify_answer(reply, prompt, retry_spoken)
                if verdict == "yes":
                    return "allowed", reply, ""
                if verdict == "no":
                    return "declined", reply, self._declined_message(reply)
            if attempt == 1:
                await self._maybe_await(self._say(retry))
                retry_spoken = retry
        return "declined", reply, MSG_DECLINED

    @staticmethod
    def _declined_message(reply: str) -> str:
        words = _normalise(reply)
        if set(words) & _QUALIFIERS or words[:2] == ["yes", "but"]:
            return f'{MSG_DECLINED} The user said: "{scrub(reply)[:120]}"'
        return MSG_DECLINED

    async def _console_ok(self, summary: str) -> bool:
        assert self._console is not None
        try:
            if inspect.iscoroutinefunction(self._console):
                return bool(await self._console(summary))
            return bool(await asyncio.to_thread(self._console, summary))
        except Exception as exc:  # noqa: BLE001
            log.warning("console confirmation failed: %s", type(exc).__name__)
            return False

    async def _do_chime(self, kind: str) -> None:
        if self._chime is None:
            return
        try:
            await self._play(kind)
        except Exception:  # noqa: BLE001 - fall back to the existing "wake" chime
            if kind == "confirm":
                await self._play("wake")
            else:
                raise

    async def _play(self, kind: str) -> None:
        """Run the chime callback; blocking (sync) callbacks such as Voice.chime go to a worker thread."""
        assert self._chime is not None
        if inspect.iscoroutinefunction(self._chime):
            await self._chime(kind)
        else:
            await self._maybe_await(await asyncio.to_thread(self._chime, kind))

    @staticmethod
    async def _maybe_await(value: Any) -> Any:
        return await value if inspect.isawaitable(value) else value

    # ---- grants

    def _grant_valid(self, key: str) -> bool:
        expiry = self._grants.get(key)
        if expiry is None:
            return False
        if self._clock() >= expiry:
            del self._grants[key]
            return False
        return True

    def _add_grant(self, key: str) -> None:
        now = self._clock()
        self._grants = {k: v for k, v in self._grants.items() if v > now}
        while len(self._grants) >= _MAX_GRANTS:
            self._grants.pop(next(iter(self._grants)))
        self._grants[key] = now + _GRANT_SECONDS

    # ---- audit

    def _finish(self, record: dict, started: float, tool: str, inp: Any, allowed: bool, outcome: str, message: str,
                *, asked: bool, reply: str | None = None) -> tuple[bool, str]:
        self._seq += 1
        record.update({
            "ts": datetime.now().astimezone().isoformat(timespec="seconds"), "seq": self._seq, "input": redact_input(tool, inp),
            "asked": asked, "reply": None if reply is None else scrub(reply)[:80], "result": outcome,
            "ms": int((self._clock() - started) * 1000),
        })
        record.setdefault("challenge_ok", None)
        try:
            self._audit(record)
        except Exception as exc:  # noqa: BLE001
            if allowed and record.get("decision") == "ALLOW":
                log.warning("audit write failed (allowed call proceeds): %s", type(exc).__name__)
            elif allowed:
                log.error("audit write failed, declining: %s", type(exc).__name__)
                return False, MSG_ERROR
            else:
                log.error("audit write failed (call stays declined): %s", type(exc).__name__)
        return allowed, message

    def _best_effort_audit(self, record: dict) -> None:
        try:
            self._audit(record)
        except Exception as exc:  # noqa: BLE001
            log.warning("audit write failed: %s", type(exc).__name__)


def _resolve_paths(paths: list[str]) -> dict:
    real: dict[str, str] = {}
    exists: dict[str, bool] = {}
    for p in paths:
        try:
            resolved = os.path.realpath(p)
            if resolved.startswith("\\\\?\\") and not resolved.startswith("\\\\?\\UNC"):
                resolved = resolved[4:]
            real[p] = _n(resolved)
            exists[p] = os.path.exists(p)
        except (OSError, ValueError):
            continue
    return {"real": real, "exists": exists}
