# Phone remote (iPhone over home Wi-Fi)

Owner's request: control Max from the iPhone on the home Wi-Fi. A small web page served by this PC (Safari, add to home
screen), type or push-to-talk; Max carries the instruction out here exactly as if it had been said aloud; the answer comes
back as text and optionally as audio on the phone. LAN only, paired with a code/token so nobody else on the network can use it.

## Shape

- New listener, separate from `[ask]` (that one stays tool-less for Triton). `[phone]` config, code defaults only
  (`config_defaults()` is parity-pinned): `enabled` (false), `port` (8780), `allow` (same rules as `[ask] lan_allow`: RFC 1918
  only, empty = this PC's /24), `speak_on_pc` (false: a phone turn is shown in the window, not spoken here), `voice_on_phone` (true).
- HTTPS only, reusing `src/ask/tls.*`, `http.*`, `lan.*` (allowlist checked right after accept, before TLS) and the limits
  pattern of `lan_server.cpp`.
- Every instruction goes through `PhoneBridge` (`src/ask/phone_bridge.hpp`) into MaxApp's normal turn: same brain, same tools,
  same risk gate. Risk-gate questions for a phone turn are asked ON THE PHONE (Yes / No buttons) instead of aloud; the gate's
  decision logic is unchanged, only the channel. No answer within `[brain] gate_timeout_s` = No.

## Certificate (iOS needs a trusted cert for the microphone and for a home-screen app)

- A local CA ("Max local CA - <computer>", ECDSA P-256, CA:true, pathlen 0, keyCertSign, 10 y), non-exportable key in the
  user's key storage like the `[ask]` cert; its DER at `GET /ca.cer` (`application/x-x509-ca-cert`) so iOS installs it as a
  profile (Settings > General > VPN & Device Management, then About > Certificate Trust Settings).
- A server leaf signed by that CA: SAN = this PC's current LAN IPv4 address(es) + `<computername>.local`, EKU serverAuth,
  digitalSignature, validity 397 days (iOS rejects longer), re-issued when the LAN IP changes or within 30 days of expiry.
- Files: `data\phone_ca.thumb`, `data\phone_leaf.thumb` (thumbprints into `CurrentUser\My`), no private key on disk.

## Pairing

- The window (settings panel "Pair a phone", also the tray menu) shows the URL `https://<ip>:8780/` and a 6-digit code made
  with the Windows RNG, valid 5 minutes, single use; 5 wrong tries invalidate it. `max.exe --check` never makes one.
- `POST /api/pair {"code","name"}` -> `{"token","device_id"}`. Token = 32 random bytes hex; stored only as SHA-256 in
  `data\phone_devices.json` `[{"id","name","token_sha256","created","last_seen"}]` (ISO-8601 UTC). "Forget paired phones" in
  the settings panel empties it. Tokens are compared in constant time and never logged.

## API (all JSON unless noted; `/api/*` except pair need `Authorization: Bearer <token>`)

| Route | Result |
|---|---|
| `GET /`, `/app.js`, `/app.css`, `/manifest.webmanifest`, `/icon-180.png`, `/icon-512.png` | the web app (embedded in the exe, no auth) |
| `GET /ca.cer` | the CA cert |
| `POST /api/pair` | see Pairing; 5/min per IP |
| `GET /api/status` | `{"ready":bool,"device":"<name>","voice":bool}` |
| `POST /api/say {"text"}` | 202 `{"turn_id"}`; 409 `{"error"}` if a phone turn is running; 503 not ready; text <= 2000 chars |
| `POST /api/listen` body `audio/L16; rate=16000` (PCM16 LE mono, <= 30 s) | transcribe then as `say`: 202 `{"turn_id","heard"}`, 422 if nothing heard |
| `GET /api/turn/<id>?since=<v>&wait=<ms<=25000>` | `PhoneTurnView` + `"version"` (long poll) |
| `POST /api/confirm {"turn_id","confirm_id","yes"}` | 200 / 404 |
| `POST /api/cancel {"turn_id"}` | 200 |
| `GET /api/turn/<id>/audio` | `audio/wav`, 404 if none |

Errors are `{"error":"one sentence"}`. Headers: `Content-Security-Policy: default-src 'self'; media-src 'self' blob:;
connect-src 'self'` (no inline script), `X-Content-Type-Options: nosniff`, `X-Frame-Options: DENY`, `Referrer-Policy:
no-referrer`, `Cache-Control: no-store` on `/api`. Limits: headers 8 KB, JSON bodies 8 KB, audio 1 MB, 8 connections,
60 requests/min per address (bad tokens count), long polls do not count.

## Photo upload

- `POST /api/upload?name=<url-encoded original file name>` (Bearer token like every `/api` route), body = the raw file bytes,
  `Content-Type` as the phone sends it. 201 `{"saved":"<final name>","bytes":n}`.
- Saved byte-for-byte (original quality) into `<Pictures>\Max uploads` (`SHGetKnownFolderPath(FOLDERID_Pictures)`, so a
  OneDrive-redirected Pictures works; folder created on first use). Written to a hidden `.part` file next to it, then renamed
  with no-overwrite semantics; a name that exists gets ` (2)`, ` (3)`, ... before the extension; a failed or aborted upload
  leaves nothing behind.
- Allowed types, decided by the first bytes and the extension together (`src/ask/phone_upload.cpp`, `classify_upload`),
  otherwise 415 and nothing is kept:
  - Photos: JPEG, PNG, HEIC/HEIF/AVIF (`ftyp` brands), GIF, WebP, TIFF/DNG or BMP, by content. The extension is normalised
    to the detected type when missing or wrong (as before).
  - PDF: `%PDF-` and extension `pdf`.
  - Office Open XML, iWork and ODF/EPUB: ZIP magic `PK\x03\x04` and extension `docx`, `xlsx`, `pptx`, `pages`, `numbers`,
    `key`, `odt`, `ods`, `odp` or `epub`. A plain `.zip` or any other zip-based extension (`.jar`, `.apk`, `.msix`, ...) is refused.
  - Legacy Office: OLE magic `D0 CF 11 E0 A1 B1 1A E1` and extension `doc`, `xls` or `ppt` (`.msi` is OLE too, so refused).
  - RTF: `{\rtf` and extension `rtf`.
  - Plain text: extension `txt`, `csv`, `md`, `json` or `log`, and the first 64 KB has no NUL byte and is valid UTF-8 (a BOM is
    fine; a sequence cut at the 64 KB mark is tolerated).
  - Video is not accepted.
  - Blocked whatever the bytes: magic `MZ` or `#!`, and a last extension (case-insensitive, trailing dots and spaces ignored
    first, as Windows does) in exe dll com scr msi msix appx bat cmd ps1 psm1 vbs vbe js jse wsf wsh hta lnk url reg jar cpl
    inf scf sys drv ocx iso img vhd vhdx html htm svg xml mht chm.
  - Documents keep their own extension (no guessing), and a document is saved with Mark-of-the-Web: the `Zone.Identifier`
    stream `[ZoneTransfer]` / `ZoneId=3`, so Office and Windows open it in Protected View. Photos get no mark. If the stream
    cannot be written (no NTFS streams), Max logs it at INFO and keeps the file.
- File name sanitised: base name only, no path separators, no `..`, no control or `<>:"/\|?*` characters, no reserved
  device names (CON, NUL, COM1, ...), at most 120 characters; empty -> `photo-<UTC timestamp>`.
- Limits: 200 MB per file (413), refuse with 507 when the disk would keep less than 1 GB free, streamed to disk (never held
  in memory), idle timeout 20 s, whole request up to 15 min; at most 2 uploads at a time (429). Uploads with a valid token do
  not count toward the 60/min limit; bad tokens still do.
- Logged: one INFO line per upload with size and result, never the file name or contents.
- Voice: "open my uploads folder" (also "open the uploads folder", "open Max uploads", "show my uploads") is a local intent
  that opens the folder in Explorer (creating it if missing), through the same gate path as the other local intents.

## Phone page

Dark glass look matching Max's window (accent #4F5FE8 -> #7B4FE0). One screen: chat of instructions and answers, text box +
send, a big hold-to-talk button (Web Audio, downsample to 16 kHz PCM16 in the page, max 30 s), a speaker toggle (play Max's
answer audio; fall back to `speechSynthesis` when the server has none), confirm card with Yes / No, Stop button while running.
First run: pairing screen (code + device name), token kept in `localStorage`. `apple-mobile-web-app-capable`, icons, safe
areas, no service worker. Plain HTML/CSS/JS, no build step, no CDN.

## Away from home

Decision: Tailscale (a private WireGuard network between the PC and the iPhone), not a public endpoint: Max is never exposed to
the internet, no router ports, no public DNS. The owner installs Tailscale on both devices and runs the firewall rule; Max installs
and changes nothing.

- `[phone] tailscale` (code default false, not in `config_defaults()`). On: peers from 100.64.0.0/10 are allowed in addition to
  the normal allowlist (`lan_peer_allowed(..., tailscale_ok)`); the RFC 1918 rule for all other peers and the refusal of public
  addresses are unchanged. Host may also end in `.ts.net`.
- The leaf SAN also holds this PC's Tailscale IPv4 (`local_tailscale_ipv4s()`: an up adapter's address in 100.64/10) and, when
  `C:\Program Files\Tailscale\tailscale.exe status --json` answers within 2 s, its MagicDNS name (optional, never required). The
  "re-issue the leaf when the SAN lacks a wanted name" check includes both. Addresses are read in `load_or_create`, i.e. at Max
  start: a Tailscale address that appears while Max runs is picked up at the next start (the peer allowlist itself is re-read
  every 30 s, but the certificate is not re-made under a running server). The CA is kept, so the phone needs no new profile.
- `PhoneCert::urls` lists the Tailscale address (and MagicDNS name) first, labelled "works away from home".
- Another address is another web origin: the phone pairs once more and gets its own token and home-screen icon.
- `--check` phone row: "tailscale on (100.x.y.z)", "tailscale on, not connected" or "tailscale off".

## Siri Shortcut (hands-free, app closed)

An iOS home-screen web app cannot keep the mic or JS running in the background, so hands-free use is a Siri Shortcut ("Hey Siri,
Max": Dictate Text, Get Contents of URL, Play Sound, Get Contents of URL (result), Play Sound). Three synchronous routes, same auth / Host / Origin / limits as the other `/api` routes:

- `POST /api/ask {"text"}` submits like `/api/say`, then waits in the bridge's 1 s poll slices (so `stop()` stays fast) until the turn is done /
  error / cancelled or needs a confirmation, at most `min(ask_wait_ms, quick_ms)` (`[phone] siri_quick_ms`, default 7 s, clamped 1-9 s: Siri reports a problem when one Shortcut action blocks ~10 s, though the Shortcut keeps running). 200 with `{"state":"done","answer","turn_id"}` (+ `"audio_path":
  "/api/turn/<id>/audio"` when answer audio exists; it is synthesized before replying, omitted if that fails), `{"state":"confirm","question",
  "turn_id","confirm_id","say"}`, `{"state":"error","answer"}` (error and cancelled) or, when the budget ends first, `{"state":"running","answer":"On it.","turn_id"}` (with `"voice"`: a WAV of "On it." made once through the bridge's `speak()` and cached, a tiny silent WAV if TTS cannot; headers `X-Max-State: running`, `X-Max-Turn`). Max keeps working on the turn.
  400 / 409 / 503 carry both `"error"` and a speakable `"answer"`.
  Optional `"voice": true` (or "true"/"yes") on `/api/ask` and `/api/ask/confirm`: a turn that ends done with audio is answered with the
  WAV itself (`audio/wav`, `X-Max-State: done`, `X-Max-Answer` URL-encoded, 1000 bytes at most), so the Shortcut needs one request
  (Get Contents of URL, then Play Sound). Everything else stays JSON (the bridge cannot synthesize an arbitrary sentence). A fifth of
  `ask_wait_ms` is held back for the synthesis. Every 400 is logged at INFO with its fixed reason only, never URL, token or body.
- `POST /api/ask/result {"voice":true}` (Bearer): waits up to the same budget for THIS device's most recent Siri turn (tracked per device id in the
  server) and returns its final answer in the `/api/ask` shapes. Nothing to deliver (no turn, or its final answer already went out in `/api/ask` or an
  earlier result call) = a 0.1 s silent WAV (`X-Max-State: none`) or `{"state":"none","answer":""}`, so Play Sound never errors. Still running =
  "Still working on it. I'll show the result in the Max app." Confirm state = the gate question as JSON (`/api/ask/confirm` as before).
  Another device's turn is never returned.
- `POST /api/ask/confirm {"turn_id","confirm_id","yes"}` (`yes` boolean or the dictated string "yes" / "no", else 400) answers the gate like
  `/api/confirm`, then waits and replies in the same shapes (the just-answered question is not reported again).
- Authorised ask calls are treated like long polls: they do not count toward the 60/min limit (bad tokens still do) and hold one connection
  for the wait; the read timeouts do not apply to the wait.
- Audio: the WAV stays available while the turn is among the bridge's last 4 turns, with `Content-Type: audio/wav` and `Content-Length`.
- The page's "Siri" sheet shows the address, a Copy key button and the Shortcut steps. Background playback of replies from the page itself is
  best effort: a looped silent clip on the unlocked `<audio>` element plus Media Session metadata while a turn runs, then the answer WAV on that element.

## Work split (parallel)

1. Server/API + certificate + pairing store: `src/ask/phone_server.*`, `phone_pair.*`, `phone_cert.*` (may extend `tls.*`),
   `src/ask/CMakeLists.txt`, embedding of `web/phone/*` into the exe, tests `tests/ask/test_phone_*.cpp`.
2. Phone web UI: `web/phone/*` only.
3. App integration: `src/app/phone_bridge_impl.*` (implements `PhoneBridge`), wiring in `src/app/app.*` / runner, gate
   channel, answer audio WAV, GUI "Pair a phone" / "Forget paired phones", `--check` row; tests `tests/app/test_phone_bridge.cpp`.
4. Security + end-to-end: review of all of the above, `tests/ask/phone_e2e` (client over TLS on loopback against a fake
   bridge), `docs/GATE_REVIEW.md` entry for the phone confirmation channel, README section, `config.example.toml`.

## iOS microphone permission

Problem: the home-screen app asks for the mic every time it is launched from a closed state.

- iOS does not persist getUserMedia grants for home-screen (standalone) web apps. WebKit bugs [215884](https://bugs.webkit.org/show_bug.cgi?id=215884) (standalone re-prompts; 14.5 reduced per-page prompts but the grant is still not kept across sessions; fix would be in Safari's standalone implementation, no delegate exposed) and [280394](https://lists.webkit.org/pipermail/webkit-unassigned/2024-September/1186699.html) (request to persist, no "always allow" for Home Screen apps) are still open. Apple forum reports: [788518](https://developer.apple.com/forums/thread/788518), [797987](https://developer.apple.com/forums/thread/797987).
- Safari tabs behave better: Settings > Apps > Safari > Microphone (Allow) and per-site Website Settings (aA menu) apply to Safari tabs. Whether they cover the standalone app is not documented; reports say only the blanket Safari setting helps ("Allow" for all sites), so it is worth setting but not guaranteed.
- Navigator permissions API: Safari supports `permissions.query({name:'microphone'})` only in newer versions and it cannot grant anything; not used (there is no pre-prompt UI to skip).
- Not verified on a device (no iPhone here): re-prompting when stopping tracks and calling getUserMedia again within one session, and the indicator behaviour of `track.enabled=false`. WebKit keeps capture (and the orange dot) active while a track is live, even if disabled.
- Recorder mode in app.js (kept, see "Voice input on iPhone"): one MediaStream per launch, reused for every recording (new MediaRecorder each time); between recordings tracks are disabled; the stream is stopped on `visibilitychange` (hidden) and `pagehide`, so the next launch/foreground press asks at most once and the indicator is off in the background.
- **The fix (2026-12-07):** in the Home Screen app the default is keyboard dictation, which never asks for a web permission. See "Voice input on iPhone" below.
- Siri ("Hey Siri, Max") uses the Shortcuts Dictate Text action and never asks for the app's mic permission. The Siri sheet says so.

## Voice input on iPhone

Decision: in the Home Screen app, keyboard dictation is the main voice input. The mic button focuses the text box, which opens
the iOS keyboard, and the keyboard's own microphone key does the listening. Apple's dictation needs no getUserMedia and no web
permission, so it never prompts, and it works standalone, on Wi-Fi and over Tailscale.

- In standalone mode (`navigator.standalone` or `display-mode: standalone`) the default is `dictation`; in a Safari tab it stays
  `recorder`, because Safari's per-site "Allow" persists there.
- The choice is `localStorage['max.micMode']` (`dictation` | `recorder`), set from the "Voice input" radios in the More sheet.
  `defaultMicMode` and `micModeFor` (app.js, marked `MIC-MODE`) are tested by `tests/phone/micmode.test.js`.
- The one-time tip "Tap the microphone on the keyboard, speak, then tap Send." is remembered in `max.dictationTip`.
- `#text` has `enterkeyhint="send"`. Recorder mode (`/api/listen`) is unchanged on the server.
- Trade-off: dictation is Apple's speech recognition (on-device for most languages on recent iPhones, otherwise Apple servers),
  not Max's Moonshine STT. Dictation must be on: Settings > General > Keyboard > Enable Dictation.
- Still available: the Safari-tab route (aA > Website Settings > Microphone > Allow), which the More sheet describes; and the
  Siri Shortcut, which never prompts.
- Rejected: keeping the page alive longer (iOS suspends standalone pages; the stream is already reused per launch); persisting the
  grant with the Permissions API (it cannot grant, and WebKit does not persist grants for standalone apps, bugs 215884 and 280394);
  telling only Safari users (it loses the full-screen app); a native app or App Clip (Xcode, developer account, distribution).

## Remote screen

The owner's request: see the PC screen on the phone and click and type where Max cannot type (passwords). Off by default.

Enable: `[phone] remote_control = true` (restart Max), then set the control PIN from the tray ("Phone control PIN...").

Decisions:
- A separate path from Max's brain. `ask::RemoteDesktop` is the only consumer. Remote routes never touch `PhoneBridge`, `MaxApp`,
  chat history, memory, the audit or disk. Frames go only to the phone; the brain sees the screen only through `desktop_screenshot`.
- Unlock is a PIN (6-12 digits) set only at the PC, stored as PBKDF2-HMAC-SHA256 (310000 iterations, 16-byte salt) in
  `<data>\phone_control.json`. A confirmation on the PC would fail when the owner is away, which is when this is needed.
- One session for the whole PC. Its id lives only in page memory. A start from another device gets `busy`.
- Idle limit `[phone] remote_idle_minutes` (5, 1..30); hard cap 60 minutes.
- A PC-side banner (not captured, so not in the phone's frame) says who is in control and the stop key; the tray shows
  "End phone control". Kill hotkey `[phone] remote_stop_hotkey` (`ctrl+alt+shift+x`, "" = none). A kill refuses new starts until
  "Allow phone control again" in the tray or a restart (`stopped_on_pc`).
- Clipboard both ways needs a session (the clipboard may hold secrets). Media and volume keys are ordinary key events.
- Lock PC (`POST /api/remote/lock`, paired token only, works with remote control off) ends any session.
- Rejected: opening URLs or apps on the PC (already gated through chat); Web Push reminders (a service worker and Apple's push
  service); shutdown, restart, sleep (destructive, stay gated through chat); WebRTC or MJPEG video (JPEG on demand at 1-2 fps is
  enough); unlocking the Windows lock screen (needs a credential provider, widens the attack surface).

Limits (shown in the page):
- The lock screen, UAC and Ctrl+Alt+Del run on another desktop. Max cannot capture or drive them, and it runs unelevated.
  Before each frame or batch the input desktop is checked (`409 secure_desktop`). The phone cannot unlock a locked PC or approve
  a UAC prompt. This is by design.
- Admin windows may ignore input (UIPI). Ctrl+Alt+Del cannot be sent. A PC that is asleep cannot be reached; a screen that is off
  wakes on the first mouse move.
- The phone shows the PRIMARY monitor only (the one holding (0,0)), in physical pixels, re-read on every frame. Coordinates are
  normalised over that monitor and converted to SendInput's virtual-desktop absolute values on the PC (`shortcut: primary only,
  add a monitor picker if the owner wants the others`).

API (under the existing chain: allowlist, TLS, Host/Origin, Bearer, 8 KB JSON limit). Errors are `{"error":"<static>","code":"<code>"}`.
`X-Max-Session` must be 64 lowercase hex characters. Remote routes skip the 60/min `rate_` only when the token is valid.

| Route | Auth | Result | Errors and limits |
|---|---|---|---|
| `GET /api/remote/status` | Bearer | `{"enabled","pin_set","active","mine","holder","stopped_on_pc","locked_out_s","idle_s"}` | 401 |
| `POST /api/remote/start` `{"pin"}` | Bearer | `{"session","idle_s","max_s"}` | 403 `off`, `no_pin`, `stopped_on_pc`, `pin_reset_needed`, `bad_pin` (`tries_left`); 409 `busy` (`holder`); 429 `locked_out` (`retry_after_s`); 5/min per IP |
| `POST /api/remote/end` | Bearer + session | `{"ok":true}` | 401 `session` |
| `GET /api/remote/frame?w=320..2560` | Bearer + session | `image/jpeg` (or `204` = unchanged since `e=<etag>`), `X-Max-Frame: WxH`, `X-Max-Rect: x,y,w,h` (the primary monitor), `X-Max-Etag`, `no-store`. The phone times each request out after 3 s, ignores frames older than the one shown, backs off exponentially and restarts the loop if nothing arrived for 6 s while visible | 409 `secure_desktop`; 429; 503 `capture`; 4/s per session |
| `POST /api/remote/input` `{"events":[...]}` (1..64) | Bearer + session | `{"ok":true,"sent":n}` | 400 `events` (names the bad index and field, never the value); 409 `secure_desktop`, `blocked`; 25 requests/s and 3000 events/min |
| `GET /api/remote/clipboard` | Bearer + session | `{"text"}` (at most 32 KB) | 1/s |
| `POST /api/remote/clipboard` `{"text"}` (at most 4000 code points) | Bearer + session | `{"ok":true}` | 1/s |
| `POST /api/remote/lock` | Bearer only | `{"ok":true}` (ends any session) | 500 `lock` |

Events: `move`, `click` (`b` left/right/middle, `n` 1 or 2), `down` / `up` (drags, released on session end), `scroll` (`dy`, `dx`
in -15..15 notches), `key` (one combo through `resolve_key`, at most 4 keys), `text` (1..500 code points; `\n` is Enter, `\t` is Tab,
no other control characters). Invalid batches are rejected whole: nothing is injected.

Security and logging:
- Input and clipboard bodies are wiped (`SecureZeroMemory`) after use. Nothing from these routes is written to disk.
- Logs record only device names, end reasons, PIN failures, lockouts and kills. Never coordinates, keys, text, clipboard, frames,
  the PIN or the session id. Remote error replies are static strings.
- Frames are encoded in memory, sent and dropped; never cached.
- Wrong PINs: 5 across all devices lock every start for 15 minutes; 15 in total disable remote control until the PIN is set again
  at the PC. The counters are in memory (`shortcut: they reset when Max restarts, persist them if restarts become remotely
  triggerable`).
- The page keeps the session and typed text in memory only (no localStorage). The "Send text" field is cleared at once.
- CSP adds `img-src 'self' blob:` (nothing else loosened) so the JPEG can be shown from a blob URL.
- Not in the audit: this is the owner's own hand on the PC, not Max acting.
