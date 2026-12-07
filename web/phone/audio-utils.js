/* Pure audio helpers for the phone page (no DOM). Loaded before app.js; also require()-able under Node for tests. */
(function (root) {
  'use strict';

  // Average all channels (arrays of Float32Array) into one.
  function mixToMono(channels) {
    if (channels.length === 1) return channels[0];
    const n = channels[0].length;
    const out = new Float32Array(n);
    for (let c = 0; c < channels.length; c++) {
      const ch = channels[c];
      for (let i = 0; i < n; i++) out[i] += ch[i];
    }
    for (let i = 0; i < n; i++) out[i] /= channels.length;
    return out;
  }

  // Box-average downsample (simple low-pass) to `outRate`, then PCM16 little-endian. Returns an ArrayBuffer.
  function toPcm16(src, rate, outRate) {
    outRate = outRate || 16000;
    const n = src.length;
    const ratio = rate / outRate;
    const outLen = Math.max(0, Math.floor(n / ratio));
    const dv = new DataView(new ArrayBuffer(outLen * 2));
    for (let i = 0; i < outLen; i++) {
      const a = Math.floor(i * ratio);
      const b = Math.min(n, Math.max(a + 1, Math.floor((i + 1) * ratio)));
      let s = 0;
      for (let j = a; j < b; j++) s += src[j];
      s /= (b - a);
      dv.setInt16(i * 2, Math.max(-32768, Math.min(32767, Math.round(s * 32767))), true);
    }
    return dv.buffer;
  }

  // Chat history kept on the phone (localStorage). Pure: callers pass the list in and save the result.
  const MaxHistory = {
    MAX: 50,
    TEXT_MAX: 2000,
    KINDS: ['me', 'max', 'sys'],   // finished bubbles only: never pending ones, confirm questions or upload cards
    clip(text) { return String(text == null ? '' : text).slice(0, MaxHistory.TEXT_MAX); },
    trim(list, n) { return list.length > n ? list.slice(list.length - n) : list; },
    add(list, kind, text, ts) {
      if (MaxHistory.KINDS.indexOf(kind) < 0) return list;
      return MaxHistory.trim(list.concat([{ k: kind, t: MaxHistory.clip(text), ts: ts }]), MaxHistory.MAX);
    },
    parse(json) {   // bad or foreign JSON gives an empty list, never an error
      let v;
      try { v = JSON.parse(json); } catch (e) { return []; }
      if (!Array.isArray(v)) return [];
      const ok = v.filter((e) => e && MaxHistory.KINDS.indexOf(e.k) >= 0 && typeof e.t === 'string');
      return MaxHistory.trim(ok.map((e) => ({ k: e.k, t: MaxHistory.clip(e.t), ts: typeof e.ts === 'number' ? e.ts : 0 })), MaxHistory.MAX);
    },
  };
  root.MaxHistory = MaxHistory;

  const api = { mixToMono, toPcm16 };
  root.MaxAudio = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})(typeof self !== 'undefined' ? self : this);
