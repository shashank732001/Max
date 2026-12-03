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

  const api = { mixToMono, toPcm16 };
  root.MaxAudio = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})(typeof self !== 'undefined' ? self : this);
