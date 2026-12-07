/* Max phone "Remote screen" (docs/PHONE_PLAN.md). Plain browser JS, no inline code, no innerHTML.
   Typed text and the session id live only in closure variables: never in storage or history. */
(function () {
  'use strict';

  const TAP_PX = 10, LONG_MS = 500, NOTCH_PX = 40, MOVE_MS = 50, GAIN = 1.6, MAX_ZOOM = 6, PINCH_PX = 14;
  const FRAME_GAP_MS = 300, BUSY_GAP_MS = 250, ERR_GAP_MS = 1500;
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
  const OSK = 'win+ctrl+o';  // Windows' own on-screen keyboard toggle
  const MODS = [['ctrl', 'Ctrl'], ['alt', 'Alt'], ['shift', 'Shift'], ['win', 'Windows key']];

  // ---- Pure helpers (tested in node) ----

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

  // Stage point -> [0,1] over the picture.
  function toNorm(v, bw, bh, px, py) {
    if (!(bw > 0 && bh > 0)) return { x: 0, y: 0 };
    return { x: clamp01((px - v.x) / (bw * v.s)), y: clamp01((py - v.y) / (bh * v.s)) };
  }

  // Trackpad: finger movement (stage px) -> new pointer position in [0,1].
  function moveCursor(c, dx, dy, v, bw, bh) {
    return { x: clamp01(c.x + (dx * GAIN) / (bw * v.s)), y: clamp01(c.y + (dy * GAIN) / (bh * v.s)) };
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

  // Two fingers: still pinching, scrolling, or neither yet (null)?
  function twoKind(d0, d, m0, m) {
    if (Math.abs(d - d0) > PINCH_PX) return 'pinch';
    if (Math.hypot(m.x - m0.x, m.y - m0.y) > PINCH_PX) return 'scroll';
    return null;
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

  const pure = { fitSize, clampView, zoomAt, toNorm, moveCursor, classify, twoKind, keyString, textEvents, typedEvents, KEYS, OSK };

  // ---- UI ----

  let show = null;   // set by the first open(): the page wires up once, later opens just reset it
  function open(api, notify) {
    if (show) { show(); return; }
    const $ = (id) => document.getElementById(id);
    const sheet = $('remote-sheet'), pinRow = $('remote-pin-row'), pinIn = $('remote-pin'), go = $('remote-go');
    const msg = $('remote-msg'), stage = $('remote-stage'), img = $('remote-img'), tools = $('remote-tools');
    const typeIn = $('remote-type'), sendBtn = $('remote-send'), keysBox = $('remote-keys'), clipBox = $('remote-clip');
    const endBtn = $('remote-end'), cursorEl = $('remote-cursor'), kb = $('remote-kb'), panel = $('remote-panel'), help = $('remote-help');
    if (!sheet || !pinIn || !img || !stage) return;

    // Per-open state. Nothing here is persisted.
    let session = '', idleS = 300, lastAct = 0, imgUrl = '', imgW = 1600;
    let trackpad = false, dragHold = false, enterAfter = false, busy = false, looping = false, shown = false, problem = '', needOk = false;
    let loopT = 0, markT = 0, lastSend = 0;
    let view = { s: 1, x: 0, y: 0 }, bw = 0, bh = 0, sw = 0, sh = 0;
    let cur = { x: 0.5, y: 0.5 };
    const mods = [];
    const pointers = new Map();
    let one = null, two = null;
    const ui = {};

    const hdr = () => ({ 'X-Max-Session': session });
    const errInfo = (e) => ({ status: e && e.status, code: (e && (e.code || (e.data && e.data.code))) || '', data: (e && e.data) || {}, text: (e && e.message) || '' });
    const say = (t, bad) => { msg.textContent = t; msg.classList.toggle('remote-bad', !!bad); };
    const SECURE = 'PC screen locked — unlock the PC first (the lock screen and Windows security prompts can\'t be shown here).';
    const idleText = () => 'Ends after ' + Math.round(idleS / 60) + ' minutes without touches';
    const okText = () => (trackpad ? 'Connected — drag to move the pointer, tap to click' : 'Connected — tap to click');

    // ---- picture layout ----
    function layout(reset) {
      sw = stage.clientWidth; sh = stage.clientHeight;
      const nw = img.naturalWidth, nh = img.naturalHeight;
      const f = fitSize(sw, sh, nw, nh);
      if (!f.w) return;
      if (reset || Math.abs(f.w - bw) > 0.5 || Math.abs(f.h - bh) > 0.5) {
        const k = bw ? f.w / bw : 1;
        bw = f.w; bh = f.h;
        img.style.width = bw + 'px'; img.style.height = bh + 'px';
        view = clampView(reset ? { s: 1, x: 0, y: 0 } : { s: view.s, x: view.x * k, y: view.y * k }, sw, sh, bw, bh);
      }
      paint();
    }
    function paint() {
      img.style.transform = 'translate(' + view.x + 'px,' + view.y + 'px) scale(' + view.s + ')';
      const px = view.x + cur.x * bw * view.s, py = view.y + cur.y * bh * view.s;
      cursorEl.style.transform = 'translate(' + px + 'px,' + py + 'px)';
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
      const px = view.x + cur.x * bw * view.s, py = view.y + cur.y * bh * view.s;
      let dx = 0, dy = 0;
      if (px < 20) dx = 20 - px; else if (px > sw - 20) dx = sw - 20 - px;
      if (py < 20) dy = 20 - py; else if (py > sh - 20) dy = sh - 20 - py;
      if (dx || dy) setView({ s: view.s, x: view.x + dx, y: view.y + dy });
    }

    function setImg(blob) {
      const u = URL.createObjectURL(blob);
      img.src = u;
      if (imgUrl) URL.revokeObjectURL(imgUrl);
      imgUrl = u;
    }
    function dropImg() {
      if (imgUrl) URL.revokeObjectURL(imgUrl);
      imgUrl = '';
      img.removeAttribute('src');
      img.hidden = true;
      shown = false;
    }

    function toPin(text, bad) {
      session = '';
      looping = false;
      clearTimeout(loopT);
      dropImg();
      stage.hidden = tools.hidden = panel.hidden = cursorEl.hidden = true;
      pinRow.hidden = help.hidden = false;
      endBtn.textContent = 'Close';
      try { kb.blur(); } catch (x) { /* not focused */ }
      say(text || '', bad);
    }

    // Plain-words message for any API failure; returns true if the session is gone.
    function fail(e) {
      const i = errInfo(e);
      if (i.status === 401 || i.code === 'session') { toPin('The remote session ended. Enter the PIN to start again.', true); return true; }
      if (i.code === 'secure_desktop' || (i.status === 409 && /locked|security/i.test(i.text))) { problem = SECURE; say(SECURE, true); return false; }
      if (i.code === 'rate' || i.status === 429) return false;
      if (i.code === 'blocked') { say('Windows refused the input (an admin window may be in front).', true); return false; }
      if (i.code === 'capture' || i.status === 503) { problem = "The PC screen couldn't be captured right now."; say(problem, true); return false; }
      if (i.status === 0) { problem = "Can't reach Max. Check the Wi-Fi."; say(problem, true); return false; }
      problem = i.text || 'Something went wrong.';
      say(problem, true);
      return false;
    }

    async function frame() {
      if (!session || document.hidden || busy) return false;
      busy = true;
      let good = false;
      try {
        const res = await api('/api/remote/frame?w=' + imgW, { raw: true, headers: hdr() });
        const blob = await res.blob();
        if (session) { if (problem) { problem = ''; needOk = true; } setImg(blob); good = true; }
      } catch (e) { fail(e); }
      busy = false;
      return good;
    }
    function loop() {
      if (looping || !session || document.hidden) return;
      looping = true;
      const step = async () => {
        if (!session || document.hidden) { looping = false; return; }
        const good = await frame();
        if (!session || document.hidden) { looping = false; return; }
        loopT = setTimeout(step, good ? (nowMs() - lastSend < 3000 ? BUSY_GAP_MS : FRAME_GAP_MS) : ERR_GAP_MS);
      };
      step();
    }

    async function post(path, json) {
      lastAct = Date.now();
      try { return await api(path, { method: 'POST', json, headers: hdr() }); } catch (e) { fail(e); return null; }
    }
    async function input(events) {
      if (!session || !events.length) return;
      lastSend = nowMs();
      for (let i = 0; i < events.length; i += 64) await post('/api/remote/input', { events: events.slice(i, i + 64) });
    }

    // ---- gestures on the stage ----
    const spt = (e) => { const r = stage.getBoundingClientRect(); return { t: e.timeStamp, x: e.clientX - r.left, y: e.clientY - r.top }; };
    const normAt = (x, y) => toNorm(view, bw, bh, x, y);

    function clickAt(p, b) {
      flashMarker(p);
      input([{ t: 'click', x: p.x, y: p.y, b, n: 1 }]);
    }
    function onDown(e) {
      if (!session || !bw) return;
      e.preventDefault();
      const p = spt(e);
      pointers.set(e.pointerId, p);
      try { stage.setPointerCapture(e.pointerId); } catch (x) { /* not capturable */ }
      if (pointers.size === 1) {
        one = { s0: p, last: p, moved: false, held: false, cancel: false };
      } else if (pointers.size === 2) {
        if (one) { one.cancel = true; if (one.held) { one.held = false; input([{ t: 'up', x: cur.x, y: cur.y, b: 'left' }]); } }
        const [a, b] = Array.from(pointers.values());
        const m = { x: (a.x + b.x) / 2, y: (a.y + b.y) / 2 };
        two = { d0: Math.hypot(a.x - b.x, a.y - b.y), d: 0, m0: m, m, kind: null, acc: { x: 0, y: 0 }, t0: e.timeStamp };
        two.d = two.d0;
      }
    }
    function onMove(e) {
      if (!pointers.has(e.pointerId)) return;
      e.preventDefault();
      const p = spt(e);
      pointers.set(e.pointerId, p);
      if (pointers.size >= 2 && two) {
        const [a, b] = Array.from(pointers.values());
        const m = { x: (a.x + b.x) / 2, y: (a.y + b.y) / 2 }, d = Math.hypot(a.x - b.x, a.y - b.y);
        if (!two.kind) two.kind = twoKind(two.d0, d, two.m0, m);
        if (two.kind === 'pinch') {
          setView(zoomAt({ s: view.s, x: view.x + (m.x - two.m.x), y: view.y + (m.y - two.m.y) }, d / (two.d || d), m.x, m.y, sw, sh, bw, bh));
        } else if (two.kind === 'scroll') {
          two.acc.x += two.m.x - m.x; two.acc.y += two.m.y - m.y;   // fingers up = content down = positive notches
          const ny = Math.trunc(two.acc.y / NOTCH_PX), nx = Math.trunc(two.acc.x / NOTCH_PX);
          if (ny || nx) {
            two.acc.y -= ny * NOTCH_PX; two.acc.x -= nx * NOTCH_PX;
            const at = trackpad ? cur : normAt(m.x, m.y);
            const ev = { t: 'scroll', x: at.x, y: at.y };
            if (ny) ev.dy = Math.max(-15, Math.min(15, ny));
            if (nx) ev.dx = Math.max(-15, Math.min(15, nx));
            input([ev]);
          }
        }
        two.d = d; two.m = m;
        return;
      }
      if (!one || one.cancel || pointers.size !== 1) return;
      const dx = p.x - one.last.x, dy = p.y - one.last.y;
      one.last = p;
      if (!one.moved && Math.hypot(p.x - one.s0.x, p.y - one.s0.y) < TAP_PX) return;
      one.moved = true;
      if (trackpad) {
        cur = moveCursor(cur, dx, dy, view, bw, bh);
        followCursor(); paint();
        if (dragHold && !one.held) { one.held = true; input([{ t: 'down', x: cur.x, y: cur.y, b: 'left' }]); }
        else if (e.timeStamp - lastSend >= MOVE_MS) input([{ t: 'move', x: cur.x, y: cur.y }]);
      } else if (dragHold) {
        const at = normAt(p.x, p.y);
        if (!one.held) { one.held = true; const s0 = normAt(one.s0.x, one.s0.y); input([{ t: 'down', x: s0.x, y: s0.y, b: 'left' }]); }
        if (e.timeStamp - lastSend >= MOVE_MS) input([{ t: 'move', x: at.x, y: at.y }]);
        cur = at;
      } else {
        setView({ s: view.s, x: view.x + dx, y: view.y + dy });   // direct mode: one finger pans a zoomed picture
      }
    }
    function onUp(e) {
      if (!pointers.delete(e.pointerId)) return;
      const p = spt(e);
      if (two) {
        if (!two.kind && e.timeStamp - two.t0 < 400) {            // two-finger tap = right click
          const at = trackpad ? cur : normAt(two.m.x, two.m.y);
          clickAt(at, 'right');
        }
        two = null;
        if (pointers.size === 0) one = null;
        return;
      }
      const g = one;
      if (pointers.size === 0) one = null;
      if (!g || g.cancel) return;
      if (g.held) { const at = trackpad ? cur : normAt(p.x, p.y); input([{ t: 'up', x: at.x, y: at.y, b: 'left' }]); return; }
      if (g.moved) return;
      const long = e.timeStamp - (g.s0.t) >= LONG_MS;
      clickAt(trackpad ? cur : normAt(g.s0.x, g.s0.y), long ? 'right' : 'left');
    }
    function onCancel(e) {
      pointers.delete(e.pointerId);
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
    function setTrackpad(v) {
      trackpad = v;
      ui.mode.textContent = v ? 'Mode: Trackpad' : 'Mode: Tap on screen';
      ui.mode.setAttribute('aria-pressed', String(v));
      cursorEl.hidden = !v || !session;
      if (session) { if (v) { followCursor(); paint(); } if (!problem) say(okText()); }
    }
    function setHold(v) {
      dragHold = v;
      ui.drag.setAttribute('aria-pressed', String(v));
      ui.drag.textContent = v ? 'Drag: on' : 'Drag: off';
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
      ui.mode = mk('button', '', 'remote-btn', () => setTrackpad(!trackpad));
      ui.kb = mk('button', 'Keyboard', 'remote-btn', () => { lastAct = Date.now(); kb.focus(); });
      ui.keys = mk('button', 'Keys', 'remote-btn', () => { panel.hidden = !panel.hidden; ui.keys.setAttribute('aria-pressed', String(!panel.hidden)); requestAnimationFrame(() => layout(false)); });
      ui.keys.setAttribute('aria-pressed', 'false');
      ui.drag = mk('button', '', 'remote-btn', () => setHold(!dragHold));
      const fit = mk('button', 'Fit screen', 'remote-btn', () => layout(true));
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
      for (const [label, combo] of KEYS) keysBox.appendChild(mk('button', label, 'remote-btn', () => key(combo)));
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
      clipBox.appendChild(mk('p', "Ctrl+Alt+Del can't be sent from a phone. Admin windows and the Windows lock screen can't be controlled.", 'remote-note'));

      for (const [n, f] of [['pointerdown', onDown], ['pointermove', onMove], ['pointerup', onUp], ['pointercancel', onCancel]]) stage.addEventListener(n, f);
      stage.addEventListener('contextmenu', (e) => e.preventDefault());
      img.addEventListener('load', () => {
        const first = !shown;
        shown = true; img.hidden = false;
        layout(first);
        if (first || needOk) { needOk = false; say(okText()); }
      });
      window.addEventListener('resize', () => layout(false));
      if (typeof ResizeObserver !== 'undefined') new ResizeObserver(() => layout(false)).observe(stage);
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
      document.addEventListener('visibilitychange', () => { if (!document.hidden && session) loop(); });
      window.addEventListener('pagehide', () => {
        if (session) { try { api('/api/remote/end', { method: 'POST', json: {}, headers: hdr(), keepalive: true }); } catch (e) { /* idle expiry ends it */ } }
      });
      kb.setAttribute('autocapitalize', 'off'); kb.setAttribute('autocorrect', 'off');
      kb.setAttribute('autocomplete', 'off'); kb.spellcheck = false;
      typeIn.setAttribute('autocapitalize', 'off'); typeIn.setAttribute('autocorrect', 'off');
      typeIn.setAttribute('autocomplete', 'off'); typeIn.spellcheck = false;
      pinIn.setAttribute('inputmode', 'numeric'); pinIn.setAttribute('autocomplete', 'off'); pinIn.type = 'password';
      setInterval(() => {
        if (!session) return;
        const left = Math.max(0, Math.round(idleS - (Date.now() - lastAct) / 1000));
        ui.idle.textContent = left <= 60 ? 'Ending in ' + left + ' s without a touch — touch the screen to keep going' : idleText();
        if (left <= 0) end('The remote session ended after ' + Math.round(idleS / 60) + ' minutes without touches.');
      }, 1000);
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
        endBtn.textContent = 'End';
        ui.idle.textContent = idleText();
        cur = { x: 0.5, y: 0.5 }; cursorEl.hidden = !trackpad;
        problem = '';
        say('Connecting…');
        loop();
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
      panel.hidden = true; ui.keys.setAttribute('aria-pressed', 'false');
      setTrackpad(false); setHold(false); resetMods();
      pinIn.focus();
    };
    show();
  }

  window.MaxRemote = { open, pure };
})();
