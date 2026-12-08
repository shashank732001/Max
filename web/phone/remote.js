/* Max phone "Remote screen" (docs/PHONE_PLAN.md). Plain browser JS, no inline code, no innerHTML.
   Typed text and the session id live only in closure variables: never in storage or history.
   Picture <-> pointer: the server answers every frame with X-Max-Rect (the captured PRIMARY monitor: origin + size in physical pixels);
   a touch is turned into [0,1] over the picture as it is drawn (stage padding box, letterbox and zoom included) and the PC maps that
   onto the same rect, so a tap lands on the pixel under the finger at any zoom or orientation. */
(function () {
  'use strict';

  const TAP_PX = 10, LONG_MS = 500, DOUBLE_MS = 350, DOUBLE_PX = 40, MOVE_MS = 40, GAIN = 1.6, MAX_ZOOM = 8, PINCH_PX = 12, NOTCH_PC_PX = 100;
  const FRAME_GAP_MS = 90, IDLE_GAP_MS = 250, DEPTH = 3;   // ~11 requests/s, 3 in flight (hides the per-request TLS setup)
  const FRAME_TIMEOUT_MS = 3000, STALL_MS = 6000, BACKOFF_BASE_MS = 300, BACKOFF_MAX_MS = 4000, RECONNECT_AFTER = 2;   // a stalled request never hangs the loop
  const nowMs = () => (typeof performance !== 'undefined' ? performance : Date).now();  // same clock as event.timeStamp
  const SESSION_RE = /^[0-9a-f]{64}$/;

  // Key bar: [label, combo]. Every name must be one resolve_key accepts (checked in tests/phone/remote.test.js).
  const KEYS = [
    ['Enter', 'enter'], ['Backspace', 'backspace'], ['Tab', 'tab'], ['Esc', 'esc'], ['Delete', 'delete'],
    ['←', 'left'], ['↑', 'up'], ['↓', 'down'], ['→', 'right'],
    ['Home', 'home'], ['End', 'end'], ['PgUp', 'pgup'], ['PgDn', 'pgdn'], ['Start menu', 'win'],
    ['Copy', 'ctrl+c'], ['Paste', 'ctrl+v'], ['Undo', 'ctrl+z'], ['Select all', 'ctrl+a'],
    ['Alt+Tab', 'alt+tab'], ['Close window', 'alt+f4'], ['Show desktop', 'win+d'], ['Task Manager', 'ctrl+shift+esc'],
    ['Vol-', 'volumedown'], ['Vol+', 'volumeup'], ['Mute', 'mute'], ['Play/Pause', 'playpause'],
    ['Prev', 'prevtrack'], ['Next', 'nexttrack'],
  ];
  const KEY_BREAKS = new Set([0, 5, 9, 14, 18, 22]);
  const OSK = 'win+ctrl+o';  // Windows' own on-screen keyboard toggle
  const MODS = [['ctrl', 'Ctrl'], ['alt', 'Alt'], ['shift', 'Shift'], ['win', 'Windows key']];

  // ---- Pure helpers (tested in node: tests/phone/remote.test.js) ----

  const clamp01 = (v) => Math.min(1, Math.max(0, v));

  // Largest size with the picture's shape that fits the stage.
  function fitSize(sw, sh, nw, nh) {
    if (!(sw > 0 && sh > 0 && nw > 0 && nh > 0)) return { w: 0, h: 0 };
    const k = Math.min(sw / nw, sh / nh);
    return { w: nw * k, h: nh * k };
  }

  // View = {s, x, y}: picture (bw x bh at s=1) drawn at s times its size with its top-left at (x, y) in the stage.
  // Never lets the picture leave the stage (smaller than the stage = centred).
  function clampView(v, sw, sh, bw, bh) {
    const s = Math.min(MAX_ZOOM, Math.max(1, v.s));
    const fix = (p, c, sz) => (c <= sz ? (sz - c) / 2 : Math.min(0, Math.max(sz - c, p)));
    return { s, x: fix(v.x, bw * s, sw), y: fix(v.y, bh * s, sh) };
  }

  // Zoom by `factor` keeping the stage point (px, py) still.
  function zoomAt(v, factor, px, py, sw, sh, bw, bh) {
    const s = Math.min(MAX_ZOOM, Math.max(1, v.s * factor));
    const k = s / v.s;
    return clampView({ s, x: px - (px - v.x) * k, y: py - (py - v.y) * k }, sw, sh, bw, bh);
  }

  // A pointer event's client point -> a point in the stage's own (padding-box) coordinates, which is where the picture is positioned.
  function stagePoint(box, clientLeft, clientTop, cx, cy) {
    return { x: cx - box.left - clientLeft, y: cy - box.top - clientTop };
  }

  // Stage point -> [0,1] over the picture.
  function toNorm(v, bw, bh, px, py) {
    if (!(bw > 0 && bh > 0)) return { x: 0, y: 0 };
    return { x: clamp01((px - v.x) / (bw * v.s)), y: clamp01((py - v.y) / (bh * v.s)) };
  }

  // [0,1] over the picture -> stage point (the inverse of toNorm; where the pointer marker is drawn).
  function fromNorm(v, bw, bh, nx, ny) {
    return { x: v.x + nx * bw * v.s, y: v.y + ny * bh * v.s };
  }

  // [0,1] -> the PC pixel the server will click: floor(n * size) inside the captured rect (rect = {x, y, w, h}, physical pixels).
  function pcPoint(n, rect) {
    const px = (v, size) => Math.min(size - 1, Math.max(0, Math.floor(v * size)));
    return { x: rect.x + px(n.x, rect.w), y: rect.y + px(n.y, rect.h) };
  }

  // "x,y,w,h" (the X-Max-Rect header) -> {x, y, w, h}, or null.
  function parseRect(s) {
    const m = /^(-?\d{1,6}),(-?\d{1,6}),(\d{1,6}),(\d{1,6})$/.exec(s || '');
    if (!m) return null;
    const r = { x: +m[1], y: +m[2], w: +m[3], h: +m[4] };
    return r.w > 0 && r.h > 0 ? r : null;
  }

  // Trackpad acceleration: slow finger = fine (1x), fast flick = up to 3.4x.  speed in stage px per ms.
  function trackGain(speed) {
    const v = Math.max(0, speed);
    if (v <= 0.15) return 1;
    return Math.min(3.4, 1 + 2.4 * Math.min(1, (v - 0.15) / 1.6));
  }

  // Trackpad: finger movement (stage px) -> new pointer position in [0,1].
  function moveCursor(c, dx, dy, v, bw, bh, gain) {
    const g = gain === undefined ? GAIN : gain;
    return { x: clamp01(c.x + (dx * g) / (bw * v.s)), y: clamp01(c.y + (dy * g) / (bh * v.s)) };
  }

  // Scrolling: finger travel `accPx` (stage px, positive = fingers up = content down) -> wheel notches in 1/8 steps and the travel left over.
  // pcPerPx = PC pixels per stage pixel; one notch is NOTCH_PC_PX PC pixels, so the page follows the finger about 1:1.
  function scrollStep(accPx, pcPerPx) {
    const notches = Math.max(-15, Math.min(15, Math.trunc((accPx * pcPerPx * 8) / NOTCH_PC_PX) / 8));
    return { notches, rest: accPx - (notches * NOTCH_PC_PX) / pcPerPx };
  }

  // Momentum after the fingers lift: v (stage px / ms) decays; returns the new speed and the distance covered in dt ms.
  function momentumStep(v, dt) {
    const k = Math.pow(0.94, dt / 16);
    return { v: v * k, dist: v * dt * (1 + k) / 2 };
  }

  // One finger's samples [{t,x,y}] (first = down, last = up) -> 'tap' | 'long' | 'drag' | 'move'.
  function classify(samples, opt) {
    if (!samples || !samples.length) return 'none';
    const a = samples[0];
    let far = 0;
    for (const s of samples) far = Math.max(far, Math.hypot(s.x - a.x, s.y - a.y));
    if (far >= TAP_PX) return opt && opt.drag ? 'drag' : 'move';
    return samples[samples.length - 1].t - a.t >= LONG_MS ? 'long' : 'tap';
  }

  // Two fingers: pinching (the distance changed more than the midpoint travelled), scrolling, or neither yet (null)?
  function twoKind(d0, d, m0, m) {
    const dd = Math.abs(d - d0), dm = Math.hypot(m.x - m0.x, m.y - m0.y);
    if (dd <= PINCH_PX && dm <= PINCH_PX) return null;
    return dd > dm ? 'pinch' : 'scroll';
  }

  // A second tap close in time and place to the first?
  function isDoubleTap(prev, cur) {
    return !!prev && cur.t - prev.t <= DOUBLE_MS && Math.hypot(cur.x - prev.x, cur.y - prev.y) <= DOUBLE_PX;
  }

  // The long edge (px) to ask the PC for: what the phone shows (CSS px * devicePixelRatio, a little more when zoomed), scaled down
  // when the link is slow, in 160 px steps so the picture does not jump sizes constantly.
  function frameEdge(bw, bh, dpr, zoom, scale) {
    const want = Math.max(bw, bh) * (dpr || 1) * Math.min(Math.max(zoom, 1), 2.5) * (scale || 1);
    return Math.min(2560, Math.max(640, Math.ceil(want / 160) * 160));
  }

  // Slow link -> smaller pictures; fast again -> bigger.  fps = answers per second over the last 2 s while the screen was changing.
  function adaptScale(scale, fps) {
    if (fps < 8) return Math.max(0.5, scale - 0.15);
    if (fps > 11.5) return Math.min(1, scale + 0.1);
    return scale;
  }

  // Sticky modifiers (array of 'ctrl'...) + a key-bar combo -> one combo string of at most 4 keys, or null.
  function keyString(mods, combo) {
    const parts = combo.split('+');
    const out = [];
    for (const m of MODS.map((x) => x[0])) if (mods.indexOf(m) >= 0 && parts.indexOf(m) < 0) out.push(m);
    const all = out.concat(parts);
    return all.length > 4 ? null : all.join('+');
  }

  // Text -> text events of at most 500 code points each.
  function textEvents(s) {
    const cps = Array.from(s);
    const ev = [];
    for (let i = 0; i < cps.length; i += 500) ev.push({ t: 'text', s: cps.slice(i, i + 500).join('') });
    return ev;
  }

  // What the hidden keyboard field produced -> key events (a sticky Ctrl/Alt/Win + one letter is a shortcut, not text).
  function typedEvents(s, mods) {
    if (!s) return [];
    if (mods.length && Array.from(s).length === 1 && /^[a-z0-9]$/i.test(s)) {
      const k = keyString(mods, s.toLowerCase());
      if (k) return [{ t: 'key', keys: k }];
    }
    return textEvents(s);
  }

  // Wait before the next frame request after `fails` failures in a row: 0 when fine, then 300, 600, 1200 ... capped (recovers at the first answer).
  function backoffMs(fails) {
    if (!(fails > 0)) return 0;
    return Math.min(BACKOFF_MAX_MS, BACKOFF_BASE_MS * Math.pow(2, Math.min(fails, 10) - 1));
  }

  // A frame request numbered `mine` (numbers grow with each request) is stale once a newer one has been shown.
  function isStale(mine, shownSeq) { return mine < shownSeq; }

  // No answer for STALL_MS while the page is visible = the loop is stuck.
  function stalled(now, lastOk, hidden) { return !hidden && now - lastOk > STALL_MS; }

  // The stage and/or picture changed size (rotation, keyboard, bars): keep the picture point at the stage centre where it was, then clamp.
  // old/next = {sw, sh, bw, bh}.  A picture that was centred (not zoomed) stays centred.
  function refitView(v, old, next) {
    if (!(old.bw > 0 && old.bh > 0 && next.bw > 0 && next.bh > 0)) return clampView({ s: 1, x: 0, y: 0 }, next.sw, next.sh, next.bw, next.bh);
    const cx = (old.sw / 2 - v.x) / (old.bw * v.s), cy = (old.sh / 2 - v.y) / (old.bh * v.s);   // [0,1] under the stage centre
    return clampView({ s: v.s, x: next.sw / 2 - cx * next.bw * v.s, y: next.sh / 2 - cy * next.bh * v.s }, next.sw, next.sh, next.bw, next.bh);
  }

  const pure = { backoffMs, isStale, stalled, refitView, fitSize, clampView, zoomAt, stagePoint, toNorm, fromNorm, pcPoint, parseRect, trackGain, moveCursor, scrollStep, momentumStep, classify, twoKind,
                 isDoubleTap, frameEdge, adaptScale, keyString, textEvents, typedEvents, KEYS, OSK };

  // ---- UI ----

  let show = null;   // set by the first open(): the page wires up once, later opens just reset it
  function open(api, notify) {
    if (show) { show(); return; }
    const $ = (id) => document.getElementById(id);
    const sheet = $('remote-sheet'), pinRow = $('remote-pin-row'), pinIn = $('remote-pin'), go = $('remote-go');
    const msg = $('remote-msg'), stage = $('remote-stage'), img = $('remote-img'), tools = $('remote-tools');
    const typeIn = $('remote-type'), sendBtn = $('remote-send'), keysBox = $('remote-keys'), clipBox = $('remote-clip');
    const endBtn = $('remote-end'), cursorEl = $('remote-cursor'), kb = $('remote-kb'), panel = $('remote-panel'), help = $('remote-help');
    const handle = $('remote-handle'), fpsEl = $('remote-fps');
    if (!sheet || !pinIn || !img || !stage) return;

    // Per-open state. Nothing here is persisted.
    let session = '', idleS = 300, lastAct = 0, imgUrl = '';
    let trackpad = false, dragHold = false, enterAfter = false, shown = false, problem = '', needOk = false, minimal = false;
    let loopT = 0, markT = 0, lastSend = 0, lastStart = 0, errUntil = 0, seq = 0, shownSeq = 0, quiet = 0, etag = '', scale = 1;
    let fails = 0, lastOk = 0, layoutQ = 0, reconnecting = false;
    const flights = new Set();            // {ctl, stop} of the requests in flight: the count cannot leak
    let view = { s: 1, x: 0, y: 0 }, bw = 0, bh = 0, sw = 0, sh = 0;
    let rect = null;                      // the captured virtual desktop {x, y, w, h} (X-Max-Rect)
    let cur = { x: 0.5, y: 0.5 };         // pointer in [0,1] over the picture (trackpad mode: where the PC pointer was last put)
    const stamps = [];                    // when the last answers arrived (for the fps text and the size adaption)
    const mods = [];
    const pointers = new Map();
    let one = null, two = null, lastTap = null, lastMove = 0, momT = 0;
    const ui = {};

    const hdr = () => ({ 'X-Max-Session': session });
    const errInfo = (e) => ({ status: e && e.status, code: (e && (e.code || (e.data && e.data.code))) || '', data: (e && e.data) || {}, text: (e && e.message) || '' });
    const say = (t, bad) => {
      msg.textContent = t; msg.classList.toggle('remote-bad', !!bad); msg.classList.toggle('remote-wait', !bad && /\u2026$/.test(t));
      if (bad && minimal) setMinimal(false);     // a problem must not stay hidden behind the collapsed bar
    };
    const SECURE = 'PC screen locked — unlock the PC first (the lock screen and Windows security prompts can\'t be shown here).';
    const idleText = () => 'Ends after ' + Math.round(idleS / 60) + ' minutes without touches';
    const ICONS = {   // simple stroke icons (24 grid) built with createElementNS, no external files
      pointer: 'M5 3l14 7-6 2-2 6z',
      keyboard: 'M3 6h18a1 1 0 0 1 1 1v10a1 1 0 0 1-1 1H3a1 1 0 0 1-1-1V7a1 1 0 0 1 1-1zM6 10h.01M10 10h.01M14 10h.01M18 10h.01M7 14h10',
      keys: 'M15 6v12a3 3 0 1 0 3-3H6a3 3 0 1 0 3 3V6a3 3 0 1 0-3 3h12a3 3 0 1 0-3-3',
      lock: 'M7 11h10a2 2 0 0 1 2 2v6a1 1 0 0 1-1 1H6a1 1 0 0 1-1-1v-6a2 2 0 0 1 2-2zM8 11V8a4 4 0 0 1 8 0v3',
      fit: 'M4 9V6a2 2 0 0 1 2-2h3M15 4h3a2 2 0 0 1 2 2v3M20 15v3a2 2 0 0 1-2 2h-3M9 20H6a2 2 0 0 1-2-2v-3',
      expand: 'M15 3h6v6M9 21H3v-6M21 3l-7 7M3 21l7-7',
      shrink: 'M4 14h6v6M20 10h-6V4M14 10l7-7M3 21l7-7',
    };
    function icon(name) {
      if (typeof document.createElementNS !== 'function' || !ICONS[name]) return null;
      const NS = 'http://www.w3.org/2000/svg';
      const svg = document.createElementNS(NS, 'svg');
      svg.setAttribute('viewBox', '0 0 24 24'); svg.setAttribute('aria-hidden', 'true'); svg.setAttribute('focusable', 'false');
      const p = document.createElementNS(NS, 'path');
      p.setAttribute('d', ICONS[name]);
      svg.appendChild(p);
      return svg;
    }
    const okText = () => (trackpad ? 'Connected \u00B7 drag to move' : 'Connected \u00B7 tap to click');
    const dpr = () => window.devicePixelRatio || 1;

    // ---- sheet + picture layout ----
    // The sheet follows the visual viewport (iOS toolbars and the keyboard change it without a window resize).
    function fitSheet() {
      const vv = window.visualViewport;
      if (!vv || sheet.hidden) return;
      sheet.style.top = vv.offsetTop + 'px'; sheet.style.left = vv.offsetLeft + 'px';
      sheet.style.width = vv.width + 'px'; sheet.style.height = vv.height + 'px';
    }
    function layout(reset) {
      fitSheet();
      const osw = sw, osh = sh, obw = bw, obh = bh;
      sw = stage.clientWidth; sh = stage.clientHeight;
      const nw = rect ? rect.w : img.naturalWidth, nh = rect ? rect.h : img.naturalHeight;   // the picture IS the captured rect
      const f = fitSize(sw, sh, nw, nh);
      if (!f.w) return;
      bw = f.w; bh = f.h;
      img.style.width = bw + 'px'; img.style.height = bh + 'px';
      // Always refit and clamp: a rotation can change the stage without changing the picture size (or the other way round).
      view = reset ? clampView({ s: 1, x: 0, y: 0 }, sw, sh, bw, bh) : refitView(view, { sw: osw, sh: osh, bw: obw, bh: obh }, { sw, sh, bw, bh });
      paint();
    }
    // Resize / rotation signals come in bursts (ResizeObserver, visualViewport, window, orientationchange): one layout per frame.
    function queueLayout() {
      if (layoutQ) return;
      layoutQ = 1;
      const run = () => { layoutQ = 0; if (!sheet.hidden) layout(false); };
      if (typeof requestAnimationFrame === 'function') requestAnimationFrame(run); else run();
    }
    function paint() {
      img.style.transform = 'translate(' + view.x + 'px,' + view.y + 'px) scale(' + view.s + ')';
      const p = fromNorm(view, bw, bh, cur.x, cur.y);
      cursorEl.style.transform = 'translate(' + p.x + 'px,' + p.y + 'px)';
    }
    function setView(v) { view = clampView(v, sw, sh, bw, bh); paint(); }
    function flashMarker(p) {
      if (trackpad) return;
      cur = p; cursorEl.hidden = false; paint();
      clearTimeout(markT);
      markT = setTimeout(() => { if (!trackpad) cursorEl.hidden = true; }, 700);
    }
    function followCursor() {   // keep the pointer inside the zoomed view
      if (view.s <= 1) return;
      const p = fromNorm(view, bw, bh, cur.x, cur.y);
      let dx = 0, dy = 0;
      if (p.x < 20) dx = 20 - p.x; else if (p.x > sw - 20) dx = sw - 20 - p.x;
      if (p.y < 20) dy = 20 - p.y; else if (p.y > sh - 20) dy = sh - 20 - p.y;
      if (dx || dy) setView({ s: view.s, x: view.x + dx, y: view.y + dy });
    }
    function setMinimal(v) {
      minimal = v;
      sheet.classList.toggle('remote-min', v);
      handle.textContent = '';
      const ic = icon(v ? 'shrink' : 'expand');
      if (ic) handle.appendChild(ic); else handle.textContent = v ? 'Controls' : 'Hide controls';
      handle.setAttribute('aria-label', v ? 'Show controls' : 'Hide controls');
      handle.setAttribute('aria-expanded', String(!v));
      requestAnimationFrame(() => layout(false));
    }

    // Decode off-screen first, then swap: the visible <img> never restarts a load (a swap per 100 ms would cancel slow decodes) and never
    // shows a half-decoded picture.  Resolves false when the blob does not decode.
    async function setImg(blob, current) {
      const u = URL.createObjectURL(blob);
      try {
        if (typeof Image === 'function') {
          const probe = new Image();
          probe.src = u;
          if (probe.decode) await probe.decode();
        }
      } catch (e) { URL.revokeObjectURL(u); return false; }
      if (!session || (current && !current())) { URL.revokeObjectURL(u); return false; }   // a newer picture won the race
      img.src = u;
      if (imgUrl) URL.revokeObjectURL(imgUrl);
      imgUrl = u;
      return true;
    }
    function dropImg() {
      if (imgUrl) URL.revokeObjectURL(imgUrl);
      imgUrl = '';
      img.removeAttribute('src');
      img.hidden = true;
      shown = false; rect = null; etag = '';
    }
    function abortAll() { for (const f of Array.from(flights)) { f.stop = true; try { if (f.ctl) f.ctl.abort(); } catch (e) { /* already done */ } } }

    function toPin(text, bad) {
      session = '';
      clearTimeout(loopT); clearTimeout(momT);
      abortAll(); fails = 0; reconnecting = false;
      dropImg();
      stage.hidden = tools.hidden = panel.hidden = cursorEl.hidden = true;
      sheet.classList.toggle('remote-live', false);
      pinRow.hidden = help.hidden = false;
      setMinimal(false);
      endBtn.textContent = 'Close';
      fpsEl.textContent = '';
      try { kb.blur(); } catch (x) { /* not focused */ }
      say(text || '', bad);
    }

    // Plain-words message for any API failure; returns true if the session is gone.
    function fail(e) {
      const i = errInfo(e);
      if (i.status === 401 || i.code === 'session') { toPin('The remote session ended. Enter the PIN to start again.', true); return true; }
      if (i.code === 'secure_desktop' || (i.status === 409 && /locked|security/i.test(i.text))) { problem = SECURE; say(SECURE, true); return false; }
      if (i.code === 'rate' || i.status === 429) { errUntil = nowMs() + 250; return false; }
      if (i.code === 'blocked') { say('Windows refused the input (an admin window may be in front).', true); return false; }
      if (i.code === 'capture' || i.status === 503) { problem = "The PC screen couldn't be captured right now."; say(problem, true); return false; }
      if (i.status === 0) { problem = "Can't reach Max. Check the Wi-Fi."; say(problem, true); return false; }
      problem = i.text || 'Something went wrong.';
      say(problem, true);
      return false;
    }

    // ---- the picture loop: up to DEPTH requests in flight, a new one at most every FRAME_GAP_MS (~11/s). Unchanged desktop = empty answer. ----
    function stamp() {
      const t = nowMs();
      stamps.push(t);
      while (stamps.length && t - stamps[0] > 2000) stamps.shift();
    }
    // A frame request failed: transient (network, timeout, 5xx, 429, capture) = back off and show a calm "Reconnecting…"; the session is
    // gone or the PC is locked = say so.  Returns nothing; the loop decides the wait from `fails`.
    function frameFail(e) {
      const i = errInfo(e);
      if (i.status === 401 || i.code === 'session') { fail(e); return; }
      if (i.code === 'secure_desktop' || (i.status === 409 && /locked|security/i.test(i.text))) { fails = 0; problem = SECURE; say(SECURE, true); errUntil = nowMs() + 1000; return; }
      fails++;
      errUntil = nowMs() + backoffMs(fails);
      if (fails >= RECONNECT_AFTER && !reconnecting) { reconnecting = true; problem = 'Reconnecting…'; say(problem, false); }
    }
    async function fetchFrame() {
      const sid = session, mine = ++seq;
      const ctl = typeof AbortController === 'function' ? new AbortController() : null;
      const entry = { ctl, stop: false };
      flights.add(entry);
      const timer = ctl ? setTimeout(() => ctl.abort(), FRAME_TIMEOUT_MS) : 0;   // covers the headers AND the body
      try {
        const edge = frameEdge(bw, bh, dpr(), view.s, scale);
        const res = await api('/api/remote/frame?w=' + edge + (etag ? '&e=' + etag : ''), { raw: true, headers: hdr(), signal: ctl ? ctl.signal : undefined });
        if (sid !== session) return;
        const r = parseRect(res.headers.get('X-Max-Rect'));
        const tag = res.headers.get('X-Max-Etag') || '';
        const moved = !!r && (!rect || r.x !== rect.x || r.y !== rect.y || r.w !== rect.w || r.h !== rect.h);   // another resolution / DPI on the PC
        if (res.status === 204) {                       // nothing changed since the picture shown
          if (isStale(mine, shownSeq)) { stamp(); return; }
          if (moved) { rect = r; etag = ''; if (shown) layout(true); }   // same pixels, another rect: refit and fetch a full frame next
          else quiet++;
          stamp(); lastOk = nowMs(); recovered();
          return;
        }
        const blob = await res.blob();
        stamp(); lastOk = nowMs();
        quiet = 0;
        if (sid !== session || isStale(mine, shownSeq)) { recovered(); return; }   // an older picture that arrived late
        if (!(await setImg(blob, () => sid === session && !isStale(mine, shownSeq)))) { if (sid === session && !isStale(mine, shownSeq)) etag = ''; return; }
        shownSeq = mine;
        if (moved) { rect = r; if (shown) layout(true); }
        etag = /^[0-9a-f]{1,16}$/.test(tag) ? tag : '';
        recovered();
      } catch (e) {
        if (sid === session) {
          if (!entry.stop) frameFail(e);   // stop = aborted on purpose (hidden, watchdog, end): not a failure
        }
      } finally {
        clearTimeout(timer);
        flights.delete(entry);
        if (session) pump();
      }
    }
    function recovered() {
      fails = 0; errUntil = 0;
      reconnecting = false;
      if (problem) { problem = ''; if (shown) say(okText()); else needOk = true; }
    }
    function pump() {
      clearTimeout(loopT);
      if (!session || document.hidden) return;        // hidden page: no polling at all
      const t = nowMs();
      const gap = quiet > 6 && t - lastSend > 2000 ? IDLE_GAP_MS : FRAME_GAP_MS;
      const wait = Math.max(lastStart + gap - t, errUntil - t, 0);
      const depth = fails ? 1 : DEPTH;                // failing: one probe at a time, no pile-up on the PC
      if (flights.size < depth && wait <= 0) { lastStart = t; fetchFrame(); }
      loopT = setTimeout(pump, flights.size < depth ? Math.max(10, wait || gap) : 60);
    }
    // Page hidden: stop and drop what is in flight.  Visible again: start at once with a clean slate (and no instant "stalled").
    function resume() {
      if (!session) return;
      if (document.hidden) { clearTimeout(loopT); abortAll(); return; }
      abortAll(); fails = 0; errUntil = 0; lastOk = nowMs(); stamps.length = 0;
      pump();
    }
    function tick() {      // once a second: fps text, size adaption, idle countdown
      if (!session) return;
      const t = nowMs();
      while (stamps.length && t - stamps[0] > 2000) stamps.shift();
      if (stalled(t, lastOk, document.hidden)) {      // nothing at all for STALL_MS: restart the loop
        abortAll(); lastOk = t; errUntil = 0;
        if (!reconnecting) { reconnecting = true; problem = 'Reconnecting…'; say(problem, false); }
        pump();
      }
      const fps = stamps.length / 2;
      fpsEl.textContent = document.hidden ? '' : (quiet > 6 ? 'still' : fps.toFixed(1) + ' fps');
      if (!document.hidden && quiet === 0 && stamps.length >= 6) scale = adaptScale(scale, fps);
      const left = Math.max(0, Math.round(idleS - (Date.now() - lastAct) / 1000));
      ui.idle.textContent = left <= 60 ? 'Ending in ' + left + ' s. Touch the screen to keep going' : idleText();
      ui.idle.classList.toggle('remote-warn', left <= 60);
      if (left <= 0) end('The remote session ended after ' + Math.round(idleS / 60) + ' minutes without touches.');
    }

    async function post(path, json) {
      lastAct = Date.now();
      try { return await api(path, { method: 'POST', json, headers: hdr() }); } catch (e) { fail(e); return null; }
    }
    async function input(events) {
      if (!session || !events.length) return;
      lastSend = nowMs();
      quiet = 0;
      for (let i = 0; i < events.length; i += 64) await post('/api/remote/input', { events: events.slice(i, i + 64) });
    }

    // ---- gestures on the stage ----
    const spt = (e) => { const p = stagePoint(stage.getBoundingClientRect(), stage.clientLeft, stage.clientTop, e.clientX, e.clientY); return { t: e.timeStamp, x: p.x, y: p.y }; };
    const normAt = (x, y) => toNorm(view, bw, bh, x, y);
    const mid = (a, b) => ({ x: (a.x + b.x) / 2, y: (a.y + b.y) / 2 });
    const pcPerPx = () => ((rect ? rect.w : 1920) / (bw * view.s)) || 1;

    function clickAt(p, b) {
      flashMarker(p);
      input([{ t: 'click', x: p.x, y: p.y, b, n: 1 }]);
    }
    function sendMove(p, t) {
      lastMove = t;
      input([{ t: 'move', x: p.x, y: p.y }]);
    }
    function stopMomentum() { clearTimeout(momT); momT = 0; }
    // Scroll with the travel accumulated so far (throttled to the server's input rate); the leftover keeps accumulating.
    function flushScroll(s, at) {
      const x = scrollStep(s.acc.x, pcPerPx()), y = scrollStep(s.acc.y, pcPerPx());
      if (!x.notches && !y.notches) return false;
      s.acc.x = x.rest; s.acc.y = y.rest;
      const ev = { t: 'scroll', x: at.x, y: at.y };
      if (y.notches) ev.dy = y.notches;
      if (x.notches) ev.dx = x.notches;
      input([ev]);
      return true;
    }
    function startMomentum(s, at) {
      let v = { x: s.vx, y: s.vy };
      if (Math.hypot(v.x, v.y) < 0.25) return;
      let last = nowMs();
      const step = () => {
        const t = nowMs(), dt = Math.min(64, t - last);
        last = t;
        const a = momentumStep(v.x, dt), b = momentumStep(v.y, dt);
        v = { x: a.v, y: b.v };
        s.acc.x += a.dist; s.acc.y += b.dist;
        flushScroll(s, at);
        momT = Math.hypot(v.x, v.y) > 0.04 && session ? setTimeout(step, MOVE_MS) : 0;
      };
      momT = setTimeout(step, MOVE_MS);
    }

    function onDown(e) {
      if (!session || !bw || (e.target && e.target.closest && e.target.closest('.remote-handle'))) return;
      e.preventDefault();
      stopMomentum();
      const p = spt(e);
      pointers.set(e.pointerId, p);
      try { stage.setPointerCapture(e.pointerId); } catch (x) { /* not capturable */ }
      if (pointers.size === 1) {
        one = { s0: p, last: p, moved: false, held: false, cancel: false, long: false, longT: 0 };
        const g = one;
        if (!dragHold) g.longT = setTimeout(() => {          // long press = right click, as soon as it is clear it is one
          if (one !== g || g.moved || g.cancel) return;
          g.long = true;
          clickAt(trackpad ? cur : normAt(g.s0.x, g.s0.y), 'right');
        }, LONG_MS);
      } else if (pointers.size === 2) {
        if (one) {
          clearTimeout(one.longT); one.cancel = true;
          if (one.held) { one.held = false; input([{ t: 'up', x: cur.x, y: cur.y, b: 'left' }]); }
        }
        const [a, b] = Array.from(pointers.values());
        const m = mid(a, b), d = Math.hypot(a.x - b.x, a.y - b.y);
        two = { d0: d, d, m0: m, m, kind: null, acc: { x: 0, y: 0 }, vx: 0, vy: 0, t0: e.timeStamp, tl: e.timeStamp, sent: 0 };
      }
    }
    function onMove(e) {
      if (!pointers.has(e.pointerId)) return;
      e.preventDefault();
      const p = spt(e);
      pointers.set(e.pointerId, p);
      if (pointers.size >= 2 && two) {
        const [a, b] = Array.from(pointers.values());
        const m = mid(a, b), d = Math.hypot(a.x - b.x, a.y - b.y);
        if (!two.kind) two.kind = twoKind(two.d0, d, two.m0, m);
        const dt = Math.max(1, e.timeStamp - two.tl);
        if (two.kind === 'pinch') {
          setView(zoomAt({ s: view.s, x: view.x + (m.x - two.m.x), y: view.y + (m.y - two.m.y) }, d / (two.d || d), m.x, m.y, sw, sh, bw, bh));
        } else if (two.kind === 'scroll') {
          const dx = two.m.x - m.x, dy = two.m.y - m.y;   // fingers up = content down = positive
          two.acc.x += dx; two.acc.y += dy;
          two.vx = two.vx * 0.6 + (dx / dt) * 0.4; two.vy = two.vy * 0.6 + (dy / dt) * 0.4;
          if (e.timeStamp - two.sent >= MOVE_MS && flushScroll(two, trackpad ? cur : normAt(m.x, m.y))) two.sent = e.timeStamp;
          two.at = trackpad ? cur : normAt(m.x, m.y);
        }
        two.d = d; two.m = m; two.tl = e.timeStamp;
        return;
      }
      if (!one || one.cancel || pointers.size !== 1) return;
      const dx = p.x - one.last.x, dy = p.y - one.last.y, dt = Math.max(1, p.t - one.last.t);
      one.last = p;
      if (!one.moved && Math.hypot(p.x - one.s0.x, p.y - one.s0.y) < TAP_PX) return;
      if (!one.moved) clearTimeout(one.longT);
      one.moved = true;
      if (one.long) return;
      if (trackpad) {
        cur = moveCursor(cur, dx, dy, view, bw, bh, trackGain(Math.hypot(dx, dy) / dt));
        followCursor(); paint();
        if (dragHold && !one.held) { one.held = true; input([{ t: 'down', x: cur.x, y: cur.y, b: 'left' }]); lastMove = e.timeStamp; }
        else if (e.timeStamp - lastMove >= MOVE_MS) sendMove(cur, e.timeStamp);
      } else if (dragHold) {
        const at = normAt(p.x, p.y);
        if (!one.held) { one.held = true; const s0 = normAt(one.s0.x, one.s0.y); input([{ t: 'down', x: s0.x, y: s0.y, b: 'left' }]); lastMove = e.timeStamp; }
        else if (e.timeStamp - lastMove >= MOVE_MS) sendMove(at, e.timeStamp);
        cur = at;
      } else {
        setView({ s: view.s, x: view.x + dx, y: view.y + dy });   // direct mode: one finger pans a zoomed picture
      }
    }
    function onUp(e) {
      if (!pointers.delete(e.pointerId)) return;
      const p = spt(e);
      if (two) {
        if (!two.kind && e.timeStamp - two.t0 < 400) clickAt(trackpad ? cur : normAt(two.m.x, two.m.y), 'right');   // two-finger tap = right click
        else if (two.kind === 'scroll') { flushScroll(two, two.at || cur); startMomentum(two, two.at || cur); }
        two = null;
        if (pointers.size === 0) one = null;
        return;
      }
      const g = one;
      if (pointers.size === 0) one = null;
      if (!g) return;
      clearTimeout(g.longT);
      if (g.cancel || g.long) return;
      if (g.held) { const at = trackpad ? cur : normAt(p.x, p.y); input([{ t: 'up', x: at.x, y: at.y, b: 'left' }]); return; }
      if (g.moved) { if (trackpad) sendMove(cur, e.timeStamp); return; }   // the last small step may have been throttled away
      const at = trackpad ? cur : normAt(g.s0.x, g.s0.y);
      const tap = { t: e.timeStamp, x: g.s0.x, y: g.s0.y, at };
      if (isDoubleTap(lastTap, tap)) {          // a second tap lands on the first one's spot, so Windows sees a double click
        const first = lastTap.at;
        lastTap = null;
        clickAt(first, 'left');
        return;
      }
      lastTap = { t: tap.t, x: tap.x, y: tap.y, at };
      clickAt(at, 'left');
    }
    function onCancel(e) {
      pointers.delete(e.pointerId);
      if (one) clearTimeout(one.longT);
      if (one && one.held) { one.held = false; input([{ t: 'up', x: cur.x, y: cur.y, b: 'left' }]); }
      one = null;
      if (pointers.size < 2) two = null;
    }

    // ---- controls (built once per page load) ----
    function mk(tag, text, cls, fn) {
      const b = document.createElement(tag);
      if (text) b.textContent = text;
      if (cls) b.className = cls;
      if (fn) b.addEventListener('click', fn);
      if (tag === 'button') b.type = 'button';
      return b;
    }
    // A toolbar button: stroke icon over a short label. The label span is kept in .lbl so state changes never touch the icon.
    function tb(name, label, fn) {
      const b = mk('button', '', 'remote-btn remote-tb', fn);
      const ic = icon(name);
      if (ic) b.appendChild(ic);
      b.setAttribute('title', label);
      b.lbl = mk('span', label, 'remote-lbl');
      b.appendChild(b.lbl);
      return b;
    }
    function setTrackpad(v) {
      trackpad = v;
      ui.mode.lbl.textContent = 'Trackpad';
      ui.mode.setAttribute('aria-pressed', String(v));
      cursorEl.hidden = !v || !session;
      if (session) { if (v) { followCursor(); paint(); } if (!problem) say(okText()); }
    }
    function setHold(v) {
      dragHold = v;
      ui.drag.setAttribute('aria-pressed', String(v));
      ui.drag.lbl.textContent = 'Drag lock';
    }
    function resetMods() { mods.length = 0; for (const b of ui.mods) b.setAttribute('aria-pressed', 'false'); }
    async function sendText() {
      const s = typeIn.value;
      if (!s || !session) return;
      typeIn.value = '';                          // cleared at once; never stored
      await input(textEvents(enterAfter ? s + '\n' : s));
    }
    async function key(combo) {
      const k = keyString(mods, combo);
      resetMods();
      if (!k) { say('Too many keys in one combination.', true); return; }
      await input([{ t: 'key', keys: k }]);
    }
    // Everything typed on the iPhone keyboard goes straight to the PC; the field is emptied at once.
    function typed() {
      const s = kb.value;
      kb.value = '';
      const ev = typedEvents(s, mods);
      if (ev.length) { if (mods.length) resetMods(); input(ev); }
    }
    async function clipSend() {
      const s = typeIn.value;
      if (!s || !session) return;
      typeIn.value = '';
      if (await post('/api/remote/clipboard', { text: s })) say('Sent to the PC clipboard.');
    }
    async function clipGet() {
      lastAct = Date.now();
      try {
        const r = await api('/api/remote/clipboard', { headers: hdr() });
        ui.clipOut.value = (r && r.text) || '';
        ui.clipOut.hidden = ui.clipCopy.hidden = false;
      } catch (e) { fail(e); }
    }
    function clearClip() { ui.clipOut.value = ''; ui.clipOut.hidden = ui.clipCopy.hidden = true; }

    function build() {
      tools.textContent = ''; keysBox.textContent = ''; clipBox.textContent = '';
      ui.mode = tb('pointer', 'Trackpad', () => setTrackpad(!trackpad));
      ui.kb = tb('keyboard', 'Keyboard', () => { lastAct = Date.now(); kb.focus(); });
      ui.keys = tb('keys', 'Keys', () => { panel.hidden = !panel.hidden; ui.keys.setAttribute('aria-pressed', String(!panel.hidden)); requestAnimationFrame(() => layout(false)); });
      ui.keys.setAttribute('aria-pressed', 'false');
      ui.drag = tb('lock', 'Drag lock', () => setHold(!dragHold));
      const fit = tb('fit', 'Fit', () => { layout(true); cur = { x: 0.5, y: 0.5 }; paint(); });
      tools.append(ui.mode, ui.kb, ui.keys, ui.drag, fit);
      ui.idle = mk('span', '', 'remote-idle');
      tools.appendChild(ui.idle);

      ui.mods = MODS.map(([m, label]) => {
        const b = mk('button', label, 'remote-btn', () => {
          const i = mods.indexOf(m);
          if (i >= 0) mods.splice(i, 1); else mods.push(m);
          b.setAttribute('aria-pressed', String(mods.indexOf(m) >= 0));
        });
        b.setAttribute('aria-pressed', 'false');
        return b;
      });
      keysBox.append(...ui.mods);
      for (const [i, [label, combo]] of KEYS.entries()) {
        if (KEY_BREAKS.has(i)) keysBox.appendChild(mk('span', '', 'remote-brk'));   // groups: edit, arrows, navigation, shortcuts, windows, media
        keysBox.appendChild(mk('button', label, 'remote-btn', () => key(combo)));
      }
      keysBox.appendChild(mk('button', 'Windows keyboard', 'remote-btn', () => { resetMods(); input([{ t: 'key', keys: OSK }]); }));
      const lbl = mk('label', '', 'remote-check');
      const cb = document.createElement('input');
      cb.type = 'checkbox';
      cb.addEventListener('change', () => { enterAfter = cb.checked; });
      lbl.append(cb, document.createTextNode(' Press Enter after sending text'));
      clipBox.appendChild(lbl);
      ui.clipSend = mk('button', 'Send to PC clipboard', 'remote-btn', clipSend);
      ui.clipGet = mk('button', 'Get PC clipboard', 'remote-btn', clipGet);
      ui.clipOut = document.createElement('textarea');
      ui.clipOut.readOnly = true; ui.clipOut.rows = 3; ui.clipOut.hidden = true;
      ui.clipOut.setAttribute('autocomplete', 'off');
      ui.clipCopy = mk('button', 'Copy', 'remote-btn', async () => {
        try { await navigator.clipboard.writeText(ui.clipOut.value); notify('Copied'); } catch (e) { ui.clipOut.select(); }
      });
      ui.clipCopy.hidden = true;
      clipBox.append(ui.clipSend, ui.clipGet, ui.clipOut, ui.clipCopy);
      clipBox.appendChild(mk('p', 'Two fingers: scroll or pinch to zoom. Tap with two fingers or long press for right click. Double tap to double click.', 'remote-note'));
      clipBox.appendChild(mk('p', "Ctrl+Alt+Del can't be sent from a phone. Admin windows and the Windows lock screen can't be controlled.", 'remote-note'));

      for (const [n, f] of [['pointerdown', onDown], ['pointermove', onMove], ['pointerup', onUp], ['pointercancel', onCancel]]) stage.addEventListener(n, f);
      stage.addEventListener('contextmenu', (e) => e.preventDefault());
      // iOS Safari would zoom / scroll the page under a two-finger gesture; the stage owns every touch on it.
      stage.addEventListener('touchmove', (e) => e.preventDefault(), { passive: false });
      for (const n of ['gesturestart', 'gesturechange', 'gestureend']) sheet.addEventListener(n, (e) => e.preventDefault());
      handle.addEventListener('click', () => { lastAct = Date.now(); setMinimal(!minimal); });
      img.addEventListener('error', () => { etag = ''; });   // a picture that cannot be drawn: ask for a full one
      img.addEventListener('load', () => {
        const first = !shown;
        shown = true; img.hidden = false;
        layout(first);
        if (first || needOk) { needOk = false; say(okText()); }
      });
      // Rotation / bars / keyboard: the stage's own size is the truth (ResizeObserver); the viewport events are the fallback.
      window.addEventListener('resize', queueLayout);
      window.addEventListener('orientationchange', queueLayout);
      if (window.visualViewport) { window.visualViewport.addEventListener('resize', queueLayout); window.visualViewport.addEventListener('scroll', fitSheet); }
      if (typeof ResizeObserver !== 'undefined') new ResizeObserver(queueLayout).observe(stage);
      window.addEventListener('online', () => { if (session) { fails = 0; errUntil = 0; pump(); } });
      sendBtn.addEventListener('click', sendText);
      typeIn.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); sendText(); } });
      kb.addEventListener('keydown', (e) => {
        if (!session) return;
        const k = e.key === 'Enter' ? 'enter' : e.key === 'Backspace' ? 'backspace' : e.key === 'Tab' ? 'tab' : e.key === 'Escape' ? 'esc' : '';
        if (k) { e.preventDefault(); key(k); }
      });
      kb.addEventListener('input', (e) => {
        if (e.isComposing) return;
        if (e.inputType === 'deleteContentBackward') { kb.value = ''; key('backspace'); return; }
        if (e.inputType === 'insertLineBreak' || e.inputType === 'insertParagraph') { kb.value = ''; key('enter'); return; }
        typed();
      });
      kb.addEventListener('compositionend', typed);
      go.addEventListener('click', start);
      pinIn.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); start(); } });
      endBtn.addEventListener('click', end);
      document.addEventListener('visibilitychange', resume);
      window.addEventListener('pageshow', resume);   // hidden = no polling, visible = straight back
      window.addEventListener('pagehide', () => {
        if (session) { try { api('/api/remote/end', { method: 'POST', json: {}, headers: hdr(), keepalive: true }); } catch (e) { /* idle expiry ends it */ } }
      });
      kb.setAttribute('autocapitalize', 'off'); kb.setAttribute('autocorrect', 'off');
      kb.setAttribute('autocomplete', 'off'); kb.spellcheck = false;
      typeIn.setAttribute('autocapitalize', 'off'); typeIn.setAttribute('autocorrect', 'off');
      typeIn.setAttribute('autocomplete', 'off'); typeIn.spellcheck = false;
      pinIn.setAttribute('inputmode', 'numeric'); pinIn.setAttribute('autocomplete', 'off'); pinIn.type = 'password';
      setInterval(tick, 1000);
    }

    async function start() {
      const pin = pinIn.value;
      pinIn.value = '';
      if (!/^\d{6,12}$/.test(pin)) { say('Enter the 6 to 12 digit control PIN set on the PC.', true); return; }
      say('Starting…');
      try {
        const r = await api('/api/remote/start', { method: 'POST', json: { pin } });
        if (!r || !SESSION_RE.test(r.session || '')) { say('Unexpected reply from Max.', true); return; }
        session = r.session; idleS = r.idle_s > 0 ? r.idle_s : 300; lastAct = Date.now();
        pinRow.hidden = help.hidden = true;
        stage.hidden = tools.hidden = false;
        sheet.classList.toggle('remote-live', true);
        endBtn.textContent = 'End';
        ui.idle.textContent = idleText();
        cur = { x: 0.5, y: 0.5 }; cursorEl.hidden = !trackpad;
        problem = ''; etag = ''; quiet = 0; scale = 1; errUntil = 0; stamps.length = 0; shownSeq = seq; fails = 0; reconnecting = false; lastOk = nowMs(); abortAll();
        say('Connecting…');
        fitSheet();
        pump();
      } catch (e) {
        const i = errInfo(e);
        if (i.code === 'bad_pin' && i.data.tries_left !== undefined) say('Wrong PIN. ' + i.data.tries_left + ' tries left.', true);
        else if (i.code === 'busy') say('Another phone is controlling the PC' + (i.data.holder ? ' (' + i.data.holder + ')' : '') + '.', true);
        else if (i.code === 'locked_out' || (i.code === 'rate' && i.data.retry_after_s)) countdown(i.data.retry_after_s || 60);
        else say(i.text || 'Could not start.', true);
      }
    }
    function countdown(s) {
      say('Too many wrong PINs. Try again in ' + Math.ceil(s / 60) + ' min.', true);
    }

    async function end(text) {
      const s = session;
      session = '';   // stops the picture loop and any touch at once
      if (s) { try { await api('/api/remote/end', { method: 'POST', json: {}, headers: { 'X-Max-Session': s } }); } catch (e) { /* PC ends it on idle */ } }
      clearClip(); typeIn.value = ''; pinIn.value = ''; kb.value = ''; resetMods();
      if (typeof text === 'string' && text) { toPin(text, false); return; }
      sheet.hidden = true;
      toPin('', false);
    }

    build();
    show = () => {
      clearClip();
      toPin('', false);
      sheet.hidden = false;
      fitSheet();
      panel.hidden = true; ui.keys.setAttribute('aria-pressed', 'false');
      setTrackpad(false); setHold(false); resetMods();
      pinIn.focus();
    };
    show();
  }

  window.MaxRemote = { open, pure };
})();
