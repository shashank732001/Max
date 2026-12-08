/* Max phone page. Plain browser JS, no build step. Talks to /api/* only (docs/PHONE_PLAN.md). */
(function () {
  'use strict';

  const TOKEN_KEY = 'max.phone.token';
  const SPEAKER_KEY = 'max.phone.speaker';
  const MIC_KEY = 'max.micMode';        // 'dictation' | 'recorder', see micModeFor()
  const TIP_KEY = 'max.dictationTip';   // '1' once the one-time dictation tip has been shown
  const RATE = 16000;          // what the server expects: PCM16 LE mono
  const MAX_SECONDS = 30;
  const MIN_MS = 300;          // shorter recordings are not sent
  const RELEASE_RACE_MS = 1500; // released this long after pressing while getUserMedia was pending = permission prompt
  const TAP_MS = 350;          // shorter press = tap-to-toggle instead of hold-to-talk
  const TERMINAL = { done: 1, error: 1, cancelled: 1, unknown: 1 };
  const HISTORY_KEY = 'max.phone.history';
  const BUSY_RETRIES = 5;       // a 409 (Max busy) is retried this many times...
  const BUSY_WAIT_MS = 3000;    // ...this far apart. Confirm and cancel are never retried.

  const $ = (id) => document.getElementById(id);
  const el = {
    pair: $('pair'), pairForm: $('pair-form'), code: $('code'), device: $('device'),
    pairError: $('pair-error'), pairBtn: $('pair-btn'),
    main: $('main'), dot: $('dot'), heroOrb: $('hero-orb'), heroTitle: $('hero-title'), heroSub: $('hero-sub'), hero: $('hero'), statusText: $('status-text'), speaker: $('speaker'),
    chat: $('chat'), confirm: $('confirm'), confirmQ: $('confirm-q'),
    confirmYes: $('confirm-yes'), confirmNo: $('confirm-no'),
    notice: $('notice'), composer: $('composer'), text: $('text'), send: $('send'),
    stop: $('stop'), mic: $('mic'), ring: $('ring'), player: $('player'),
    sendPc: $('send-pc'), fileInput: $('file-input'), sheet: $('upload-sheet'), clear: $('clear'),
  };

  // localStorage can throw (private window, blocked site data): never let it break the page.
  const store = {
    get(k) { try { return localStorage.getItem(k); } catch (e) { return null; } },
    set(k, v) { try { localStorage.setItem(k, v); } catch (e) { /* not persisted */ } },
    del(k) { try { localStorage.removeItem(k); } catch (e) { /* ignore */ } },
  };

  let token = store.get(TOKEN_KEY) || '';
  let speakerPref = store.get(SPEAKER_KEY);   // '1' | '0' | null = follow the PC's voice setting
  let serverVoice = true;
  let turn = null;      // { id, version, bubble } while an instruction runs
  let mic = null;       // recording state, see micStart()
  let audioCtx = null;
  const toPcm16 = MaxAudio.toPcm16;
  let confirmId = '';
  let noticeTimer = 0;
  let answerUrl = '';
  let silentUrl = '';
  let pendingSpeech = null;   // an answer that could not be played yet (page hidden): { id, text, hasAudio }
  let hist = MaxHistory.parse(store.get(HISTORY_KEY) || '');   // saved chat bubbles, see remember()
  let connLabel = 'Checking';
  let speaking = false;       // the answer is being played (audio element or speech synthesis)
  let retryRun = null;        // { cancelled } while a busy (409) request is being retried

  // Voice input mode (docs/PHONE_PLAN.md, "Voice input on iPhone"). Dictation is iOS keyboard dictation: no web permission prompt.
  // MIC-MODE-BEGIN
  function defaultMicMode(opts) { return opts && opts.standalone ? 'dictation' : 'recorder'; }
  function micModeFor(stored, opts) {
    return stored === 'dictation' || stored === 'recorder' ? stored : defaultMicMode(opts);
  }
  // MIC-MODE-END
  const standalone = navigator.standalone === true ||
    (!!window.matchMedia && window.matchMedia('(display-mode: standalone)').matches);
  let micMode = micModeFor(store.get(MIC_KEY), { standalone });

  const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

  // code = the server's static error code (e.g. "pin", "busy"), data = the whole parsed error body.
  class ApiError extends Error {
    constructor(status, message, code, data) {
      super(message);
      this.status = status;
      this.code = code || '';
      this.data = data || null;
    }
  }

  async function api(path, opt = {}) {
    const headers = Object.assign({}, opt.headers);
    let body = opt.body;
    if (opt.json !== undefined) {
      headers['Content-Type'] = 'application/json';
      body = JSON.stringify(opt.json);
    }
    if (token && path !== '/api/pair') headers.Authorization = 'Bearer ' + token;
    let res;
    try {
      res = await fetch(path, { method: opt.method || 'GET', headers, body, cache: 'no-store', credentials: 'omit',
                                keepalive: !!opt.keepalive, signal: opt.signal });
    } catch (e) {
      throw new ApiError(0, 'Network error');
    }
    let data = null;
    if (!opt.raw || !res.ok) {  // raw errors carry JSON too (a remote frame's 401 "session" must not unpair)
      try { data = await res.json(); } catch (e) { /* no JSON body */ }
    }
    const code = (data && data.code) || '';
    // A 401 from a remote session route with code "session" means this session is gone, not that the pairing is.
    // The device token is only dropped for any other 401 (the token itself is refused).
    const sessionGone = path.indexOf('/api/remote/') === 0 && code === 'session';
    if (res.status === 401 && path !== '/api/pair' && !sessionGone) {
      forgetToken();
      throw new ApiError(401, 'Pairing expired');
    }
    if (opt.raw) {
      if (!res.ok) throw new ApiError(res.status, (data && data.error) || 'HTTP ' + res.status, code, data);
      return res;
    }
    if (!res.ok) throw new ApiError(res.status, (data && data.error) || 'HTTP ' + res.status, code, data);
    return data;
  }

  function explain(e) {
    if (e.status === 0) return "Can't reach Max. Check the Wi-Fi and try again. Your text is still here.";
    if (e.status === 409) return 'Max is busy with another phone request.';
    if (e.status === 503) return "Max isn't ready (locked or starting).";
    if (e.status === 429) return 'Too many requests. Wait a moment.';
    return e.message || 'Something went wrong.';
  }

  function notify(msg) {
    el.notice.textContent = msg;
    el.notice.hidden = false;
    clearTimeout(noticeTimer);
    noticeTimer = setTimeout(() => { el.notice.hidden = true; }, 7000);
  }

  // ---- Screens, pairing ----

  function showPair() {
    el.main.hidden = true;
    el.pair.hidden = false;
    el.code.value = '';
  }

  function showMain() {
    el.pair.hidden = true;
    el.main.hidden = false;
    if (!el.chat.childElementCount) hist.forEach((h) => paintBubble(h.k, h.t));
    refreshStatus();
  }

  function forgetToken() {
    token = '';
    store.del(TOKEN_KEY);
    hist = [];
    store.del(HISTORY_KEY);
    el.chat.replaceChildren();
    turn = null;
    hideConfirm();
    setBusy(false);
    showPair();
  }

  function pairError(msg) {
    el.pairError.textContent = msg;
    el.pairError.hidden = false;
  }

  el.pairForm.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    el.pairError.hidden = true;
    const code = el.code.value.trim();
    if (!/^\d{6}$/.test(code)) return pairError('Enter the 6-digit code from the PC.');
    el.pairBtn.disabled = true;
    try {
      const name = el.device.value.trim().slice(0, 40) || 'iPhone';
      const r = await api('/api/pair', { method: 'POST', json: { code, name } });
      token = r.token;
      store.set(TOKEN_KEY, token);
      showMain();
    } catch (e) {
      if (e.status === 0) pairError(explain(e));
      else if (e.status === 429) pairError('Too many tries. Wait a minute.');
      else if (e.status === 503) pairError(explain(e));
      else pairError("That code didn't work. Check the PC for a new one.");
    } finally {
      el.pairBtn.disabled = false;
    }
  });

  // ---- Status dot ----

  function setDot(kind, label) {
    connLabel = label;
    el.main.dataset.conn = kind;
    el.dot.setAttribute('aria-label', 'Status: ' + label);
    paintOrb();
  }

  // ---- The Max orb: one presence, five states (idle, listening, thinking, speaking, confirming) ----
  // CSS draws each state from #main[data-orb]; this only works out which one applies and builds the little DOM.

  function buildOrb(host) {
    if (!host) return;
    ['orb-ring', 'orb-ring r2', 'orb-comet', 'orb-dash', 'orb-core'].forEach((c) => {
      const s = document.createElement('span');
      s.className = c;
      host.appendChild(s);
    });
  }
  buildOrb(el.dot);
  buildOrb(el.heroOrb);

  const HERO_LINE = 'Tell Max what to do on your PC';
  const ORB_WORD = { listening: 'Listening', thinking: 'Thinking', speaking: 'Speaking', confirming: 'Needs OK' };

  function orbState() {
    if (confirmId && !el.confirm.hidden) return 'confirming';
    if (mic) return 'listening';
    if (speaking) return 'speaking';
    if (turn) return 'thinking';
    return 'idle';
  }

  function paintOrb() {
    const st = orbState();
    el.main.dataset.orb = st;
    el.statusText.textContent = st === 'idle' ? connLabel : ORB_WORD[st];
    el.main.classList.toggle('empty', !el.chat.childElementCount);
    el.heroTitle.textContent = st === 'idle' ? HERO_LINE : ORB_WORD[st];   // the state in display type while the orb is the whole screen
    el.heroSub.hidden = st !== 'idle';
  }
  new MutationObserver(paintOrb).observe(el.chat, { childList: true });
  el.main.dataset.conn = 'warn';
  paintOrb();

  async function refreshStatus() {
    if (!token) return;
    try {
      const s = await api('/api/status');
      serverVoice = !!s.voice;
      setDot(s.ready ? 'ok' : 'warn', s.ready ? 'Ready' : 'Not ready');
    } catch (e) {
      if (e.status !== 401) setDot('bad', e.status === 0 ? 'Offline' : 'Error');
    }
    paintSpeaker();
  }

  // ---- Chat ----

  function paintBubble(kind, text) {
    const d = document.createElement('div');
    d.className = 'bubble ' + kind;
    d.textContent = text;
    el.chat.appendChild(d);
    el.chat.scrollTop = el.chat.scrollHeight;
    return d;
  }

  // Saves a finished bubble for the next visit. MaxHistory ignores pending kinds.
  function remember(kind, text) {
    hist = MaxHistory.add(hist, kind, text, Date.now());
    store.set(HISTORY_KEY, JSON.stringify(hist));
  }

  function addBubble(kind, text) {
    remember(kind, text);
    return paintBubble(kind, text);
  }

  function setBusy(on) {
    el.stop.hidden = !on;
    el.mic.disabled = on;
    el.clear.disabled = on;
    document.querySelectorAll('.chip').forEach((c) => { c.disabled = on; });
    paintOrb();
  }

  // Runs a request that Max may refuse with 409 (busy). Shows "retrying" and tries again every few seconds.
  // Resolves to null when Stop cancelled the retries (the text or recording is kept by the caller).
  async function sendRetrying(send) {
    const run = { cancelled: false };
    retryRun = run;
    setBusy(true);
    try {
      for (let attempt = 0; ; attempt++) {
        try {
          return await send();
        } catch (e) {
          if (run.cancelled) return null;
          if (e.status !== 409 || attempt >= BUSY_RETRIES) throw e;
          notify('Max is busy - retrying...');
          await sleep(BUSY_WAIT_MS);
          if (run.cancelled) return null;
        }
      }
    } finally {
      retryRun = null;
      setBusy(false);
    }
  }

  // ---- Sending text or audio ----

  // Typed text and the quick chips share this path. A chip leaves whatever the user was typing alone.
  async function sendTyped(text, fromField) {
    unlockAudio();   // this is the user gesture iOS needs for later playback
    let r;
    try {
      r = await sendRetrying(() => api('/api/say', { method: 'POST', json: { text } }));
    } catch (e) {
      notify(explain(e));   // keep the typed text so nothing is lost
      return;
    }
    if (!r) return;
    if (fromField) el.text.value = '';
    startTurn(r.turn_id, text);
  }

  el.composer.addEventListener('submit', (ev) => {
    ev.preventDefault();
    const text = el.text.value.trim();
    if (!text || retryRun) return;
    sendTyped(text, true);
  });

  document.querySelectorAll('.chip').forEach((chip) => {
    chip.addEventListener('click', () => {
      if (!turn && !retryRun) sendTyped(chip.dataset.say, false);
    });
  });

  async function sendAudio(pcm) {
    let r;
    try {
      r = await sendRetrying(() => api('/api/listen', {
        method: 'POST',
        headers: { 'Content-Type': 'audio/L16; rate=16000' },
        body: pcm,
      }));
    } catch (e) {
      if (e.status === 422) addBubble('sys', "Didn't catch that");
      else notify(explain(e));
      return;
    }
    if (!r) return;
    startTurn(r.turn_id, r.heard || '(voice)');
  }

  el.clear.addEventListener('click', () => {
    if (turn || retryRun) return;
    hist = [];
    store.del(HISTORY_KEY);
    el.chat.replaceChildren();
  });

  el.stop.addEventListener('click', async () => {
    if (retryRun) {   // Stop while Max is busy cancels the retries, nothing is sent
      retryRun.cancelled = true;
      notify('Stopped trying.');
      return;
    }
    const t = turn;
    if (!t) return;
    el.stop.disabled = true;
    try {
      await api('/api/cancel', { method: 'POST', json: { turn_id: t.id } });
    } catch (e) {
      notify(explain(e));
    } finally {
      el.stop.disabled = false;
    }
  });

  // ---- Following a turn (long poll) ----

  function startTurn(id, heard) {
    stopPlayback();
    addBubble('me', heard);
    const bubble = addBubble('max pending', 'Working on it');
    const t = { id, version: 0, bubble };
    turn = t;
    setBusy(true);
    startKeepAlive();
    follow(t);
  }

  async function follow(t) {
    let fails = 0;
    while (turn === t) {
      let v;
      try {
        v = await api('/api/turn/' + encodeURIComponent(t.id) + '?since=' + t.version + '&wait=25000');
        fails = 0;
      } catch (e) {
        if (turn !== t || e.status === 401) return;
        if (e.status === 404 || ++fails >= 4) {
          const msg = e.status === 404
            ? 'Max lost track of that request.'
            : 'Lost the connection to Max. The answer may still be ready on the PC.';
          const err = { state: 'error', error: msg };
          render(t, err);
          return finish(t, err);
        }
        await sleep(1500 * fails);
        continue;
      }
      if (turn !== t) return;
      if (typeof v.version === 'number') t.version = v.version;
      render(t, v);
      if (TERMINAL[v.state]) return finish(t, v);
    }
  }

  function render(t, v) {
    const done = !!TERMINAL[v.state];
    let text = v.answer || '';
    if (v.state === 'error') text = v.error || 'Max hit an error.';
    else if (v.state === 'unknown') text = 'Max lost track of that request.';
    else if (!text) text = v.state === 'cancelled' ? 'Stopped.' : 'Working on it';
    t.bubble.textContent = text;
    t.bubble.classList.toggle('pending', !done);
    if (v.state === 'confirm') showConfirm(v.confirm_id, v.confirm_question);
    else hideConfirm();
    el.chat.scrollTop = el.chat.scrollHeight;
  }

  function finish(t, v) {
    if (turn !== t) return;
    remember('max', t.bubble.textContent);   // the finished answer, not the pending placeholder
    turn = null;
    hideConfirm();
    setBusy(false);
    if (v.state === 'done' && speakerIsOn()) speakAnswer(t.id, v.answer, v.has_audio);
    else stopPlayback();
  }

  // ---- Risk-gate confirm card ----

  function showConfirm(id, question) {
    if (!id) return;
    if (confirmId === id && !el.confirm.hidden) return;
    confirmId = id;
    el.confirmQ.textContent = question || 'Max wants your OK to continue.';
    el.confirm.hidden = false;
    paintOrb();
  }

  function hideConfirm() {
    confirmId = '';
    el.confirm.hidden = true;
    paintOrb();
  }

  async function answerConfirm(yes) {
    const id = confirmId;
    const t = turn;
    if (!id || !t) return;
    el.confirmYes.disabled = true;
    el.confirmNo.disabled = true;
    try {
      await api('/api/confirm', { method: 'POST', json: { turn_id: t.id, confirm_id: id, yes } });
      addBubble('sys', yes ? 'Approved' : 'Declined');
      if (confirmId === id) hideConfirm();
    } catch (e) {
      if (e.status === 404) {
        hideConfirm();
        notify('That question has expired.');
      } else {
        notify(explain(e));
      }
    } finally {
      el.confirmYes.disabled = false;
      el.confirmNo.disabled = false;
    }
  }

  el.confirmYes.addEventListener('click', () => answerConfirm(true));
  el.confirmNo.addEventListener('click', () => answerConfirm(false));

  // ---- Speaker (answer audio) ----

  function speakerIsOn() {
    return speakerPref === null ? serverVoice : speakerPref === '1';
  }

  function paintSpeaker() {
    el.speaker.setAttribute('aria-pressed', String(speakerIsOn()));
  }

  el.speaker.addEventListener('click', () => {
    const on = !speakerIsOn();
    speakerPref = on ? '1' : '0';
    store.set(SPEAKER_KEY, speakerPref);
    paintSpeaker();
    if (on) unlockAudio();
    else stopPlayback();
  });

  function wavFromPcm(pcm, rate) {
    const dv = new DataView(new ArrayBuffer(44 + pcm.byteLength));
    const str = (off, s) => { for (let i = 0; i < s.length; i++) dv.setUint8(off + i, s.charCodeAt(i)); };
    str(0, 'RIFF'); dv.setUint32(4, 36 + pcm.byteLength, true); str(8, 'WAVE');
    str(12, 'fmt '); dv.setUint32(16, 16, true); dv.setUint16(20, 1, true); dv.setUint16(22, 1, true);
    dv.setUint32(24, rate, true); dv.setUint32(28, rate * 2, true); dv.setUint16(32, 2, true); dv.setUint16(34, 16, true);
    str(36, 'data'); dv.setUint32(40, pcm.byteLength, true);
    new Uint8Array(dv.buffer, 44).set(new Uint8Array(pcm.buffer, pcm.byteOffset, pcm.byteLength));
    return new Blob([dv.buffer], { type: 'audio/wav' });
  }

  // iOS only lets an <audio> element play later if it was started inside a user gesture.
  // Play 0.1 s of silence now (called from send, mic press, speaker toggle) to unlock it.
  function unlockAudio() {
    try {
      if (!silentUrl) silentUrl = URL.createObjectURL(wavFromPcm(new Int16Array(RATE / 10), RATE));
      el.player.loop = false;
      el.player.src = silentUrl;
      el.player.play().catch(() => { /* still locked: the speech fallback covers it */ });
    } catch (e) { /* ignore */ }
  }

  // Lock-screen / background playback (best effort): while a turn runs, loop silence on the unlocked <audio> element so iOS keeps the
  // page alive, then swap in the answer audio on that same element, even when the page is hidden.
  function setSession(artist, state) {
    if (!('mediaSession' in navigator)) return;
    try {
      if (typeof MediaMetadata === 'function') navigator.mediaSession.metadata = new MediaMetadata({ title: 'Max', artist });
      navigator.mediaSession.playbackState = state;
    } catch (e) { /* ignore */ }
  }

  function clearSession() {
    if (!('mediaSession' in navigator)) return;
    try {
      navigator.mediaSession.metadata = null;
      navigator.mediaSession.playbackState = 'none';
    } catch (e) { /* ignore */ }
  }

  function startKeepAlive() {
    if (!speakerIsOn() || !silentUrl) return;
    try {
      el.player.loop = true;
      el.player.src = silentUrl;
      el.player.play().catch(() => { /* not unlocked: no keep-alive, the answer still plays when the page is visible */ });
      setSession('Thinking\u2026', 'playing');
    } catch (e) { /* ignore */ }
  }

  el.player.addEventListener('ended', () => { if (!el.player.loop) clearSession(); });

  // Speaking = the answer audio is playing (not the silent keep-alive or unlock clip).
  function setSpeaking(on) { if (speaking !== on) { speaking = on; paintOrb(); } }
  el.player.addEventListener('playing', () => setSpeaking(!!answerUrl && el.player.src === answerUrl));
  el.player.addEventListener('pause', () => setSpeaking(false));
  el.player.addEventListener('ended', () => setSpeaking(false));

  function stopPlayback() {
    pendingSpeech = null;
    setSpeaking(false);
    clearSession();
    try { el.player.loop = false; } catch (e) { /* ignore */ }
    try { el.player.pause(); } catch (e) { /* ignore */ }
    try { if ('speechSynthesis' in window) speechSynthesis.cancel(); } catch (e) { /* ignore */ }
  }

  async function speakAnswer(id, text, hasAudio) {
    if (hasAudio) {
      try {
        const res = await api('/api/turn/' + encodeURIComponent(id) + '/audio', { raw: true });
        const blob = await res.blob();
        if (!speakerIsOn()) return;
        if (answerUrl) URL.revokeObjectURL(answerUrl);
        answerUrl = URL.createObjectURL(blob);
        el.player.loop = false;
        el.player.src = answerUrl;
        setSession((text || '').slice(0, 60), 'playing');
        await el.player.play();
        return;
      } catch (e) {
        if (e.status === 401) return;
      }
    }
    // speechSynthesis cannot run in the background: wait until the page is visible again.
    if (document.hidden) { pendingSpeech = { id, text, hasAudio }; return; }
    clearSession();
    speakText(text);
  }

  function speakText(text) {
    if (!text || !('speechSynthesis' in window)) return;
    try {
      speechSynthesis.cancel();
      const u = new SpeechSynthesisUtterance(text);
      u.addEventListener('start', () => setSpeaking(true));
      u.addEventListener('end', () => setSpeaking(false));
      u.addEventListener('error', () => setSpeaking(false));
      speechSynthesis.speak(u);
    } catch (e) { /* ignore */ }
  }

  // ---- Recording ----
  // Pointer down starts; pointer up after TAP_MS sends (hold-to-talk). A shorter press leaves it
  // recording in toggle mode: tap again to send. The keyboard (Enter/Space) always uses toggle mode.

  function ensureCtx() {
    if (!audioCtx) {
      const AC = window.AudioContext || window.webkitAudioContext;
      if (!AC) return null;
      audioCtx = new AC();   // created inside the gesture; used for the level ring and for decoding
    }
    try {
      const p = audioCtx.resume();
      if (p && p.catch) p.catch(() => { /* not needed for decoding */ });
    } catch (e) { /* ignore */ }
    return audioCtx;
  }

  function pickMime() {
    if (typeof MediaRecorder.isTypeSupported !== 'function') return '';
    const list = ['audio/mp4', 'audio/webm;codecs=opus', 'audio/webm', 'audio/ogg;codecs=opus'];
    for (const t of list) { try { if (MediaRecorder.isTypeSupported(t)) return t; } catch (e) { /* next */ } }
    return '';
  }

  // One MediaStream per app launch: iOS re-prompts on every new getUserMedia in a home-screen app, so reuse it for
  // every recording and release it when the page is hidden (privacy, mic indicator off).
  let micStream = null;

  function releaseStream() {
    if (micStream) micStream.getTracks().forEach((t) => t.stop());
    micStream = null;
  }

  async function getStream() {
    if (!micStream || !micStream.getAudioTracks().some((t) => t.readyState === 'live')) {
      releaseStream();
      micStream = await navigator.mediaDevices.getUserMedia({ audio: true });
    }
    micStream.getTracks().forEach((t) => { t.enabled = true; });
    return micStream;
  }

  // Between recordings the shared stream stays open but silent (no audio is captured).
  function stopTracks(m) {
    if (m.stream) m.stream.getTracks().forEach((t) => { t.enabled = false; });
  }

  function micAbort(m, msg) {
    stopMeter(m);
    stopTracks(m);
    if (mic === m) { mic = null; setMicUI(false); }
    if (msg) notify(msg);
  }

  function micStart(held) {
    unlockAudio();
    if (!window.MediaRecorder || !navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) {
      notify('This browser cannot record audio.');
      return;
    }
    try { ensureCtx(); } catch (e) { /* level ring and decoding fall back below */ }
    const m = {
      state: 'starting', held, mode: held ? 'hold' : 'toggle', t0: Date.now(), released: false,
      stream: null, rec: null, chunks: [], mime: '', rt0: 0, timer: 0, meter: 0, src: null, an: null,
    };
    mic = m;
    setMicUI(true);
    beginCapture(m).catch((e) => micAbort(m, micError(e)));
  }

  async function beginCapture(m) {
    const stream = await getStream();
    m.stream = stream;
    if (m.cancelled) return micAbort(m);
    if (document.hidden) { releaseStream(); return micAbort(m); }
    if (mic !== m) { stopTracks(m); return; }
    // Released while the permission prompt was open: don't record a surprise, tell the user.
    if (m.released && Date.now() - m.t0 > RELEASE_RACE_MS) {
      return micAbort(m, 'Microphone ready — hold the button and speak');
    }
    m.mime = pickMime();
    m.rec = m.mime ? new MediaRecorder(stream, { mimeType: m.mime }) : new MediaRecorder(stream);
    m.rec.ondataavailable = (ev) => { if (ev.data && ev.data.size) m.chunks.push(ev.data); };
    m.rec.onstop = () => onRecorded(m);
    m.rec.start(250);
    m.rt0 = Date.now();
    m.state = 'recording';
    m.timer = setTimeout(finishRecording, MAX_SECONDS * 1000);
    startMeter(m);
    if (!m.held) m.mode = 'toggle';
  }

  // Live level ring. Purely cosmetic: recording never depends on it.
  function startMeter(m) {
    let data = null;
    try {
      if (audioCtx) {
        m.src = audioCtx.createMediaStreamSource(m.stream);
        m.an = audioCtx.createAnalyser();
        m.an.fftSize = 512;
        m.src.connect(m.an);
        data = new Uint8Array(m.an.fftSize);
      }
    } catch (e) { data = null; }
    let tick = 0;
    m.meter = setInterval(() => {
      let lvl;
      if (data) {
        m.an.getByteTimeDomainData(data);
        let sum = 0;
        for (let i = 0; i < data.length; i++) { const v = (data[i] - 128) / 128; sum += v * v; }
        lvl = Math.min(1, Math.sqrt(sum / data.length) * 5);
      } else {
        lvl = 0.35 + 0.25 * Math.sin(++tick / 3);
      }
      setRing(lvl);
    }, 80);
  }

  function stopMeter(m) {
    clearTimeout(m.timer);
    clearInterval(m.meter);
    try { if (m.src) m.src.disconnect(); } catch (e) { /* ignore */ }
    m.src = null;
  }

  function finishRecording() {
    const m = mic;
    if (!m || m.state !== 'recording') return;
    m.state = 'sending';
    stopMeter(m);
    setMicUI(false);
    try { m.rec.stop(); } catch (e) { onRecorded(m); }   // onstop delivers the last chunk
  }

  function decodeBlob(ab) {
    return new Promise((resolve, reject) => {
      let ctx = audioCtx;
      if (!ctx) {
        const AC = window.AudioContext || window.webkitAudioContext;
        if (!AC) return reject(new Error('no-audio-api'));
        ctx = audioCtx = new AC();
      }
      // Older Safari only has the callback form; newer ones also return a promise.
      const p = ctx.decodeAudioData(ab, resolve, reject);
      if (p && p.then) p.then(resolve, reject);
    });
  }

  async function onRecorded(m) {
    if (m.done) return;
    m.done = true;
    stopTracks(m);
    if (mic === m) { mic = null; paintOrb(); }   // free the button now: decoding and the upload can take seconds
    if (m.cancelled) return;
    try {
      const short = m.mode === 'toggle' ? "Tap again when you're done" : 'Hold the button while you speak';
      const blob = new Blob(m.chunks, { type: (m.rec && m.rec.mimeType) || m.mime || 'audio/mp4' });
      if (Date.now() - m.rt0 < MIN_MS || blob.size === 0) return notify(short);
      let buf;
      try {
        buf = await decodeBlob(await blob.arrayBuffer());
      } catch (e) {
        return notify("Couldn't read the recording");
      }
      const chans = [];
      for (let c = 0; c < buf.numberOfChannels; c++) chans.push(buf.getChannelData(c));
      const pcm = toPcm16(MaxAudio.mixToMono(chans), buf.sampleRate, RATE);
      if (pcm.byteLength < RATE * 2 * 0.25) return notify(short);
      await sendAudio(pcm);
    } catch (e) {
      notify("Couldn't send the recording");
    }
  }

  function micError(e) {
    return e && e.name === 'NotAllowedError'
      ? 'Microphone is off. Allow it in Settings › Apps › Safari › Microphone'
      : 'Could not start the microphone.';
  }

  function setMicUI(on) {
    el.mic.classList.toggle('recording', on);
    el.mic.setAttribute('aria-label', on
      ? 'Recording. Release to send, or tap to stop.'
      : (micMode === 'dictation'
        ? 'Dictate. Opens the keyboard, then use its microphone.'
        : 'Hold to talk. Or tap to start, tap again to stop.'));
    el.ring.classList.toggle('live', on);
    if (!on) setRing(0);
    paintOrb();
  }

  function setRing(level) {
    el.ring.style.setProperty('--lvl', level.toFixed(3));
  }

  // Dictation mode never touches the microphone: focusing the text box opens the keyboard, and its mic key does the listening.
  function dictationFocus() {
    el.text.focus();
    if (store.get(TIP_KEY) !== '1') {
      store.set(TIP_KEY, '1');
      notify('Tap the microphone on the keyboard, speak, then tap Send.');
    }
  }

  el.mic.addEventListener('pointerdown', (ev) => {
    ev.preventDefault();
    if (micMode === 'dictation') return dictationFocus();
    if (mic && mic.state === 'recording' && mic.mode === 'toggle') return finishRecording();
    if (mic) return;
    try { el.mic.setPointerCapture(ev.pointerId); } catch (e) { /* optional */ }
    micStart(true);
  });

  function onMicUp() {
    const m = mic;
    if (!m) return;
    m.held = false;
    if (m.state === 'starting') m.released = true;
    else if (m.state === 'recording' && m.mode === 'hold') {
      if (Date.now() - m.t0 >= TAP_MS) finishRecording();
      else m.mode = 'toggle';
    }
  }

  // Sliding well off the button while holding cancels: nothing is sent.
  el.mic.addEventListener('pointermove', (ev) => {
    const m = mic;
    if (!m || !m.held || m.cancelled) return;
    const r = el.mic.getBoundingClientRect(), pad = 40;
    if (ev.clientX >= r.left - pad && ev.clientX <= r.right + pad && ev.clientY >= r.top - pad && ev.clientY <= r.bottom + pad) return;
    m.cancelled = true;
    notify('Cancelled');
    if (m.state === 'recording') finishRecording();   // onRecorded drops it
  });
  el.mic.addEventListener('pointerup', onMicUp);
  el.mic.addEventListener('pointercancel', onMicUp);
  el.mic.addEventListener('contextmenu', (ev) => ev.preventDefault());
  el.mic.addEventListener('keydown', (ev) => {
    if ((ev.key !== 'Enter' && ev.key !== ' ') || ev.repeat) return;
    ev.preventDefault();
    if (micMode === 'dictation') return dictationFocus();
    if (mic && mic.state === 'recording') finishRecording();
    else if (!mic) micStart(false);
  });

  // ---- Send to PC (photos and files) ----
  // One file at a time over XHR (fetch has no upload progress). The body is the File itself: original bytes.

  const UPLOAD_RETRIES = 3;      // on 429, wait 2 s and retry each file this many times
  let uploadRun = null;          // { cancelled, xhr } while a batch runs

  function uploadReason(status) {
    if (status === 413) return 'too large (over 200 MB)';
    if (status === 415) return "this type of file can't be sent (apps and scripts are blocked)";
    if (status === 507) return 'PC is low on disk space';
    if (status === 429) return 'Max is busy, try again later';
    if (status === 0) return 'network error';
    return 'failed (HTTP ' + status + ')';
  }

  function uploadFile(file, run, onProgress) {
    return new Promise((resolve, reject) => {
      const xhr = new XMLHttpRequest();
      run.xhr = xhr;
      xhr.open('POST', '/api/upload?name=' + encodeURIComponent(file.name || 'file'));
      xhr.setRequestHeader('Authorization', 'Bearer ' + token);
      xhr.setRequestHeader('Content-Type', file.type || 'application/octet-stream');
      xhr.upload.onprogress = (ev) => { if (ev.lengthComputable) onProgress(ev.loaded); };
      xhr.onload = () => {
        run.xhr = null;
        if (xhr.status === 401) { forgetToken(); return reject(new ApiError(401, 'Pairing expired')); }
        if (xhr.status === 201) return resolve();
        reject(new ApiError(xhr.status, uploadReason(xhr.status)));
      };
      xhr.onerror = () => { run.xhr = null; reject(new ApiError(0, uploadReason(0))); };
      xhr.onabort = () => { run.xhr = null; reject(new ApiError(-1, 'cancelled')); };
      xhr.send(file);
    });
  }

  function addUploadCard(run) {
    const root = document.createElement('div');
    root.className = 'card upload';
    const title = document.createElement('p');
    title.className = 'upload-title';
    const bar = document.createElement('div');
    bar.className = 'upload-bar';
    bar.setAttribute('role', 'progressbar');
    bar.setAttribute('aria-valuemin', '0');
    bar.setAttribute('aria-valuemax', '100');
    bar.setAttribute('aria-valuenow', '0');
    const fill = document.createElement('div');
    fill.className = 'upload-fill';
    bar.appendChild(fill);
    const note = document.createElement('p');
    note.className = 'upload-note';
    const cancel = document.createElement('button');
    cancel.className = 'btn';
    cancel.type = 'button';
    cancel.textContent = 'Cancel';
    cancel.addEventListener('click', () => {
      if (run.finished) { el.sheet.hidden = true; return; }
      run.cancelled = true;
      cancel.disabled = true;
      if (run.xhr) run.xhr.abort();
    });
    root.append(title, bar, note, cancel);
    el.sheet.replaceChildren(root);
    el.sheet.hidden = false;
    return { root, title, bar, fill, note, cancel };
  }

  function paintUpload(ui, text, pct) {
    const p = Math.max(0, Math.min(1, pct));
    ui.title.textContent = text;
    ui.fill.style.width = (p * 100).toFixed(1) + '%';
    ui.bar.setAttribute('aria-valuenow', String(Math.round(p * 100)));
  }

  function fileWord(n) { return n === 1 ? 'file' : 'files'; }

  async function sendFiles(files) {
    const run = { cancelled: false, xhr: null };
    const ui = addUploadCard(run);
    const n = files.length;
    const total = files.reduce((sum, f) => sum + f.size, 0) || 1;
    let doneBytes = 0;          // bytes of files already finished (saved or failed)
    let saved = 0;
    let failCount = 0;
    const lines = [];           // "name: reason" for each failure
    let stopped = '';           // why the rest were not sent
    let i = 0;
    uploadRun = run;
    el.sendPc.disabled = true;

    for (; i < n; i++) {
      const f = files[i];
      const name = f.name || 'file';
      const label = 'Sending ' + (i + 1) + ' of ' + n + ' — ' + name;
      let attempt = 0;
      for (;;) {
        paintUpload(ui, label, doneBytes / total);
        try {
          await uploadFile(f, run, (loaded) => paintUpload(ui, label, (doneBytes + loaded) / total));
          saved++;
          break;
        } catch (e) {
          if (run.cancelled) break;
          if (e.status === 429 && attempt < UPLOAD_RETRIES) {
            attempt++;
            await sleep(2000);
            if (run.cancelled) break;
            continue;
          }
          if (e.status === 401) { stopped = 'pairing expired'; break; }
          failCount++;
          lines.push(name + ': ' + e.message);
          if (e.status === 507) { stopped = 'PC is low on disk space'; break; }
          break;
        }
      }
      if (run.cancelled || stopped) break;
      doneBytes += f.size;
    }

    // Count what was never tried.
    const notSent = n - saved - failCount;
    if (run.cancelled) {
      paintUpload(ui, 'Stopped. Saved ' + saved + ' of ' + n + ' ' + fileWord(n) + '.', 1);
    } else if (stopped === 'pairing expired') {
      paintUpload(ui, 'Pairing expired. Pair again to continue.', doneBytes / total);
    } else if (failCount === 0 && notSent === 0) {
      paintUpload(ui, 'Saved ' + saved + ' ' + fileWord(saved) + ' to Max uploads on your PC', 1);
    } else {
      if (notSent > 0) lines.push(notSent + ' not sent: ' + stopped);
      paintUpload(ui, 'Saved ' + saved + ', ' + failCount + ' failed', doneBytes / total);
    }
    if (lines.length) ui.note.textContent = lines.join('\n');
    run.finished = true;
    ui.cancel.textContent = 'Close';
    ui.cancel.disabled = false;
    uploadRun = null;
    el.sendPc.disabled = false;
    if (document.hidden && (failCount || notSent)) notify('Some files did not upload.');
  }

  el.sendPc.addEventListener('click', () => {
    if (uploadRun || !token) return;
    el.fileInput.click();
  });

  el.fileInput.addEventListener('change', () => {
    // Copy the picked files, then clear the input so the same files can be chosen again.
    const files = Array.from(el.fileInput.files || []);
    el.fileInput.value = '';
    if (files.length && !uploadRun) sendFiles(files);
  });

  // ---- Siri setup ----
  const siri = { btn: $('siri-btn'), sheet: $('siri-sheet'), url: $('siri-url'), key: $('siri-key'), copy: $('siri-copy'),
                 copied: $('siri-copied'), steps: $('siri-steps'), close: $('siri-close') };

  function siriSteps(origin) {
    return [
      'Open Shortcuts \u203A + \u203A name it "Max".',
      'Add "Dictate Text" (Prompt: "What should Max do?", Stop Listening: After Pause).',
      'Add "Get Contents of URL": URL = ' + origin + '/api/ask; Method POST; Headers: Authorization = Bearer <paste key>; ' +
        'Request Body JSON: "text" = Dictated Text, and a second field of type Boolean "voice" = true.',
      'Add "Play Sound": Contents of URL. Max answers within a few seconds; for a longer task you hear "On it." here.',
      'Add a second "Get Contents of URL": URL = ' + origin + '/api/ask/result; Method POST; the same Authorization header; Request Body JSON: Boolean "voice" = true.',
      'Add a second "Play Sound": Contents of URL (the second one). It plays the result once the task is done, and is silent when you already heard the answer.',
      'Say "Hey Siri, Max", speak your request. Tailscale must be connected when away from home.',
      'Siri never asks for microphone permission. The app asks once each time you open it; to reduce that, set Settings › Apps › Safari › Microphone › Allow (iOS may still ask after a full close).',
    ];
  }

  siri.btn.addEventListener('click', () => {
    siri.url.value = location.origin + '/api/ask';
    siri.copied.hidden = true;
    siri.steps.replaceChildren(...siriSteps(location.origin).map((t) => {
      const li = document.createElement('li');
      li.textContent = t;
      return li;
    }));
    siri.sheet.hidden = false;
  });
  siri.close.addEventListener('click', () => {
    siri.sheet.hidden = true;
    siri.key.value = '';
    siri.key.className = 'sr-only';
    siri.key.setAttribute('aria-hidden', 'true');
    siri.key.tabIndex = -1;
  });
  siri.copy.addEventListener('click', async () => {
    let ok = false;
    try { await navigator.clipboard.writeText(token); ok = true; } catch (e) { /* fall back to selecting */ }
    if (!ok) {
      siri.key.value = token;
      siri.key.className = 'field';
      siri.key.removeAttribute('aria-hidden');
      siri.key.removeAttribute('tabindex');
      siri.key.focus();
      siri.key.select();
      siri.key.setSelectionRange(0, token.length);
      try { ok = document.execCommand('copy'); } catch (e) { /* user copies by hand */ }
    }
    siri.copied.textContent = ok ? 'Key copied.' : 'Select the key above and copy it.';
    siri.copied.hidden = false;
  });

  // ---- More sheet: voice input, Lock PC, Remote screen (remote.js owns the Remote screen) ----

  const more = { btn: $('more-btn'), sheet: $('more-sheet'), close: $('more-close'), lock: $('lock-pc'), remote: $('remote-open') };

  function paintMicMode() {
    document.querySelectorAll('input[name="mic-mode"]').forEach((r) => { r.checked = r.value === micMode; });
    setMicUI(!!mic);
  }

  document.querySelectorAll('input[name="mic-mode"]').forEach((r) => {
    r.addEventListener('change', () => {
      if (mic) { paintMicMode(); return notify('Finish the recording first.'); }
      micMode = r.value;
      store.set(MIC_KEY, micMode);
      paintMicMode();
    });
  });

  more.btn.addEventListener('click', () => {
    paintMicMode();
    more.remote.hidden = true;   // shown only when the PC has remote control on
    more.sheet.hidden = false;
    api('/api/remote/status').then((s) => { more.remote.hidden = !s.enabled; }).catch(() => { /* stays hidden */ });
  });
  more.close.addEventListener('click', () => { more.sheet.hidden = true; });

  more.lock.addEventListener('click', async () => {
    more.lock.disabled = true;
    try {
      await api('/api/remote/lock', { method: 'POST', json: {} });
      more.sheet.hidden = true;
      notify('PC locked');
    } catch (e) {
      notify(explain(e));
    } finally {
      more.lock.disabled = false;
    }
  });

  more.remote.addEventListener('click', () => {
    more.sheet.hidden = true;
    if (window.MaxRemote) window.MaxRemote.open(api, notify);
    else notify("Remote screen didn't load. Reload the page.");
  });

  // ---- Start-up ----

  window.addEventListener('pagehide', releaseStream);
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) return releaseStream();
    refreshStatus();
    if (pendingSpeech && speakerIsOn()) {
      const p = pendingSpeech;
      pendingSpeech = null;
      speakAnswer(p.id, p.text, p.hasAudio);
    }
  });
  setInterval(refreshStatus, 30000);

  paintSpeaker();
  paintMicMode();
  if (token) showMain();
  else showPair();
})();
