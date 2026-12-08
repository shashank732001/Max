// Node check for the Remote screen pure helpers (web/phone/remote.js). Run: node tests/phone/remote.test.js
'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const root = path.join(__dirname, '..', '..');
const src = fs.readFileSync(path.join(root, 'web', 'phone', 'remote.js'), 'utf8');
const sandbox = {};
sandbox.window = sandbox;
vm.runInNewContext(src, sandbox, { filename: 'remote.js' });
const P = sandbox.MaxRemote.pure;

// Layout: the picture fits the stage; zoom keeps the picture covering the stage; coordinates stay inside [0,1].
assert.deepEqual(P.fitSize(390, 600, 1600, 900), { w: 390, h: 219.375 });
assert.ok(Math.abs(P.fitSize(800, 300, 1600, 900).w - 533.3333) < 1e-3);
assert.deepEqual(P.fitSize(0, 0, 1, 1), { w: 0, h: 0 });
const v1 = { s: 1, x: 0, y: 190 };
assert.deepEqual(P.clampView(v1, 390, 600, 390, 219.375), { s: 1, x: 0, y: (600 - 219.375) / 2 }); // centred
const z = P.zoomAt({ s: 1, x: 0, y: 190.3125 }, 2, 195, 300, 390, 600, 390, 219.375);
assert.strictEqual(z.s, 2);
assert.ok(z.x <= 0 && z.x >= 390 - 780);
assert.strictEqual(P.zoomAt({ s: 5.9, x: 0, y: 0 }, 9, 0, 0, 390, 600, 390, 219).s, 8);
assert.deepEqual(P.toNorm({ s: 1, x: 0, y: 190 }, 390, 220, 195, 300), { x: 0.5, y: 110 / 220 });
assert.deepEqual(P.toNorm({ s: 2, x: -100, y: 0 }, 400, 200, 9999, -9999), { x: 1, y: 0 });
assert.deepEqual(P.toNorm({ s: 1, x: 0, y: 0 }, 0, 0, 5, 5), { x: 0, y: 0 });
const mc = P.moveCursor({ x: 0.5, y: 0.5 }, 100, -9999, { s: 1, x: 0, y: 0 }, 400, 200);
assert.strictEqual(mc.y, 0);
assert.ok(mc.x > 0.5 && mc.x < 1);
assert.ok(P.moveCursor({ x: 0.5, y: 0.5 }, 100, 0, { s: 2, x: 0, y: 0 }, 400, 200).x < mc.x); // zoomed in = finer

// Gestures.
const s = (t, x, y) => ({ t, x, y });
assert.strictEqual(P.classify([s(0, 5, 5), s(80, 7, 6)]), 'tap');
assert.strictEqual(P.classify([s(0, 5, 5), s(600, 5, 5)]), 'long');
assert.strictEqual(P.classify([s(0, 5, 5), s(100, 50, 5)]), 'move');
assert.strictEqual(P.classify([s(0, 5, 5), s(100, 50, 5)], { drag: true }), 'drag');
assert.strictEqual(P.twoKind(50, 90, { x: 0, y: 0 }, { x: 1, y: 1 }), 'pinch');
assert.strictEqual(P.twoKind(50, 52, { x: 0, y: 0 }, { x: 0, y: 30 }), 'scroll');
assert.strictEqual(P.twoKind(50, 52, { x: 0, y: 0 }, { x: 2, y: 2 }), null);

// ---- Pointer accuracy: a tap must land on the PC pixel under the finger, at any zoom, pan, orientation and desktop shape. ----
// Mirror of src/desktop/remote.cpp norm_to_abs + what SendInput ABSOLUTE|VIRTUALDESK does with it (floor(abs * size / 65536)).
const serverPixel = (n, size) => {
  const px = Math.min(size - 1, Math.max(0, Math.floor(n * size)));
  const a = Math.min(65535, Math.floor(((2 * px + 1) * 65536 + size) / (2 * size)));
  return Math.floor((a * size) / 65536);
};
const rects = [
  { x: 0, y: 0, w: 1920, h: 1080 },
  { x: -1920, y: 0, w: 4480, h: 1440 },   // a second monitor on the left: negative origin
  { x: 0, y: 0, w: 2720, h: 1200 },       // this PC: 1920x1200 at 150% + 800x600
  { x: 0, y: -1080, w: 1920, h: 2160 },   // a monitor above
];
const stages = [{ w: 390, h: 640 }, { w: 640, h: 390 }, { w: 844, h: 320 }, { w: 320, h: 844 }]; // portrait, landscape, notch-sized
const border = { left: 0, top: 0 };
let worst = 0, checked = 0;
for (const rect of rects) {
  for (const st of stages) {
    const f = P.fitSize(st.w, st.h, rect.w, rect.h);
    for (const s of [1, 1.7, 3, 8]) {
      for (const pan of [[0, 0], [-37.3, -11.9], [-1e6, -1e6]]) {
        const v = P.clampView({ s, x: pan[0], y: pan[1] }, st.w, st.h, f.w, f.h);
        for (let i = 0; i <= 12; i++) for (let j = 0; j <= 12; j++) {
          // a finger somewhere on the stage; the page was scrolled/offset by (13, 29) css px and the stage sits 1 px inside a border
          const cx = 13 + 1 + (st.w * i) / 12 * 0.999, cy = 29 + 1 + (st.h * j) / 12 * 0.999;
          const sp = P.stagePoint({ left: 13, top: 29 }, 1, 1, cx, cy);
          const n = P.toNorm(v, f.w, f.h, sp.x, sp.y);
          // what is under the finger, worked out from the drawing alone (picture px = (stage - view) / s over the fitted size)
          const ux = (sp.x - v.x) / v.s / f.w, uy = (sp.y - v.y) / v.s / f.h;
          if (ux < 0 || ux >= 1 || uy < 0 || uy >= 1) continue;           // letterbox: clamped to the edge, checked below
          const ex = Math.floor(ux * rect.w), ey = Math.floor(uy * rect.h);
          const got = P.pcPoint(n, rect);
          const dx = Math.abs(serverPixel(n.x, rect.w) - ex), dy = Math.abs(serverPixel(n.y, rect.h) - ey);
          worst = Math.max(worst, dx, dy); checked++;
          assert.ok(dx <= 1 && dy <= 1, 'tap off by ' + dx + ',' + dy + ' px');
          assert.ok(Math.abs(got.x - rect.x - ex) <= 1 && Math.abs(got.y - rect.y - ey) <= 1);
        }
        // outside the picture: the nearest edge pixel, never off the desktop
        const edge = P.toNorm(v, f.w, f.h, -1e9, 1e9);
        assert.deepEqual(edge, { x: 0, y: 1 });
      }
    }
  }
}
assert.ok(checked > 2000 && worst <= 1, 'checked ' + checked + ', worst ' + worst);
// Rotating: a new stage shape, the picture is fitted again and the centre and corners still map exactly.
{
  const rect = rects[2];
  for (const [w, h] of [[390, 640], [640, 390]]) {
    const f = P.fitSize(w, h, rect.w, rect.h), v = P.clampView({ s: 1, x: 0, y: 0 }, w, h, f.w, f.h);
    const c = P.toNorm(v, f.w, f.h, v.x + f.w / 2, v.y + f.h / 2);
    assert.ok(Math.abs(c.x - 0.5) < 1e-9 && Math.abs(c.y - 0.5) < 1e-9);
    assert.deepEqual(P.pcPoint(P.toNorm(v, f.w, f.h, v.x, v.y), rect), { x: 0, y: 0 });
    assert.deepEqual(P.pcPoint(P.toNorm(v, f.w, f.h, v.x + f.w, v.y + f.h), rect), { x: 2719, y: 1199 });
    assert.ok(f.w <= w + 1e-9 && f.h <= h + 1e-9 && (Math.abs(f.w - w) < 1e-6 || Math.abs(f.h - h) < 1e-6), 'the picture uses the whole width or height');
    const back = P.fromNorm(v, f.w, f.h, 0.25, 0.75);
    const n = P.toNorm(v, f.w, f.h, back.x, back.y);
    assert.ok(Math.abs(n.x - 0.25) < 1e-9 && Math.abs(n.y - 0.75) < 1e-9);
  }
}
assert.deepEqual(P.stagePoint({ left: 10, top: 20 }, 2, 3, 50, 60), { x: 38, y: 37 });
assert.deepEqual(P.parseRect('-1920,0,4480,1440'), { x: -1920, y: 0, w: 4480, h: 1440 });
assert.strictEqual(P.parseRect('1,2,0,4'), null);
assert.strictEqual(P.parseRect('<script>'), null);
assert.strictEqual(P.parseRect(null), null);

// ---- Gestures ----
assert.strictEqual(P.trackGain(0), 1);
assert.ok(P.trackGain(0.5) > 1 && P.trackGain(0.5) < P.trackGain(1.5));
assert.strictEqual(P.trackGain(50), 3.4);
let g0 = 0; for (let v = 0; v < 3; v += 0.05) { const g = P.trackGain(v); assert.ok(g >= g0); g0 = g; }   // never slows as you speed up
// 7 PC px per stage px at zoom 1: a 50 px swipe is 350 PC px = 3.5 notches; leftovers carry over (nothing lost, nothing doubled).
let acc = 0, sent = 0;
for (let i = 0; i < 50; i++) { acc += 1; const r = P.scrollStep(acc, 7); sent += r.notches; acc = r.rest; }
assert.ok(Math.abs(sent - 3.5) <= 0.125);
assert.ok(Math.abs((sent * 100) / 7 + acc - 50) < 1e-9, "nothing lost");
assert.deepEqual(P.scrollStep(1, 7), { notches: 0, rest: 1 });                  // too little for 1/8 notch: kept
assert.strictEqual(P.scrollStep(1e6, 7).notches, 15);                           // capped to what the server accepts
assert.strictEqual(P.scrollStep(-1e6, 7).notches, -15);
assert.ok(P.scrollStep(-30, 7).notches < 0);
const m1 = P.momentumStep(1, 16), m2 = P.momentumStep(m1.v, 16);
assert.ok(m1.v < 1 && m2.v < m1.v && m1.dist > 0 && m1.dist < 16);
let mv = 2, total = 0; for (let i = 0; i < 400 && mv > 0.04; i++) { const r = P.momentumStep(mv, 40); mv = r.v; total += r.dist; }
assert.ok(mv <= 0.04 && total > 50 && total < 2000, 'momentum dies out: ' + total);
assert.strictEqual(P.twoKind(50, 52, { x: 0, y: 0 }, { x: 0, y: 12 }), null);
assert.strictEqual(P.twoKind(50, 50, { x: 0, y: 0 }, { x: 0, y: -40 }), 'scroll');
assert.strictEqual(P.twoKind(50, 100, { x: 0, y: 0 }, { x: 5, y: 5 }), 'pinch');
assert.ok(P.isDoubleTap({ t: 0, x: 10, y: 10 }, { t: 300, x: 30, y: 12 }));
assert.ok(!P.isDoubleTap({ t: 0, x: 10, y: 10 }, { t: 400, x: 10, y: 10 }));   // too slow
assert.ok(!P.isDoubleTap({ t: 0, x: 10, y: 10 }, { t: 100, x: 90, y: 10 }));   // too far
assert.ok(!P.isDoubleTap(null, { t: 100, x: 90, y: 10 }));

// ---- Picture size and speed ----
assert.strictEqual(P.frameEdge(390, 219, 3, 1, 1), 1280);     // an iPhone in portrait asks for what it can show, not the full desktop
assert.strictEqual(P.frameEdge(844, 380, 3, 1, 1), 2560);     // landscape: wide, at the server's limit
assert.strictEqual(P.frameEdge(100, 50, 1, 1, 1), 640);       // never tiny
assert.ok(P.frameEdge(390, 219, 3, 4, 1) > P.frameEdge(390, 219, 3, 1, 1) && P.frameEdge(390, 219, 3, 9, 1) <= 2560);
assert.ok(P.frameEdge(390, 219, 3, 1, 0.5) < P.frameEdge(390, 219, 3, 1, 1));
assert.strictEqual(P.adaptScale(1, 5), 0.85);
assert.strictEqual(P.adaptScale(0.55, 2), 0.5);
assert.strictEqual(P.adaptScale(0.8, 10), 0.8);
assert.strictEqual(P.adaptScale(0.95, 12), 1);

// Key bar: every key name is one resolve_key accepts (names read from src/desktop/logic.cpp).
const cpp = fs.readFileSync(path.join(root, 'src', 'desktop', 'logic.cpp'), 'utf8');
const block = cpp.slice(cpp.indexOf('const std::map<std::string, int>& mods()'), cpp.indexOf('const std::map<char, int>& punct()'));
const known = new Set([...block.matchAll(/\{"([a-z]+)",/g)].map((m) => m[1]));
const ok = (n) => known.has(n) || /^[a-z0-9]$/.test(n) || /^f([1-9]|1\d|2[0-4])$/.test(n);
for (const [label, combo] of P.KEYS) {
  const parts = combo.split('+');
  assert.ok(parts.length <= 4, label);
  for (const n of parts) assert.ok(ok(n), label + ': ' + n);
}
assert.strictEqual(P.keyString(['ctrl'], 'c'), 'ctrl+c');
assert.strictEqual(P.OSK, 'win+ctrl+o');
assert.deepEqual(P.typedEvents('c', ['ctrl']), [{ t: 'key', keys: 'ctrl+c' }]);
assert.deepEqual(P.typedEvents('hello', ['ctrl']), [{ t: 'text', s: 'hello' }]);
assert.deepEqual(P.typedEvents('', []), []);
assert.strictEqual(P.keyString(['ctrl', 'shift'], 'ctrl+shift+esc'), 'ctrl+shift+esc');
assert.strictEqual(P.keyString(['alt', 'win'], 'ctrl+shift+esc'), null); // 5 keys
assert.strictEqual(P.keyString([], 'enter'), 'enter');

// Text goes out in chunks of at most 500 code points and nothing is lost.
const ev = P.textEvents('a'.repeat(1001));
assert.deepEqual(ev.map((e) => e.s.length), [500, 500, 1]);
assert.strictEqual(P.textEvents('\u{1F600}'.repeat(501)).length, 2);

// Plain words: no jargon on screen.
assert.ok(!/idle limit/i.test(src), 'jargon');

// Source rules: no inline code, no innerHTML, no storage of text or session.
assert.ok(!/innerHTML|outerHTML|insertAdjacentHTML|eval\(|new Function|style\s*=\s*['"]|\.on[a-z]+\s*=|localStorage|sessionStorage|console\.[a-z]/.test(src.replace(/\/\*[\s\S]*?\*\//g, '')), 'forbidden construct');

// Behaviour: the text field is cleared at once on send (fake DOM).
function el(tag) {
  const e = { tag, children: [], value: '', hidden: false, style: {}, attrs: {}, listeners: {}, classList: { toggle() {} }, closest() { return null; },
    appendChild(c) { this.children.push(c); return c; }, append(...c) { this.children.push(...c); },
    setAttribute(k, v) { this.attrs[k] = v; }, removeAttribute() {}, addEventListener(n, f) { this.listeners[n] = f; },
    focus() {}, getBoundingClientRect() { return { left: 0, top: 0, width: 100, height: 100 }; }, set textContent(v) { this._t = v; if (v === '') this.children = []; }, get textContent() { return this._t || ''; } };
  return e;
}
const ids = {};
for (const id of ['remote-sheet', 'remote-pin-row', 'remote-pin', 'remote-go', 'remote-msg', 'remote-stage', 'remote-img', 'remote-cursor', 'remote-kb', 'remote-panel', 'remote-help', 'remote-tools', 'remote-type', 'remote-send', 'remote-keys', 'remote-clip', 'remote-end', 'remote-handle', 'remote-fps']) ids[id] = el('x');
// Reliability helpers: exponential backoff with a cap, stale frames, stall watchdog.
assert.strictEqual(P.backoffMs(0), 0);
assert.strictEqual(P.backoffMs(1), 300);
assert.strictEqual(P.backoffMs(2), 600);
assert.strictEqual(P.backoffMs(3), 1200);
assert.strictEqual(P.backoffMs(5), 4000);
assert.strictEqual(P.backoffMs(500), 4000);
assert.strictEqual(P.backoffMs(NaN), 0);
assert.ok(P.backoffMs(4) > P.backoffMs(3));
assert.strictEqual(P.isStale(4, 5), true);
assert.strictEqual(P.isStale(5, 5), false);
assert.strictEqual(P.isStale(6, 5), false);
assert.strictEqual(P.stalled(10000, 1000, false), true);
assert.strictEqual(P.stalled(3000, 1000, false), false);
assert.strictEqual(P.stalled(99999, 1000, true), false, 'hidden page is never stalled');

// Rotation: portrait phone -> landscape stage, picture 1920x1080 (primary monitor).
{
  const port = { sw: 390, sh: 700 }, land = { sw: 700, sh: 390 };
  const fp = P.fitSize(port.sw, port.sh, 1920, 1080), fl = P.fitSize(land.sw, land.sh, 1920, 1080);
  const op = { sw: port.sw, sh: port.sh, bw: fp.w, bh: fp.h }, nl = { sw: land.sw, sh: land.sh, bw: fl.w, bh: fl.h };
  // unzoomed: centred in both
  let v = P.refitView(P.clampView({ s: 1, x: 0, y: 0 }, op.sw, op.sh, op.bw, op.bh), op, nl);
  assert.deepEqual(v, P.clampView({ s: 1, x: 0, y: 0 }, nl.sw, nl.sh, nl.bw, nl.bh));
  // zoomed: the picture point under the stage centre stays under it, and the view stays clamped
  const z2 = P.zoomAt({ s: 1, x: (op.sw - op.bw) / 2, y: (op.sh - op.bh) / 2 }, 3, 300, 100, op.sw, op.sh, op.bw, op.bh);
  const before = P.toNorm(z2, op.bw, op.bh, op.sw / 2, op.sh / 2);
  v = P.refitView(z2, op, nl);
  const after = P.toNorm(v, nl.bw, nl.bh, nl.sw / 2, nl.sh / 2);
  assert.ok(Math.abs(before.x - after.x) < 1e-9 && Math.abs(before.y - after.y) < 1e-9);
  assert.ok(v.x <= 0 && v.x >= nl.sw - nl.bw * v.s - 1e-9 && v.y <= 0 && v.y >= nl.sh - nl.bh * v.s - 1e-9);
  assert.deepEqual(P.clampView(v, nl.sw, nl.sh, nl.bw, nl.bh), v);
  // a touch at the stage centre maps to the same picture point before and after rotating back
  const back = P.refitView(v, nl, op);
  const again = P.toNorm(back, op.bw, op.bh, op.sw / 2, op.sh / 2);
  assert.ok(Math.abs(before.x - again.x) < 1e-9 && Math.abs(before.y - again.y) < 1e-9);
  // unknown old size (first layout) = fresh fit
  assert.deepEqual(P.refitView({ s: 1, x: 5, y: 5 }, { sw: 0, sh: 0, bw: 0, bh: 0 }, nl), P.clampView({ s: 1, x: 0, y: 0 }, nl.sw, nl.sh, nl.bw, nl.bh));
}
// Primary monitor rect: [0,1] -> the PC pixel inside the primary (origin 0,0 whatever is left of it), exactly like the server.
assert.deepEqual(P.pcPoint({ x: 0, y: 0 }, { x: 0, y: 0, w: 1920, h: 1080 }), { x: 0, y: 0 });
assert.deepEqual(P.pcPoint({ x: 1, y: 1 }, { x: 0, y: 0, w: 1920, h: 1080 }), { x: 1919, y: 1079 });
assert.deepEqual(P.pcPoint({ x: 0.5, y: 0.5 }, { x: 0, y: 0, w: 1920, h: 1080 }), { x: 960, y: 540 });

const sb2 = { URL: { createObjectURL: () => 'blob:x', revokeObjectURL() {} }, setInterval() { return 1; }, setTimeout() { return 1; }, clearTimeout() {},
  requestAnimationFrame: (f) => f(), navigator: {}, Array, Math, Date, String, Map, RegExp, Promise,
  document: { getElementById: (i) => ids[i], createElement: el, createTextNode: (t) => ({ t }), addEventListener() {}, hidden: false } };
sb2.window = sb2; sb2.addEventListener = () => {};
vm.runInNewContext(src, sb2, { filename: 'remote.js' });
const posts = [];
const api = async (p, o) => {
  if (p === '/api/remote/start') return { session: 'a'.repeat(64), idle_s: 300, max_s: 3600 };
  if (p.startsWith('/api/remote/frame')) return { status: 200, headers: { get: () => null }, blob: async () => ({}) };
  posts.push({ p, body: o && o.json });
  return { ok: true };
};
(async () => {
  sb2.MaxRemote.open(api, () => {});
  ids['remote-pin'].value = '123456';
  await ids['remote-go'].listeners.click();
  await new Promise((r) => setImmediate(r));
  ids['remote-type'].value = 'SECRET123';
  const p = ids['remote-send'].listeners.click();
  assert.strictEqual(ids['remote-type'].value, '', 'cleared before the request finishes');
  await p;
  assert.deepEqual(posts[0].body.events, [{ t: 'text', s: 'SECRET123' }]);
  assert.strictEqual(ids['remote-pin'].value, '');
  console.log('remote tests passed');
})().catch((e) => { console.error(e); process.exit(1); });
