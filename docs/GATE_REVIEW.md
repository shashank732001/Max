# Risk gate: differential review (C++ port vs the Python gate)

The Python gate (`maxbot/riskgate.py`, read only) is the oracle. A seeded differential harness generates inputs, runs them through
Python in-process and through `max_gate_batch.exe` (the C++ gate), and reports, minimises and stores every disagreement.
This review was cut short to fit the usage window: what was and was not covered is stated plainly below.

## Tools (all new, all under `tools\` and `tests\gate\`)

| File | Purpose |
|---|---|
| `tools\gate_diff.py` | driver: Python oracle vs C++ worker, delta-debugging minimiser, rule and rule-pair coverage counters |
| `tools\gate_gen_fuzz.py`, `gate_gen_fuzz2.py` | 22 seeded families (grammar for PowerShell / cmd / bash, path spellings, Unicode, URLs, MCP and desktop tools with foreground classes, structure and types, huge and deep inputs, regex-adversarial, dialogue / grants / taint traces, answers, rule-steered corpus mutation) |
| `tools\gate_gen_json.py` | JSON parser vs `json.loads` / `json.dumps` corpus (6,090 rows) |
| `tools\gate_make_regress.py` | builds `regress*.jsonl` (every disagreement + hand-written rows) and `fuzz*.jsonl` (sample) from a run |
| `tools\gate_diff_full.sh`, `gate_diff_par.sh` | parallel runs of all families (`gate_diff_full.sh OUT SEED [SCALE]`) |
| `tools\gate_timing.py`, `gate_triage.py` | worst-case timing probe (Python child killed after a limit), compact triage |
| `tools\gate_build_asan.bat`, `gate_asan_run.sh`, `gate_build_quiet.bat` | ASan / RTC builds, ASan corpus run, quiet release build |
| `tests\gate\batch_main.cpp` (`max_gate_batch`) | JSON-lines worker used by the driver |

Corpus additions: `json.jsonl` (6,090), `regress.jsonl` (353 explicit rows), `regress_traces.jsonl` (87 authorize traces),
`fuzz.jsonl` (1,097 sampled rows), `fuzz_traces.jsonl` (26 traces), `fuzz.counts.json`. The bulk is regenerated from seeds:
`tools\gate_diff_full.sh OUT 11 1.0` (seed 11, default sizes below). The parity runner and `max_gate_tests` replay all of it.

## Rows tested (differential, Python vs C++)

Full run, seed 11, scale 1.0 (about 540,000 rows), plus earlier seed 2/3/5 runs and a final seed 23 re-run at scale 0.08 (about
51,000 rows) after the fixes:

| family | rows | | family | rows |
|---|---|---|---|---|
| shell (grammar, wrappers, encodings) | 60,000 | | corpus_mut (new mutation operators on test cases) | 60,000 |
| shell_known (vocabulary x flag x path) | 50,000 | | rules (rule-id steered) | 50,000 |
| paths (all file tools) | 40,000 | | corpus_wrap | 30,000 |
| paths_shell | 40,000 | | mcp | 30,000 |
| unicode | 40,000 | | desktop (x foreground classes) | 30,000 |
| urls | 30,000 | | structure (types, keys, tool names) | 25,000 |
| unicode_words | 15,000 | | bash / cmd | 15,000 each |
| repr (non-dict inputs) | 15,000 | | dialogue traces | 6,000 |
| answers (speech-recognition slop) | 5,000 | | realroot | 3,000 |
| taint traces | 2,000 | | huge / regex | 600 / 800 |

Existing corpus: 147,581 rows in `max_gate_parity` (was 139,980) at 0 mismatches after all fixes (see "Final numbers").

## Disagreements found and fixed (C++ changed, Python untouched)

1. **`urllib.parse` bracket check (3.13.7).** Python 3.13.7 `urlsplit` runs `_check_bracketed_netloc` (data before `[`, data after `]`
   that is not `:`, hostname taken after the last `@`); the port had an older check. Minimal: `WebFetch {"url": "p://[::]\ua789"}`
   (Python: "unreadable web address", C++: fetch a page from ::). Also `http://[::1]@example.com/`. Fixed in `pynet.cpp`.
2. **Lone surrogates at the JSON boundary.** Python keeps `"\ud800"` in a `str` and gates normally; the C++ JSON parser rejected the
   whole message and `py::decode` threw (everything became GATE-ERR). Minimal: `PowerShell {"command":"\ud800"}`. Fixed: new
   `parse_python_json` (a `json.loads` clone: WTF-8 lone surrogates, NaN / Infinity, big ints, dict duplicate-key semantics,
   depth bound 1000), `py::decode` accepts WTF-8, new `json_dumps` serialiser (nlohmann `dump()` throws on them).
3. **Audit hash of surrogates.** Python hashes `text.encode("utf-8","replace")` (a surrogate becomes `?`); C++ hashed the raw bytes, so
   `keys` / `content` audit hashes and the REPEAT challenge words differed (`mcp__ma\udc00x__upload_file`: "hammer tunnel" vs
   "otter marble"). Fixed in `sha256_hex` / `placeholder_challenge`.
4. **Case-folded subject vs `\w` / `\b`.** re.IGNORECASE is emulated by folding the subject; U+1FBE (a word character) folds to U+0345
   (not one), so `remove-\u1fbe` escaped the relaxed keyword fallback (Python CONFIRM SH-UNKNOWN, C++ ALLOW) and `\b` boundaries
   differed (secret-scrub URL rule). Fixed: in caseless patterns `\w` / `\W` / `\b` use the word set plus fold targets of word members.
   Residual: a genuine U+0345 now counts as a word char in caseless patterns (Python: not). No other class is affected in the tables.
5. **Malformed `facts`** (non-mapping `real` / `exists`): Python raises, so GATE-ERR; C++ ignored them. Matched (internal data only).
6. **Dangling match view (found by AddressSanitizer).** `Shell::net_static` searched a temporary `std::string` and used the match after
   it died (`[IO.File]::Delete('literal')`): heap-use-after-free; the corpus passed by luck. Fixed (`shell_rules.cpp`).
7. Harness-only: the stateful runner treated a truthy non-bool console answer as false; fixed in `tests\gate\parity.cpp`.

## Native-only robustness (things Python cannot suffer from)

* **Bounds.** Every `pcre2_match` has a match limit (3,000,000 steps, override `MAX_GATE_MATCH_LIMIT`), depth limit and 20 MB heap limit, and
  each `assess` runs under a 4 s wall-clock budget (`py::set_time_budget_ms`). Exceeding any of them throws inside the policy walk and ends
  in `DENY GATE-ERR`; the verdict is built after the budget is disarmed. The spoken dialogue is deliberately not under a budget.
* **Timings** (release, this machine): 100 KB shell commands 0.3-1 s (Python 0.3-2.6 s); `powershell -enc` followed by 100,000 x `` `n`` in
  the relaxed profile: C++ 4 s then GATE-ERR; Python is quadratic there (2 s at n=2,000, hours at 300,000: effectively a hang). A
  `delete from t` + 200 KB query: C++ GATE-ERR in 0.03 s (Python about a minute). The regex family's worst C++ row was 3.5 s.
  These are Python hangs where C++ ends in DENY within the budget: a deliberate, documented divergence.
* **Exceptions.** `assess` catches everything (including `bad_alloc`, budget, match limit) and also guards `make_verdict` (Python lets a
  `RecursionError` escape `_verdict` on a REPEAT with a very deep input); `authorize` catches `...` and returns `MSG_ERROR`.
  Deep values: `dump` is depth-bounded (1000); a 1,500-deep value gives a fail-closed verdict (unit test).
* **Thread safety.** `RiskGate` now serialises every public member on one recursive mutex. `authorize` holds it through the spoken
  dialogue, so a second tool call waits for the first decision (one microphone, one speaker, one grant order; callbacks run on the
  caller thread, re-entry from a callback is allowed). Wiring rule: never hold a lock the callbacks need while calling `authorize`.
  `assess` and all free functions are pure (thread_local caches only) and need no lock. Unit test: 8 threads x 25 calls, results equal
  to a serial run, audits = calls, dialogues never overlap. No ThreadSanitizer exists for MSVC; this is a stress test, not a proof.
* **AddressSanitizer.** `tools\gate_build_asan.bat asan` builds `build-gate-asan` (MSVC cannot combine ASan with `/RTC`; use
  `tools\gate_build_asan.bat rtc` for the Debug/RTC build). It found finding 6. The full-corpus ASan run takes hours (the `lib` code-point
  sweeps) and was not completed; the fuzz families were not run under ASan, and the RTC build was not run. Treat ASan as partially done.

## Key order of the tool-input object (question from the app agent)

Test: 23,234 comparisons, Python gate only (families mcp, desktop, structure, paths, urls, corpus_mut, rules, repr), each input run in
original, key-sorted and key-reversed order. Result: **order changes the verdict in 4 cases, always the ORDER of the rule ids** (and therefore
`reason`; the spoken summary can differ whenever the first max-tier hit changes) in the MCP assessors, which iterate `inp.items()` and
append hits per key (e.g. `mcp__playwright__checkout` with `["aria_label","url","uri","element"]`: `MCP-REPEAT; URL-RULE; P-UNRES` vs
`MCP-REPEAT; P-UNRES; URL-RULE`). The decision tier and the set of rules never changed in the sample, but "never" is not proven.
**The wiring must pass insertion-ordered JSON** (the CLI's own key order, `nlohmann::ordered_json`, which is what the gate's `Json` is). A sorted
`nlohmann::json` is not provably equivalent; also, `Authorizer` should hand the gate the object exactly as parsed (use `parse_python_json`, which
keeps duplicate-key semantics too). The placeholder challenge words are key-order independent (canonical form sorts keys).

## Rule coverage gaps

The coverage counters are in each `summary.*.json` (`rules`, `pairs`). Rule ids that exist in the Python source but that the harvested corpus
never fires cannot be steered by the `rules` family (it seeds from corpus cases that fire a rule); a few ids that need special state
(`DESKTOP-MAX` through a real ancestor pid, `GLOB-SECRET`, `SEND-CLOUD` variants) are only reached through the hand-built families. A full
list of never-exercised rule ids and pairs was not produced in this window: run `tools\gate_diff_full.sh OUT 11 1.0` and compare `rules`
in the summaries against `grep -o 'Hit([A-Z]*, "[A-Z0-9-]*"' maxbot/riskgate.py`.

## Suspicious Python-gate behaviours (for the lead; nothing was changed)

1. Raising paths that become GATE-ERR (fail closed, fine) but are surprising: `RecursionError` from `_verdict` escapes `assess` for a REPEAT verdict on
   a very deep input (outside the `try`).
2. `_check_bracketed_netloc` makes `urlsplit` raise for `http://[::1]@example.com/`: the gate answers "unreadable web address" (CONFIRM). Fine,
   but the verdict depends on the Python patch level (3.13.7 here): re-run this corpus when the interpreter changes.
3. Order-dependence of rule order / summary on dict key order (section above): harmless for the decision, visible in spoken text and audit.
4. No ALLOW for a plain deletion / send / vault read / credential read was observed in any of the sampled verdicts reviewed by rule id; no
   systematic review of the 300,000+ ALLOW verdicts was possible in this window, so this is absence of evidence, not a clean bill.

## Final numbers and honest residual risk

See the last section of the lead report for the final parity counts. Residual risk, in order: (1) behaviour that depends on the Python version
and on library tables (urllib, ipaddress, unicodedata of 3.13.7) drifts silently when the interpreter changes; (2) caseless-regex emulation
by subject folding is an approximation (finding 4 was one class; the exact fix is a real Python-semantics regex layer); (3) families not run:
IPv6 zone edge cases beyond those sampled, `ctypes` paths (ancestor pids are real, tested only with fake pids), real filesystem facts
(`resolve_paths` is injected in all tests), concurrency under a real brain; (4) ASan only partly done; (5) the spoken dialogue is tested with
scripted callbacks, not with real speech recognition output.

## End-to-end test findings (intentional C++ divergences from the Python reference)

Found by an end-to-end run of Max (real Claude turns, relaxed profile). Each is stricter than `riskgate.py`, listed here so the parity
corpus (147,581 rows, still 0 mismatches) is understood to cover the reference behaviour only. Count of corpus rows that changed: 0 in every
case (the new behaviour is behind a C++-only flag or matches no corpus row); the unit tests in `tests\gate\test_gate.cpp`,
`tests\app\test_gate_authorizer.cpp` and `tests\desktop\test_ui.cpp` lock the new behaviour.

1. **Deletes that slipped through (reported: a `Remove-Item` ran with `rules: []`, `asked: false`).** Not a defect in the common shapes:
   `Remove-Item`, `rm`, `del`, `erase`, `ri`, `rd`, `rmdir`, `-LiteralPath`, `-Path`, quoted, `-Force`, piped, `;` and `&&` chains,
   `cmd /c del`, `[IO.File]::Delete` all CONFIRM (REPEAT when wildcard / recursive). The ALLOW is the documented "disposable delete"
   (`SECURITY_POLICY_V2.md` section 2): a target strictly inside `%TEMP%`, or a file a `Write` call created in this process
   (`RelaxState::created`, `gate.cpp after_allowed`). A sandbox folder under `%TEMP%`, or a file Max just wrote, therefore deletes without a
   question while siblings made by the shell ask. Kept as designed (test: "documented exemptions stay"). Real gaps found and closed, all previously ALLOW outside `%TEMP%`: `node/bun -e "require('fs').rmSync/rm/rmdir/unlink(Sync)(...)"` and
   destructured `rmSync(...)` (the reference only knew the literal `fs.rm...`; the corpus even holds `node -e "require('fs').rmSync('a')"`
   as ALLOW), `Shell.Application ... InvokeVerb('delete')`, and `wmic ... delete` (`SH-METHOD` knew it, the relaxed tiering did not).
   Done as ONE new relaxed-only hit `DEL-SCRIPT` (CONFIRM) in `relaxed_extras`, behind `PolicyContext::extra_delete_shapes` (C++ only,
   default false, set by `make_policy_context`), so the strict profile and every corpus row are untouched. Divergence: stricter on those
   inputs only, in the app.
   Not closed (inherent to a text gate): constructed command names such as `&('Remove'+'-Item')`, `sdelete`, `npx del-cli`.
2. **audit.log readable.** The reference rule P-AUDIT allows reading `data\audit.log*` and `data\max.log*` (`SECURITY_POLICY_V2.md`
   table: "P-AUDIT read ALLOW"). The owner wants them unreadable by the tools. `PolicyContext::deny_audit_read` (C++ only, default
   false so the corpus is unchanged; `make_policy_context` sets it) makes `classify_one` fall through to P-VAULT (DENY) for them.
   The effective data folder was already covered: with `--data-dir` the root is the data folder's parent, `ask.token`, `unlock.dpapi`
   and everything else under `data\` were already P-VAULT DENY for Read / Grep / Glob / Edit / shell. Divergence: reads of `audit.log*` /
   `max.log*` directly under the vault folder, app only.
3. **Taint after WebFetch.** Works as designed: `taint_source` returns `webfetch` / `websearch`, `after_allowed` sets the state, and the
   audit field `tainted` is the state BEFORE the call (so the fetch's own record says false) and is reset by `begin_turn()` for every
   new owner request (design section 4). Records of later calls in the same request say true. Tests added; no code change.
4. **`Start-Process 'mailto:...'`.** ALLOW by design (`SECURITY_DESIGN.md` SH-START, `SECURITY_POLICY_V2.md` `open_app`: "it only opens a
   draft"); the UI-SEND pre-check and SH-MAIL gate the actual send. Unchanged.
5. **"Don't Save" raised UI-DELETE.** `kDeletePhrases` (`ui_logic.cpp`) listed discard / don't save / do not save / without saving. Removed
   (they discard an unsaved scratch document: neither a delete nor a send); added "to recycle bin". Delete, Remove, Erase, Empty (Recycle
   Bin), Trash, Uninstall, Format, Clear all / history / cache / data still ask. C++-only UI check, not part of the parity corpus.
6. **"Python" in refusals.** The P-SELF text ("change Max's own program files or Python") is part of the reference rows (thousands of corpus
   rows compare it), so the gate library keeps it; `GateAuthorizer` removes " or Python" from every spoken line and returned message.

## Security-review follow-ups (C++ only; same pattern: new strictness behind flags the app sets, parity corpus untouched)

7. **Wildcards and recursive Grep/Glob reaching Max's data files** (`PolicyContext::deny_data_reach`, default false; `make_policy_context`
   sets it). Before: `Get-Content C:\max\d*\unlock.dpapi`, `...\dat?\ask.token`, `...\*\audit.log`, `cat /c/max/d*/ask.token` were ALLOW because
   `wild_reps` / `vault_suffix` did not list `audit.log`, `max.log`, `ask.token`, `unlock.dpapi`, `unlock.fail`. Now (flag on): all five names are
   in `wild_reps` (any wildcard that can match one is P-VAULT DENY like the literal path; `audit.log` follows `deny_audit_read`), `ask.token` and
   `unlock.dpapi` join the vault-name suffix rule, and the Glob/Grep GLOB-SECRET word list gains them.
   **Rule for Grep / Glob** (`assess.cpp search_reaches_data`): the search root is `path` (default: the working folder). It matters only when
   that root is the data folder's ancestor (the config root, the home folder when Max lives under it, a drive root). Then, for Grep (a
   recursive content search): no `glob` filter, a `!`-only filter, or a filter that can match a data file name (`*.log`, `**/*.{py,token}`) is
   DENY (P-VAULT: "search a folder that contains Max's private data; pick a narrower folder or a file filter that leaves it out"); a
   filter that cannot match one (`*.py`, `*.{cpp,hpp}`) is allowed. For Glob (names only): DENY only when `pattern` (relative to the root, `**`
   recursive) can match a data file, so `**/*.py` and `*.log` (not recursive) in the home folder stay allowed. The gate cannot express "exclude
   this folder", so there is no rewrite; the message tells the model to narrow the path. Searches elsewhere are unaffected. Shell recursion
   (`gci -r`, `findstr /s`, `rg`, `grep -r` piped to a reader) was already modelled by `SH-ENUM-DATA` (DENY inside Max's folder, CONFIRM from
   an ancestor such as home) and now also sees the added names. Divergence: stricter on those inputs only, in the app.
8. **Constructed delete commands** (`extra_delete_shapes`, relaxed `relaxed_extras`): the call operator or `.` followed by `(`
   (`&('Remove'+'-Item') x`, `& (gcm R*-It*) x`), and `iex` / `Invoke-Expression` of a parenthesised, `$variable` or concatenated argument, give
   CONFIRM `SH-UNKNOWN` (what `$c='Remove-Item'; & $c` already got). `DEL-SCRIPT` now also matches `.rm(` / `.rmdir(` / `.unlink(` (+`Sync`),
   e.g. `fs.promises.rm(...)`, `const fs=require('fs'); fs.rm(...)`, but only when the text names fs / require / node / bun / deno. A literal
   `iex 'Get-Date'` and plain text such as `echo "a.rm(b)"` are not flagged.
9. **"Discard" is a delete again** (`ui_logic.cpp`): "Discard Changes" (VS Code, GitHub Desktop) and a mail "Discard" destroy work, so they
   ask. Only "Don't Save" / "Do not save" and "Without saving" stay non-destructive; "Delete without saving" and "Discard and close" ask.
   (Replaces the discard part of item 5.)
10. **"or Python" strip** (`gate_authorizer.cpp user_text`): rewrites only the gate's exact fixed wording ("Max's own program files or Python")
    instead of every " or Python" in the spoken text, so a model-chosen path or name like `x or Python.txt` is read out as it is.
11. **`[gate] block_mode = "ask"`** (`PolicyContext::block_ask`, default false in the library; `make_policy_context` sets it to true unless the
    profile says `block_mode = "deny"`). Incident: a DENY (`DESKTOP-MAX`, typing into Max's own window that had focus) made the model announce that its
    tools were blocked. With the flag on, `RiskGate::decide` turns a DENY verdict into the strongest confirmation (REPEAT: two random words, no
    grant is remembered) with the preface "I flagged this as risky, and I may have misheard you: <summary>. To go ahead, repeat: <words>."
    Rules that stay DENY: `P-VAULT`, `P-CRED`, `P-BROWSER`, `SH-CRED`, `GLOB-SECRET` (Max's secret material, saved-credential extraction) and the
    fail-closed `GATE-ERR`. `DESKTOP-MAX` becomes a silent tool error ("the window in front is Max's own window; focus the target app first"), not a
    question: it is a focus mistake the model can fix itself. Former DENYs that now ask: `P-SELF`, `P-ROOTDEL`, `OBF-HIDDEN`, `OBF-DISGUISED`. Divergence: the
    Python gate DENYs all of these; the parity corpus runs with the flag off (0 mismatches).
    **Messages** (`gate_authorizer.cpp model_text`, all modes): the model-facing denial / decline / timeout texts are rewritten to say that only
    THIS action was not carried out and nothing else is blocked (the gate library keeps the Python texts for the parity corpus). The gate keeps no
    strike, lockout or persistent taint across requests (`begin_turn` clears taint; grants are per exact call, 120 s, and never issued for these).
12. **Variable-built paths ending in a protected name** (`PolicyContext::deny_data_reach`; `shell.cpp scan_segments`, `paths.cpp var_path_names_vault`).
    Before: `$d = "<data dir>"; Get-Content $d\recovery.key`, `Get-Content ${d}\vault.key`, `cat $D/ask.token` were not path-checked at all (a token
    that starts with `$` other than `$env:` / `$home` is not "path-like"), so the `$d\...` read could be ALLOW. Now (flag on): any token that contains a
    `$` and ends in `\` or `/` plus `vault.key`, `core.mem`, `week.mem`, `secrets.mem`, `unlock.fail`, `unlock.dpapi`, `ask.token`, `recovery.key`
    or `ask_lan.thumb` (optionally with a `.bak`-style suffix) is DENY `P-VAULT`, whatever the variable holds. `ask_lan.thumb` also joins the
    vault-name suffix rule. Not covered: a bare name built by a function (`Join-Path $d vault.key`) has no `$` in the token; the data folder itself
    is still denied by its resolved path. Divergence: stricter on those inputs only; the parity corpus runs with the flag off (0 mismatches).
    **Spoken summary of a delete through a variable** (`PolicyContext::extra_delete_shapes`): `Remove-Item $d\notes.txt` used to read "delete files I
    can't see listed, plus 1 more step"; it now reads "delete files at a path I can't check, $d\notes.txt, plus 1 more step". The Python text stays
    when the flag is off (the corpus compares it).
13. **Watch tools** (`PolicyContext::allow_watch_tools`, default false in the library; `make_policy_context` sets it). `mcp__max__watch_until`,
    `watch_list` and `watch_cancel` only look at a window with UI Automation and store the owner's follow-up text; they act on nothing, so they are
    ALLOW in both profiles with no spoken confirmation (strict used to ask `MCP-MAX` for any unknown `max` tool; the parity corpus has no such row and
    runs with the flag off, 0 mismatches). When a watch ends, the stored follow-up runs as an ordinary model turn: every tool call in it goes through
    the same authorizer, grants and confirmations as if the owner had just spoken it. Text read from the watched window is only compared with the
    owner's `text_appears` / `text_gone` string; it is never put in a prompt or in `then`. Divergence: the Python gate asks for these tools.
14. **Screen share tool** (`PolicyContext::allow_screen_share`, default false in the library; `make_policy_context` sets it). `mcp__max__screen_share`
    only writes one line to the Triton Screen Share app's control pipe (`\\.\pipe\TritonScreenShare`, this user only) on this laptop and, if the
    app is not running, starts it with `--background`. The app shares only to devices already paired on the LAN and the owner asks for it by voice, so
    it is ALLOW with no spoken confirmation in both profiles (strict used to ask `MCP-MAX`; the parity corpus has no such row and runs with the flag
    off, 0 mismatches). Divergence: the Python gate asks for this tool.
15. **Confirmations over the phone remote** (`src/app/phone_bridge_impl.*`, `runner.cpp`; docs/PHONE_PLAN.md). Not a gate rule: the gate's policy,
    verdicts, taint, grants, REPEAT challenge, `confirm_timeout_s` (8 s per attempt), `dialog_budget_s` (40 s) and the brain's `gate_timeout_s` are
    untouched for voice, and `gate.cpp` / the parity corpus are not changed. Only the I/O channel of `GateDeps` is swapped: while a PHONE turn is running
    (`PhoneBridgeImpl::gate_active()`, one phone turn at a time, never at the same time as a voice turn) the `say` / `listen` / `chime` the app hands
    the gate go to the phone instead of the speakers and the microphone. The gate still holds the app's dialog lock for the whole dialogue.
    * `say(question)` becomes the phone's confirm card (`state = "confirm"`, `confirm_question` = the exact words Max would have spoken, a fresh random
      `confirm_id`); the gate's refusal lines ("Only that one action is off the table ...", "I didn't catch that, so I left it.") are appended to the
      answer; its "Sorry, I need a clear yes or no." / "Please say: ..." retry lines are not shown (the card is still up).
    * `listen(timeout)` waits for `POST /api/confirm` and returns exactly `"yes"` or `"no"` to the gate's own classifier, which decides as for a spoken
      answer. Nothing else is ever returned as an answer: no default, no timeout-as-yes, no answer carried over from another question (a new question
      gets a new `confirm_id`; a stale or wrong id is a 404; an answer is taken once). No answer within the gate's `timeout` returns "nothing heard":
      the gate asks once more and then records `timeout` = No, says its "I left it" line and ends the turn (`GateDeps::unanswered`), as for voice.
      Cancelling the turn or shutting down also ends the wait with "nothing heard".
    * Phone confirm window: picking up a phone takes longer than answering aloud, so for the PHONE channel only `gate_listen` ignores the gate's 8 s
      and waits `[phone] confirm_timeout_s` (code default 60, clamped 5-600) for the Yes / No. The gate's decision logic is unchanged: no answer is
      still "nothing heard" (never a yes); the gate's second attempt at the same unanswered question returns "nothing heard" at once (one window per
      question, not two; the 40 s dialog budget would end it anyway), so the outcome is `timeout` = No after one window. Tests:
      `tests/app/test_phone_bridge.cpp` (window longer than the gate's, one window per question, default 60) and the e2e over TLS.
    * Request hygiene added in the security review: `Host` must be an IPv4 literal, `name` or `name.local` and an `Origin`, when sent, must equal
      `https://<Host>` (DNS rebinding / CSRF from a page open on the owner's devices); no CORS headers; confirm / turn ids come from the OS RNG.
    * A REPEAT-tier question (a two-word challenge: "Security check ... say: x y") cannot be answered from the phone: the card has only Yes / No and
      the bridge never supplies the challenge words, so a Yes fails the challenge and the call is declined, a No declines it. Those actions stay
      voice-only. The phone's Yes is also never used for `console_confirm`.
    * The request needs the phone's bearer token (paired with a code shown on this PC); the channel adds no way to approve anything without it. A
      phone turn is subject to the same `begin_turn()` taint reset, the same audit entries (`asked`, `result`, `reply` = "yes" / "no") and the same
      tool registry as a voice turn.
    * The Siri Shortcut routes (`POST /api/ask`, `POST /api/ask/confirm`) use this same phone confirmation channel: the gate question is returned as
      `state = "confirm"` and answered with a yes / no ("yes" / "no" text or a boolean) from a paired device (bearer token); it ends in the same
      `PhoneBridge::confirm`. REPEAT-tier questions are still not approvable (the bridge never supplies the challenge words), and no answer within
      `[phone] confirm_timeout_s` is a No (the turn ends as declined, never an allow). An anything-else answer is a 400 and answers nothing.
    Divergence from voice: none in decisions; the confirmation is not spoken and no chime plays on the PC. A stolen paired phone can approve what
    its owner could approve by voice (CONFIRM tier, not REPEAT): "Forget paired phones" in the settings panel revokes every token.
