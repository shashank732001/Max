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
assert.strictEqual(P.zoomAt({ s: 5.9, x: 0, y: 0 }, 9, 0, 0, 390, 600, 390, 219).s, 6);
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
  const e = { tag, children: [], value: '', hidden: false, style: {}, attrs: {}, listeners: {}, classList: { toggle() {} },
    appendChild(c) { this.children.push(c); return c; }, append(...c) { this.children.push(...c); },
    setAttribute(k, v) { this.attrs[k] = v; }, removeAttribute() {}, addEventListener(n, f) { this.listeners[n] = f; },
    focus() {}, getBoundingClientRect() { return { left: 0, top: 0, width: 100, height: 100 }; }, set textContent(v) { this._t = v; if (v === '') this.children = []; }, get textContent() { return this._t || ''; } };
  return e;
}
const ids = {};
for (const id of ['remote-sheet', 'remote-pin-row', 'remote-pin', 'remote-go', 'remote-msg', 'remote-stage', 'remote-img', 'remote-cursor', 'remote-kb', 'remote-panel', 'remote-help', 'remote-tools', 'remote-type', 'remote-send', 'remote-keys', 'remote-clip', 'remote-end']) ids[id] = el('x');
const sb2 = { URL: { createObjectURL: () => 'blob:x', revokeObjectURL() {} }, setInterval() { return 1; }, setTimeout() { return 1; }, clearTimeout() {},
  navigator: {}, Array, Math, Date, String, Map, RegExp, Promise,
  document: { getElementById: (i) => ids[i], createElement: el, createTextNode: (t) => ({ t }), addEventListener() {}, hidden: false } };
sb2.window = sb2; sb2.addEventListener = () => {};
vm.runInNewContext(src, sb2, { filename: 'remote.js' });
const posts = [];
const api = async (p, o) => {
  if (p === '/api/remote/start') return { session: 'a'.repeat(64), idle_s: 300, max_s: 3600 };
  if (p.startsWith('/api/remote/frame')) return { blob: async () => ({}) };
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
