// Node check for MaxHistory (web/phone/audio-utils.js). Run: node tests/phone/history.test.js
// Loads the browser file in a sandbox, so no DOM or dependencies are needed.
'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const src = fs.readFileSync(path.join(__dirname, '..', '..', 'web', 'phone', 'audio-utils.js'), 'utf8');
const sandbox = {};
sandbox.self = sandbox;
vm.runInNewContext(src, sandbox, { filename: 'audio-utils.js' });
const H = sandbox.MaxHistory;

// Trim to 50: the newest 50 are kept, in order.
let list = [];
for (let i = 0; i < 60; i++) list = H.add(list, 'me', 'msg ' + i, i);
assert.strictEqual(list.length, 50);
assert.strictEqual(list[0].t, 'msg 10');
assert.strictEqual(list[49].t, 'msg 59');

// Bad or foreign JSON gives an empty list, never an error.
assert.deepEqual(H.parse('not json'), []);
assert.deepEqual(H.parse(''), []);
assert.deepEqual(H.parse(null), []);
assert.deepEqual(H.parse('{"k":"me"}'), []);
assert.deepEqual(H.parse('[1, "x", null]'), []);

// Pending bubbles, confirm questions and upload cards are never kept.
for (const k of ['max pending', 'confirm', 'upload']) {
  assert.deepEqual(H.add([], k, 'nope', 1), []);
}
const filtered = H.parse(JSON.stringify([
  { k: 'me', t: 'hi', ts: 1 },
  { k: 'max pending', t: 'Working on it', ts: 2 },
  { k: 'max', t: 'hello', ts: 3 },
  { k: 'sys', t: 'Approved', ts: 4 },
  { k: 'confirm', t: 'Delete?', ts: 5 },
]));
assert.deepEqual(filtered.map((e) => e.k), ['me', 'max', 'sys']);

// Each text is cut to 2000 characters, both when added and when parsed.
const long = 'x'.repeat(2500);
assert.strictEqual(H.add([], 'max', long, 1)[0].t.length, 2000);
assert.strictEqual(H.parse(JSON.stringify([{ k: 'max', t: long, ts: 1 }]))[0].t.length, 2000);
assert.strictEqual(H.clip(null), '');

// A saved list survives a round trip unchanged.
const saved = H.add(H.add([], 'me', 'turn the lights on', 10), 'max', 'Done.', 11);
assert.deepEqual(H.parse(JSON.stringify(saved)), saved);

console.log('history tests passed');
