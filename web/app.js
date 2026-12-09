/* epiphany-webkit-debug web UI: device status, session browser, zoomable charts (uPlot), live updates over /ws. */
'use strict';

const $ = (s, el = document) => el.querySelector(s);
const el = (tag, attrs = {}, ...kids) => {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs)) {
    if (k === 'class') e.className = v;
    else if (k.startsWith('on')) e.addEventListener(k.slice(2), v);
    else if (v !== undefined && v !== null && v !== false) e.setAttribute(k, v === true ? '' : v);
  }
  for (const k of kids.flat()) if (k !== null && k !== undefined) e.append(k instanceof Node ? k : document.createTextNode(String(k)));
  return e;
};

const MARKER_KINDS = ['gc', 'pressure', 'console', 'stall', 'nav', 'heap', 'ws_open', 'ws_close', 'ws_err'];
const DEFAULT_HIDDEN = new Set(['net', 'ws_hs', 'info']);

const state = {
  devices: [],
  sessions: [],
  sel: null,          // selected session id
  view: null,         // {from, to} explicit zoom, or null
  span: 900,          // seconds shown from the end when no explicit view (0 = all)
  follow: false,
  data: null,
  hiddenKinds: new Set(DEFAULT_HIDDEN),
  fetching: false,
  refetch: false,
};
let charts = [];
let ws = null, wsDelay = 1000, reqSeq = 0;

/* ---------- formatting ---------- */
const cssv = (n) => getComputedStyle(document.documentElement).getPropertyValue(n).trim();
function fmtBytes(b, dec = 1) {
  if (b === null || b === undefined || !isFinite(b)) return '–';
  const a = Math.abs(b);
  if (a >= 1e9) return (b / 1e9).toFixed(2) + ' GB';
  if (a >= 1e6) return (b / 1e6).toFixed(dec) + ' MB';
  if (a >= 1e3) return (b / 1e3).toFixed(dec) + ' KB';
  return Math.round(b) + ' B';
}
const pad = (n, w = 2) => String(n).padStart(w, '0');
function fmtClock(t, ms = false) {
  const d = new Date(t * 1000);
  return `${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}` + (ms ? '.' + pad(d.getMilliseconds(), 3) : '');
}
function fmtDate(t) {
  const d = new Date(t * 1000);
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${fmtClock(t)}`;
}
function fmtStamp(t) {
  if (!isFinite(t)) return '';
  const d = new Date(t * 1000);
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${fmtClock(t, true)}`;
}
function parseStamp(s) {
  const m = String(s || '').trim().match(/^(\d{4})-(\d{2})-(\d{2})[ T](\d{2}):(\d{2})(?::(\d{2})(?:\.(\d{1,3}))?)?$/);
  if (!m) return NaN;
  const ms = (m[7] || '0').padEnd(3, '0');
  const d = new Date(+m[1], +m[2] - 1, +m[3], +m[4], +m[5], +(m[6] || 0), +ms);
  return d.getTime() / 1000;
}
function fmtDur(s) {
  if (!isFinite(s)) return '–';
  s = Math.max(0, Math.round(s));
  const h = Math.floor(s / 3600), m = Math.floor((s % 3600) / 60), x = s % 60;
  return h ? `${h}h ${pad(m)}m` : m ? `${m}m ${pad(x)}s` : `${x}s`;
}
const fmtNum = (v, d = 1) => (v === null || v === undefined || !isFinite(v)) ? '–' : v.toFixed(d);

let toastTimer;
function toast(msg) {
  const t = $('#toast');
  t.textContent = msg;
  t.classList.remove('hidden');
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => t.classList.add('hidden'), 4000);
}

/* ---------- server API ---------- */
async function api(path, opts = {}) {
  const r = await fetch(path, { headers: { 'Content-Type': 'application/json' }, ...opts });
  let j = {};
  try { j = await r.json(); } catch (e) { /* empty */ }
  if (!r.ok) throw new Error(j.error || r.statusText);
  return j;
}

function wsSend(obj) {
  if (!ws || ws.readyState !== 1) { toast('Not connected to epiphany-webkit-debug'); return; }
  obj.req = ++reqSeq;
  ws.send(JSON.stringify(obj));
}

function connectWs() {
  ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/ws');
  ws.onopen = () => {
    wsDelay = 1000;
    setBadge($('#conn'), 'online', 'good');
    loadSessions();
    if (state.sel) selectData(state.sel);  // resubscribe; history is refetched
  };
  ws.onclose = () => {
    setBadge($('#conn'), 'offline – reconnecting', 'bad');
    setTimeout(connectWs, wsDelay);
    wsDelay = Math.min(wsDelay * 2, 10000);
  };
  ws.onmessage = (ev) => {
    let m;
    try { m = JSON.parse(ev.data); } catch (e) { return; }
    m._bytes = ev.data.length;
    onWsMessage(m);
  };
}

function onWsMessage(m) {
  switch (m.type) {
    case 'status':
      state.devices = m.devices || [];
      renderDevices();
      break;
    case 'session': {
      const s = m.session;
      if (s) mergeSession(s);
      loadSessions().then(() => {
        const cur = currentEntry();
        // Follow-live: when the watched device starts a new session (reconnect / crash
        // recovery), switch to it automatically.
        if (m.event === 'start' && state.follow && cur && cur.device === s.device && !cur.live &&
            (!cur.name || cur.name === s.name)) {
          toast(`New session on ${s.device} – switching`);
          selectSession(s.id, { keepFollow: true });
        } else if (s && state.sel === s.id) {
          renderHeader();
          redrawNoteMarks();
        }
      });
      break;
    }
    case 'tick':
      break;
    case 'subscribed':
      onSubscribed(m);
      break;
    case 'history':
      onHistory(m);
      break;
    case 'ack':
      if (!m.ok) toast('Error: ' + m.error);
      break;
    case 'rec':
      if (ds && ds.ready && m.session === ds.id && m.rec) { tailAppend(m.rec); scheduleRender(); }
      if (m.rec && m.rec.k === 'heap' && m.session === state.sel)
        toast(`Heap snapshot: ${m.rec.nodes ?? '?'} objects, ${fmtBytes(m.rec.size)} (saved ${m.rec.file})`);
      break;
  }
}

/* ---------- devices ---------- */
function setBadge(b, text, cls) {
  b.textContent = text;
  b.className = 'badge ' + cls;
}
const STATE_CLASS = { attached: 'good', connected: 'good', connecting: 'warn', handshake: 'warn', waiting: 'bad', paused: 'muted', disabled: 'muted' };

function renderDevices() {
  const root = $('#devices');
  root.replaceChildren();
  if (!state.devices.length) root.append(el('div', { class: 'card dev-addr' }, 'No devices yet. Add one above, pass --device on the command line, or add a [device:NAME] section to the config file.'));
  for (const d of state.devices) {
    const label = d.state === 'connected' ? 'connected · no targets' :
      d.state === 'waiting' ? `retry in ≤${d.next_retry_s}s` : d.state;
    const pauseTitle = 'Stop recording and release the inspector connection so Epiphany can attach' +
      (d.auto_resume ? ` (recording resumes automatically after ${d.auto_resume} min)` : '');
    const actions = el('div', { class: 'row' },
      d.paused
        ? el('button', { class: 'ghost small rec-btn', title: 'Start recording (keeps recording with the browser closed)', onclick: () => wsSend({ cmd: 'resume', device: d.name }) }, '● Record')
        : el('button', { class: 'ghost small', title: pauseTitle, onclick: () => wsSend({ cmd: 'pause', device: d.name }) }, 'Pause'),
      d.origin === 'runtime' ? el('button', { class: 'ghost small', onclick: () => editDevice(d) }, 'Edit') : null,
      d.origin === 'runtime' ? el('button', { class: 'ghost small', onclick: () => removeDevice(d) }, 'Remove') : null,
      el('button', { class: 'ghost small', onclick: () => { $('#sessFilter').value = d.name; renderSessions(); } }, 'Sessions'));
    const card = el('div', { class: 'card' },
      el('div', { class: 'dev-head' },
        el('span', { class: 'dev-name' }, d.name),
        el('span', { class: 'badge ' + (STATE_CLASS[d.state] || 'muted') }, label)),
      el('div', { class: 'dev-addr' }, `${d.host}:${d.port} · ${d.origin}` + (d.target_match ? ` · filter “${d.target_match}”` : '') +
        (d.reconnects ? ` · ${d.reconnects} reconnects` : '')),
      recLine(d),
      d.last_error && d.state !== 'attached' ? el('div', { class: 'dev-err' }, d.last_error) : null,
      d.caps && !d.caps.includes('memory') ? el('div', { class: 'dev-err' }, 'Memory/CPU tracking not available in this WebKit build') : null,
      ...(d.targets || []).map((t) => el('div', {
        class: 'dev-target', title: t.url,
        onclick: () => { if (t.session) selectSession(t.session, { follow: true }); }
      },
        el('div', { class: 'tn' }, t.name || t.url || t.id),
        el('div', { class: 'tv' },
          `mem ${fmtBytes(t.mem)} (peak ${fmtBytes(t.peak_mem)}) · cpu ${fmtNum(t.cpu)}% · lat ${fmtNum(t.lat_ms)} ms` +
          (t.stalled ? ' · STALLED' : '') + (t.tracking ? '' : ' · waiting for page') +
          (t.missing && t.missing.length ? ` · unavailable: ${t.missing.join(', ')}` : '')))),
      actions);
    root.append(card);
  }
  const f = $('#sessFilter'), cur = f.value;
  const names = state.devices.map((d) => d.name);
  const known = new Set([...names, ...state.sessions.map((s) => s.device)]);
  f.replaceChildren(el('option', { value: '' }, 'All devices'), ...[...known].sort().map((n) => el('option', { value: n }, n)));
  f.value = known.has(cur) ? cur : '';
}

function recLine(d) {
  const policy = (d.auto_record ? 'auto-record' : 'manual') + (d.auto_resume ? ` · auto-resume ${d.auto_resume} min` : '');
  if (!d.enabled) return el('div', { class: 'rec-line' }, 'disabled');
  const liveN = (d.targets || []).filter((t) => t.session).length;
  if (!d.paused && d.state === 'attached' && !liveN)
    return el('div', { class: 'rec-line off', title: 'Inspector is held but this recording was stopped. Restart session to open a new file.' },
      'Session stopped · inspector held', el('span', { class: 'rec-policy' }, ' · ' + policy));
  if (!d.paused) return el('div', { class: 'rec-line on', title: 'Recording to disk on the server, whether or not a browser is open' },
    el('span', { class: 'rec-dot' }), 'Recording', el('span', { class: 'rec-policy' }, ' · ' + policy));
  const left = d.resume_at ? Math.max(0, d.resume_at - Date.now() / 1000) : 0;
  return el('div', { class: 'rec-line off' },
    d.resume_at ? `Paused · resumes in ${left >= 60 ? Math.ceil(left / 60) + ' min' : Math.ceil(left) + ' s'}` : 'Not recording',
    el('span', { class: 'rec-policy' }, ' · ' + policy));
}

async function removeDevice(d) {
  if (!confirm(`Stop monitoring ${d.name} (${d.host})? Recorded sessions are kept.`)) return;
  try { await api('/api/devices/' + encodeURIComponent(d.name), { method: 'DELETE' }); }
  catch (e) { toast(e.message); }
}

async function editDevice(d) {
  const host = prompt(`Host (or host:port) for ${d.name}`, `${d.host}:${d.port}`);
  if (host === null) return;
  const tm = prompt('Target filter (substring of page name/URL; empty = all WebPage targets)', d.target_match || '');
  if (tm === null) return;
  const ar = confirm(`Record ${d.name} automatically whenever the daemon runs?\n\nOK = automatic. Cancel = manual: it keeps whatever Record/Pause state you last chose, across restarts.`);
  const rs = prompt('After pausing, resume recording automatically after how many minutes? (0 = stay paused)', String(d.auto_resume || 0));
  if (rs === null) return;
  const body = { host, target_match: tm, auto_record: ar, auto_resume: Math.max(0, Number(rs) || 0) };
  try { await api('/api/devices/' + encodeURIComponent(d.name), { method: 'PATCH', body: JSON.stringify(body) }); }
  catch (e) { toast(e.message); }
}

function setupAddForm() {
  const form = $('#addForm');
  $('#addToggle').onclick = () => form.classList.toggle('hidden');
  $('#addCancel').onclick = () => form.classList.add('hidden');
  form.onsubmit = async (ev) => {
    ev.preventDefault();
    const fd = new FormData(form);
    const body = { host: fd.get('host').trim() };
    if (fd.get('name').trim()) body.name = fd.get('name').trim();
    if (fd.get('port')) body.port = Number(fd.get('port'));
    if (fd.get('target_match').trim()) body.target_match = fd.get('target_match').trim();
    body.auto_record = fd.get('auto_record') === 'on';
    if (fd.get('auto_resume')) body.auto_resume = Number(fd.get('auto_resume'));
    try {
      await api('/api/devices', { method: 'POST', body: JSON.stringify(body) });
      form.reset();
      form.classList.add('hidden');
      $('#addError').textContent = '';
    } catch (e) { $('#addError').textContent = e.message; }
  };
}

/* ---------- sessions ---------- */
async function loadSessions() {
  try { state.sessions = await api('/api/sessions'); } catch (e) { return; }
  renderSessions();
  renderDevices();
}
const currentEntry = () => state.sessions.find((s) => s.id === state.sel);

function mergeSession(s) {
  if (!s || !s.id) return;
  const i = state.sessions.findIndex((x) => x.id === s.id);
  if (i >= 0) state.sessions[i] = { ...state.sessions[i], ...s };
  else state.sessions.unshift(s);
}

function renderSessions() {
  const filter = $('#sessFilter').value;
  const root = $('#sessions');
  root.replaceChildren();
  const list = state.sessions.filter((s) => !filter || s.device === filter).slice(0, 400);
  if (!list.length) root.append(el('div', { class: 'dev-addr' }, 'No sessions recorded yet.'));
  for (const s of list) {
    const dur = (s.live ? Date.now() / 1000 : s.end) - s.start;
    const nMark = (s.markers || []).length;
    const primary = s.title || `${s.device} · ${fmtDate(s.start)}`;
    const secondary = (s.title ? `${s.device} · ${fmtDate(s.start)} · ` : '') +
      `${s.name || s.url || ''} · ${s.live ? 'live' : s.reason}` +
      (s.peak_mem ? ` · peak ${fmtBytes(s.peak_mem)}` : '') +
      (nMark ? ` · ${nMark} note${nMark === 1 ? '' : 's'}` : '');
    root.append(el('div', { class: 'sess' + (s.id === state.sel ? ' active' : ''), onclick: () => selectSession(s.id, { follow: s.live }) },
      el('div', { class: 's1' },
        el('span', {}, s.live ? el('span', { class: 'live-dot', title: 'live' }) : null, primary),
        el('span', {}, fmtDur(dur))),
      el('div', { class: 's2' }, secondary)));
  }
}

function selectSession(id, opts = {}) {
  flushSessionComment();
  closeNoteEditor();
  cancelPlace();
  const entry = state.sessions.find((s) => s.id === id);
  state.sel = id;
  state.view = null;
  if (!opts.keepFollow) {
    state.follow = !!(opts.follow ?? (entry && entry.live));
    state.span = state.follow ? (state.span || 900) : 0;
  }
  $('#follow').checked = state.follow;
  markSpan();
  $('#empty').classList.add('hidden');
  $('#view').classList.remove('hidden');
  if (!charts.length) buildCharts();
  renderHeader();
  renderSessions();
  selectData(id);
}

function renderHeader() {
  const s = currentEntry();
  if (!s) return;
  if (!$('#vTitle input'))
    $('#vTitle').textContent = s.title || `${s.device} — ${s.name || s.url || 'session'}`;
  const end = s.live ? 'live' : `ended ${fmtDate(s.end)} (${s.reason})`;
  $('#vMeta').textContent = `${s.device}${s.url ? ' · ' + s.url : ''} · started ${fmtDate(s.start)} · ${end} · ${s.id}`;
  $('#rawBtn').href = `/api/sessions/${encodeURIComponent(s.id)}/raw`;
  $('#gcBtn').disabled = $('#snapBtn').disabled = !s.live;
  $('#stopSessBtn').disabled = !s.live;
  $('#restartSessBtn').disabled = !s.device;
  renderNotesPanel();
}

function markSpan() {
  for (const b of document.querySelectorAll('#spans button'))
    b.classList.toggle('on', !state.view && Number(b.dataset.span) === state.span);
}

/* ---------- data: live stream + throttled history backfill ---------- */
// The selected session is subscribed over /ws. Records written after the subscription arrive
// live and go into `tail`; everything older is fetched as history chunks, newest first, one at
// a time and paced to BF.bps so live records never queue behind a big transfer. Chunks
// are downsampled to a resolution that matches the view. Ranges not loaded yet are shaded.
const BF = { buckets: 300,             // buckets per history request
             bps: 256 * 1024 };         // history bytes per second, at most
const TAIL_MAX = 4000, TAIL_KEEP = 2000;  // live points kept raw; older ones are refetched as history
const SER = {
  mem: ['js', 'jit', 'images', 'layers', 'page', 'other', 'total'],
  cpu: ['usage', 'th0', 'th1', 'th2', 'th3', 'th4', 'th5'],
  lat: ['ms'],
  wsr: ['rx_n', 'rx_b', 'tx_n', 'tx_b'],
  script: ['busy_ms'],
};
const MINMAX = { mem: 'total', cpu: 'usage', lat: 'ms', script: 'busy_ms' };
const SER_KEYS = (name) => [...SER[name], ...(MINMAX[name] ? [MINMAX[name] + '_min', MINMAX[name] + '_max'] : [])];

let ds = null;  // data state of the selected session

function emptyPiece(from = -Infinity, to = Infinity) {
  const p = { from, to, events: [], downsampled: false };
  for (const name of Object.keys(SER)) {
    p[name] = { t: [] };
    for (const k of SER_KEYS(name)) p[name][k] = [];
  }
  return p;
}

// A server history response -> piece clipped to [from, to), with uniform columns.
function toPiece(d, from, to) {
  const p = emptyPiece(from, to);
  p.downsampled = !!d.downsampled;
  // map the server's thread columns onto ds.threads
  const thMap = (d.threads || []).map((n) => ds.threads.indexOf(n));
  for (const name of Object.keys(SER)) {
    const src = d[name];
    if (!src) continue;
    const mm = MINMAX[name];
    for (let i = 0; i < src.t.length; i++) {
      const t = src.t[i];
      if (t < from || t >= to) continue;
      p[name].t.push(t);
      for (const k of SER[name]) {
        if (k.startsWith('th')) continue;
        p[name][k].push(src[k] ? src[k][i] : null);
      }
      if (name === 'cpu') {
        const row = [null, null, null, null, null, null];
        thMap.forEach((j, si) => { if (j >= 0 && j < 6 && src['th' + si]) row[j] = src['th' + si][i]; });
        row.forEach((v, j) => p.cpu['th' + j].push(v));
      }
      if (mm) {
        const v = src[mm] ? src[mm][i] : null;
        p[name][mm + '_min'].push(src[mm + '_min'] ? src[mm + '_min'][i] : v);
        p[name][mm + '_max'].push(src[mm + '_max'] ? src[mm + '_max'][i] : v);
      }
    }
  }
  p.events = (d.events || []).filter((e) => e.t >= from && e.t < to);
  return p;
}

function tailAppend(rec) {
  const p = ds.tail, t = rec.t;
  const push = (name, vals) => {
    p[name].t.push(t);
    for (const k of SER_KEYS(name)) p[name][k].push(vals[k] ?? null);
  };
  switch (rec.k) {
    case 'mem': push('mem', { ...rec, total_min: rec.total, total_max: rec.total }); break;
    case 'cpu': {
      const th = rec.threads || [];
      if (!ds.threads) ds.threads = [...th].sort((a, b) => b.u - a.u).slice(0, 6).map((x) => x.n);
      const v = { usage: rec.usage, usage_min: rec.usage, usage_max: rec.usage };
      for (const x of th) { const j = ds.threads.indexOf(x.n); if (j >= 0) v['th' + j] = (v['th' + j] || 0) + x.u; }
      push('cpu', v);
      break;
    }
    case 'lat': push('lat', { ms: rec.ms, ms_min: rec.ms, ms_max: rec.ms }); break;
    case 'wsr': push('wsr', rec); break;
    case 'script': push('script', { busy_ms: rec.busy_ms, busy_ms_min: rec.busy_ms, busy_ms_max: rec.busy_ms }); break;
    case 'ws': break;  // per-frame records are not charted
    default: p.events.push(rec);
  }
  if (t > ds.last) ds.last = t;
  if (rec.k === 'end') ds.live = false;
  if (p.mem.t.length > TAIL_MAX) trimTail();
}

// Keep the live tail bounded: drop its oldest points and move the history boundary forward;
// the dropped range is refetched from the server like any other history.
function trimTail() {
  const p = ds.tail, nb = p.mem.t[p.mem.t.length - TAIL_KEEP];
  for (const name of Object.keys(SER)) {
    const s = p[name];
    let i = 0;
    while (i < s.t.length && s.t[i] < nb) i++;
    for (const k of Object.keys(s)) s[k] = s[k].slice(i);
  }
  p.events = p.events.filter((e) => e.t >= nb);
  const ob = ds.boundary;
  ds.boundary = nb;
  const g = ds.gen;
  if (g && g.hi >= ob) { g.todo.unshift([ob, nb]); g.hi = nb; g.total += nb - ob; pump(); }
}

function selectData(id) {
  if (ds && ds.gen) clearTimeout(ds.gen.timer);
  ds = { id, ready: false, live: false, start: NaN, last: NaN, boundary: NaN, threads: null, gen: null,
         prev: null, tail: emptyPiece(), subReq: 0 };
  state.data = null;
  subscribe();
}

function subscribe() {
  if (!ds || !ws || ws.readyState !== 1) return;  // (re)sent from ws.onopen
  ds.subReq = ++reqSeq;
  ws.send(JSON.stringify({ cmd: 'subscribe', session: ds.id, req: ds.subReq }));
}

function onSubscribed(m) {
  if (!ds || m.session !== ds.id || m.req !== ds.subReq) return;
  if (m.error) { toast(`Session ${m.session}: ${m.error}`); return; }
  Object.assign(ds, { ready: true, live: m.live, start: m.start, last: Math.max(m.last, ds.last || -Infinity),
                      boundary: m.last + 5e-4 });
  planView();
  scheduleRender();
}

function viewWindow() {
  if (state.view) return [state.view.from, state.view.to];
  const end = ds.last;
  return state.span > 0 ? [end - state.span, end] : [ds.start, end];
}

// Make sure the history behind the current view is (being) loaded at a fitting resolution.
function planView() {
  if (!ds || !ds.ready) return;
  const [a, b] = viewWindow();
  const px = Math.max(300, ($('#cMem').clientWidth || 1000) - 140);
  const res = Math.pow(2, Math.ceil(Math.log2(Math.max((b - a) / px, 1 / 16))));
  const lo = Math.max(a, ds.start), hi = Math.min(b, ds.boundary);
  let g = ds.gen;
  if (!g || g.res !== res) {
    if (g) {
      // keep what is loaded (at the old resolution) on screen until the new chunks replace it,
      // but only around the view so repeated zooming can't accumulate data without bound
      clearTimeout(g.timer);
      const w = b - a;
      ds.prev = composePieces(a - w, Math.min(b + w, ds.boundary), true);
    }
    g = ds.gen = { res, lo: hi, hi, todo: [], chunks: [], inflight: null, timer: 0, total: 0 };
  }
  if (hi > g.hi) { g.todo.unshift([g.hi, hi]); g.total += hi - g.hi; g.hi = hi; }
  if (lo < g.lo) { g.todo.push([lo, g.lo]); g.total += g.lo - lo; g.lo = lo; }
  pump();
}

function pump() {
  const g = ds && ds.gen;
  if (!g || g.inflight || g.timer || !ws || ws.readyState !== 1) return;
  while (g.todo.length && g.todo[0][1] - g.todo[0][0] < 1e-6) g.todo.shift();
  const iv = g.todo[0];
  if (!iv) { scheduleRender(); return; }
  const to = iv[1];
  const from = Math.max(iv[0], Math.floor((to - BF.buckets * g.res) / g.res) * g.res);
  g.inflight = { from, to, req: ++reqSeq };
  ws.send(JSON.stringify({ cmd: 'history', session: ds.id, from, to, req: g.inflight.req,
    points: Math.max(1, Math.round((to - from) / g.res)), threads: ds.threads || undefined }));
}

function onHistory(m) {
  const g = ds && ds.gen;
  if (!g || !g.inflight || m.req !== g.inflight.req || m.session !== ds.id) return;  // stale
  const { from, to } = g.inflight;
  g.inflight = null;
  if (m.error) { toast('Loading history failed: ' + m.error); g.todo = []; scheduleRender(); return; }
  if (!ds.threads) ds.threads = m.data.threads || [];
  g.chunks.push(toPiece(m.data, from, to));
  const iv = g.todo[0];
  if (iv) iv[1] = Math.min(iv[1], from);
  scheduleRender();
  // pace the backfill: at most BACKFILL_BPS, and always leave room for live records
  g.timer = setTimeout(() => { g.timer = 0; pump(); }, Math.max(40, 1000 * m._bytes / BF.bps));
}

function pendingRanges() {
  if (!ds) return [];
  if (!ds.ready) return state.data ? [state.data.range] : [];
  const g = ds.gen;
  return g ? g.todo.filter((iv) => iv[1] - iv[0] > 1e-6) : [];
}

function backfillProgress() {
  const g = ds && ds.gen;
  if (!g || !g.total) return 1;
  const left = g.todo.reduce((s, iv) => s + Math.max(0, iv[1] - iv[0]), 0);
  return Math.max(0, Math.min(1, 1 - left / g.total));
}

// Merge the pieces covering [a, b): previous-resolution data where the current generation has
// nothing yet, the current generation's chunks, then the live tail.
function composePieces(a, b, histOnly = false) {
  const g = ds.gen;
  const covered = (t) => g && g.chunks.some((c) => t >= c.from && t < c.to);
  const parts = [];
  if (ds.prev) parts.push([ds.prev, (t) => t < ds.boundary && !covered(t)]);
  if (g) for (const c of g.chunks) parts.push([c, () => true]);
  if (!histOnly) parts.push([ds.tail, (t) => t >= ds.boundary]);
  const out = emptyPiece(a, b);
  for (const name of Object.keys(SER)) {
    const keys = SER_KEYS(name);
    const rows = [];
    for (const [p, ok] of parts) {
      const s = p[name];
      for (let i = 0; i < s.t.length; i++) {
        const t = s.t[i];
        if (t < a || t >= b || !ok(t)) continue;
        rows.push([t, ...keys.map((k) => s[k][i])]);
      }
    }
    rows.sort((x, y) => x[0] - y[0]);
    out[name].t = rows.map((r) => r[0]);
    keys.forEach((k, j) => { out[name][k] = rows.map((r) => r[j + 1]); });
  }
  for (const [p, ok] of parts) for (const e of p.events) if (e.t >= a && e.t < b && ok(e.t)) out.events.push(e);
  out.events.sort((x, y) => x.t - y.t);
  out.downsampled = parts.some(([p]) => p.downsampled);
  return out;
}

function compose() {
  const [a, b] = viewWindow();
  const g = ds.gen, pad = (g ? g.res : 1) * 2;
  const p = composePieces(a - pad, b + pad);
  if (p.events.length > 5000) p.events = p.events.slice(-5000);
  const mm = (name) => { if (!p.downsampled) { delete p[name][MINMAX[name] + '_min']; delete p[name][MINMAX[name] + '_max']; } };
  ['mem', 'cpu', 'lat', 'script'].forEach(mm);
  return { ...p, id: ds.id, live: ds.live, range: [a, b], full: [ds.start, ds.last], threads: ds.threads || [] };
}

let renderTimer = 0;
function scheduleRender() {
  if (renderTimer) return;
  renderTimer = setTimeout(() => {
    renderTimer = 0;
    if (!ds || !ds.ready) return;
    planView();  // follow-live windows move; "All" may need a coarser resolution
    state.data = compose();
    render();
  }, 200);
}

/* ---------- charts ---------- */
const MEM_KEYS = [['js', 'JavaScript', '--c1'], ['jit', 'JIT', '--c4'], ['images', 'Images', '--c3'],
  ['layers', 'Layers', '--c2'], ['page', 'Page', '--c5'], ['other', 'Other', '--c6']];
const THREAD_COLORS = ['--c2', '--c3', '--c4', '--c5', '--c6', '--c7'];
let progScale = false;

function setView(from, to) {
  if (from === null) {
    state.view = null;
    state.span = 0;
  } else {
    const full = state.data ? state.data.full : null;
    if (full) {
      const w = to - from, fw = full[1] - full[0];
      if (w >= fw) {
        // Window wider than the data (e.g. a 15m span with 3m recorded): keep that width rather
        // than stretching the data, but never zoom out past the widest of the data, the
        // current window / selected span, and keep all the data inside it.
        const x = charts[0] && charts[0].scales.x;
        const cap = Math.max(fw, state.span || 0, x && x.max > x.min ? x.max - x.min : fw);
        if (w > cap) { const mid = (from + to) / 2; from = mid - cap / 2; to = mid + cap / 2; }
        if (from > full[0]) { to -= from - full[0]; from = full[0]; }
        if (to < full[1]) { from += full[1] - to; to = full[1]; }
      } else {  // don't pan beyond the data
        if (from < full[0]) { to += full[0] - from; from = full[0]; }
        if (to > full[1]) { from -= to - full[1]; to = full[1]; }
      }
    }
    state.view = { from, to };
  }
  state.follow = false;
  $('#follow').checked = false;
  markSpan();
  if (state.view) applyX(state.view.from, state.view.to);
  planView();
  scheduleRender();
}

function applyX(min, max) {
  progScale = true;
  for (const u of charts) u.setScale('x', { min, max });
  progScale = false;
}

function markersPlugin() {
  return {
    hooks: {
      draw: (u) => {
        const d = state.data;
        const ctx = u.ctx, { left, top, width, height } = u.bbox;
        ctx.save();
        ctx.beginPath();
        ctx.rect(left, top, width, height);
        ctx.clip();
        for (const e of (d && d.events) || []) {
          if (!MARKER_KINDS.includes(e.k) || state.hiddenKinds.has(e.k)) continue;
          let color, full = true, dash = null;
          switch (e.k) {
            case 'gc': color = cssv('--ev-gc'); full = e.type === 'full'; break;
            case 'pressure': color = cssv('--ev-pressure'); break;
            case 'console': if (e.level !== 'error') continue; color = cssv('--ev-error'); break;
            case 'stall': color = cssv('--ev-stall'); dash = [4, 3]; break;
            case 'nav': color = cssv('--ev-nav'); break;
            case 'heap': color = cssv('--ev-heap'); break;
            default: color = cssv('--ev-ws'); dash = [2, 3];
          }
          const x = Math.round(u.valToPos(e.t, 'x', true)) + 0.5;
          if (x < left || x > left + width) continue;
          ctx.strokeStyle = color;
          ctx.globalAlpha = full ? 0.8 : 0.35;
          ctx.lineWidth = devicePixelRatio;
          ctx.setLineDash(dash ? dash.map((v) => v * devicePixelRatio) : []);
          ctx.beginPath();
          const y0 = full ? top : top + height * 0.85;
          ctx.moveTo(x, y0);
          ctx.lineTo(x, top + height);
          ctx.stroke();
        }
        drawNoteLines(u);
        ctx.restore();
        layoutNoteHits(u);
      },
    },
  };
}

function drawNoteLines(u) {
  const s = currentEntry();
  const marks = s && s.markers;
  if (!marks || !marks.length) return;
  const ctx = u.ctx, { left, top, width, height } = u.bbox;
  const active = noteUI.open && noteUI.open.id;
  for (const m of marks) {
    const x = Math.round(u.valToPos(m.at, 'x', true)) + 0.5;
    if (x < left - 1 || x > left + width + 1) continue;
    ctx.strokeStyle = cssv('--ev-note');
    ctx.globalAlpha = m.id === active ? 1 : 0.9;
    ctx.lineWidth = (m.id === active ? 2 : 1.5) * devicePixelRatio;
    ctx.setLineDash([5 * devicePixelRatio, 4 * devicePixelRatio]);
    ctx.beginPath();
    ctx.moveTo(x, top);
    ctx.lineTo(x, top + height);
    ctx.stroke();
  }
  ctx.setLineDash([]);
  ctx.globalAlpha = 1;
}

function layoutNoteHits(u) {
  let layer = u.over.querySelector('.note-layer');
  if (!layer) {
    layer = el('div', { class: 'note-layer' });
    u.over.append(layer);
  }
  const s = currentEntry();
  const marks = (s && s.markers) || [];
  const cssW = u.over.clientWidth;
  const preview = layer.querySelector('.note-preview');
  layer.replaceChildren(...marks.map((m) => {
    const x = u.valToPos(m.at, 'x');
    if (x < -6 || x > cssW + 6) return null;
    const hit = el('div', {
      class: 'note-hit' + (noteUI.open && noteUI.open.id === m.id ? ' active' : ''),
      style: `left:${x}px`,
      'data-id': m.id,
      onmouseenter: (ev) => showNoteTip(m, ev),
      onmousemove: (ev) => showNoteTip(m, ev),
      onmouseleave: hideNoteTip,
      onclick: (ev) => { ev.preventDefault(); ev.stopPropagation(); openNoteEditor(m, ev); },
    });
    return hit;
  }).filter(Boolean));
  if (preview) layer.append(preview);
  layoutPlacePreview(u);
}

function chartTimeAtEvent(u, e) {
  const rect = u.over.getBoundingClientRect();
  return u.posToVal(e.clientX - rect.left, 'x');
}

function notesReadyHook(u) {
  u.over.addEventListener('mousedown', (e) => {
    if (noteUI.mode !== 'place' && noteUI.mode !== 'move' && !e.altKey) return;
    e.preventDefault();
    e.stopPropagation();
  }, true);
  u.over.addEventListener('mousemove', (e) => {
    if (noteUI.mode !== 'place' && noteUI.mode !== 'move') return;
    noteUI.hoverAt = chartTimeAtEvent(u, e);
    for (const c of charts) layoutPlacePreview(c);
  });
  u.over.addEventListener('mouseleave', () => {
    if (noteUI.mode !== 'place' && noteUI.mode !== 'move') return;
    noteUI.hoverAt = NaN;
    for (const c of charts) layoutPlacePreview(c);
  });
  u.over.addEventListener('click', (e) => {
    const placing = noteUI.mode === 'place' || noteUI.mode === 'move';
    if (!placing && !e.altKey) return;
    e.preventDefault();
    e.stopPropagation();
    finishPlace(chartTimeAtEvent(u, e), { repeat: placing && noteUI.mode === 'place', viaAlt: e.altKey && !placing });
  });
}

function layoutPlacePreview(u) {
  if (!u || !u.over) return;
  let layer = u.over.querySelector('.note-layer');
  if (!layer) {
    layer = el('div', { class: 'note-layer' });
    u.over.append(layer);
  }
  let p = layer.querySelector('.note-preview');
  if (!p) {
    p = el('div', { class: 'note-preview hidden' });
    layer.append(p);
  }
  const show = (noteUI.mode === 'place' || noteUI.mode === 'move') && isFinite(noteUI.hoverAt);
  p.classList.toggle('hidden', !show);
  if (show) p.style.left = u.valToPos(noteUI.hoverAt, 'x') + 'px';
}

function redrawNoteMarks() {
  for (const u of charts) u.redraw(false, false);
}

// Wheel over a chart: plain = scroll the page (left alone), Ctrl/Cmd = zoom around the
// cursor (trackpad pinch arrives as Ctrl+wheel too), Shift = pan in time.
const WHEEL_PX = { 0: 1, 1: 16, 2: 400 };  // deltaMode: pixels, lines, pages
let wheelHintTimer = 0;
function showWheelHint(u) {
  let h = u.root.querySelector('.wheel-hint');
  if (!h) {
    h = el('div', { class: 'wheel-hint' }, 'Ctrl + scroll to zoom · Shift + scroll to pan');
    u.over.append(h);
  }
  for (const c of document.querySelectorAll('.wheel-hint.show')) if (c !== h) c.classList.remove('show');
  h.classList.add('show');
  clearTimeout(wheelHintTimer);
  wheelHintTimer = setTimeout(() => h.classList.remove('show'), 1200);
}

// Shades the time ranges whose history is still being backfilled (beneath the series), and
// labels the largest one on the memory chart.
function backfillPlugin(label) {
  const ranges = (u) => {
    const out = [];
    for (const [a, b] of pendingRanges()) {
      const x0 = Math.max(u.bbox.left, u.valToPos(a, 'x', true)), x1 = Math.min(u.bbox.left + u.bbox.width, u.valToPos(b, 'x', true));
      if (x1 - x0 >= 1) out.push([x0, x1]);
    }
    return out;
  };
  return {
    hooks: {
      drawClear: (u) => {
        const rs = ranges(u);
        if (!rs.length) return;
        const ctx = u.ctx, { top, height } = u.bbox;
        ctx.save();
        ctx.fillStyle = cssv('--backfill');
        ctx.strokeStyle = cssv('--backfill-edge');
        ctx.lineWidth = 1;
        for (const [x0, x1] of rs) {
          ctx.fillRect(x0, top, x1 - x0, height);
          ctx.beginPath();  // diagonal hatching
          ctx.rect(x0, top, x1 - x0, height);
          ctx.clip();
          ctx.globalAlpha = 0.35;
          for (let x = x0 - height; x < x1; x += 14) { ctx.moveTo(x, top + height); ctx.lineTo(x + height, top); }
          ctx.stroke();
          ctx.restore();
          ctx.save();
          ctx.fillStyle = cssv('--backfill');
          ctx.strokeStyle = cssv('--backfill-edge');
        }
        ctx.restore();
      },
      draw: (u) => {
        if (!label) return;
        const rs = ranges(u);
        if (!rs.length) return;
        const [x0, x1] = rs.reduce((m, r) => (r[1] - r[0] > m[1] - m[0] ? r : m));
        if (x1 - x0 < 90) return;
        const ctx = u.ctx;
        ctx.save();
        ctx.font = `${12 * devicePixelRatio}px system-ui, sans-serif`;
        ctx.fillStyle = cssv('--warn');
        ctx.textAlign = 'center';
        ctx.fillText('loading history…', (x0 + x1) / 2, u.bbox.top + 18 * devicePixelRatio);
        ctx.restore();
      },
    },
  };
}

function wheelZoomPlugin() {
  return {
    hooks: {
      ready: (u) => {
        u.over.addEventListener('wheel', (e) => {
          if (!state.data) return;
          const zoom = e.ctrlKey || e.metaKey, pan = e.shiftKey && !zoom;
          if (!zoom && !pan) {  // let the page scroll
            if (Math.abs(e.deltaY) > Math.abs(e.deltaX)) showWheelHint(u);
            return;
          }
          e.preventDefault();
          const k = WHEEL_PX[e.deltaMode] || 1;
          const { min, max } = u.scales.x;
          if (zoom) {
            const rect = u.over.getBoundingClientRect();
            const xv = u.posToVal(e.clientX - rect.left, 'x');
            // proportional to the wheel distance, so trackpads and notched wheels feel alike
            const f = Math.min(4, Math.max(0.25, Math.exp(e.deltaY * k * 0.0025)));
            setView(xv - (xv - min) * f, xv + (max - xv) * f);
          } else {
            // Shift+wheel arrives as deltaX in some browsers, deltaY in others
            const d = (Math.abs(e.deltaX) > Math.abs(e.deltaY) ? e.deltaX : e.deltaY) * k;
            const dt = (d / u.over.clientWidth) * (max - min);
            setView(min + dt, max + dt);
          }
        }, { passive: false });
        u.over.addEventListener('dblclick', () => setView(null));
        notesReadyHook(u);
      },
    },
  };
}

function baseOpts(height, series, axes, isMem = false) {
  const axis = cssv('--axis'), grid = cssv('--grid');
  const ax = (o = {}) => ({ stroke: axis, grid: { stroke: grid, width: 1 }, ticks: { stroke: grid, width: 1 }, ...o });
  // Identical left/right gutters on every chart keep the plot areas (and the synced
  // cursor / event markers) vertically aligned.
  axes = axes.map((a, i) => ({ ...a, size: i === 0 ? 76 : 56 }));
  if (axes.length < 2) axes.push({ side: 1, size: 56, values: () => [], grid: { show: false }, ticks: { show: false } });
  return {
    width: Math.max(300, $('#cMem').clientWidth || 800),
    height,
    series: [{}, ...series],
    axes: [ax(), ...axes.map(ax)],
    scales: { x: { time: true } },
    cursor: {
      sync: { key: 'ewd', setSeries: false },
      drag: { x: true, y: false, setScale: false },
      bind: { dblclick: () => null },
    },
    legend: { live: true },
    plugins: [backfillPlugin(isMem), markersPlugin(), wheelZoomPlugin()],
    hooks: {
      setSelect: [(u) => {
        if (noteUI.mode === 'place' || noteUI.mode === 'move') {
          u.setSelect({ left: 0, width: 0, top: 0, height: 0 }, false);
          return;
        }
        if (u.select.width < 4) return;
        const a = u.posToVal(u.select.left, 'x'), b = u.posToVal(u.select.left + u.select.width, 'x');
        u.setSelect({ left: 0, width: 0, top: 0, height: 0 }, false);
        setView(a, b);
      }],
    },
  };
}

function line(label, colorVar, extra = {}) {
  return { label, stroke: cssv(colorVar), width: 1.5, points: { show: false }, spanGaps: false, ...extra };
}

// Memory series hold cumulative values for stacking; legend shows the raw category value.
let memRaw = [];
function buildCharts() {
  for (const u of charts) u.destroy();
  charts = [];
  const bytesAxis = { values: (u, sp) => sp.map((v) => fmtBytes(v, 0)), size: 70 };
  const memSeries = MEM_KEYS.map(([k, label, c], i) => ({
    ...line(label, c, { fill: cssv(c) + '55', width: 1 }),
    value: (u, v, si, di) => (di === null || di === undefined) ? '–' : fmtBytes(memRaw[i] && memRaw[i][di]),
  }));
  memSeries.push(line('Total', '--text', { width: 1.5, value: (u, v) => fmtBytes(v) }));
  memSeries.push(line('Total (max in bucket)', '--text', { width: 1, dash: [3, 3], value: (u, v) => fmtBytes(v), show: true }));
  const memOpts = baseOpts(260, memSeries, [bytesAxis], true);
  memOpts.bands = MEM_KEYS.slice(1).map((_, i) => ({ series: [i + 2, i + 1] }));
  charts.push(new uPlot(memOpts, [[], ...memSeries.map(() => [])], $('#cMem')));

  const cpuSeries = [line('Total %', '--c1', { width: 2, value: (u, v) => fmtNum(v) + '%' }),
    ...THREAD_COLORS.map((c, i) => line(`thread ${i + 1}`, c, { width: 1, value: (u, v) => fmtNum(v) + '%' }))];
  charts.push(new uPlot(baseOpts(200, cpuSeries, [{ values: (u, sp) => sp.map((v) => v + '%'), size: 50 }]),
    [[], ...cpuSeries.map(() => [])], $('#cCpu')));

  const latSeries = [line('Latency', '--c3', { value: (u, v) => fmtNum(v, 2) + ' ms' }),
    line('Latency (max in bucket)', '--c3', { width: 1, dash: [3, 3], value: (u, v) => fmtNum(v, 2) + ' ms' })];
  charts.push(new uPlot(baseOpts(150, latSeries, [{ values: (u, sp) => sp.map((v) => v + ' ms'), size: 60 }]),
    [[], [], []], $('#cLat')));

  const wsSeries = [line('RX frames/s', '--c2', { value: (u, v) => fmtNum(v) }),
    line('TX frames/s', '--c4', { value: (u, v) => fmtNum(v) }),
    line('RX KB/s', '--c3', { scale: 'kb', width: 1, dash: [4, 2], value: (u, v) => fmtNum(v) })];
  const wsOpts = baseOpts(170, wsSeries, [{ size: 50 }, { scale: 'kb', side: 1, size: 50, grid: { show: false } }]);
  wsOpts.scales.kb = { auto: true };
  charts.push(new uPlot(wsOpts, [[], [], [], []], $('#cWs')));

  const scSeries = [line('Busy ms/s', '--c5', { value: (u, v) => fmtNum(v, 1) })];
  charts.push(new uPlot(baseOpts(140, scSeries, [{ size: 50 }]), [[], []], $('#cScript')));
}

const nz = (a) => (a || []);
function render() {
  const d = state.data;
  if (!d) return;
  const [cMem, cCpu, cLat, cWs, cSc] = charts;

  // memory: cumulative stack
  const m = d.mem;
  memRaw = MEM_KEYS.map(([k]) => nz(m[k]));
  const n = m.t.length;
  const cum = [];
  let acc = new Array(n).fill(0);
  for (const raw of memRaw) {
    acc = acc.map((v, i) => v + (raw[i] || 0));
    cum.push(acc.map((v, i) => (raw[i] === null || raw[i] === undefined) && m.total[i] === null ? null : v));
  }
  cMem.setData([m.t, ...cum, nz(m.total), m.total_max || new Array(n).fill(null)], false);
  cMem.setSeries(MEM_KEYS.length + 2, { show: !!m.total_max });

  const c = d.cpu;
  const threads = d.threads || [];
  const thData = THREAD_COLORS.map((_, i) => i < threads.length ? nz(c['th' + i]) : new Array(c.t.length).fill(null));
  cCpu.setData([c.t, nz(c.usage), ...thData], false);
  THREAD_COLORS.forEach((_, i) => {
    const lbl = cCpu.root.querySelectorAll('.u-legend .u-series')[i + 2];
    if (lbl) {
      const name = threads[i] || '';
      $('.u-label', lbl).textContent = name;
      lbl.style.display = name ? '' : 'none';
    }
  });

  cLat.setData([d.lat.t, nz(d.lat.ms), d.lat.ms_max || new Array(d.lat.t.length).fill(null)], false);
  cLat.setSeries(2, { show: !!d.lat.ms_max });

  const w = d.wsr;
  cWs.setData([w.t, nz(w.rx_n), nz(w.tx_n), nz(w.rx_b).map((v) => v === null ? null : v / 1000)], false);

  const hasScript = d.script.t.length > 0;
  $('#scriptBox').classList.toggle('hidden', !hasScript);
  if (hasScript) cSc.setData([d.script.t, nz(d.script.busy_ms)], false);

  applyX(d.range[0], d.range[1]);
  const pend = pendingRanges().length > 0, bf = $('#backfill');
  bf.classList.toggle('hidden', !pend);
  if (pend) bf.textContent = `loading history ${Math.floor(backfillProgress() * 100)}%`;
  renderStats();
  renderEventsThrottled();
}

// The events table can hold thousands of rows: rebuild it only when its content changed, and
// at most once a second while live data streams in.
let evSig = '', evTimer = 0, evLast = 0;
function renderEventsThrottled() {
  const d = state.data, last = d.events.length ? d.events[d.events.length - 1] : null;
  const sig = `${d.id}|${d.events.length}|${last ? last.t : ''}|${d.events.length ? d.events[0].t : ''}`;
  if (sig === evSig) return;
  const wait = 1000 - (Date.now() - evLast);
  if (wait > 0) { if (!evTimer) evTimer = setTimeout(() => { evTimer = 0; if (state.data) renderEventsThrottled(); }, wait); return; }
  evSig = sig;
  evLast = Date.now();
  renderEvents();
}

function renderStats() {
  const d = state.data;
  const maxOf = (a) => a.reduce((m, v) => (v !== null && v > m ? v : m), -Infinity);
  const avgOf = (a) => { let s = 0, k = 0; for (const v of a) if (v !== null && v !== undefined) { s += v; k++; } return k ? s / k : NaN; };
  const last = (a) => { for (let i = a.length - 1; i >= 0; i--) if (a[i] !== null) return a[i]; return NaN; };
  const tot = d.mem.total_max || d.mem.total;
  const gcs = d.events.filter((e) => e.k === 'gc');
  const gcFull = gcs.filter((e) => e.type === 'full').length;
  const gcTime = gcs.reduce((s, e) => s + (e.dur_ms || 0), 0);
  const errs = d.events.filter((e) => e.k === 'console' && e.level === 'error').length;
  const stalls = d.events.filter((e) => e.k === 'stall').length;
  const items = [
    ['Range', (() => {
      const win = d.range[1] - d.range[0];
      const have = Math.max(0, Math.min(d.range[1], d.full[1]) - Math.max(d.range[0], d.full[0]));
      return have < win * 0.98 ? `${fmtDur(win)} (${fmtDur(have)} data)` : fmtDur(win);
    })()],
    ['Memory now', fmtBytes(last(d.mem.total))],
    ['Memory peak', fmtBytes(maxOf(tot))],
    ['JS heap peak', fmtBytes(maxOf(d.mem.js))],
    ['CPU avg / max', `${fmtNum(avgOf(d.cpu.usage), 0)} / ${fmtNum(maxOf(d.cpu.usage_max || d.cpu.usage), 0)}%`],
    ['Latency max', fmtNum(maxOf(d.lat.ms_max || d.lat.ms), 1) + ' ms'],
    ['GCs (full)', `${gcs.length} (${gcFull}) · ${fmtNum(gcTime, 0)} ms`],
    ['WS RX avg', fmtNum(avgOf(d.wsr.rx_n), 1) + ' fr/s'],
    ['Errors / stalls', `${errs} / ${stalls}`],
  ];
  $('#stats').replaceChildren(...items.map(([k, v]) => el('div', { class: 'stat' }, el('div', { class: 'k' }, k), el('div', { class: 'v' }, v))));
}

function evDetail(e) {
  switch (e.k) {
    case 'gc': return `${e.type} collection, ${fmtNum(e.dur_ms, 2)} ms`;
    case 'pressure': return `memory pressure (${e.severity})`;
    case 'console': return `[${e.level}] ${e.text || ''}` + (e.url ? ` — ${e.url}${e.line ? ':' + e.line : ''}` : '') + (e.repeat ? ` ×${e.repeat}` : '');
    case 'ws_open': return `opened ${e.url || e.req}`;
    case 'ws_close': return `closed ${e.url || e.req}`;
    case 'ws_err': return `error ${e.err || ''} (${e.req})`;
    case 'ws_hs': return `handshake ${e.status} (${e.req})`;
    case 'net':
      if (e.ph === 'start') return `${e.method || ''} ${e.url || ''}`;
      if (e.ph === 'resp') return `response ${e.status} ${e.mime || ''} (${e.req})`;
      if (e.ph === 'done') return `finished ${e.size !== undefined ? fmtBytes(e.size) : ''} (${e.req})`;
      return `failed: ${e.err || ''}${e.canceled ? ' (canceled)' : ''} (${e.req})`;
    case 'nav': return `navigation: page target ${e.from} → ${e.to} (new web process)`;
    case 'note': return e.msg;
    case 'stall': return `main thread not responding for ${fmtNum(e.after_s, 0)} s`;
    case 'stall_end': return `main thread responsive again (ping took ${fmtNum(e.ms / 1000, 1)} s)`;
    case 'heap': return `heap snapshot: ${e.nodes ?? '?'} objects, ${fmtBytes(e.size)}; top: ` +
      (e.top || []).slice(0, 5).map((c) => `${c.c} ${fmtBytes(c.s)} (${c.n})`).join(', ') + ` — ${e.file}`;
    case 'info': return `target renamed: ${e.name} ${e.url}`;
    case 'end': return `session ended: ${e.reason}`;
    default: return JSON.stringify(e);
  }
}

function renderEvents() {
  const d = state.data;
  const kinds = [...new Set(d.events.map((e) => e.k))].sort();
  const box = $('#evKinds');
  box.replaceChildren(...kinds.map((k) => el('label', {},
    el('input', { type: 'checkbox', checked: !state.hiddenKinds.has(k), onchange: (ev) => {
      if (ev.target.checked) state.hiddenKinds.delete(k); else state.hiddenKinds.add(k);
      renderEvents();
      for (const u of charts) u.redraw(false, false);
    } }), k)));
  const rows = d.events.filter((e) => !state.hiddenKinds.has(e.k));
  const shown = rows.slice(-2000).reverse();
  $('#evCount').textContent = `(${rows.length}${d.events_truncated ? '+, truncated' : ''}${rows.length > shown.length ? `, newest ${shown.length} shown` : ''})`;
  const colorFor = { gc: '--ev-gc', pressure: '--ev-pressure', stall: '--ev-stall', nav: '--ev-nav', heap: '--ev-heap', console: '--ev-error' };
  $('#evBody').replaceChildren(...shown.map((e) => el('tr', { onclick: () => setView(e.t - 30, e.t + 30), title: 'Zoom to ±30 s' },
    el('td', {}, fmtClock(e.t, true)),
    el('td', {}, el('span', { class: 'kind', style: colorFor[e.k] && (e.k !== 'console' || e.level === 'error') ? `color: var(${colorFor[e.k]})` : null }, e.k)),
    el('td', {}, evDetail(e)))));
}

/* ---------- session rename + notes ---------- */
const noteUI = { mode: null, moveId: null, open: null, hoverAt: NaN, repeat: false,
  commentTimer: 0, commentDirty: false };

function freezeView() {
  if (!state.follow) return;
  state.follow = false;
  $('#follow').checked = false;
}

function sessApi(id) {
  return '/api/sessions/' + encodeURIComponent(id);
}

async function patchSession(body) {
  const s = currentEntry();
  if (!s) return;
  try {
    const j = await api(sessApi(s.id), { method: 'PATCH', body: JSON.stringify(body) });
    mergeSession(j);
    renderSessions();
    renderHeader();
    redrawNoteMarks();
    return j;
  } catch (e) { toast(e.message); }
}

function renderNotesPanel() {
  const s = currentEntry();
  const ta = $('#sessComment');
  if (!s) return;
  if (document.activeElement !== ta && !noteUI.commentDirty)
    ta.value = s.comment || '';
  const list = $('#noteList');
  const marks = [...(s.markers || [])].sort((a, b) => a.at - b.at);
  const head = $('#noteListHead');
  head.classList.toggle('hidden', !marks.length);
  head.textContent = marks.length ? `Timestamp notes (${marks.length})` : 'Timestamp notes';
  if (!marks.length) {
    list.replaceChildren();
    return;
  }
  list.replaceChildren(...marks.map((m) => el('div', {
    class: 'note-item',
    title: 'Open this timestamp comment',
    onclick: (ev) => { ev.stopPropagation(); setView(m.at - 30, m.at + 30); openNoteEditor(m, ev); },
  },
    el('span', { class: 'mark' }),
    el('span', { class: 't' }, fmtClock(m.at, true)),
    el('span', { class: 'txt' }, m.text))));
}

function startTitleEdit() {
  const s = currentEntry();
  if (!s || $('#vTitle input')) return;
  const cur = s.title || '';
  const inp = el('input', {
    value: cur, maxlength: '200',
    placeholder: `${s.device} — ${s.name || s.url || 'session'}`,
    onclick: (ev) => ev.stopPropagation(),
  });
  $('#vTitle').replaceChildren(inp);
  inp.focus();
  inp.select();
  const finish = async (save) => {
    if (!$('#vTitle input')) return;
    const next = inp.value.trim();
    $('#vTitle').textContent = next || `${s.device} — ${s.name || s.url || 'session'}`;
    if (save && next !== (s.title || ''))
      await patchSession({ title: next });
    else
      renderHeader();
  };
  inp.onkeydown = (ev) => {
    if (ev.key === 'Enter') { ev.preventDefault(); finish(true); }
    if (ev.key === 'Escape') { ev.preventDefault(); finish(false); }
  };
  inp.onblur = () => finish(true);
}

function flushSessionComment() {
  clearTimeout(noteUI.commentTimer);
  noteUI.commentTimer = 0;
  if (!noteUI.commentDirty) return;
  const s = currentEntry();
  const ta = $('#sessComment');
  if (!s || !ta) return;
  noteUI.commentDirty = false;
  const next = ta.value;
  if ((s.comment || '') === next) return;
  patchSession({ comment: next });
}

function scheduleCommentSave() {
  noteUI.commentDirty = true;
  clearTimeout(noteUI.commentTimer);
  noteUI.commentTimer = setTimeout(flushSessionComment, 700);
}

function showNoteTip(m, ev) {
  if (noteUI.open && noteUI.open.id === m.id) { hideNoteTip(); return; }
  const tip = $('#noteTip');
  tip.textContent = m.text;
  tip.classList.remove('hidden');
  const pad = 12;
  let x = ev.clientX + 12, y = ev.clientY + 16;
  requestAnimationFrame(() => {
    const r = tip.getBoundingClientRect();
    if (x + r.width > innerWidth - pad) x = ev.clientX - r.width - 12;
    if (y + r.height > innerHeight - pad) y = ev.clientY - r.height - 12;
    tip.style.left = Math.max(pad, x) + 'px';
    tip.style.top = Math.max(pad, y) + 'px';
  });
}
function hideNoteTip() { $('#noteTip').classList.add('hidden'); }

function positionEditor(ev) {
  const box = $('#noteEditor');
  const pad = 12;
  let x = (ev && ev.clientX) || innerWidth / 2;
  let y = (ev && ev.clientY) || 120;
  box.classList.remove('hidden');
  const r = box.getBoundingClientRect();
  if (x + r.width > innerWidth - pad) x = innerWidth - r.width - pad;
  if (y + r.height > innerHeight - pad) y = innerHeight - r.height - pad;
  box.style.left = Math.max(pad, x) + 'px';
  box.style.top = Math.max(pad, y) + 'px';
}

function closeNoteEditor() {
  noteUI.open = null;
  $('#noteEditor').classList.add('hidden');
  hideNoteTip();
  redrawNoteMarks();
}

function openNoteEditor(m, ev) {
  hideNoteTip();
  noteUI.open = { ...m };
  $('#noteEdText').value = m.text || '';
  $('#noteEdTime').value = fmtStamp(m.at);
  $('#noteEdMove').classList.toggle('hidden', !m.id);
  $('#noteEdDel').classList.toggle('hidden', !m.id);
  positionEditor(ev);
  $('#noteEdText').focus();
  redrawNoteMarks();
}

function startPlace(mode, moveId) {
  freezeView();
  closeNoteEditor();
  noteUI.mode = mode;
  noteUI.moveId = moveId || null;
  noteUI.repeat = mode === 'place';
  noteUI.hoverAt = NaN;
  document.body.classList.add('placing-note');
  $('#addNoteBtn').classList.toggle('on', mode === 'place');
  $('#placeHint').textContent = mode === 'move'
    ? 'Click a chart to move this note · Ctrl+scroll zooms · Esc to cancel'
    : 'Click a chart to place a note · Ctrl+scroll zooms · click again for more · Esc when done';
  $('#placeHint').classList.remove('hidden');
}

function cancelPlace() {
  noteUI.mode = null;
  noteUI.moveId = null;
  noteUI.repeat = false;
  noteUI.hoverAt = NaN;
  document.body.classList.remove('placing-note');
  $('#addNoteBtn').classList.remove('on');
  $('#placeHint').classList.add('hidden');
  for (const c of charts) layoutPlacePreview(c);
}

async function finishPlace(at, opts = {}) {
  if (!isFinite(at)) { cancelPlace(); return; }
  freezeView();
  const mode = noteUI.mode, moveId = noteUI.moveId;
  const keep = !!(opts.repeat && mode === 'place');
  if (mode === 'move' && moveId) {
    cancelPlace();
    const s = currentEntry();
    if (!s) return;
    try {
      const j = await api(`${sessApi(s.id)}/comments/${encodeURIComponent(moveId)}`, {
        method: 'PATCH', body: JSON.stringify({ at }),
      });
      mergeSession(j);
      renderSessions();
      renderNotesPanel();
      redrawNoteMarks();
      const m = (j.markers || []).find((x) => x.id === moveId);
      if (m) openNoteEditor(m);
    } catch (e) { toast(e.message); }
    return;
  }
  if (!keep) cancelPlace();
  else {
    noteUI.mode = null;
    document.body.classList.remove('placing-note');
    $('#placeHint').classList.add('hidden');
  }
  openNoteEditor({ id: null, at, text: '' });
  noteUI.repeat = keep;
}

function noteEditorTime() {
  const typed = parseStamp($('#noteEdTime').value);
  if (isFinite(typed)) return typed;
  return noteUI.open && isFinite(noteUI.open.at) ? noteUI.open.at : NaN;
}

async function saveNoteEditor() {
  const s = currentEntry();
  const open = noteUI.open;
  if (!s || !open) return;
  const text = $('#noteEdText').value;
  if (!text.trim()) { toast('Comment text is empty'); return; }
  const at = noteEditorTime();
  if (!isFinite(at)) { toast('Time must be YYYY-MM-DD HH:MM:SS.mmm'); return; }
  const keep = noteUI.repeat && !open.id;
  try {
    let j;
    if (open.id) {
      const body = { text };
      if (Math.abs(at - open.at) > 0.0005) body.at = at;
      j = await api(`${sessApi(s.id)}/comments/${encodeURIComponent(open.id)}`, {
        method: 'PATCH', body: JSON.stringify(body),
      });
    } else {
      j = await api(`${sessApi(s.id)}/comments`, {
        method: 'POST', body: JSON.stringify({ at, text }),
      });
    }
    mergeSession(j);
    closeNoteEditor();
    renderSessions();
    renderNotesPanel();
    redrawNoteMarks();
    if (keep) startPlace('place');
  } catch (e) { toast(e.message); }
}

async function deleteOpenNote() {
  const s = currentEntry();
  const open = noteUI.open;
  if (!s || !open || !open.id) return;
  if (!confirm('Delete this timestamp comment?')) return;
  try {
    await api(`${sessApi(s.id)}/comments/${encodeURIComponent(open.id)}`, { method: 'DELETE' });
    s.markers = (s.markers || []).filter((m) => m.id !== open.id);
    closeNoteEditor();
    renderSessions();
    renderNotesPanel();
    redrawNoteMarks();
  } catch (e) { toast(e.message); }
}

function setupNotes() {
  $('#vTitle').onclick = startTitleEdit;
  $('#sessComment').oninput = scheduleCommentSave;
  $('#sessComment').onblur = flushSessionComment;
  $('#addNoteBtn').onclick = () => {
    if (noteUI.mode === 'place') cancelPlace();
    else startPlace('place');
  };
  $('#noteEdTime').onkeydown = (ev) => { if (ev.key === 'Enter') { ev.preventDefault(); saveNoteEditor(); } };
  $('#noteEdSave').onclick = saveNoteEditor;
  $('#noteEdCancel').onclick = () => {
    const keep = noteUI.repeat;
    closeNoteEditor();
    if (keep) startPlace('place');
  };
  $('#noteEdMove').onclick = () => {
    const open = noteUI.open;
    if (!open || !open.id) return;
    startPlace('move', open.id);
  };
  $('#noteEdDel').onclick = deleteOpenNote;
  document.addEventListener('keydown', (ev) => {
    if (ev.key !== 'Escape') return;
    if (noteUI.mode) { cancelPlace(); ev.preventDefault(); }
    else if (noteUI.open) {
      const keep = noteUI.repeat;
      closeNoteEditor();
      if (keep) startPlace('place');
      ev.preventDefault();
    }
  });
}

/* ---------- wiring ---------- */
function setupControls() {
  for (const b of document.querySelectorAll('#spans button')) {
    b.onclick = () => {
      state.span = Number(b.dataset.span);
      state.view = null;
      markSpan();
      planView();
      scheduleRender();
    };
  }
  $('#follow').onchange = (ev) => {
    state.follow = ev.target.checked;
    if (state.follow) {
      state.view = null;
      if (!state.span) state.span = 0;
      markSpan();
    }
    planView();
    scheduleRender();
  };
  const zoom = (f) => {
    if (!state.data) return;
    const [a, b] = state.data.range, mid = (a + b) / 2, half = (b - a) / 2 * f;
    setView(mid - half, mid + half);
  };
  const pan = (f) => {
    if (!state.data) return;
    const [a, b] = state.data.range, w = (b - a) * f;
    setView(a + w, b + w);
  };
  $('#zoomIn').onclick = () => zoom(0.5);
  $('#zoomOut').onclick = () => zoom(2);
  $('#panL').onclick = () => pan(-0.5);
  $('#panR').onclick = () => pan(0.5);
  $('#stopSessBtn').onclick = async () => {
    const s = currentEntry();
    if (!s || !s.live) return;
    if (!confirm('End this recording? The inspector stays attached. Use Restart session to begin a new file, or Pause on the device to release the inspector.'))
      return;
    try { await api(sessApi(s.id) + '/stop', { method: 'POST' }); }
    catch (e) { toast(e.message); }
  };
  $('#restartSessBtn').onclick = async () => {
    const s = currentEntry();
    if (!s) return;
    const msg = s.live
      ? 'Close this recording and start a new session file on the same device?'
      : 'Start a new recording on this device?';
    if (!confirm(msg)) return;
    state.follow = true;
    $('#follow').checked = true;
    try { await api(sessApi(s.id) + '/restart', { method: 'POST' }); }
    catch (e) { toast(e.message); }
  };
  $('#gcBtn').onclick = () => { const s = currentEntry(); if (s) wsSend({ cmd: 'gc', device: s.device, session: s.id }); };
  $('#snapBtn').onclick = () => {
    const s = currentEntry();
    if (s && confirm('Take a heap snapshot? This pauses the page briefly and can use a lot of memory on the device.'))
      wsSend({ cmd: 'heap-snapshot', device: s.device, session: s.id });
  };
  $('#pauseAll').onclick = () => wsSend({ cmd: 'pause-all' });
  $('#resumeAll').onclick = () => wsSend({ cmd: 'resume-all' });
  $('#reloadBtn').onclick = async () => {
    if (!confirm('Pause inspectors, reload the daemon, then start recording again? Live sessions will end with reason “reload”.'))
      return;
    try {
      await api('/api/reload', { method: 'POST' });
      toast('Reloading daemon…');
    } catch (e) { toast(e.message); }
  };
  $('#sessFilter').onchange = renderSessions;

  const ro = new ResizeObserver(() => {
    const w = Math.max(300, $('#cMem').clientWidth);
    for (const u of charts) if (Math.abs(u.width - w) > 2) u.setSize({ width: w, height: u.height });
  });
  ro.observe($('.charts'));
  matchMedia('(prefers-color-scheme: dark)').addEventListener('change', () => { if (charts.length) { buildCharts(); render(); } });
  setInterval(() => { if (state.sessions.some((s) => s.live)) renderSessions(); }, 5000);
}

setupAddForm();
setupControls();
setupNotes();
connectWs();
