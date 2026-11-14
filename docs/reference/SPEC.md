# Max — voice assistant: architecture contract

Local, always-listening voice assistant for this Windows 11 laptop
(i5-1135G7, 4c/8t, 16 GB RAM, **no discrete GPU** — everything local must be CPU-light).
Python 3.13, venv at `max/.venv`. Package name: `maxbot` (never `max`, it shadows the builtin).

## Pipeline

```
mic 16 kHz mono ─► VAD segmenter ─► wake check (Moonshine base via sherpa-onnx, Whisper base.en fallback; "Max", "Hey Max", "..., Max?")
                                        │ matched
                                        ▼
                       command STT (same Moonshine pass when single_pass; Whisper if selected)
                                        ▼
        Brain (Claude Agent SDK, uses the logged-in Claude Code subscription)
          │ every tool call ─► RiskGate ─► ALLOW | spoken CONFIRM | spoken REPEAT | DENY
          ▼
   sentence stream ─► Voice (ElevenLabs streaming PCM ─► speakers; SAPI fallback)
          ▼
   Memory.log(turn)   (encrypted, rolling 7 days)   +   remember() tool (encrypted core memory)
```

Half-duplex: the mic is ignored while Max is speaking (barge-in aside). Called by name alone he answers with a short
spoken word ("Yeah?", cached audio, no beep); with a request he just starts. After a reply Max stays in conversation
mode for `followup_window_s` (default 20 s, renewed each exchange) so the user needs the name only once; "thanks,
that's all" ends it. A request silent for `progress_after_s` gets one spoken progress line. Beeps are off
(`app.chimes`); the risk gate's "confirm" chime stays.

## Layout and ownership (one writer per file)

| Path | Owner | Purpose |
|---|---|---|
| `maxbot/audio_io.py`, `wake.py`, `stt.py`, `tts.py`, `ears.py` | AUDIO agent | mic, VAD, wake phrase, STT, TTS |
| `maxbot/__init__.py`, `__main__.py`, `app.py`, `config.py`, `brain.py`, `persona.py`, `config.toml` | BRAIN agent | orchestration, Claude session, persona |
| `maxbot/vault.py`, `memory.py`, `riskgate.py` | SECURITY agent (implements `docs/SECURITY_DESIGN.md`) | encryption, memory, risk policy |
| `tests/test_<module>.py` | owner of that module | pytest, no network / no mic needed |
| `requirements.txt`, `.venv/`, `models/`, `scripts/` | SETUP agent | environment, model downloads, launcher |
| `data/` | runtime only | `core.mem`, `week.mem`, `secrets.mem`, `audit.log` |

## Fixed interfaces (may be extended, never changed)

```python
# maxbot/ears.py  — blocking; app calls via asyncio.to_thread
class Ears:
    def __init__(self, cfg: dict): ...
    def wait_for_wake(self) -> str: ...            # blocks until "hey max"; returns the rest of that utterance ("" if none)
    def listen(self, timeout_s: float = 8.0) -> str | None: ...   # one utterance -> text; None if nobody spoke
    def pause(self) -> None: ...                   # stop consuming mic (while Max speaks)
    def resume(self) -> None: ...
    def close(self) -> None: ...

# maxbot/tts.py — blocking
class Voice:
    def __init__(self, cfg: dict, api_key: str | None): ...   # api_key None -> offline SAPI fallback
    def say(self, text: str) -> None: ...          # returns when playback is finished
    def stop(self) -> None: ...                    # cut playback now
    def chime(self, kind: str) -> None: ...        # "wake" | "done" | "error" — short synthesized tones, no asset files

# maxbot/riskgate.py
class Decision(enum.Enum): ALLOW; CONFIRM; REPEAT; DENY
@dataclass(frozen=True)
class Verdict:
    decision: Decision
    reason: str                    # for the audit log
    spoken_summary: str            # what Max says before asking, plain speech
    challenge: str | None = None   # phrase the user must repeat when decision is REPEAT
def assess(tool_name: str, tool_input: dict) -> Verdict: ...     # pure, deterministic, no I/O
class RiskGate:
    def __init__(self, say, listen, audit): ...    # say: async (str)->None ; listen: async (timeout_s)->str|None ; audit: (dict)->None
    async def authorize(self, tool_name: str, tool_input: dict) -> tuple[bool, str]: ...   # (allowed, message for the model)

# maxbot/memory.py
class WrongPassphrase(Exception): ...
class Memory:
    def __init__(self, data_dir: pathlib.Path): ...
    def exists(self) -> bool: ...                          # False on first run
    def create(self, passphrase: str) -> None: ...
    def unlock(self, passphrase: str) -> None: ...         # raises WrongPassphrase
    def context(self) -> str: ...                          # compact text injected into the system prompt
    def remember(self, fact: str, category: str = "general") -> str: ...   # core memory; returns id
    def forget(self, fact_id: str) -> bool: ...
    def log(self, text: str) -> None: ...                  # append to today's running memory
    def rollover(self, summarize=None) -> None: ...        # drop days older than 7; summarize(text)->str compacts closed days
    def get_secret(self, name: str) -> str | None: ...     # e.g. "elevenlabs_api_key"
    def set_secret(self, name: str, value: str) -> None: ...
    def lock(self) -> None: ...                            # wipe keys from RAM

# maxbot/brain.py
class Brain:
    def __init__(self, cfg: dict, memory: Memory, gate: RiskGate): ...
    async def start(self) -> None: ...
    async def ask(self, text: str): ...    # async generator yielding complete speakable sentences
    async def interrupt(self) -> None: ...
    async def close(self) -> None: ...
```

## Design rules

- **Security lives in code, not in the prompt.** The model cannot bypass `RiskGate`; the gate fails closed
  (timeout, unclear answer, exception ⇒ deny). Passphrase is typed in the console, never spoken, never logged.
- **Memory is tiny.** Terse one-line facts, compressed then encrypted. Target: core < 8 KB, week < 16 KB on disk.
- **No plaintext secrets on disk** — the ElevenLabs key lives in the vault.
- Replies are for the ear: 1–3 short sentences, no markdown, no code read aloud.
- Config in `config.toml` (non-secret). Every model name, voice id, threshold and timeout is configurable.
- No new heavyweight dependencies (no torch). List anything extra you need in your final report instead of editing `requirements.txt`.
