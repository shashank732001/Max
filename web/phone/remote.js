/* Max phone "Remote screen" (docs/PHONE_PLAN.md). Plain browser JS, no inline code, no innerHTML.
   Typed text and the session id live only in closure variables: never in storage or history. */
(function () {
  'use strict';

  const TAP_PX = 10, LONG_MS = 500, DOUBLE_MS = 300, DOUBLE_PX = 30, NOTCH_PX = 40, DRAG_MS = 60, AFTER_MS = 350;
  const SESSION_RE = /^[0-9a-f]{64}$/;

  // Key bar: [label, combo]. Every name must be one resolve_key accepts (checked in tests/phone/remote.test.js).
  const KEYS = [
    ['Enter', 'enter'], ['Tab', 'tab'], ['Esc', 'esc'], ['Bksp', 'backspace'], ['Del', 'delete'],
    ['←', 'left'], ['↑', 'up'], ['↓', 'down'], ['→', 'right'],
    ['Home', 'home'], ['End', 'end'], ['PgUp', 'pgup'], ['PgDn', 'pgdn'], ['Win', 'win'],
    ['Ctrl+C', 'ctrl+c'], ['Ctrl+V', 'ctrl+v'], ['Ctrl+Z', 'ctrl+z'], ['Ctrl+A', 'ctrl+a'],
    ['Alt+Tab', 'alt+tab'], ['Alt+F4', 'alt+f4'], ['Win+D', 'win+d'], ['Ctrl+Shift+Esc', 'ctrl+shift+esc'],
    ['Vol-', 'volumedown'], ['Vol+', 'volumeup'], ['Mute', 'mute'], ['Play/Pause', 'playpause'],
    ['Prev', 'prevtrack'], ['Next', 'nexttrack'],
  ];
  const MODS = ['ctrl', 'alt', 'shift', 'win'];

  // ---- Pure helpers (tested in node) ----

  const clamp01 = (v) => Math.min(1, Math.max(0, v));

  // Pointer position -> [0,1] over the image. rect is img.getBoundingClientRect(), which already includes scroll and zoom.
  function normalize(rect, clientX, clientY) {
    if (!rect || !(rect.width > 0) || !(rect.height > 0)) return { x: 0, y: 0 };
    return { x: clamp01((clientX - rect.left) / rect.width), y: clamp01((clientY - rect.top) / rect.height) };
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

  function isDouble(prev, cur) {
    return !!prev && cur.t - prev.t <= DOUBLE_MS && Math.hypot(cur.x - prev.x, cur.y - prev.y) <= DOUBLE_PX;
  }

  // Sticky modifiers (array of 'ctrl'...) + a key-bar combo -> one combo string of at most 4 keys, or null.
  function keyString(mods, combo) {
    const parts = combo.split('+');
    const out = [];
    for (const m of MODS) if (mods.indexOf(m) >= 0 && parts.indexOf(m) < 0) out.push(m);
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

  const pure = { normalize, classify, isDouble, keyString, textEvents, KEYS };

  // ---- UI ----

  let show = null;   // set by the first open(): the page wires up once, later opens just reset it
  function open(api, notify) {
    if (show) { show(); return; }
    const $ = (id) => document.getElementById(id);
    const sheet = $('remote-sheet'), pinRow = $('remote-pin-row'), pinIn = $('remote-pin'), go = $('remote-go');
    const msg = $('remote-msg'), stage = $('remote-stage'), img = $('remote-img'), tools = $('remote-tools');
    const typeIn = $('remote-type'), sendBtn = $('remote-send'), keysBox = $('remote-keys'), clipBox = $('remote-clip');
    const endBtn = $('remote-end');
    if (!sheet || !pinIn || !img) return;

    // Per-open state. Nothing here is persisted.
    let session = '', idleS = 300, lastAct = 0, imgUrl = '', imgW = 1600;
    let live = 0, mode = 'pan', zoom = 1, enterAfter = false, busy = false, wantFrame = false;
    let afterTimer = 0, tapTimer = 0, prevTap = null, tick = 0;
    const mods = [];
    const heldBtn = { on: false };
    const pointers = new Map();
    let one = null, two = null, lastMove = 0;
    const ui = {};

    const hdr = () => ({ 'X-Max-Session': session });
    const errInfo = (e) => ({ status: e && e.status, code: (e && (e.code || (e.data && e.data.code))) || '', data: (e && e.data) || {}, text: (e && e.message) || '' });
    const say = (t, bad) => { msg.textContent = t; msg.classList.toggle('remote-bad', !!bad); };
    const SECURE = "PC is locked or showing a Windows security prompt - can't be seen or controlled from the phone.";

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
    }

    function toPin(text, bad) {
      session = '';
      clearTimeout(afterTimer);
      dropImg();
      stage.hidden = tools.hidden = keysBox.hidden = clipBox.hidden = typeIn.hidden = sendBtn.hidden = true;
      pinRow.hidden = false;
      say(text || '', bad);
    }

    // Maps any API failure to a friendly message; returns true if the session is gone.
    function fail(e) {
      const i = errInfo(e);
      if (i.status === 401 || i.code === 'session') { toPin('The remote session ended. Enter the PIN to start again.', true); return true; }
      if (i.code === 'secure_desktop' || (i.status === 409 && /locked|security/i.test(i.text))) { say(SECURE, true); return false; }
      if (i.code === 'rate' || i.status === 429) return false;
      if (i.code === 'blocked') { say('Windows refused the input (an admin window may be in front).', true); return false; }
      if (i.status === 0) { say("Can't reach Max.", true); return false; }
      say(i.text || 'Something went wrong.', true);
      return false;
    }

    async function frame() {
      if (!session || document.hidden) { wantFrame = true; return; }
      if (busy) { wantFrame = true; return; }
      busy = true; wantFrame = false;
      try {
        const res = await api('/api/remote/frame?w=' + imgW, { raw: true, headers: hdr() });
        const blob = await res.blob();
        if (session) { setImg(blob); if (msg.textContent === SECURE) say(''); }
      } catch (e) { fail(e); }
      busy = false;
    }
    const soon = () => { clearTimeout(afterTimer); afterTimer = setTimeout(frame, AFTER_MS); };

    async function post(path, json) {
      lastAct = Date.now();
      try { return await api(path, { method: 'POST', json, headers: hdr() }); } catch (e) { fail(e); return null; }
    }
    async function input(events) {
      if (!session || !events.length) return;
      for (let i = 0; i < events.length; i += 64) await post('/api/remote/input', { events: events.slice(i, i + 64) });
      soon();
    }

    // ---- gestures on the image ----
    const pt = (e) => ({ t: e.timeStamp, x: e.clientX, y: e.clientY });
    const here = (e) => normalize(img.getBoundingClientRect(), e.clientX, e.clientY);

    function clickAt(p, b, n) {
      input([{ t: 'click', x: p.x, y: p.y, b, n }]);
    }
    function onDown(e) {
      if (!session) return;
      pointers.set(e.pointerId, pt(e));
      try { img.setPointerCapture(e.pointerId); } catch (x) { /* not capturable */ }
      if (pointers.size === 2) {
        const [a, b] = Array.from(pointers.values());
        two = { y: (a.y + b.y) / 2, acc: 0, p: normalize(img.getBoundingClientRect(), (a.x + b.x) / 2, (a.y + b.y) / 2) };
        one = null;
      } else if (pointers.size === 1) {
        one = { s: [pt(e)], dragging: false };
      }
    }
    function onMove(e) {
      if (!pointers.has(e.pointerId)) return;
      pointers.set(e.pointerId, pt(e));
      if (two && pointers.size === 2) {
        const [a, b] = Array.from(pointers.values());
        const y = (a.y + b.y) / 2;
        two.acc += two.y - y; two.y = y;           // fingers up = content down = positive notches
        const n = Math.trunc(two.acc / NOTCH_PX);
        if (n) { two.acc -= n * NOTCH_PX; input([{ t: 'scroll', x: two.p.x, y: two.p.y, dy: Math.max(-15, Math.min(15, n)) }]); }
        return;
      }
      if (!one) return;
      one.s.push(pt(e));
      const a = one.s[0];
      const far = Math.hypot(e.clientX - a.x, e.clientY - a.y);
      if (mode === 'drag') {
        if (!one.dragging && far >= TAP_PX) {
          one.dragging = true; heldBtn.on = true;
          const p = normalize(img.getBoundingClientRect(), a.x, a.y);
          input([{ t: 'down', x: p.x, y: p.y, b: 'left' }]);
        }
        if (one.dragging && e.timeStamp - lastMove >= DRAG_MS) {
          lastMove = e.timeStamp;
          const p = here(e);
          input([{ t: 'move', x: p.x, y: p.y }]);
        }
      } else if (mode === 'scroll' && far >= TAP_PX) {
        one.scroll = (one.scroll || 0) + (one.last === undefined ? a.y - e.clientY : one.last - e.clientY);
        one.last = e.clientY;
        const n = Math.trunc(one.scroll / NOTCH_PX);
        if (n) { one.scroll -= n * NOTCH_PX; const p = here(e); input([{ t: 'scroll', x: p.x, y: p.y, dy: Math.max(-15, Math.min(15, n)) }]); }
      }
    }
    function onUp(e) {
      const had = pointers.delete(e.pointerId);
      if (!had) return;
      if (two) { if (pointers.size < 2) two = null; one = null; return; }
      const g = one; one = null;
      if (!g) return;
      g.s.push(pt(e));
      const kind = classify(g.s, { drag: mode === 'drag' });
      const p = here(e);
      if (g.dragging) {
        heldBtn.on = false;
        input([{ t: 'up', x: p.x, y: p.y, b: 'left' }]);
        return;
      }
      if (kind === 'long') { clickAt(normalize(img.getBoundingClientRect(), g.s[0].x, g.s[0].y), 'right', 1); return; }
      if (kind !== 'tap') return;
      const cur = g.s[0];
      if (isDouble(prevTap, cur)) {
        clearTimeout(tapTimer); prevTap = null;
        clickAt(normalize(img.getBoundingClientRect(), cur.x, cur.y), 'left', 2);
        return;
      }
      prevTap = cur;
      const np = normalize(img.getBoundingClientRect(), cur.x, cur.y);
      clearTimeout(tapTimer);
      tapTimer = setTimeout(() => { prevTap = null; clickAt(np, 'left', 1); }, DOUBLE_MS);
    }
    function onCancel(e) {
      pointers.delete(e.pointerId);
      one = null;
      if (pointers.size < 2) two = null;
      if (heldBtn.on) { heldBtn.on = false; input([{ t: 'up', x: 0, y: 0, b: 'left' }]); }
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
    function setMode(m) {
      mode = mode === m ? 'pan' : m;
      img.style.touchAction = mode === 'pan' ? '' : 'none';
      ui.drag.setAttribute('aria-pressed', String(mode === 'drag'));
      ui.scroll.setAttribute('aria-pressed', String(mode === 'scroll'));
    }
    function setZoom(z) {
      zoom = z;
      img.style.width = z * 100 + '%';
      for (const [k, b] of ui.zoom) b.setAttribute('aria-pressed', String(k === z));
    }
    function setLive(v) {
      live = v;
      ui.live.textContent = v ? 'Live ' + v + ' fps' : 'Live off';
      ui.live.setAttribute('aria-pressed', String(!!v));
    }
    async function sendText() {
      const s = typeIn.value;
      if (!s || !session) return;
      typeIn.value = '';                          // cleared at once; never stored
      await input(textEvents(enterAfter ? s + '\n' : s));
    }
    async function key(combo) {
      const k = keyString(mods, combo);
      mods.length = 0;
      for (const b of ui.mods) b.setAttribute('aria-pressed', 'false');
      if (!k) { say('Too many keys in one combination.', true); return; }
      await input([{ t: 'key', keys: k }]);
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
      ui.zoom = new Map();
      for (const z of [1, 2, 3]) { const b = mk('button', z + 'x', 'remote-btn', () => setZoom(z)); ui.zoom.set(z, b); tools.appendChild(b); }
      ui.drag = mk('button', 'Drag', 'remote-btn', () => setMode('drag'));
      ui.scroll = mk('button', 'Scroll', 'remote-btn', () => setMode('scroll'));
      ui.live = mk('button', 'Live off', 'remote-btn', () => setLive(live === 0 ? 1 : live === 1 ? 2 : 0));
      const refresh = mk('button', 'Refresh', 'remote-btn', () => frame());
      tools.append(ui.drag, ui.scroll, ui.live, refresh);
      ui.mods = MODS.map((m) => {
        const b = mk('button', m[0].toUpperCase() + m.slice(1), 'remote-btn', () => {
          const i = mods.indexOf(m);
          if (i >= 0) mods.splice(i, 1); else mods.push(m);
          b.setAttribute('aria-pressed', String(mods.indexOf(m) >= 0));
        });
        b.setAttribute('aria-pressed', 'false');
        return b;
      });
      keysBox.append(...ui.mods);
      for (const [label, combo] of KEYS) keysBox.appendChild(mk('button', label, 'remote-btn', () => key(combo)));
      const lbl = mk('label', '', 'remote-check');
      const cb = document.createElement('input');
      cb.type = 'checkbox';
      cb.addEventListener('change', () => { enterAfter = cb.checked; });
      lbl.append(cb, document.createTextNode(' Enter after'));
      tools.appendChild(lbl);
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
      ui.idle = mk('span', '', 'remote-idle');
      tools.appendChild(ui.idle);
      const note = mk('p', "Admin windows and the Windows lock screen can't be controlled from the phone.", 'remote-note');
      clipBox.appendChild(note);

      for (const [n, f] of [['pointerdown', onDown], ['pointermove', onMove], ['pointerup', onUp], ['pointercancel', onCancel]]) img.addEventListener(n, f);
      img.draggable = false;
      img.addEventListener('contextmenu', (e) => e.preventDefault());
      sendBtn.addEventListener('click', sendText);
      typeIn.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); sendText(); } });
      go.addEventListener('click', start);
      pinIn.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); start(); } });
      endBtn.addEventListener('click', end);
      document.addEventListener('visibilitychange', () => { if (!document.hidden && session) frame(); });
      window.addEventListener('pagehide', () => {
        if (session) { try { api('/api/remote/end', { method: 'POST', json: {}, headers: hdr(), keepalive: true }); } catch (e) { /* idle expiry ends it */ } }
      });
      typeIn.setAttribute('autocapitalize', 'off'); typeIn.setAttribute('autocorrect', 'off');
      typeIn.setAttribute('autocomplete', 'off'); typeIn.spellcheck = false;
      pinIn.setAttribute('inputmode', 'numeric'); pinIn.setAttribute('autocomplete', 'off'); pinIn.type = 'password';
      setInterval(() => {
        if (!session) return;
        const left = Math.max(0, Math.round(idleS - (Date.now() - lastAct) / 1000));
        ui.idle.textContent = 'Idle limit ' + Math.floor(left / 60) + ':' + String(left % 60).padStart(2, '0');
        if (left <= 0) toPin('The remote session timed out.', false);
        else if (live && !busy && !document.hidden && ++tick % (live === 2 ? 1 : 2) === 0) frame();
      }, 500);
    }

    async function start() {
      const pin = pinIn.value;
      pinIn.value = '';
      if (!/^\d{6,12}$/.test(pin)) { say('Enter the 6 to 12 digit control PIN set on the PC.', true); return; }
      say('Starting...');
      try {
        const r = await api('/api/remote/start', { method: 'POST', json: { pin } });
        if (!r || !SESSION_RE.test(r.session || '')) { say('Unexpected reply from Max.', true); return; }
        session = r.session; idleS = r.idle_s > 0 ? r.idle_s : 300; lastAct = Date.now();
        pinRow.hidden = true;
        stage.hidden = tools.hidden = keysBox.hidden = clipBox.hidden = typeIn.hidden = sendBtn.hidden = false;
        say('');
        frame();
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

    async function end() {
      const s = session;
      if (s) { try { await api('/api/remote/end', { method: 'POST', json: {}, headers: { 'X-Max-Session': s } }); } catch (e) { /* PC ends it on idle */ } }
      session = '';
      clearClip(); typeIn.value = ''; pinIn.value = '';
      dropImg();
      sheet.hidden = true;
      toPin('', false);
    }

    build();
    show = () => {
      clearClip();
      toPin('', false);
      sheet.hidden = false;
      mode = 'x'; setMode('pan'); setZoom(1); setLive(0);
      pinIn.focus();
    };
    show();
  }

  window.MaxRemote = { open, pure };
})();
