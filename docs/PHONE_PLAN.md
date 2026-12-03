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
- Fix in app.js: one MediaStream per launch, reused for every recording (new MediaRecorder each time); between recordings tracks are disabled; the stream is stopped on `visibilitychange` (hidden) and `pagehide`, so the next launch/foreground press asks at most once and the indicator is off in the background.
- Siri ("Hey Siri, Max") uses the Shortcuts Dictate Text action and never asks for the app's mic permission. The Siri sheet says so.
