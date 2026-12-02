# Max wake-word take recorder

Records your own voice for the personal "Max" wake model (plan: `docs/WAKE_MODEL_PLAN.md`, section 2).
Standalone: it does not import Triton, and it uses the Windows default microphone.

## Run it

Close Max first (it holds the microphone). Then, in PowerShell:

Quick session (about 15 min, 200 takes: 60 + 20 "hey max", 60 + 20 "max", 40 negatives):

```
& "C:\Users\shash\playground\TritonBundle\Voice Assistant\.venv\Scripts\python.exe" "C:\Users\shash\playground\max-cpp\tools\wake_train\record_takes.py" --quick
```

Full session (about 45 min, 536 takes: 150 + 30 "hey max", 150 + 30 "max", 40 + 10 "max + command", 126 negatives):

```
& "C:\Users\shash\playground\TritonBundle\Voice Assistant\.venv\Scripts\python.exe" "C:\Users\shash\playground\max-cpp\tools\wake_train\record_takes.py"
```

Useful options:

- `--only hey_max max command negatives` records only those sets (split the full session over several sittings).
- `--device "Rapoo"` or `--device 5` picks a different mic (part of the name or the index). Run `--list-devices` to see them.
- `--selftest` records 0.5 s to a temp folder, checks the WAV, opens and closes the window, then deletes the take. It touches nothing in `wake_takes/`.

Python: the Triton venv (has numpy 2.5, sounddevice 0.5.6 and tkinter). Nothing was installed.

## What to expect

- A window with the prompt in large text, a mode badge (NORMAL / QUIET / FAR / MEDIA / ROOM), and the instruction (e.g. "Stand across the room (3-4 m) and say it").
- Progress shows as `Hey Max - train    23/150`: the position in the current group, plus the prompt number for this run.
- Space, Enter or a click records. A beep sounds, then the take stops by itself: 2 s for wake words, 3.5 s for commands, 4 s for sentences, 5 s for room noise.
- The meter shows the live level in dBFS. A take that is too quiet is not saved; say it again. A clipped take is saved and flagged; press R to redo it.
- R (or "Redo last") deletes the last saved take and puts the prompt back. Esc closes the window. Takes already saved are kept.
- Media prompts ask you to play a video or music yourself. The recorder does not play anything.

## Where the takes go

```
max-cpp\wake_takes\
  hey_max\train\normal_001.wav ...   quiet_, far_, media_ prefixes
  hey_max\test\...                   held-out: keep on the laptop, never upload
  max\train\  max\test\
  max_command\train\  max_command\test\
  negatives\train\                   near words, normal sentences, room noise (prefix room_)
  manifest.csv                       one row per take: file, prompt, mode, peak_dbfs, clipped, device
```

Files are 16 kHz mono 16-bit WAV. Existing takes are never overwritten: numbering continues from what is on disk, so a second run adds more takes. Running `--quick` and then the full session adds both sets to the same folders, so run only one of them if you want the plan's numbers.

`wake_takes/` is in `.gitignore`. Do not commit or upload `test\`.

## Not done here

- Nothing was recorded during testing. Only the selftest ran, against the default mic.
- The sentences list has 30 unique lines; the 60 negative sentences cycle through them twice.
