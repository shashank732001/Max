// Node check for the voice input mode helpers in web/phone/app.js (between the MIC-MODE markers).
// Run: node tests/phone/micmode.test.js
// app.js runs against the DOM when loaded, so only the marked block is evaluated here.
'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const src = fs.readFileSync(path.join(__dirname, '..', '..', 'web', 'phone', 'app.js'), 'utf8');
const begin = src.indexOf('// MIC-MODE-BEGIN');
const end = src.indexOf('// MIC-MODE-END');
assert.ok(begin >= 0 && end > begin, 'MIC-MODE markers missing in app.js');
const sandbox = {};
vm.runInNewContext(src.slice(begin, end) + '\n;this.defaultMicMode = defaultMicMode; this.micModeFor = micModeFor;', sandbox);
const { defaultMicMode, micModeFor } = sandbox;

// Home Screen app: dictation by default. Safari tab: recorder by default.
assert.strictEqual(defaultMicMode({ standalone: true }), 'dictation');
assert.strictEqual(defaultMicMode({ standalone: false }), 'recorder');
assert.strictEqual(defaultMicMode({}), 'recorder');
assert.strictEqual(defaultMicMode(undefined), 'recorder');

// A stored choice wins over the default, in both directions.
assert.strictEqual(micModeFor('recorder', { standalone: true }), 'recorder');
assert.strictEqual(micModeFor('dictation', { standalone: false }), 'dictation');
assert.strictEqual(micModeFor(null, { standalone: true }), 'dictation');
assert.strictEqual(micModeFor(null, { standalone: false }), 'recorder');

// Anything else stored (old values, tampered storage) falls back to the default.
assert.strictEqual(micModeFor('bogus', { standalone: true }), 'dictation');
assert.strictEqual(micModeFor('', { standalone: false }), 'recorder');
assert.strictEqual(micModeFor('__proto__', { standalone: false }), 'recorder');

console.log('micmode tests passed');
