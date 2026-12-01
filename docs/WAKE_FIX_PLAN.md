# Wake fix plan (false repeated-call wake, missed wakes under media)

One work package, one builder: all changes touch `src/wake/kws_policy.cpp`, `src/wake/kws.hpp`, `src/ears/ears.cpp|hpp`, `src/apps/max_wake_bench.cpp` and the same tests.

## Facts checked in the code

- The repeated-call rule is `Ears::wait_for_wake`, ears.cpp ~140-153. It runs BEFORE the KWS block, so it never sees the hit. State is `last_near_miss_` only. `WakeMatcher::is_short_near_miss` (wake.cpp:436): clip <= 1200 ms, 1-2 tokens, `best_score >= repeat_min_score` (40).
- The KWS has NO confidence. `KwsHit` carries only keyword, end_sample, offset_s and the keyword's configured threshold (sherpa C API reports no score; kws.hpp:17). A "hit confidence" guard is not possible. Guards must be structural (transcript, offset, length, rejected phrase).
- `KwsPolicy::near_miss_score` is read from `repeat_min_score` (kws_policy.cpp:75). The repeat rule and the KWS "short burst, near miss" clause share one knob. Split them.
- `kws_decide` has no idea speakers are playing. `Ears::media_mode_` exists; it is set by `update_media_mode()` and only gates chunking and the log tag.
- Late-offset rule: `offset_s` is measured from the chunk start, including the 1 s carry. A media chunk cut is arbitrary, so "late" says nothing about whether the name opens a sentence. Hits are consumed per chunk (`take_hits` forgets), so relaxing the offset cannot double fire on the carry.
- Config: `config_defaults()` (src/core/config.cpp:15) has `"wake": {}`. All wake defaults live in code (`wake.value("k", default)` / `num(...)`). The parity test (tests/test_core.cpp:106, `config_defaults() == corpus["defaults"]`) is therefore NOT affected by new wake keys. Do not add them to config_defaults or tests/corpus/wake_corpus.json.
- Log evidence on repeated-call wakes (max.log*; first clip score / second clip score, kws):
  - 11-30 19:37 "Thank you." 44 none, then "Oh, okay." 62 none, media playing: FALSE.
  - 11-26 19:13 "I'm Matt." 57 none, then "Mx" 80 kws=MAX, media: plausible real.
  - 11-28 17:03 "Few marks" 89 kws=MAX (rejected, real word), then "A match" 50: plausible real.
  - 11-30 13:15 "Three, my." 46, then "Hey mugs" 71, kws none, no media: plausible real, ungrounded.
  - 11-23 13:06 "In Max" 100, then "It works" 44 kws=MAX: plausible real.
  - Every plausible-real case has either a KWS hit on one clip or scores that are not both mid-teens; the false one has no KWS hit, media on, and a 44. So: under media require KWS grounding and a higher score. Outside media keep today's behaviour (13:15 would be lost by a blanket grounding rule).
- KWS-near-miss wakes in the log: 13:04 "Femat" 50 (+1.25 s, no media), 11-16 "Thanks" 60 ("maks" alias, media). Both are doubtful.
- Media numbers from the logs: of KWS wakes, 0 under speakers, 3 without. 5 "late/no corroboration" rejections under speakers (log grep, only partially covering the 843 utterances).

## Change A: repeated call needs acoustic grounding under media

Files: src/wake/kws.hpp + kws_policy.cpp (pure helper, testable), src/ears/ears.cpp (use it).

New pure function (kws.hpp):

```
/// "Max, Max": may the second near-miss clip wake him?  While speakers play it needs the spotter to have heard MAX on one of the two clips
/// and a closer transcript, because a TV says "Thank you." / "Oh, okay." all evening.
struct RepeatCall { bool media; bool kws_now, kws_prev; double score_now, score_prev; };
bool repeat_call_allowed(const RepeatCall& r, double media_min_score);   // kDefaultRepeatMediaMinScore = 55.0
// body:
//   if (!r.media) return true;                       // unchanged outside media
//   return (r.kws_now || r.kws_prev) && std::max(r.score_now, r.score_prev) >= media_min_score;   // one clip must look like the name
```

Using max (not min) keeps 11-28 (89/50) and 11-26 (57/80). 19:37 (44/62) is rejected by the missing grounding alone; the score adds margin.

ears.cpp, move the repeat block after the KWS block (currently 140-153), keep it before `log_wake_heard`:

```
// state (ears.hpp): double last_near_miss_=0; bool last_near_miss_kws_=false; double last_near_miss_score_=0;
const bool kws_now = hits seen in this burst (kws_best_hit != nullptr), set in the KWS block (hoist a bool out of it)
if (!match.matched && matcher_.is_short_near_miss(match, text, clip.speech_ms/1000.0)) {
  t = now_s();
  if (last_near_miss_ > 0 && t - last_near_miss_ <= matcher_.repeat_window_s &&
      wake::repeat_call_allowed({media_mode_, kws_now, last_near_miss_kws_, match.best_score, last_near_miss_score_}, repeat_media_min_score_)) {
    ...existing matched=true, via = "repeated call" (log "repeated call, spotter-grounded" when media)
  } else { last_near_miss_ = t; last_near_miss_kws_ = kws_now; last_near_miss_score_ = match.best_score; }
}
```

Note the existing `is_short_near_miss` call currently runs before KWS and needs `match` unmatched; after the move a KWS wake (via decide) already sets `matched`, so the near-miss path only runs for non-woken clips. Reset all three in the two places `last_near_miss_ = 0` is set.
Config key: `[wake] repeat_media_min_score` (default 55.0), read in Ears ctor next to `media_chunk_s`.

Tests (tests/ears/test_kws.cpp unless noted):
- `repeat call: speakers playing, no spotter hit on either clip never wakes` : the 19:37 values `{media=true,false,false,44,62}` -> false.
- `repeat call: speakers playing, grounded and close wakes`: `{true,true,false,80,57}` (11-26) -> true; `{true,false,true,50,89}` (11-28) -> true.
- `repeat call: speakers playing, grounded but nothing close`: `{true,true,false,44,46}` -> false.
- `repeat call: no media, behaviour unchanged`: `{false,false,false,46,71}` (11-30 13:15) -> true.
- Ears level, Harness in test_kws.cpp: `ears + kws: "Thank you." then "Oh, okay." with speakers playing do not wake`. Set `h.mic->set_media_db_for_test(-30.0)`, `h.stt->texts = {"Thank you.", "Oh, okay."}`, two `h.utterance(6, 40)` (6 frames = 192 ms > idle_min_speech_ms), sleep 300 ms, `CHECK_FALSE(a.done)`, close. REQUIRE first that `matcher.match("Thank you.",0.2)` gives `is_short_near_miss` true so the test fails on the old code; if the real fuzzy score is below 40 for either text, use texts that score >= 40 ("Oh, okay." 62 is stable, "Thank you." 44 is from the log). Control case in the same file: no media, `{"Months.","Match."}` with no hit still wakes through "repeated call" (existing behaviour).
- tests/test_wake.cpp: nothing to change (is_short_near_miss untouched).

## Change B: KWS under media (bare MAX hit with empty or non-sentence transcript)

Files: src/wake/kws.hpp (`KwsPolicy` + signature), kws_policy.cpp, ears.cpp:166, max_wake_bench.cpp:205.

```
// kws.hpp
struct KwsPolicy { ...  bool media_relax = true;        // [wake] kws_media_relax: kill switch
                        double near_miss_score = 55.0;  // [wake] kws_near_miss_score (was repeat_min_score; see C)
};
KwsDecision kws_decide(const KwsPolicy&, const KwsHit&, const std::string& transcript, double speech_s, double best_score, bool media = false);
// kws_policy.cpp from_config:
p.media_relax = wake.value("kws_media_relax", true) (bool)
p.near_miss_score = num("kws_near_miss_score", p.near_miss_score);   // stop reading repeat_min_score here
```

In `kws_decide`, corroborated path, after the `kws_rejected_phrase` check and the "named in a sentence" check is moved ABOVE the offset check (so media saying "max is..." is still rejected):

```
const bool relax = media && p.media_relax;
if (!relax && hit.offset_s > p.bare_max_offset_s) { why = "bare name late in the burst"; return d; }
...
// media chunk (3-4 s): speech_s is the chunk, never "short".  The transcript is empty or is no real sentence -> the spotter alone is the evidence.
if (relax) {
  if (w.empty())                          d.why = "media chunk, empty transcript";
  else if (all_confusion)                 d.why = "media chunk, confusion word";
  else if (w.size() <= p.short_words && !real && best_score >= p.near_miss_score) d.why = "media chunk, near miss";
  else fall through to the normal ladder
  -> wake with strip_words = (hit.offset_s <= bare_max_offset_s ? min(kw_words, w.size()) : 0)
}
```

`real` / `named` / rejected-phrase guards stay: a chunk whose transcript is a real sentence (the media actually saying "max" in speech Moonshine can read) is still rejected, because the transcript path is then the judge. The residual risk is media saying "max" while Moonshine returns "": nothing acoustic can tell that apart (no KWS score). That is measured, not argued: see gates below. If media-alone false wakes rise, add `kws_media_min_gap_s` (no media-grounded wake within N s of the previous one) before shipping; do not ship without the gate number.

Wire-up: ears.cpp:166 pass `media_mode_`; bench 205 pass `s.chunk_s > 0` (`s` has `chunk_s`; check the member name in the Session struct at line ~139-141). Log tag already carries `speakers playing`.

Tests (tests/ears/test_kws.cpp, hit offset via `hit("MAX", off)`; add param `media` at the end):
- `kws decision (media): 19:29:37 4.0 s chunk, hit late, empty transcript wakes`: `kws_decide(P, hit("MAX",2.6), "", 3.6, 0, true)` -> wake, why "media chunk, empty transcript", strip 0. Same call with `media=false` -> no wake "bare name late in the burst" (regression pin).
- `... 19:35:17 no corroboration -> media wake`: `kws_decide(P, hit("MAX",0.9), "", 3.4, 0, true)` -> wake (was "no corroboration" because speech_s > short_ms).
- `media: confusion word`: `("months", 2.6)` wake; `("mac", ...,60)` no wake ("real word"); `("Maximum")` no.
- `media: real sentence stays rejected`: `("I really think we should go now", 3.5, 10, true)` no; `("at max volume", true)` no; `("Max is a good dog", true)` no; `("the match was great today", 3.0, 55, true)` no (confusion word not first, not all confusion).
- `media_relax = false` restores old result for the 19:29 call.
- config test (existing `kws config: defaults...`): `from_config` defaults `media_relax == true`, `near_miss_score == 55`, keys `kws_media_relax`, `kws_near_miss_score`, `repeat_media_min_score` parse.
- Ears-level: Harness, `set_media_db_for_test(-30)`, `kws->arm("MAX")`, `stt->texts={""}`, `h.frames(0.5f, 130)` (4.2 s chunk) -> wait_for_wake returns (woken). Control: media off, same -> must NOT wake (late + empty + not short).

## Change C: "short burst, near miss" clause

Today: `is_short && !real && best_score >= near_miss_score` where near_miss_score = `repeat_min_score` (40). Log: "Femat" 50 and "Thanks" 60 both woke. A transcript score is edit distance to "max"; 50-60 is routinely a plain word. The empty-transcript and confusion-list branches keep the real recall, so this branch can be stricter without hurting 11-25 (empty) or "Months"/"Match".
- New separate key `kws_near_miss_score`, default 55. Blocks "Femat" (50); leaves "Mecs" (60, existing test) and "Thanks" (60) which needs word list help: add to `kDefaultKwsRealWords`: "thanks", "thank", "you", "okay", "oh", "yeah", "yes", "well", "so", "now" (words a TV says; a real one-word call is never one of them, and "hey/okay max" greetings go through the greeting path anyway). Update the same list text in config.example.toml (line 104 already abbreviates) and README.
- Tests: `kws_decide(P, hit("MAX"), "Femat", 0.5, 50)` -> no wake; `"Thanks"`, 0.5, 60 -> "real word", no wake; `"Mecs"` 60 still wakes (existing assertion at test_kws.cpp:58-60 stays green); `"Mecs"` at 54 -> no wake.
- `repeat_min_score` keeps its meaning only for the repeated call (WakeMatcher::near_miss_score).

## Change D: cheap recall under media

1. Sweep, do not guess: `media_chunk_s` 4 -> 3 with carry 1000 (name always lands in a chunk's own 2 s, shorter chunks give Moonshine less bleed per decode, decode count +33 %: CPU check from the bench "decodes" line). Only change the default if the bench shows hits up with command accuracy not down; otherwise keep 4.
2. Do NOT lower `kws_bare_threshold` under media (spotter keywords are built once, cannot be per-mode); sweep it offline with `--kws-bare-thr 0.08/0.15` (res_D/E already did 0.10/0.15).
3. Use `--crop 1` (already in bench) so the command text of a late-hit wake is cropped at the hit (`offset_s - 0.9`); in `Ears` the same crop for strip_words=0 wakes is out of scope here (note for later: command_remainder re-decodes the whole chunk).
No other change.

## Config surface (new keys, all defaults in code)

`[wake]` `kws_media_relax = true`, `kws_near_miss_score = 55.0`, `repeat_media_min_score = 55.0`. Add to: code defaults (`KwsPolicy` fields + `kDefaultRepeatMediaMinScore` in wake/kws.hpp, Ears ctor `wake.value(...)`), `config.example.toml` (after line 102 `kws_short_words`, and the repeat_* comment at line 48-49 which should mention the media rule), README.md lines ~113-117 (the [wake] key table). NOT config_defaults() / wake_corpus.json (wake is `{}` there).

## Measuring offline before/after

Binary: `build-echo\bin\max_wake_bench.exe` (run_ab.ps1 uses it; rebuild that tree for "after"). Recordings exist: `build\echo_bench\rec_{full,m10,m20,music_full}.dump`, owner clips `build\echo_bench\owner`. Save the current build's exe as `max_wake_bench_before.exe` first.

```
$d='build\echo_bench'; $refs="$d\rec_full.dump,$d\rec_m10.dump,$d\rec_m20.dump,$d\rec_music_full.dump"
# before and after (same args; "after" uses the rebuilt exe). Output to ab_before_wakefix.txt / ab_after_wakefix.txt
build-echo\bin\max_wake_bench.exe --ref $refs --owner $d\owner --threads 2 --snr 6,0,-6,-12,-18 --front lift --chunk 4 --quiet-clips 1 --gain-db -24  > $d\ab_after_wakefix.txt
# repeat with --gain-db 0 and -36 and with --chunk 3 --crop 1 for the D sweep
```
Read: per-recording `hit=` counts (recall under media), `false wakes, media alone (...)` (precision; must not exceed the before number, ship gate), the `kws=MAX (...)` tags (new `media chunk, ...` reasons appear). Quiet-room precision/recall (corpus) must not move: 
```
build-echo\bin\max_wake_bench.exe --wavs <wake wav dir from tools\make_wake_wavs.ps1> --set both --kws 1
build-echo\bin\max_wake_bench.exe --wavs <dir> --lone
build-echo\bin\max_wake_bench.exe --wavs <dir> --stream <dir_from_make_wake_stream.ps1> 30    # false wakes on continuous speech
```
The bench has no repeated-call path (it does not model `last_near_miss_`), so Change A is gated only by the unit tests above plus replaying the 19:37 pair in the Ears harness. Unit gates: `build\bin\max_ears_tests.exe` (test_kws, test_ears) and `build\bin\max_tests.exe` (test_wake, test_core parity). Both must stay green: existing assertions that must still hold are test_kws.cpp:51-83 and test_wake.cpp:220-232.

## Not checked / risks

- Did not run the bench or tests (read-only task). The 55 thresholds come from five log pairs, not a corpus: treat them as starting points, confirmed by the media-alone false-wake gate.
- The relaxed media path trusts the spotter alone on empty transcripts; with no KWS score, a TV saying "max" with an unreadable transcript will wake him. Gate on `false wakes, media alone`; fallback is the `kws_media_min_gap_s` guard or `kws_media_relax=false`.
- Spotter-grounded repeat needs the KWS model installed; without it under media the repeated call is simply off (intended).
