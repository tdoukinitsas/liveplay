// The Remote pane: a raster of buttons and live faders for a mixer. What has
// to hold, against a server this suite owns and a fake X Air it runs itself
// (a UDP socket that answers OSC gets the way the desk does):
//   * the layout is cleaned on save: sizes fit the raster, bad controls go,
//     a step's headers (credentials) never land in it, the GET round-trips;
//   * only a connection with "Remote control" switched on can be used;
//   * a button runs its steps in order, through the connection's plugin;
//   * a fader sets the desk at once (fader law, capped by maxLevelDb), mutes
//     with the strip's ON button, and ends a fade an event has running;
//   * a window watching the pane gets every level at once, hears the desk's
//     own moves within a poll or two, and learns when the desk goes away;
//   * an API token can read the layout but can't change it.
//
// usage: node remote-e2e.js <port> [serverExe]   (never 4480: that may be the live app)
const fs    = require('fs');
const os    = require('os');
const path  = require('path');
const dgram = require('dgram');
const { spawn } = require('child_process');

const PORT = process.argv[2];
if (!PORT || PORT === '4480') {
  console.error('usage: node remote-e2e.js <port other than 4480> [serverExe]');
  process.exit(2);
}
const EXE = path.resolve(process.argv[3] || path.join(__dirname, '../../build/Release/liveplay-server.exe'));
const BASE = `http://127.0.0.1:${PORT}`;

let failures = 0;
const ok = (name, pass, detail = '') => {
  console.log(`${pass ? 'PASS' : 'FAIL'}  ${name}   ${detail}`);
  if (!pass) failures++;
};
const sleep = ms => new Promise(r => setTimeout(r, ms));
const near = (a, b, eps = 1e-3) => typeof a === 'number' && Math.abs(a - b) <= eps;

async function req(p, { method = 'GET', token, body } = {}) {
  const headers = { 'content-type': 'application/json' };
  if (token) headers.Authorization = `Bearer ${token}`;
  const r = await fetch(BASE + p, {
    method, headers, body: body === undefined ? undefined : JSON.stringify(body),
  });
  const text = await r.text();
  let parsed; try { parsed = JSON.parse(text); } catch { parsed = text; }
  while (parsed && parsed.pending && parsed.jobId) {
    await sleep(50);
    const next = await fetch(`${BASE}/api/events/jobs/${parsed.jobId}`, { headers });
    parsed = await next.json();
  }
  return { status: r.status, body: parsed };
}

// ---- OSC, just enough of it ------------------------------------------------
function oscString(s) {
  const raw = Buffer.from(s, 'utf8');
  const out = Buffer.alloc(Math.ceil((raw.length + 1) / 4) * 4);
  raw.copy(out);
  return out;
}
function oscEncode(address, args = []) {
  const parts = [oscString(address), oscString(',' + args.map(a => a.type).join(''))];
  for (const a of args) {
    if (a.type === 'f') { const b = Buffer.alloc(4); b.writeFloatBE(a.value); parts.push(b); }
    else if (a.type === 'i') { const b = Buffer.alloc(4); b.writeInt32BE(a.value); parts.push(b); }
    else if (a.type === 's') parts.push(oscString(a.value));
  }
  return Buffer.concat(parts);
}
function oscDecode(buf) {
  let at = 0;
  const str = () => {
    const end = buf.indexOf(0, at);
    const s = buf.toString('utf8', at, end);
    at = Math.ceil((end + 1) / 4) * 4;
    return s;
  };
  const address = str();
  const tags = at < buf.length ? str() : ',';
  const args = [];
  for (const t of tags.slice(1)) {
    if (t === 'f') { args.push({ type: 'f', value: buf.readFloatBE(at) }); at += 4; }
    else if (t === 'i') { args.push({ type: 'i', value: buf.readInt32BE(at) }); at += 4; }
    else if (t === 's') args.push({ type: 's', value: str() });
  }
  return { address, args };
}

// The X32 / X Air fader law, as the plugin has it.
const dbToFader = db => {
  if (db <= -90) return 0;
  let f;
  if (db < -60) f = (db + 90) / 480;
  else if (db < -30) f = (db + 70) / 160;
  else if (db < -10) f = (db + 50) / 80;
  else f = (db + 30) / 40;
  return Math.min(1, Math.max(0, f));
};

// A desk: values by address, a log of what it was told, and a switch to stop
// it answering (a desk unplugged).
function fakeMixer() {
  const sock = dgram.createSocket('udp4');
  const values = new Map([
    ['/ch/01/mix/fader', { type: 'f', value: 0.75 }],
    ['/ch/01/mix/on', { type: 'i', value: 1 }],
    ['/ch/02/mix/fader', { type: 'f', value: 0.5 }],
    ['/ch/02/mix/on', { type: 'i', value: 1 }],
    ['/ch/01/mix/03/level', { type: 'f', value: 0.25 }],
  ]);
  const log = [];
  const desk = { sock, values, log, answering: true };
  sock.on('message', (m, from) => {
    let msg; try { msg = oscDecode(m); } catch { return; }
    if (msg.args.length === 0) {
      if (!desk.answering) return;
      if (msg.address === '/xinfo') {
        sock.send(oscEncode('/xinfo', [{ type: 's', value: '127.0.0.1' }, { type: 's', value: 'FAKE-XR' },
                                        { type: 's', value: 'XR18' }, { type: 's', value: '1.22' }]),
                  from.port, from.address);
        return;
      }
      const v = values.get(msg.address);
      if (v) sock.send(oscEncode(msg.address, [v]), from.port, from.address);
      return;
    }
    log.push(msg);
    values.set(msg.address, msg.args[0]);
  });
  return desk;
}

(async () => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'liveplay-remote-'));
  const dataDir = path.join(root, 'data');
  fs.mkdirSync(dataDir);

  const desk = fakeMixer();
  await new Promise(r => desk.sock.bind(0, '127.0.0.1', r));
  const deskPort = desk.sock.address().port;

  const osc = [];
  const udp = dgram.createSocket('udp4');
  udp.on('message', m => osc.push(m.toString('utf8', 0, m.indexOf(0))));
  await new Promise(r => udp.bind(0, '127.0.0.1', r));

  const server = spawn(EXE, ['--port', PORT, '--bind', '127.0.0.1', '--data-dir', dataDir],
                       { stdio: 'ignore', detached: true, windowsHide: true });
  server.unref();
  let ws;

  const connections = (xairRemote = true) => [
    { id: 'xr', name: 'Desk', plugin: 'xair', enabled: true, ...(xairRemote ? { remote: true } : {}),
      config: { host: '127.0.0.1', port: deskPort, maxLevelDb: 0 } },
    { id: 'osc', name: 'OSC', plugin: 'osc', enabled: true, remote: true,
      config: { host: '127.0.0.1', port: udp.address().port } },
    { id: 'osc-off', name: 'OSC without Remote', plugin: 'osc', enabled: true,
      config: { host: '127.0.0.1', port: udp.address().port } },
    { id: 'http', name: 'Hook', plugin: 'http', enabled: true, remote: true,
      config: { baseUrl: 'http://127.0.0.1:9', headers: '', timeoutMs: 200 } },
  ];
  const layout = {
    columns: 4,
    controls: [
      { id: 'go', kind: 'action', label: 'Intro', color: '#ff8800', icon: 'play_arrow', x: 0, y: 0, w: 2, h: 1,
        steps: [
          { connectionId: 'osc', action: 'message', options: { address: '/remote/one', args: [] } },
          { connectionId: 'xr', action: 'snapshot', options: { snapshot: 3 } },
          { connectionId: 'osc', action: 'message', options: { address: '/remote/two', args: [] } },
        ] },
      { id: 'vox', kind: 'level', label: 'Vox', x: 2, y: 0, w: 1, h: 3,
        connectionId: 'xr', level: 'fader', options: { strip: 'ch/01' } },
      { id: 'mon', kind: 'level', label: 'Mon send', x: 3, y: 0, w: 1, h: 3,
        connectionId: 'xr', level: 'send', options: { strip: 'ch/01', send: '03' } },
      { id: 'note', kind: 'label', label: 'Band', x: 0, y: 1, w: 2, h: 1 },
      { id: 'wide', kind: 'label', label: 'Too wide', x: 3, y: 70, w: 9, h: 20, color: 'red' },
      { id: 'note', kind: 'label', label: 'Duplicate id', x: 0, y: 2, w: 1, h: 1 },
      { id: 'what', kind: 'slider', label: 'Unknown kind', x: 0, y: 2, w: 1, h: 1 },
      { id: 'secret', kind: 'action', label: 'Hook', x: 0, y: 4, w: 1, h: 1,
        steps: [{ connectionId: 'http', action: 'request',
                  options: { method: 'POST', path: '/', headers: 'Authorization: Bearer leaked' } }] },
      { id: 'off', kind: 'action', label: 'Off', x: 1, y: 4, w: 1, h: 1,
        steps: [{ connectionId: 'osc-off', action: 'message', options: { address: '/never', args: [] } }] },
      { id: 'empty', kind: 'action', label: 'Empty', x: 2, y: 4, w: 1, h: 1, steps: [] },
    ],
  };

  try {
    for (let i = 0; i < 80; i++) {
      try { if ((await fetch(`${BASE}/api/health`)).ok) break; } catch { /* not yet */ }
      await sleep(100);
    }

    await req('/api/project/document', { method: 'PUT', body: { name: 'remote', eventConnections: connections() } });
    await sleep(300);

    // ---- The layout ----------------------------------------------------------
    let r = await req('/api/project/remote', { method: 'PUT', body: layout });
    ok('a layout saves', r.status === 200, `HTTP ${r.status} ${JSON.stringify(r.body).slice(0, 200)}`);
    r = await req('/api/project/remote');
    const saved = r.body?.remote ?? r.body;
    const byId = Object.fromEntries((saved?.controls ?? []).map(c => [c.id, c]));
    ok('the layout round-trips', saved?.columns === 4 && byId.go?.steps?.length === 3 &&
       byId.vox?.level === 'fader' && byId.note?.label === 'Band', JSON.stringify(saved).slice(0, 300));
    ok('a control too big for the raster is made to fit',
       byId.wide && byId.wide.w === 4 && byId.wide.x === 0 && byId.wide.h <= 8 &&
       byId.wide.y + byId.wide.h <= 64 && !('color' in byId.wide), JSON.stringify(byId.wide));
    ok('duplicate ids and unknown kinds are dropped',
       !byId.what && (saved?.controls ?? []).filter(c => c.id === 'note').length === 1,
       (saved?.controls ?? []).map(c => c.id).join(','));
    ok("a step's headers never land in the layout",
       byId.secret && !JSON.stringify(saved).includes('leaked'), JSON.stringify(byId.secret));
    r = await req('/api/project/header');
    ok('the show header carries the layout and its limits',
       r.body?.remote?.controls?.length === (saved?.controls ?? []).length && r.body?.remoteLimits?.maxColumns === 12,
       `${r.body?.remote?.controls?.length} ${JSON.stringify(r.body?.remoteLimits)}`);

    // ---- Buttons -------------------------------------------------------------
    osc.length = 0; desk.log.length = 0;
    r = await req('/api/project/remote/controls/go/fire', { method: 'POST', body: {} });
    await sleep(200);
    ok('a button runs its steps', r.body?.ok === true && osc.includes('/remote/one') && osc.includes('/remote/two'),
       `${JSON.stringify(r.body)} ${osc.join(',')}`);
    ok('…in order', osc.indexOf('/remote/one') < osc.indexOf('/remote/two'), osc.join(','));
    ok('…through each connection\'s plugin',
       desk.log.some(m => m.address === '/-snap/load' && m.args[0]?.value === 3),
       desk.log.map(m => m.address).join(','));
    osc.length = 0;
    r = await req('/api/project/remote/controls/off/fire', { method: 'POST', body: {} });
    await sleep(150);
    ok("a connection without Remote control can't be used",
       r.body?.ok === false && /Remote/.test(r.body?.error ?? '') && !osc.includes('/never'), JSON.stringify(r.body));
    r = await req('/api/project/remote/controls/empty/fire', { method: 'POST', body: {} });
    ok('an empty button says so', r.body?.ok === false && !!r.body?.error, JSON.stringify(r.body));
    r = await req('/api/project/remote/controls/vox/fire', { method: 'POST', body: {} });
    ok("a fader isn't a button", r.body?.ok === false, JSON.stringify(r.body));
    r = await req('/api/project/remote/controls/nope/fire', { method: 'POST', body: {} });
    ok('a missing control is refused', r.status === 404, `HTTP ${r.status}`);
    r = await req('/api/project/remote/controls/nope/level', { method: 'POST', body: { db: -10 } });
    ok('…by the level route too', r.status === 404, `HTTP ${r.status}`);
    r = await req('/api/project/remote/controls/go/level', { method: 'POST', body: { db: -10 } });
    ok("a button isn't a fader", r.status === 400, `HTTP ${r.status}`);

    // ---- Faders over REST ----------------------------------------------------
    desk.log.length = 0;
    r = await req('/api/project/remote/controls/vox/level', { method: 'POST', body: { db: -20 } });
    await sleep(200);
    let fader = desk.values.get('/ch/01/mix/fader')?.value;
    ok('a fader sets the desk at once', r.status === 200 && near(fader, dbToFader(-20)), `${fader}`);
    r = await req('/api/project/remote/controls/vox/level', { method: 'POST', body: { db: 6 } });
    await sleep(200);
    fader = desk.values.get('/ch/01/mix/fader')?.value;
    ok("the connection's max level caps it", near(fader, dbToFader(0)), `${fader}`);
    r = await req('/api/project/remote/controls/vox/level', { method: 'POST', body: { muted: true } });
    await sleep(200);
    ok("mute presses the strip's ON button", desk.values.get('/ch/01/mix/on')?.value === 0,
       JSON.stringify(desk.values.get('/ch/01/mix/on')));
    await req('/api/project/remote/controls/vox/level', { method: 'POST', body: { muted: false } });
    r = await req('/api/project/remote/controls/mon/level', { method: 'POST', body: { db: -10 } });
    await sleep(200);
    ok('a send level is set on its own address', near(desk.values.get('/ch/01/mix/03/level')?.value, dbToFader(-10)),
       JSON.stringify(desk.values.get('/ch/01/mix/03/level')));
    r = await req('/api/project/remote/controls/vox/level', { method: 'POST', body: {} });
    ok('a level with nothing to set is refused', r.status === 400, `HTTP ${r.status}`);
    r = await req('/api/project/remote/controls/vox/level', { method: 'POST', body: { db: 'loud' } });
    ok('a level that isn\'t a number is refused', r.status === 400, `HTTP ${r.status}`);

    // A fade an event started, then a hand on the fader: the hand wins.
    await req('/api/events/test', { method: 'POST', body: { event: {
      plugin: 'xair', connectionId: 'xr', action: 'fader', options: { strip: 'ch/01', level: -60, fade: 3 },
    } } });
    await sleep(300);
    await req('/api/project/remote/controls/vox/level', { method: 'POST', body: { db: -5 } });
    await sleep(800);
    fader = desk.values.get('/ch/01/mix/fader')?.value;
    ok('a hand on the fader ends a running fade', near(fader, dbToFader(-5)), `${fader}`);

    // ---- Watching ------------------------------------------------------------
    const frames = [];
    ws = new WebSocket(`ws://127.0.0.1:${PORT}/ws`);
    ws.addEventListener('message', (e) => {
      try {
        const m = JSON.parse(typeof e.data === 'string' ? e.data : '');
        if (m.op === 'remote_levels' || m.op === 'remote_layout_changed') frames.push(m);
      } catch { /* meters */ }
    });
    await new Promise((res, rej) => { ws.addEventListener('open', res); ws.addEventListener('error', rej); });
    ws.send(JSON.stringify({ type: 'remote_watch', on: true }));
    await sleep(900);
    const full = frames.find(f => f.full);
    ok('watching starts with every level', full && near(full.levels?.vox?.db, -5, 0.1) &&
       full.levels?.vox?.muted === false && near(full.levels?.mon?.db, -10, 0.1),
       JSON.stringify(full ?? frames[0] ?? null).slice(0, 300));

    frames.length = 0;
    desk.values.set('/ch/01/mix/fader', { type: 'f', value: dbToFader(-30) });   // a hand on the desk
    await sleep(900);
    const moved = frames.find(f => f.levels?.vox);
    ok("the desk's own moves reach the pane", moved && near(moved.levels.vox.db, -30, 0.1),
       JSON.stringify(frames).slice(0, 300));

    frames.length = 0;
    ws.send(JSON.stringify({ type: 'remote_level', controlId: 'vox', db: -12 }));
    await sleep(400);
    const echoed = frames.find(f => f.levels?.vox);
    ok('a fader moved over the socket reaches the desk and every pane',
       near(desk.values.get('/ch/01/mix/fader')?.value, dbToFader(-12)) && echoed && near(echoed.levels.vox.db, -12, 0.1),
       `${desk.values.get('/ch/01/mix/fader')?.value} ${JSON.stringify(frames).slice(0, 200)}`);

    // A drag: numbered moves, of which the last one is confirmed with its value.
    frames.length = 0;
    for (let i = 1; i <= 10; i++) {
      ws.send(JSON.stringify({ type: 'remote_level', controlId: 'vox', db: -12 - i, client: 'pane', seq: i }));
    }
    await sleep(400);
    const acked = frames.filter(f => f.acks?.vox);
    ok('the last of a run of moves is confirmed, with its value', acked.length > 0 &&
       acked.at(-1).acks.vox.pane === 10 && near(acked.at(-1).levels.vox.db, -22, 0.1) &&
       near(desk.values.get('/ch/01/mix/fader')?.value, dbToFader(-22)), JSON.stringify(acked).slice(0, 300));
    frames.length = 0;
    ws.send(JSON.stringify({ type: 'remote_level', controlId: 'vox', db: 8 }));
    await sleep(400);
    const capped = frames.filter(f => f.levels?.vox);
    ok("over the connection's max level, the panes hear what the desk got", capped.length > 0 &&
       capped.every(f => near(f.levels.vox.db, 0, 0.1) && !f.acks), JSON.stringify(capped).slice(0, 300));

    frames.length = 0;
    desk.answering = false;
    await sleep(1500);
    const gone = frames.find(f => f.offline);
    ok('a desk that stops answering is reported offline', gone && /isn't answering/.test(gone.offline.xr ?? ''),
       JSON.stringify(frames).slice(0, 300));
    // The reason changes while it is offline: nothing can even be sent.
    frames.length = 0;
    await req('/api/events/connections', { method: 'PUT', body: { connections: connections(true).map(c =>
      c.id === 'xr' ? { ...c, config: { ...c.config, host: '255.255.255.255' } } : c) } });
    await sleep(1000);
    const reasons = frames.filter(f => f.offline);
    ok('…and a new reason is passed on, once', reasons.length === 1 && /^send to /.test(reasons[0].offline.xr ?? ''),
       JSON.stringify(reasons).slice(0, 300));
    await req('/api/events/connections', { method: 'PUT', body: { connections: connections(true) } });
    frames.length = 0;
    desk.answering = true;
    await sleep(1500);
    const back = frames.find(f => f.offline);
    ok('…and back again', back && !('xr' in back.offline), JSON.stringify(frames).slice(0, 300));

    frames.length = 0;
    await req('/api/project/remote', { method: 'PUT', body: { columns: 6, controls: [] } });
    await sleep(300);
    ok('every window hears a new layout', frames.some(f => f.op === 'remote_layout_changed' && f.remote?.columns === 6),
       JSON.stringify(frames).slice(0, 200));

    // A packet that never left and a desk that says nothing are different
    // faults. Broadcast is refused at once without SO_BROADCAST, on any system.
    const silent = dgram.createSocket('udp4');
    await new Promise(res => silent.bind(0, '127.0.0.1', res));
    const check = async (config) => (await req('/api/events/test', { method: 'POST', body: {
      event: { plugin: 'xair', action: 'check', options: {} },
      connection: { id: 'probe', name: 'Probe', plugin: 'xair', enabled: true, config } } })).body;
    const quiet = await check({ host: '127.0.0.1', port: silent.address().port });
    ok("a desk that says nothing isn't answering", /isn't answering/.test(quiet?.error ?? ''), JSON.stringify(quiet));
    const pasted = await check({ host: ' 127.0.0.1 ', port: silent.address().port });
    ok('…a space pasted with the address is ignored', /at 127\.0\.0\.1 isn't answering/.test(pasted?.error ?? ''),
       JSON.stringify(pasted));
    const refused = await check({ host: '255.255.255.255', port: 10024 });
    ok('…a packet that could not be sent says why', /send to 255\.255\.255\.255 failed: ./.test(refused?.error ?? '') &&
       !/isn't answering/.test(refused?.error ?? ''), JSON.stringify(refused));
    const names = (await req('/api/events/options', { method: 'POST', body: { plugin: 'xair', source: 'strips',
      connection: { id: 'probe', name: 'Probe', plugin: 'xair', enabled: true, config: { host: '255.255.255.255' } } } })).body;
    ok('…the strip list says it too, and still lists the strips', /^send to /.test(names?.error ?? '') &&
       names?.options?.length > 0, JSON.stringify(names).slice(0, 160));
    silent.close();

    // Remote off on the desk's connection: its faders stop working.
    await req('/api/project/remote', { method: 'PUT', body: layout });
    await req('/api/events/connections', { method: 'PUT', body: { connections: connections(false) } });
    r = await req('/api/project/remote/controls/vox/level', { method: 'POST', body: { db: -40 } });
    await sleep(300);
    ok('switching Remote control off stops its faders',
       !near(desk.values.get('/ch/01/mix/fader')?.value, dbToFader(-40)), `${desk.values.get('/ch/01/mix/fader')?.value}`);
    r = await req('/api/events/connections');
    ok('the switch round-trips on the connection',
       r.body?.connections?.find(c => c.id === 'osc')?.remote === true &&
       !('remote' in (r.body?.connections?.find(c => c.id === 'xr') ?? {})), JSON.stringify(r.body?.connections?.map(c => [c.id, c.remote])));

    // ---- API tokens ----------------------------------------------------------
    await req('/api/users', { method: 'POST', body: { name: 'remoteadmin', password: 'remote-test-pass-1', role: 'admin' } });
    r = await req('/api/auth/login', { method: 'POST', body: { name: 'remoteadmin', password: 'remote-test-pass-1' } });
    const admin = r.body?.token;
    // Phones sign in as operators, and phone remote's own /api/remote routes are
    // for administrators: the pane's must not fall under that rule.
    await req('/api/users', { method: 'POST', token: admin, body: { name: 'remoteop', password: 'remote-test-pass-2', role: 'operator' } });
    r = await req('/api/auth/login', { method: 'POST', body: { name: 'remoteop', password: 'remote-test-pass-2' } });
    const operator = r.body?.token;
    r = await req('/api/remote', { token: operator });
    ok('an operator is not an administrator', !!operator && r.status === 403, `HTTP ${r.status}`);
    r = await req('/api/project/remote/controls/empty/fire', { method: 'POST', token: operator, body: {} });
    ok('…but can press a button', r.status === 200, `HTTP ${r.status}`);
    r = await req('/api/project/remote/controls/vox/level', { method: 'POST', token: operator, body: { db: -12 } });
    ok('…and move a fader', r.status === 200, `HTTP ${r.status}`);
    r = await req('/api/tokens', { method: 'POST', token: admin, body: { name: 'remote-test', password: 'remote-test-pass-1' } });
    const apiToken = r.body?.token;
    r = await req('/api/project/remote', { token: apiToken });
    ok('an API token can read the layout', r.status === 200, `HTTP ${r.status}`);
    r = await req('/api/project/remote', { method: 'PUT', token: apiToken, body: { columns: 2, controls: [] } });
    ok("an API token can't change it", r.status === 403, `HTTP ${r.status}`);
    r = await req('/api/project/remote', { token: admin });
    ok('…and it is unchanged', (r.body?.remote ?? r.body)?.columns === 4, JSON.stringify(r.body).slice(0, 100));
  } catch (e) {
    ok('the suite ran to the end', false, e?.stack ?? String(e));
  } finally {
    try { ws?.close(); } catch { /* closed */ }
    try { process.kill(server.pid); } catch { /* gone */ }
    udp.close();
    desk.sock.close();
    await sleep(400);
    try { fs.rmSync(root, { recursive: true, force: true }); } catch { /* still closing */ }
  }

  console.log(failures ? `\n${failures} check(s) failed` : '\nAll checks passed');
  process.exit(failures ? 1 : 0);
})();
