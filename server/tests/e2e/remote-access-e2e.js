// Phone remote: the server hands its UI to browsers on the network, and a
// browser on another device must pair with the PIN before it controls the rig.
//
// What this pins:
//   • OFF BY DEFAULT. No UI is served, pairing is refused, and nothing about
//     the existing posture changes (no token needed for REST or the socket).
//   • Only this machine, addressed by a loopback name, can read or change the
//     settings while accounts are off: the PIN is in them. A request relayed
//     by a proxy (any X-Forwarded-* header) is not "this machine".
//   • While on: the UI is served with a history fallback and no path escape;
//     a foreign Host is refused on REST and on the socket (DNS rebinding);
//     a web page from another device needs a paired token for state-changing
//     REST and for the socket; a client without a web Origin (Companion,
//     scripts, the desktop app) is unaffected.
//   • Pairing: wrong PIN → 401; the 5th wrong PIN reports a wait; locked → 429
//     with Retry-After; right PIN → a token that works on REST and the socket.
//   • A paired device stays out of the Server tier and the filesystem.
//   • Revoking it, or switching remote access off, closes its socket.
//   • The Cloudflare Tunnel (Cf-Connecting-Ip / Cf-Ray): every request needs a
//     device token, Origin or not; the PIN is refused; a one-time code from a
//     paired phone pairs once, as an "away" device; off means off for it too.
//   • State survives a restart.
//
// A phone is simulated with an http Origin plus an X-Forwarded-For header: the
// forwarding header makes a loopback request count as "not this machine",
// exactly as it does for a real reverse proxy in front of the server.
//
// Starts its own server and OWNS remote-access.json beside the binary for the
// duration — an existing one is moved aside and put back.
//
//   node server/tests/e2e/remote-access-e2e.js [path-to-liveplay-server] [web-root]
const WebSocket = require(require.resolve('ws', { paths: [process.cwd()] }));
const { spawn } = require('child_process');
const path = require('path');
const fs   = require('fs');
const os   = require('os');
const http = require('http');

const EXE = process.argv[2] || path.join('server', 'build', 'Release',
  process.platform === 'win32' ? 'liveplay-server.exe' : 'liveplay-server');
const PORT     = Number(process.env.LIVEPLAY_E2E_PORT) || 4574;
// Its own data folder. Without one the server keeps its state beside the
// executable, which is where the desktop app's server keeps the real phone
// remote settings: the suite would switch them, change the PIN and sign
// devices out.
const DATA_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'lp-remote-e2e-'));

// A throwaway web root, so the suite does not depend on a client build.
const WEB_ROOT = process.argv[3] || fs.mkdtempSync(path.join(os.tmpdir(), 'lp-webroot-'));
if (!process.argv[3]) {
  fs.mkdirSync(path.join(WEB_ROOT, '_nuxt'), { recursive: true });
  fs.writeFileSync(path.join(WEB_ROOT, 'index.html'), '<!doctype html><title>LivePlay</title>');
  fs.writeFileSync(path.join(WEB_ROOT, '_nuxt', 'app.js'), 'console.log(1)');
  fs.writeFileSync(path.join(WEB_ROOT, 'logo@web.svg'), '<svg xmlns="http://www.w3.org/2000/svg"/>');
  fs.writeFileSync(path.join(WEB_ROOT, 'manifest.webmanifest'), '{}');
}

// A request that came through cloudflared: Cloudflare stamps these.
const TUNNEL = { 'Cf-Connecting-Ip': '203.0.113.7', 'Cf-Ray': '8f00e2a1b2c3d4e5-AMS' };
const PHONE = { Origin: `http://192.168.1.50:${PORT}`, 'X-Forwarded-For': '192.168.1.77' };

let failures = 0;
const ok = (n, p, d = '') => {
  console.log(`${p ? 'PASS' : 'FAIL'}  ${n}   ${d}`);
  if (!p) failures++;
};
const sleep = ms => new Promise(r => setTimeout(r, ms));

async function req(p, { method = 'GET', token, body, headers = {} } = {}) {
  const h = { ...headers };
  if (token) h.Authorization = `Bearer ${token}`;
  if (body !== undefined) h['Content-Type'] = 'application/json';
  try {
    const r = await fetch(`http://127.0.0.1:${PORT}${p}`, {
      method, headers: h, body: body === undefined ? undefined : JSON.stringify(body),
    });
    const t = await r.text();
    let parsed; try { parsed = JSON.parse(t); } catch { parsed = t; }
    return { status: r.status, body: parsed, headers: r.headers };
  } catch (e) {
    return { status: 0, body: null, headers: new Map() };
  }
}

// fetch() will not send a Host header of our choosing (it is a forbidden
// header) and normalises encoded dot segments, so those cases go raw.
function raw(p, headers = {}) {
  return new Promise(resolve => {
    const r = http.request({ host: '127.0.0.1', port: PORT, path: p, headers }, res => {
      let b = '';
      res.on('data', c => { b += c; });
      res.on('end', () => resolve({ status: res.statusCode, body: b }));
    });
    r.on('error', () => resolve({ status: 0, body: '' }));
    r.end();
  });
}

function connect({ token, headers = {} } = {}) {
  return new Promise(resolve => {
    const url = `ws://127.0.0.1:${PORT}/ws` + (token ? `?access_token=${encodeURIComponent(token)}` : '');
    const ws = new WebSocket(url, { headers });
    let settled = false;
    const done = v => { if (!settled) { settled = true; resolve(v); } };
    ws.on('open', () => done({ opened: true, ws }));
    ws.on('unexpected-response', (_q, res) => done({ opened: false, status: res.statusCode, ws }));
    ws.on('error', () => done({ opened: false, status: 'error', ws }));
    setTimeout(() => done({ opened: false, status: 'timeout', ws }), 6000);
  });
}
async function waitClosed(c) {
  for (let i = 0; i < 120; i++) {
    if (c.ws.readyState === WebSocket.CLOSED) return true;
    await sleep(25);
  }
  return false;
}
const close = c => { try { c && c.ws && c.ws.close(); } catch { /* gone */ } };

(async () => {
  let proc = null;
  const start = async () => {
    // Loopback only: this server turns phone remote on, and is nobody's to reach.
    proc = spawn(EXE, ['--port', String(PORT), '--bind', '127.0.0.1', '--data-dir', DATA_DIR,
                       '--web-root', WEB_ROOT],
                 { stdio: 'ignore', windowsHide: true });
    for (let i = 0; i < 40; i++) {
      const r = await req('/api/health');
      if (r.status === 200) return true;
      await sleep(250);
    }
    return false;
  };
  const stop = async () => {
    if (!proc) return;
    try { proc.kill(); } catch { /* gone */ }
    proc = null;
    await sleep(1200);
  };

  // However the suite ends (a failure, an exception, Ctrl-C), its server goes
  // with it: a stray one would keep phone remote on, on a port of its own.
  const killNow = () => { try { proc && proc.kill(); } catch { /* gone */ } };
  process.on('exit', killNow);
  for (const sig of ['SIGINT', 'SIGTERM']) process.on(sig, () => { killNow(); process.exit(130); });

  try {
    ok('server starts', await start());

    // ---- off by default -------------------------------------------------
    let r = await req('/');
    ok('off: no UI served', r.status === 404, `status ${r.status}`);
    r = await req('/api/remote/status');
    ok('off: status says disabled', r.status === 200 && r.body.enabled === false);
    r = await req('/api/remote/pair', { method: 'POST', body: { pin: '000000' } });
    ok('off: pairing refused', r.status === 403, `status ${r.status}`);
    r = await req('/api/transport/stop_all', { method: 'POST', headers: PHONE });
    ok('off: posture unchanged, a browser on the LAN still works', r.status === 200, `status ${r.status}`);

    // ---- who may configure ------------------------------------------------
    r = await req('/api/remote', { headers: { 'X-Forwarded-For': '10.0.0.9' } });
    ok('a relayed request may not read the settings', r.status === 403, `status ${r.status}`);
    r = await raw('/api/remote', { Host: 'evil.example' });
    ok('a foreign Host may not read the settings (rebinding)', r.status === 403, `status ${r.status}`);
    r = await req('/api/remote', { method: 'PATCH', body: { enabled: true, trustProxy: true } });
    ok('this machine switches it on', r.status === 200 && r.body.enabled === true);
    const pin = r.body.pin;
    ok('a 6-digit PIN was minted', /^\d{6}$/.test(pin), pin);
    r = await req('/api/remote', { method: 'PATCH', body: { pin: '12' } });
    ok('a bad PIN is refused', r.status === 400);

    // ---- UI + Host allow-list -------------------------------------------
    r = await req('/');
    ok('on: index served', r.status === 200 && String(r.body).includes('LivePlay'));
    ok('on: index revalidated', (r.headers.get('cache-control') || '') === 'no-cache');
    ok('on: not frameable', (r.headers.get('x-frame-options') || '') === 'DENY');
    r = await req('/_nuxt/app.js');
    ok('on: hashed asset cached long', /immutable/.test(r.headers.get('cache-control') || ''));
    r = await req('/playlist/some/route');
    ok('on: client route falls back to index', r.status === 200 && String(r.body).includes('LivePlay'));
    r = await req('/missing.js');
    ok('on: missing asset is 404', r.status === 404);
    ok('on: a 404 is never kept (a proxy would cache it for hours)',
       (r.headers.get('cache-control') || '') === 'no-store');
    r = await req('/logo@web.svg');
    ok('on: @ in a file name', r.status === 200, `status ${r.status}`);
    r = await req('/logo%40web.svg');
    ok('on: @ escaped by a proxy (%40)', r.status === 200, `status ${r.status}`);
    r = await raw('/..%2f..%2fetc%2fpasswd');
    ok('on: encoded traversal refused', r.status === 404, `status ${r.status}`);
    r = await raw('/../../etc/passwd');
    ok('on: raw traversal refused', r.status === 404, `status ${r.status}`);
    r = await raw('/api/health', { Host: 'evil.example:4574' });
    ok('on: foreign Host refused', r.status === 403, `status ${r.status}`);
    r = await raw('/', { Host: 'evil.example' });
    ok('on: foreign Host gets no UI either', r.status === 403, `status ${r.status}`);
    r = await raw('/api/health', { Host: `192.168.1.50:${PORT}` });
    ok('on: IP Host allowed', r.status === 200);
    const evilWs = await connect({ headers: { Host: 'evil.example' } });
    ok('on: foreign Host refused on the socket', !evilWs.opened && evilWs.status === 403, `${evilWs.status}`);
    close(evilWs);

    // ---- the gate ---------------------------------------------------------
    r = await req('/api/remote/status', { headers: PHONE });
    ok('a phone is told to pair', r.body.pairingRequired === true && r.body.pinLength === 6);
    r = await req('/api/transport/stop_all', { method: 'POST', headers: PHONE });
    ok('an unpaired phone cannot control', r.status === 401, `status ${r.status}`);
    const unpaired = await connect({ headers: PHONE });
    ok('an unpaired phone gets no socket', !unpaired.opened && unpaired.status === 401, `${unpaired.status}`);
    close(unpaired);
    r = await req('/api/transport/stop_all', { method: 'POST' });
    ok('a client without a web Origin (Companion) is unaffected', r.status === 200);
    const native = await connect();
    ok('…and still opens a socket', native.opened);
    close(native);

    // ---- pairing + lockout -------------------------------------------------
    const wrong = { method: 'POST', body: { pin: pin === '000000' ? '111111' : '000000' } };
    const attacker = { ...PHONE, 'X-Forwarded-For': '192.168.1.66' };
    for (let i = 1; i <= 4; i++) {
      r = await req('/api/remote/pair', { ...wrong, headers: attacker });
      ok(`wrong PIN ${i} → 401`, r.status === 401 && r.body.retryAfter === 0, `status ${r.status}`);
    }
    r = await req('/api/remote/pair', { ...wrong, headers: attacker });
    ok('the 5th wrong PIN reports a wait', r.status === 401 && r.body.retryAfter >= 60, JSON.stringify(r.body));
    r = await req('/api/remote/pair', { method: 'POST', body: { pin }, headers: attacker });
    ok('locked → 429 even with the right PIN', r.status === 429 && Number(r.headers.get('retry-after')) > 0);

    r = await req('/api/remote/pair', { method: 'POST', body: { pin, deviceName: 'Stage phone' }, headers: PHONE });
    ok('another address pairs with the right PIN', r.status === 200 && /^lpd1_/.test(r.body.token || ''));
    const token = r.body.token;
    const deviceId = r.body.device && r.body.device.id;
    r = await req('/api/remote/status', { headers: PHONE, token });
    ok('status says paired', r.body.paired === true && r.body.pairingRequired === false);
    r = await req('/api/transport/stop_all', { method: 'POST', headers: PHONE, token });
    ok('a paired phone controls', r.status === 200, `status ${r.status}`);
    r = await req('/api/server/config', { method: 'PATCH', headers: PHONE, token, body: {} });
    ok('a paired phone cannot change the server', r.status === 403, `status ${r.status}`);
    r = await req('/api/fs/mkdir', { method: 'POST', headers: PHONE, token, body: { path: '/tmp/x' } });
    ok('a paired phone cannot touch files', r.status === 403, `status ${r.status}`);
    r = await req('/api/remote', { headers: PHONE, token });
    ok('a paired phone cannot read the PIN', r.status === 403, `status ${r.status}`);
    let phoneWs = await connect({ token, headers: PHONE });
    ok('a paired phone opens a socket', phoneWs.opened, `${phoneWs.status}`);

    // ---- the tunnel ---------------------------------------------------------
    r = await req('/api/remote', { method: 'PATCH', body: { tunnelHost: '203.0.113.9' } });
    ok('tunnel: an IP is not a tunnel host', r.status === 400, `status ${r.status}`);
    r = await req('/api/remote/handover', { method: 'POST', token, headers: PHONE });
    ok('tunnel: no code while no tunnel runs', r.status === 409, `status ${r.status}`);
    r = await req('/api/remote', { method: 'PATCH', body: { tunnelHost: 'Remote.Example.org' } });
    ok('tunnel: this machine sets the host', r.status === 200 && r.body.tunnelHost === 'remote.example.org',
       JSON.stringify(r.body.tunnelHost));
    r = await raw('/api/health', { Host: 'remote.example.org' });
    ok('tunnel: its host is answered', r.status === 200, `status ${r.status}`);
    r = await req('/api/remote/status', { headers: TUNNEL });
    ok('tunnel: status says so, offers no PIN and no address',
       r.body.viaTunnel === true && r.body.pinLength === 0 && r.body.pairingRequired === true && !r.body.tunnelUrl,
       JSON.stringify(r.body));
    r = await req('/api/transport/stop_all', { method: 'POST', headers: TUNNEL });
    ok('tunnel: no Origin is no excuse', r.status === 401, `status ${r.status}`);
    const tunWs = await connect({ headers: TUNNEL });
    ok('tunnel: no socket without a device', !tunWs.opened && tunWs.status === 401, `${tunWs.status}`);
    close(tunWs);
    r = await req('/api/remote/pair', { method: 'POST', body: { pin }, headers: TUNNEL });
    ok('tunnel: the right PIN is refused', r.status === 403, `status ${r.status}`);
    r = await req('/api/remote/status', { headers: PHONE, token });
    ok('tunnel: a paired phone on the Wi-Fi learns the address', r.body.tunnelUrl === 'https://remote.example.org');
    r = await req('/api/remote/handover', { method: 'POST', headers: PHONE });
    ok('tunnel: a stranger gets no code', r.status === 403, `status ${r.status}`);
    r = await req('/api/remote/handover', { method: 'POST', token, headers: PHONE });
    const code = r.body && r.body.code;
    ok('tunnel: a paired phone gets a one-time code',
       r.status === 200 && /^lph1_/.test(code || '') && r.body.expiresIn === 120 &&
       r.body.url === `https://remote.example.org/#handover=${code}`, JSON.stringify(r.body));
    r = await req('/api/remote/redeem', { method: 'POST', body: { code: 'lph1_nope', deviceName: 'x' }, headers: TUNNEL });
    ok('tunnel: a made-up code is refused', r.status === 401, `status ${r.status}`);
    r = await req('/api/remote/redeem', { method: 'POST', body: { code, deviceName: 'Stage phone (away)' }, headers: TUNNEL });
    const awayToken = r.body && r.body.token;
    const awayId = r.body && r.body.device && r.body.device.id;
    ok('tunnel: the code pairs an away device',
       r.status === 200 && /^lpd1_/.test(awayToken || '') && r.body.device.away === true, JSON.stringify(r.body));
    r = await req('/api/remote/redeem', { method: 'POST', body: { code, deviceName: 'again' }, headers: TUNNEL });
    ok('tunnel: the code works once', r.status === 401, `status ${r.status}`);
    r = await req('/api/transport/stop_all', { method: 'POST', headers: TUNNEL, token: awayToken });
    ok('tunnel: the away device controls', r.status === 200, `status ${r.status}`);
    const awayWs = await connect({ token: awayToken, headers: TUNNEL });
    ok('tunnel: the away device opens a socket', awayWs.opened, `${awayWs.status}`);
    r = await req('/api/server/config', { method: 'PATCH', headers: TUNNEL, token: awayToken, body: {} });
    ok('tunnel: the away device cannot change the server', r.status === 403, `status ${r.status}`);
    r = await req('/api/remote', { headers: TUNNEL, token: awayToken });
    ok('tunnel: nor read the PIN', r.status === 403, `status ${r.status}`);
    r = await req('/api/remote');
    ok('tunnel: the device list marks it away', r.body.devices.some(d => d.away === true));
    r = await req('/api/remote', { method: 'PATCH', body: { enabled: false } });
    ok('tunnel: switching off closes the away socket too', await waitClosed(awayWs));
    r = await req('/api/health', { headers: TUNNEL });
    ok('tunnel: off means nothing comes through', r.status === 403, `status ${r.status}`);
    await req('/api/remote', { method: 'PATCH', body: { enabled: true, tunnelHost: null } });
    r = await raw('/api/health', { Host: 'remote.example.org' });
    ok('tunnel: a closed tunnel\'s host is foreign again', r.status === 403, `status ${r.status}`);
    r = await req(`/api/remote/devices/${awayId}`, { method: 'DELETE' });
    ok('tunnel: the away device can be signed out', r.status === 200 && !r.body.devices.some(d => d.away));
    phoneWs = await connect({ token, headers: PHONE });   // switching off closed it

    // ---- revoke closes the socket ----------------------------------------
    r = await req(`/api/remote/devices/${deviceId}`, { method: 'DELETE' });
    ok('this machine signs the phone out', r.status === 200 && r.body.devices.length === 0);
    ok('…and its socket is closed', await waitClosed(phoneWs));
    r = await req('/api/transport/stop_all', { method: 'POST', headers: PHONE, token });
    ok('…and its token is refused', r.status === 401);

    // ---- switching off ----------------------------------------------------
    r = await req('/api/remote/pair', { method: 'POST', body: { pin }, headers: PHONE });
    const token2 = r.body.token;
    const ws2 = await connect({ token: token2, headers: PHONE });
    ok('re-paired socket open', ws2.opened);
    r = await req('/api/remote', { method: 'PATCH', body: { enabled: false } });
    ok('switched off', r.status === 200 && r.body.enabled === false);
    ok('switching off closes paired sockets', await waitClosed(ws2));
    r = await req('/');
    ok('switching off stops serving the UI', r.status === 404);

    // ---- restart ------------------------------------------------------------
    await req('/api/remote', { method: 'PATCH', body: { enabled: true } });
    await stop();
    ok('server restarts', await start());
    r = await req('/api/remote');
    ok('on/off and the PIN survive a restart', r.body.enabled === true && r.body.pin === pin);
    r = await req('/api/transport/stop_all', { method: 'POST', headers: PHONE, token: token2 });
    ok('a paired device survives a restart', r.status === 200, `status ${r.status}`);
    await req('/api/remote', { method: 'PATCH', body: { enabled: false } });
  } finally {
    await stop();
    fs.rmSync(DATA_DIR, { recursive: true, force: true });
    if (!process.argv[3]) fs.rmSync(WEB_ROOT, { recursive: true, force: true });
  }
  console.log(failures ? `\n${failures} FAILED` : '\nALL PASSED');
  process.exit(failures ? 1 : 0);
})();
