<?php
// web page of the MIDI relay (served by index.php)
if (!defined('MIDI_RELAY')) { http_response_code(404); exit; }
header('Content-Type: text/html; charset=utf-8');
header('X-Content-Type-Options: nosniff');
header('Referrer-Policy: no-referrer');
header("Content-Security-Policy: default-src 'self'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; media-src 'self' blob:; frame-ancestors 'none'");
?><!doctype html>
<html>
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>PHP-musica - play together</title>
<style>
  body { font-family: system-ui, sans-serif; margin: 16px; background: #111; color: #ddd; }
  h1 { font-size: 22px; margin: 0 0 12px; }
  h2 { font-size: 16px; margin: 0 0 8px; }
  button, input, select { background: #222; color: #eee; border: 1px solid #444; border-radius: 6px; padding: 6px 8px; font: inherit; }
  button { cursor: pointer; } button:hover { background: #2c2c2c; }
  button.primary { background: #1f4f7a; border-color: #2f6fa8; }
  .panel { background: #181818; border: 1px solid #333; border-radius: 10px; padding: 12px; margin-bottom: 12px; }
  .row { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; margin: 6px 0; }
  .small { opacity: .75; font-size: 12px; }
  .code { font-family: ui-monospace, monospace; font-size: 18px; letter-spacing: 2px; color: #ffd479; }
  .err { color: #ff8080; }
  ul.list, ol.list { background: #0f0f0f; border: 1px solid #333; border-radius: 8px; padding: 8px 8px 8px 28px; max-height: 180px; overflow: auto; margin: 6px 0; }
  table { border-collapse: collapse; width: 100%; } td, th { text-align: left; padding: 4px 8px; border-bottom: 1px solid #2a2a2a; font-size: 14px; }
  .good { color: #7fdc8a; } .ok { color: #ffd479; } .bad { color: #ff8080; }
  #keys { position: relative; height: 130px; user-select: none; touch-action: none; margin-top: 8px; }
  .wk, .bk { position: absolute; top: 0; border: 1px solid #000; border-radius: 0 0 6px 6px; box-sizing: border-box; }
  .wk { background: #eee; height: 130px; z-index: 1; }
  .bk { background: #222; height: 80px; z-index: 2; }
  .wk.on { background: #7cc4ff; } .bk.on { background: #2f6fa8; }
  .wk span { position: absolute; bottom: 4px; width: 100%; text-align: center; color: #777; font-size: 11px; }
  .hidden { display: none; }
</style>
</head>
<body>
<h1>PHP-musica <span class="small">play together over the internet</span></h1>

<div id="loginPanel" class="panel">
  <h2>Log in or create an account</h2>
  <div class="row">
    <input id="username" placeholder="name (3-32 letters/digits)" autocomplete="username">
    <input id="password" type="password" placeholder="password (6+ characters)" autocomplete="current-password">
    <button id="loginBtn" class="primary">Log in / create</button>
  </div>
  <div id="loginErr" class="small err"></div>
  <div class="small">A new name creates an account with that password.</div>
</div>

<div id="roomPanel" class="panel hidden">
  <div class="row"><strong>Logged in as</strong> <span id="who"></span> <button id="logoutBtn">Log out</button></div>
  <h2>Room</h2>
  <div class="row">
    <select id="roomSelect" style="min-width:240px"></select>
    <button id="enterBtn" class="primary">Enter room</button>
    <span class="small">or</span>
    <input id="newRoomName" placeholder="new room name">
    <button id="createRoomBtn">Create room</button>
    <span class="small">or</span>
    <input id="joinCode" placeholder="join code" style="width:130px; text-transform:uppercase">
    <button id="joinRoomBtn">Join</button>
  </div>
  <div id="roomErr" class="small err"></div>
</div>

<div id="mainPanel" class="hidden">
  <div class="panel">
    <div class="row"><h2 style="margin:0">Room: <span id="roomName"></span></h2>
      <span class="small">join code</span> <span id="roomCode" class="code"></span>
      <button id="copyCode">Copy</button> <button id="leaveBtn">Back to rooms</button></div>
    <div class="row">
      <label>My device</label><input id="deviceName" placeholder="e.g. keyboard" style="width:160px">
      <label>Instrument</label><select id="program"></select>
      <button id="connectBtn" class="primary">Play in this room</button>
      <span id="deviceStatus" class="small">not playing yet</span>
    </div>
    <div class="row">
      <button id="midiBtn">Use MIDI keyboard (Web MIDI)</button>
      <label>In</label><select id="midiIn" style="min-width:180px"></select>
      <label>Out</label><select id="midiOut" style="min-width:180px"></select>
      <span id="midiNote" class="small"></span>
    </div>
    <div class="row">
      <label><input type="checkbox" id="speakers" checked> play others through my speakers</label>
      <label><input type="checkbox" id="hearMe" checked> hear myself</label>
      <label>buffer <input type="range" id="buffer" min="0" max="1000" step="5" value="40" style="vertical-align:middle"></label>
      <span id="bufferVal" class="small"></span>
      <label title="sets the buffer just above the real delay of the other players (90% of their notes in time)"><input type="checkbox" id="autoBuf"> auto buffer</label>
      <label title="a note arriving after its play time + this tolerance is skipped instead of played late (and its note-off too)"><input type="checkbox" id="dropLate" checked> drop notes later than <input type="number" id="lateTol" value="30" min="0" max="500" style="width:56px"> ms</label>
      <label title="sends a quick 2nd/3rd key at once instead of after the first send comes back - only for a server WITHOUT a requests-per-second limit (timepay.ca slows down an address making more than ~7 requests a second; there leave it off)"><input type="checkbox" id="parallel"> parallel sends</label>
      <label>octave <button id="octDown">-</button> <span id="octVal">4</span> <button id="octUp">+</button></label>
    </div>
    <div class="small">Keys: A W S E D F T G Y H U J K O L P (or click / touch). The buffer evens out network jitter:
      notes play buffer ms after they were played, in the same rhythm. On a jumpy connection (e.g. Starlink) either tick
      "auto buffer" (everything in rhythm, a bit later) or keep "drop notes" on (late notes are skipped instead of coming out in a burst).</div>
    <div id="keys"></div>
  </div>

  <div class="panel">
    <h2>Players <span class="small" id="clockInfo"></span></h2>
    <table><thead><tr><th>player</th><th>device</th><th>instrument</th><th>delay to you</th><th>late / dropped</th></tr></thead>
      <tbody id="players"></tbody></table>
  </div>

  <div class="panel">
    <h2>Share a WAV with the room</h2>
    <div class="row"><input id="wavFile" type="file" accept=".wav,audio/wav"><button id="uploadBtn">Upload</button>
      <span id="uploadState" class="small"></span></div>
    <ul id="wavList" class="list"></ul>
  </div>

  <div class="panel">
    <div class="row"><h2 style="margin:0">Log</h2><button id="clearLog">Clear</button></div>
    <ol id="log" class="list"></ol>
  </div>
</div>

<script>
'use strict';
const API = location.pathname;
const $ = id => document.getElementById(id);
const sleep = ms => new Promise(r => setTimeout(r, ms));
const nowLocal = () => performance.timeOrigin + performance.now();

const INSTRUMENTS = [[0,'Piano'],[4,'Electric piano'],[11,'Vibraphone'],[16,'Organ'],[24,'Nylon guitar'],[29,'Overdrive guitar'],
  [33,'Bass'],[40,'Violin'],[48,'Strings'],[56,'Trumpet'],[65,'Sax'],[73,'Flute'],[80,'Square lead'],[81,'Saw lead'],[89,'Warm pad'],[118,'Synth drum']];
const instName = p => { let n = 'program ' + p; for (const [q, s] of INSTRUMENTS) if (q === p) n = s; return n; };

const S = { token: localStorage.getItem('musica_token') || '', user: localStorage.getItem('musica_user') || '',
  room: null, deviceId: 0, lastId: 0, pollGen: 0, offset: 0, rtt: 0, octave: 4,
  outbox: [], inflight: 0, reqTimes: [], players: new Map(), midi: null, inPort: null, outPort: null };

function log(t) {
  const li = document.createElement('li');
  li.textContent = new Date().toLocaleTimeString() + '  ' + t;
  $('log').appendChild(li);
  while ($('log').children.length > 300) $('log').removeChild($('log').firstChild);
  $('log').scrollTop = $('log').scrollHeight;
}

async function api(action, opt = {}) {
  const q = new URLSearchParams(Object.assign({action}, opt.query || {}));
  const init = { method: opt.method || 'GET', headers: {} };
  if (S.token) init.headers['Authorization'] = 'Bearer ' + S.token;
  if (opt.form) { init.method = 'POST'; init.body = opt.form; }
  else if (opt.body) { init.method = 'POST'; init.headers['Content-Type'] = 'application/json'; init.body = JSON.stringify(opt.body); }
  S.reqTimes.push(performance.now());
  const r = await fetch(API + '?' + q.toString(), init);
  let j = null; try { j = await r.json(); } catch (e) {}
  if (!r.ok) { const err = new Error((j && j.error) || ('HTTP ' + r.status)); err.status = r.status; throw err; }
  return j;
}

// ---------------------------------------------------------------- clock: server time = local time + offset
const serverNow = () => nowLocal() + S.offset;
async function syncClock() {
  let best = null;
  for (let i = 0; i < 5; i++) {
    const t0 = nowLocal(); const r = await api('time'); const t1 = nowLocal();
    if (!best || t1 - t0 < best.rtt) best = { rtt: t1 - t0, off: r.now - (t0 + t1) / 2 };
  }
  S.offset = best.off; S.rtt = best.rtt;
  $('clockInfo').textContent = '(your ping to the server ' + best.rtt.toFixed(0) + ' ms)';
}

// ---------------------------------------------------------------- built-in synth (Web Audio)
let actx = null;
const voices = new Map();
function audio() {
  if (!actx) actx = new (window.AudioContext || window.webkitAudioContext)({ latencyHint: 'interactive' });
  if (actx.state === 'suspended') actx.resume();
  return actx;
}
function waveFor(p) {
  const f = p >> 3;
  if (f === 0 || f === 1) return 'triangle'; if (f === 2) return 'square'; if (f === 3 || f === 4) return 'sawtooth';
  if (f === 5 || f === 6 || f === 7) return 'sawtooth'; if (f === 9) return 'sine'; return 'square';
}
function synthNote(key, on, note, vel, program, drum, whenSec) {
  const ac = audio(); const when = Math.max(ac.currentTime, whenSec);
  if (!on) { const v = voices.get(key); if (v) { voices.delete(key);
      v.g.gain.cancelScheduledValues(when); v.g.gain.setValueAtTime(v.g.gain.value, when);
      v.g.gain.linearRampToValueAtTime(0, when + 0.12); v.o.stop(when + 0.15); } return; }
  const g = ac.createGain(); g.connect(ac.destination);
  const peak = 0.25 * vel / 127;
  if (drum) {                                    // channel 10: short noise burst
    const len = Math.floor(ac.sampleRate * 0.2), buf = ac.createBuffer(1, len, ac.sampleRate), d = buf.getChannelData(0);
    for (let i = 0; i < len; i++) d[i] = (Math.random() * 2 - 1) * Math.pow(1 - i / len, note < 40 ? 6 : 2);
    const src = ac.createBufferSource(); src.buffer = buf; src.connect(g); g.gain.value = peak * 1.5; src.start(when); return;
  }
  const o = ac.createOscillator(); o.type = waveFor(program); o.frequency.value = 440 * Math.pow(2, (note - 69) / 12);
  o.connect(g); g.gain.setValueAtTime(0, when); g.gain.linearRampToValueAtTime(peak, when + 0.01);
  g.gain.setTargetAtTime(peak * 0.6, when + 0.05, 0.3); o.start(when);
  const old = voices.get(key); if (old) { old.g.gain.setTargetAtTime(0, when, 0.02); old.o.stop(when + 0.1); }
  voices.set(key, { o, g });
}

// play one MIDI message at a local time (ms, performance.now() clock)
function playMidi(src, s, d1, d2, program, atPerf) {
  const hi = s & 0xF0, ch = s & 0x0F;
  if (S.outPort) { try { S.outPort.send(hi === 0xC0 || hi === 0xD0 ? [s, d1] : [s, d1, d2], atPerf); } catch (e) {} }
  if (!$('speakers').checked && src !== 'me') return;
  if (src === 'me' && !$('hearMe').checked) return;
  if (S.outPort && src !== 'me') return;           // a MIDI output is chosen: it makes the sound
  const whenSec = audio().currentTime + Math.max(0, atPerf - performance.now()) / 1000;
  const key = src + ':' + ch + ':' + d1;
  if (hi === 0x90 && d2 > 0) synthNote(key, true, d1, d2, program, ch === 9, whenSec);
  else if (hi === 0x80 || (hi === 0x90 && d2 === 0)) synthNote(key, false, d1, 0, program, ch === 9, whenSec);
}

// ---------------------------------------------------------------- sending
function sendMidi(s, d1, d2) {
  if (!S.deviceId) return;
  S.outbox.push({ status: s, data1: d1, data2: d2, t: serverNow() });
  playMidi('me', s, d1, d2, +$('program').value, performance.now());
  flush();
}
// requests this page made in the last second. Shared hosting slows down an address that makes more than ~7 PHP
// requests a second (measured on timepay.ca: 6/s fine, 12/s up to 4 s late) - and the app, this page and their
// listening all count - so extra parallel sends only while the page is well under that.
function recentRequests() {
  const now = performance.now();
  while (S.reqTimes.length && now - S.reqTimes[0] > 1000) S.reqTimes.shift();
  return S.reqTimes.length;
}
async function flush() {
  // up to 3 sends on their way at once (a second key doesn't wait a round trip) - within the request budget;
  // otherwise one at a time and whatever piles up meanwhile goes out together
  if (S.inflight >= ($('parallel').checked && recentRequests() < 3 ? 3 : 1) || !S.outbox.length) return;
  S.inflight++;
  const batch = S.outbox.splice(0, 256);
  try { await api('midi', { body: { device_id: S.deviceId, events: batch } }); }
  catch (e) { log('send failed: ' + e.message); }
  S.inflight--;
  if (S.outbox.length) flush();
}

// ---------------------------------------------------------------- receiving
function player(ev) {
  let p = S.players.get(ev.device_id);
  if (!p) { p = { username: ev.username, device: ev.device_name, program: ev.program, delays: [], late: 0, dropped: 0, played: 0,
                  droppedOn: new Set(), sounding: new Set(), pendingOff: new Map(), lastNote: 0 }; S.players.set(ev.device_id, p); }
  p.username = ev.username; p.device = ev.device_name; if (ev.program !== undefined) p.program = ev.program;
  return p;
}
function handleEvent(ev) {
  if (ev.type === 'wav') { addWav(ev); log(ev.username + ' shared ' + ev.filename); return; }
  if (ev.type !== 'midi') return;
  const p = player(ev);
  const delay = serverNow() - ev.t;                 // played on their side -> arrived here
  p.delays.push(delay); if (p.delays.length > 60) p.delays.shift();
  p.lastNote = performance.now();
  const buffer = +$('buffer').value;
  let at = ev.t - S.offset + buffer - performance.timeOrigin;   // local performance.now() time to play it
  // late notes: playing them now turns a network hiccup into a burst of fast notes. A note-on later than the
  // tolerance is skipped (and later its note-off); a note-off whose note-on played always goes out (nothing hangs);
  // controllers / pedal / instrument changes always apply.
  const hi = ev.status & 0xF0, key = (ev.status & 0x0F) + ':' + ev.data1;
  const isOn = hi === 0x90 && ev.data2 > 0, isOff = hi === 0x80 || (hi === 0x90 && ev.data2 === 0);
  const tooLate = $('dropLate').checked && performance.now() - at > (+$('lateTol').value || 0);
  // parallel sends can arrive out of order: a note-off that overtakes its note-on is held and matched
  let drop = false, pairedOffT = -1;
  if (isOn) {
    if (tooLate) { p.droppedOn.add(key); drop = true; } else p.droppedOn.delete(key);
    if (p.pendingOff.has(key)) {
      const po = p.pendingOff.get(key); p.pendingOff.delete(key);
      if (po >= ev.t && !tooLate) pairedOffT = po;
    }
    if (!tooLate && pairedOffT < 0) p.sounding.add(key);
  } else if (isOff) {
    if (p.droppedOn.has(key)) { p.droppedOn.delete(key); drop = true; }
    else if (p.sounding.has(key)) p.sounding.delete(key);
    else {                                          // no note-on yet: hold it until its note-on arrives (a slow send can bring it seconds later)
      p.pendingOff.set(key, ev.t);
      const t = ev.t; setTimeout(() => { if (p.pendingOff.get(key) === t) p.pendingOff.delete(key); }, 30000);
      return;
    }
  } else if (hi === 0xA0) drop = p.droppedOn.has(key);
  if (drop) { if (isOn) p.dropped++; return; }
  if (isOn) p.played++;
  if (at < performance.now()) { p.late++; at = performance.now(); }
  if ((ev.status & 0xF0) === 0xC0) p.program = ev.data1;
  playMidi('d' + ev.device_id, ev.status, ev.data1, ev.data2, p.program, at);
  if (pairedOffT > 0)                               // the note-off that overtook it, at its own time
    playMidi('d' + ev.device_id, 0x80 | (ev.status & 0x0F), ev.data1, 0, p.program,
             Math.max(performance.now(), pairedOffT - S.offset + buffer - performance.timeOrigin, at + 1));
}
async function pollLoop(gen) {
  while (gen === S.pollGen) {
    try {
      const r = await api('events', { query: { room_id: S.room.room_id, after: S.lastId, timeout: 20, exclude_device: S.deviceId } });
      if (gen !== S.pollGen) return;
      S.lastId = r.last_id;
      const evs = r.events.slice().sort((a, b) => (a.t || 0) - (b.t || 0));   // in the order they were played
      for (const ev of evs) handleEvent(ev);
    } catch (e) {
      if (gen !== S.pollGen) return;
      log('connection problem: ' + e.message + ' (retrying)');
      if (e.status === 401) { logout(); return; }
      await sleep(1000);
    }
  }
}
function median(a) { if (!a.length) return null; const b = a.slice().sort((x, y) => x - y); return b[b.length >> 1]; }
async function refreshPlayers() {
  if (!S.room) return;
  try {
    const list = await api('devices', { query: { room_id: S.room.room_id } });
    const tb = $('players'); tb.textContent = '';
    for (const d of list) {
      const p = S.players.get(d.device_id) || { delays: [], late: 0, program: d.program };
      const m = median(p.delays);
      const tr = document.createElement('tr');
      const cells = [d.username, d.name + (d.device_id === S.deviceId ? ' (you)' : ''), instName(d.program),
                     d.device_id === S.deviceId ? '-' : (m === null ? 'no notes yet' : m.toFixed(0) + ' ms'),
                     d.device_id === S.deviceId ? '' : p.late + ' / ' + (p.dropped || 0)];
      cells.forEach((c, i) => { const td = document.createElement('td'); td.textContent = c;
        if (i === 3 && m !== null && d.device_id !== S.deviceId) td.className = m < 60 ? 'good' : m < 120 ? 'ok' : 'bad';
        tr.appendChild(td); });
      tb.appendChild(tr);
    }
  } catch (e) {}
}

// ---------------------------------------------------------------- WAV
function addWav(ev) {
  const li = document.createElement('li');
  li.textContent = ev.username + ': ' + ev.filename + ' (' + Math.round(ev.size / 1024) + ' KB) ';
  const a = document.createElement('audio'); a.controls = true; a.preload = 'none'; a.src = API + ev.url;
  li.appendChild(a); $('wavList').appendChild(li);
}
$('uploadBtn').onclick = async () => {
  const f = $('wavFile').files[0]; if (!f || !S.deviceId) { $('uploadState').textContent = 'choose a file and press "Play in this room" first'; return; }
  const fd = new FormData(); fd.append('device_id', S.deviceId); fd.append('file', f);
  $('uploadState').textContent = 'uploading...';
  try { const r = await api('wav', { form: fd }); $('uploadState').textContent = 'shared ' + r.filename;
    addWav({ username: S.user, filename: r.filename, size: r.size, url: r.url }); }
  catch (e) { $('uploadState').textContent = 'failed: ' + e.message; }
};

// ---------------------------------------------------------------- Web MIDI
$('midiBtn').onclick = async () => {
  if (!navigator.requestMIDIAccess) { $('midiNote').textContent = 'this browser has no Web MIDI (use Chrome/Edge/Firefox, or the Qt app)'; return; }
  try { S.midi = await navigator.requestMIDIAccess(); } catch (e) { $('midiNote').textContent = 'MIDI access refused'; return; }
  const fill = () => {
    $('midiIn').textContent = ''; $('midiOut').textContent = '';
    $('midiIn').add(new Option('(none)', '')); $('midiOut').add(new Option('(speakers)', ''));
    S.midi.inputs.forEach(p => $('midiIn').add(new Option(p.name, p.id)));
    S.midi.outputs.forEach(p => $('midiOut').add(new Option(p.name, p.id)));
  };
  fill(); S.midi.onstatechange = fill;
  $('midiNote').textContent = 'MIDI ready';
};
$('midiIn').onchange = () => {
  if (S.inPort) S.inPort.onmidimessage = null;
  S.inPort = S.midi && $('midiIn').value ? S.midi.inputs.get($('midiIn').value) : null;
  if (S.inPort) S.inPort.onmidimessage = m => {
    const d = m.data; if (!d.length || d[0] < 0x80 || d[0] > 0xEF) return;   // channel messages only
    sendMidi(d[0], d[1] || 0, d[2] || 0);
  };
};
$('midiOut').onchange = () => { S.outPort = S.midi && $('midiOut').value ? S.midi.outputs.get($('midiOut').value) : null; };

// ---------------------------------------------------------------- on-screen + computer keyboard
const KEYMAP = 'awsedftgyhujkolp;'.split('');
const down = new Set();
function buildKeys() {
  const box = $('keys'); box.textContent = '';
  const W = Math.max(28, Math.min(48, Math.floor((box.clientWidth || 700) / 15)));
  let x = 0;
  for (let i = 0; i < 25; i++) {
    const n = i % 12, black = [1, 3, 6, 8, 10].includes(n);
    const k = document.createElement('div'); k.className = black ? 'bk' : 'wk'; k.dataset.i = i;
    if (black) { k.style.left = (x - W * 0.3) + 'px'; k.style.width = (W * 0.6) + 'px'; }
    else { k.style.left = x + 'px'; k.style.width = W + 'px'; x += W;
      if (n === 0) { const s = document.createElement('span'); s.textContent = 'C' + (S.octave + Math.floor(i / 12)); k.appendChild(s); } }
    box.appendChild(k);
  }
}
const noteOf = i => 12 * (S.octave + 1) + i;
function keyOn(i) { if (down.has(i)) return; down.add(i); mark(i, true); sendMidi(0x90, noteOf(i), 100); }
function keyOff(i) { if (!down.has(i)) return; down.delete(i); mark(i, false); sendMidi(0x80, noteOf(i), 0); }
function mark(i, on) { const k = $('keys').querySelector('[data-i="' + i + '"]'); if (k) k.classList.toggle('on', on); }
$('keys').addEventListener('pointerdown', e => { const k = e.target.closest('[data-i]'); if (!k) return;
  audio(); e.preventDefault(); k.setPointerCapture(e.pointerId); const i = +k.dataset.i; keyOn(i);
  const up = () => { keyOff(i); k.removeEventListener('pointerup', up); k.removeEventListener('pointercancel', up); };
  k.addEventListener('pointerup', up); k.addEventListener('pointercancel', up); });
document.addEventListener('keydown', e => {
  if (e.repeat || e.ctrlKey || e.metaKey || /INPUT|SELECT|TEXTAREA/.test(document.activeElement.tagName)) return;
  const i = KEYMAP.indexOf(e.key.toLowerCase()); if (i >= 0 && S.deviceId) { audio(); keyOn(i); }
});
document.addEventListener('keyup', e => { const i = KEYMAP.indexOf(e.key.toLowerCase()); if (i >= 0) keyOff(i); });
$('octDown').onclick = () => { S.octave = Math.max(0, S.octave - 1); $('octVal').textContent = S.octave; buildKeys(); };
$('octUp').onclick = () => { S.octave = Math.min(8, S.octave + 1); $('octVal').textContent = S.octave; buildKeys(); };
$('buffer').oninput = () => { $('bufferVal').textContent = $('buffer').value + ' ms'; };

// ---------------------------------------------------------------- login / rooms / device
async function login() {
  $('loginErr').textContent = '';
  try {
    const r = await api('login', { body: { username: $('username').value.trim(), password: $('password').value } });
    S.token = r.token; S.user = r.username;
    localStorage.setItem('musica_token', S.token); localStorage.setItem('musica_user', S.user);
    $('password').value = '';
    showRooms();
  } catch (e) { $('loginErr').textContent = e.message; }
}
function logout() {
  if (S.token) api('logout', { body: {} }).catch(() => {});
  S.token = ''; S.pollGen++; S.room = null; S.deviceId = 0;
  localStorage.removeItem('musica_token');
  $('mainPanel').classList.add('hidden'); $('roomPanel').classList.add('hidden'); $('loginPanel').classList.remove('hidden');
}
async function showRooms() {
  $('loginPanel').classList.add('hidden'); $('mainPanel').classList.add('hidden'); $('roomPanel').classList.remove('hidden');
  $('who').textContent = S.user;
  try {
    const rooms = await api('rooms');
    $('roomSelect').textContent = '';
    for (const r of rooms) $('roomSelect').add(new Option(r.name + '  [' + r.code + ']', JSON.stringify(r)));
    $('enterBtn').disabled = !rooms.length;
  } catch (e) { if (e.status === 401) logout(); else $('roomErr').textContent = e.message; }
}
async function enterRoom(r) {
  S.room = r; S.deviceId = 0; S.pollGen++; S.players.clear();
  $('roomPanel').classList.add('hidden'); $('mainPanel').classList.remove('hidden');
  $('roomName').textContent = r.name; $('roomCode').textContent = r.code;
  $('deviceName').value = localStorage.getItem('musica_device') || 'browser';
  $('deviceStatus').textContent = 'not playing yet'; $('wavList').textContent = '';
  buildKeys(); refreshPlayers();
  await syncClock();
}
$('createRoomBtn').onclick = async () => { $('roomErr').textContent = '';
  try { enterRoom(await api('room_create', { body: { name: $('newRoomName').value } })); } catch (e) { $('roomErr').textContent = e.message; } };
$('joinRoomBtn').onclick = async () => { $('roomErr').textContent = '';
  try { enterRoom(await api('room_join', { body: { code: $('joinCode').value } })); } catch (e) { $('roomErr').textContent = e.message; } };
$('enterBtn').onclick = () => { const v = $('roomSelect').value; if (v) enterRoom(JSON.parse(v)); };
$('leaveBtn').onclick = () => { S.pollGen++; S.room = null; S.deviceId = 0; showRooms(); };
$('copyCode').onclick = () => { navigator.clipboard && navigator.clipboard.writeText(S.room.code); };
$('connectBtn').onclick = async () => {
  try {
    audio();
    const r = await api('device', { body: { room_id: S.room.room_id, device_name: $('deviceName').value.trim(), program: +$('program').value } });
    S.deviceId = r.device_id; S.lastId = r.last_event_id;
    localStorage.setItem('musica_device', r.name);
    $('deviceStatus').textContent = 'playing as "' + r.name + '"';
    log('in room ' + S.room.name + ' as ' + r.name);
    const gen = ++S.pollGen; pollLoop(gen); refreshPlayers();
  } catch (e) { $('deviceStatus').textContent = 'failed: ' + e.message; }
};
$('loginBtn').onclick = login;
$('password').addEventListener('keydown', e => { if (e.key === 'Enter') login(); });
$('logoutBtn').onclick = logout;
$('clearLog').onclick = () => { $('log').textContent = ''; };
for (const [p, n] of INSTRUMENTS) $('program').add(new Option(n, p));
$('program').onchange = () => { if (!S.deviceId) return; sendMidi(0xC0, +$('program').value, 0);
  api('device', { body: { room_id: S.room.room_id, device_name: $('deviceName').value.trim(), program: +$('program').value } }).catch(() => {}); };
$('bufferVal').textContent = $('buffer').value + ' ms';
setInterval(refreshPlayers, 3000);
// auto buffer: just above the delay 90% of the active players' notes arrive within (+20 ms); up at once, down slowly
function autoBuffer() {
  if (!$('autoBuf').checked) return;
  let need = -1;
  for (const p of S.players.values()) {
    if (performance.now() - p.lastNote > 20000 || p.delays.length < 5) continue;
    const d = p.delays.slice().sort((x, y) => x - y);
    need = Math.max(need, d[Math.floor(d.length * 0.9)]);
  }
  if (need < 0) return;
  // at most 400 ms: a server stall of seconds used to push it to 1000 ms, and everything stayed late for ~a minute
  // while it came back down (you'd rather miss a note than hear everything late)
  const target = Math.min(400, Math.max(0, Math.ceil((need + 20) / 10) * 10)), cur = +$('buffer').value;
  if (target > cur) $('buffer').value = target; else if (target < cur - 30) $('buffer').value = cur - 10;
  $('bufferVal').textContent = $('buffer').value + ' ms (auto)';
}
setInterval(autoBuffer, 1000);
$('autoBuf').onchange = () => { $('buffer').disabled = $('autoBuf').checked; if (!$('autoBuf').checked) $('bufferVal').textContent = $('buffer').value + ' ms'; };
setInterval(() => { if (S.room) syncClock().catch(() => {}); }, 15000);
setInterval(() => { if (S.deviceId) api('ping', { body: { device_id: S.deviceId } }).catch(() => {}); }, 30000);
window.addEventListener('resize', () => { if (S.room) buildKeys(); });
if (S.token) showRooms();
</script>
</body>
</html>
