// Phone remote: the server hands its UI to browsers on the network, which
// sign in with an account. Without accounts no phone gets in, neither on the
// network nor through the Cloudflare Tunnel.
//
// What this pins:
//   • OFF BY DEFAULT. No UI is served, and nothing about the existing posture
//     changes (no token needed for REST or the socket).
//   • Only this machine, addressed by a loopback name, can read or change the
//     settings while accounts are off. A request relayed by a proxy (any
//     X-Forwarded-* header) is not "this machine". No PIN in them.
//   • While on: the UI is served with a history fallback and no path escape;
//     a foreign Host is refused on REST and on the socket (DNS rebinding).
//   • It cannot be switched on without accounts. A phone signs in and runs the
//     show (sign-in throttling is auth-e2e.js's). Switching phone remote off
//     closes its socket and not the desk's.
//   • Accounts switched off later: a phone gets the page and the public routes,
//     no control, no socket, no account of its own making; an open socket
//     closes. Clients that are not browsers keep the open posture.
//   • The tunnel (Cf-Connecting-Ip / Cf-Ray, or its host name): everything
//     needs an account, browser or not, and nothing comes through while phone
//     remote is off. Wrong passwords throttle that visitor, not this desk.
//     Only somebody signed in learns its address. Switching phone remote or
//     accounts off closes its sockets.
//   • The old pairing routes are gone; a file from the PIN version loads
//     without its PIN. State survives a restart.
//
// A phone is simulated with an http Origin plus an X-Forwarded-For header: the
// forwarding header makes a loopback request count as "not this machine",
// exactly as it does for a real reverse proxy in front of the server.
//
// Starts its own server with its own data folder.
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
// remote settings and accounts: the suite would switch them and make one.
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
      res.on('end', () => resolve({ status: res.statusCode, body: b, headers: res.headers }));
    });
    r.on('error', () => resolve({ status: 0, body: '', headers: {} }));
    r.end();
  });
}

// Several requests over ONE kept-alive connection, the way a browser and
// Cloudflare's tunnel send them. Statuses in order; 0 for a lost one.
async function sameConnection(paths, headers = {}) {
  const agent = new http.Agent({ keepAlive: true, maxSockets: 1 });
  const sockets = new Set();
  const out = [];
  for (const p of paths) {
    out.push(await new Promise(resolve => {
      const r = http.request({ host: '127.0.0.1', port: PORT, path: p, headers, agent }, res => {
        sockets.add(res.socket);
        res.resume();
        res.on('end', () => resolve(res.statusCode));
      });
      r.on('error', () => resolve(0));
      r.setTimeout(3000, () => { r.destroy(); resolve(0); });
      r.end();
    }));
  }
  agent.destroy();
  return { statuses: out, connections: sockets.size };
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
    const p = proc;
    proc = null;
    const exited = new Promise(resolve => p.once('exit', resolve));
    try { p.kill(); } catch { /* gone */ }
    // A server still answering on the port would be mistaken for the next
    // one: give it a few seconds, then make sure.
    if (!(await Promise.race([exited.then(() => true), sleep(4000).then(() => false)]))) {
      try { p.kill('SIGKILL'); } catch { /* gone */ }
      await exited;
    }
    await sleep(300);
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
    r = await req('/api/transport/stop_all', { method: 'POST', headers: PHONE });
    ok('off: posture unchanged, a browser on the LAN still works', r.status === 200, `status ${r.status}`);

    // ---- who may configure ------------------------------------------------
    r = await req('/api/remote', { headers: { 'X-Forwarded-For': '10.0.0.9' } });
    ok('a relayed request may not read the settings', r.status === 403, `status ${r.status}`);
    r = await raw('/api/remote', { Host: 'evil.example' });
    ok('a foreign Host may not read the settings (rebinding)', r.status === 403, `status ${r.status}`);
    r = await req('/api/remote', { method: 'PATCH', body: { enabled: true } });
    ok('without accounts it cannot be switched on', r.status === 409, `status ${r.status}`);
    r = await req('/api/remote');
    ok('…and stays off', r.body.enabled === false && r.body.authRequired === false, JSON.stringify(r.body));
    const ADMIN = { name: 'stage-admin', password: 'correct horse battery' };
    r = await req('/api/users', { method: 'POST', body: ADMIN });
    ok('this machine makes the first account (accounts on)', r.status === 200, `status ${r.status}`);
    r = await req('/api/auth/login', { method: 'POST', body: ADMIN });
    ok('the desk signs in', r.status === 200 && !!r.body.token, `status ${r.status}`);
    const deskToken = r.body.token;
    const patch = body => req('/api/remote', { method: 'PATCH', token: deskToken, body });
    r = await patch({ enabled: true });
    ok('with accounts it switches on', r.status === 200 && r.body.enabled === true, `status ${r.status}`);
    ok('no PIN, no devices in the settings',
       !('pin' in r.body) && !('devices' in r.body) && r.body.authRequired === true, JSON.stringify(r.body));
    r = await patch({ allowedHosts: 'x' });
    ok('a bad value is refused', r.status === 400);

    // ---- UI + Host allow-list -------------------------------------------
    r = await req('/');
    ok('on: index served', r.status === 200 && String(r.body).includes('LivePlay'));
    ok('on: index revalidated', (r.headers.get('cache-control') || '') === 'no-cache');
    ok('on: not frameable', (r.headers.get('x-frame-options') || '') === 'DENY');
    r = await req('/_nuxt/app.js');
    ok('on: hashed asset cached long', /immutable/.test(r.headers.get('cache-control') || ''));
    r = await req('/playlist/some/route');
    ok('on: client route falls back to index', r.status === 200 && String(r.body).includes('LivePlay'));
    // One connection, the way a browser or a proxy keeps them: every file,
    // and the API call after them, must come back. A catch-all that ended its
    // response twice turned every second one into a stale 404 (a black page
    // on the phone) and the API call after a file into an empty 200.
    let kept = await sameConnection(['/_nuxt/app.js', '/_nuxt/app.js', '/', '/missing.js',
                                     '/_nuxt/app.js', '/playlist/x', '/api/remote/status']);
    ok('on: files over one kept-alive connection all arrive',
       kept.connections === 1 && JSON.stringify(kept.statuses) === JSON.stringify([200, 200, 200, 404, 200, 200, 200]),
       JSON.stringify(kept));
    r = await req('/missing.js');
    ok('on: missing asset is 404', r.status === 404);
    r = await req('/_nuxt/app.js', { method: 'HEAD' });
    ok('on: a HEAD the router answers itself is not kept either',
       r.status !== 200 ? (r.headers.get('cache-control') || '') === 'no-store' : true,
       `${r.status} ${r.headers.get('cache-control')}`);
    r = await raw('/api/health', { Host: 'evil.example' });
    ok('on: a refusal is not kept', r.status >= 400 && (r.headers['cache-control'] || '') === 'no-store',
       `${r.status} ${r.headers['cache-control']}`);
    r = await req('/missing.js');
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

    // ---- a phone signs in -----------------------------------------------------
    r = await req('/api/remote/status', { headers: PHONE });
    ok('a phone is told accounts are on',
       r.body.enabled === true && r.body.authRequired === true && r.body.needsAccounts === false, JSON.stringify(r.body));
    r = await req('/api/transport/stop_all', { method: 'POST', headers: PHONE });
    ok('a phone must sign in', r.status === 401, `status ${r.status}`);
    const anonWs = await connect({ headers: PHONE });
    ok('no socket without signing in', !anonWs.opened && anonWs.status === 401, `${anonWs.status}`);
    close(anonWs);
    r = await req('/api/auth/login', { method: 'POST', headers: PHONE, body: ADMIN });
    ok('a phone signs in', r.status === 200 && !!r.body.token, `status ${r.status}`);
    const phoneToken = r.body.token;
    r = await req('/api/transport/stop_all', { method: 'POST', headers: PHONE, token: phoneToken });
    ok('a signed-in phone controls', r.status === 200, `status ${r.status}`);
    let phoneWs = await connect({ token: phoneToken, headers: PHONE });
    ok('a signed-in phone opens a socket', phoneWs.opened, `${phoneWs.status}`);
    const native = await connect({ token: deskToken });
    ok('so does the desk', native.opened, `${native.status}`);

    // ---- the old pairing routes are gone ----------------------------------
    for (const p of ['/api/remote/pair', '/api/remote/redeem', '/api/remote/handover']) {
      r = await req(p, { method: 'POST', token: deskToken, body: { pin: '123456' } });
      ok(`gone: POST ${p}`, r.status === 404 || r.status === 405, `status ${r.status}`);
    }
    r = await req('/api/remote/devices', { method: 'DELETE', token: deskToken });
    ok('gone: DELETE /api/remote/devices', r.status === 404 || r.status === 405, `status ${r.status}`);

    // ---- the tunnel -----------------------------------------------------------
    r = await patch({ tunnelHost: '203.0.113.9' });
    ok('tunnel: an IP is not a tunnel host', r.status === 400, `status ${r.status}`);
    r = await raw('/api/health', { Host: 'remote.example.org' });
    ok('tunnel: its host is foreign until it is set', r.status === 403, `status ${r.status}`);
    r = await patch({ tunnelHost: 'Remote.Example.org' });
    ok('tunnel: an administrator sets the host', r.status === 200 && r.body.tunnelHost === 'remote.example.org',
       JSON.stringify(r.body.tunnelHost));
    r = await raw('/api/health', { Host: 'remote.example.org' });
    ok('tunnel: its host is answered', r.status === 200, `status ${r.status}`);
    r = await req('/', { headers: TUNNEL });
    ok('tunnel: the sign-in page loads', r.status === 200, `status ${r.status}`);
    r = await req('/api/remote/status', { headers: TUNNEL });
    ok('tunnel: status says so, and gives strangers no address',
       r.body.viaTunnel === true && r.body.authRequired === true && r.body.needsAccounts === false && !r.body.tunnelUrl,
       JSON.stringify(r.body));
    r = await req('/api/remote/status', { headers: PHONE });
    ok('tunnel: no address for a stranger on the Wi-Fi either', r.body.viaTunnel === false && !r.body.tunnelUrl,
       JSON.stringify(r.body));
    r = await req('/api/remote/status', { headers: PHONE, token: phoneToken });
    ok('tunnel: a signed-in phone learns the address', r.body.tunnelUrl === 'https://remote.example.org',
       JSON.stringify(r.body));
    r = await req('/api/transport/stop_all', { method: 'POST', headers: TUNNEL });
    ok('tunnel: signing in is required', r.status === 401, `status ${r.status}`);
    const anonTun = await connect({ headers: TUNNEL });
    ok('tunnel: no socket without signing in', !anonTun.opened && anonTun.status === 401, `${anonTun.status}`);
    close(anonTun);
    for (let i = 0; i < 5; i++)
      await req('/api/auth/login', { method: 'POST', headers: TUNNEL, body: { ...ADMIN, password: 'wrong-' + i } });
    r = await req('/api/auth/login', { method: 'POST', headers: TUNNEL, body: ADMIN });
    ok('tunnel: wrong passwords throttle that visitor', r.status === 429, `status ${r.status}`);
    r = await req('/api/auth/login', { method: 'POST', body: ADMIN });
    ok('…not this desk', r.status === 200, `status ${r.status}`);
    r = await req('/api/auth/login', { method: 'POST', headers: { ...TUNNEL, 'Cf-Connecting-Ip': '198.51.100.4' },
                                       body: ADMIN });
    ok('tunnel: another visitor signs in', r.status === 200 && !!r.body.token, `status ${r.status}`);
    const awayToken = r.body.token;
    r = await req('/api/transport/stop_all', { method: 'POST', headers: TUNNEL, token: awayToken });
    ok('tunnel: a signed-in phone controls', r.status === 200, `status ${r.status}`);
    // No Origin: tied to the tunnel by how it came in, not by being a browser.
    let awayWs = await connect({ token: awayToken, headers: TUNNEL });
    ok('tunnel: a signed-in phone opens a socket', awayWs.opened, `${awayWs.status}`);

    // ---- switching off closes the phone, not the desk ------------------------
    r = await patch({ enabled: false });
    ok('switched off', r.status === 200 && r.body.enabled === false);
    ok('switching off closes the phone\'s socket', await waitClosed(phoneWs));
    ok('…and the tunnel\'s', await waitClosed(awayWs));
    r = await req('/api/health', { headers: TUNNEL });
    ok('tunnel: off means nothing comes through', r.status === 403, `status ${r.status}`);
    const offWs = await connect({ token: awayToken, headers: TUNNEL });
    ok('tunnel: …no socket either', !offWs.opened && offWs.status === 403, `${offWs.status}`);
    close(offWs);
    ok('…but not the desk\'s (no web Origin)', native.ws.readyState === WebSocket.OPEN);
    close(native);
    r = await req('/');
    ok('switching off stops serving the UI', r.status === 404);
    await patch({ enabled: true });
    phoneWs = await connect({ token: phoneToken, headers: PHONE });
    ok('back on, the phone reconnects', phoneWs.opened, `${phoneWs.status}`);
    awayWs = await connect({ token: awayToken, headers: TUNNEL });
    ok('…through the tunnel too', awayWs.opened, `${awayWs.status}`);

    // ---- accounts switched off while phone remote is on -----------------------
    r = await req('/api/auth/required', { method: 'PATCH', token: deskToken,
                                          body: { required: false, password: ADMIN.password } });
    ok('accounts switched off', r.status === 200 && r.body.authRequired === false, `status ${r.status}`);
    ok('…closes the phone\'s socket', await waitClosed(phoneWs));
    ok('…and the tunnel\'s', await waitClosed(awayWs));
    r = await req('/', { headers: PHONE });
    ok('no accounts: the page still loads (to say why)', r.status === 200, `status ${r.status}`);
    r = await req('/api/remote/status', { headers: PHONE });
    ok('no accounts: a phone is told so', r.body.needsAccounts === true, JSON.stringify(r.body));
    r = await req('/api/remote/status');
    ok('no accounts: this machine is not a phone', r.body.needsAccounts === false, JSON.stringify(r.body));
    r = await req('/api/transport/stop_all', { method: 'POST', headers: PHONE, token: phoneToken });
    ok('no accounts: a phone does not control', r.status === 403, `status ${r.status}`);
    const lockedWs = await connect({ headers: PHONE });
    ok('no accounts: no socket for a phone', !lockedWs.opened && lockedWs.status === 403, `${lockedWs.status}`);
    close(lockedWs);
    r = await req('/api/users', { method: 'POST', headers: PHONE,
                                  body: { name: 'phone', password: 'phone-password-1' } });
    ok('no accounts: a phone cannot make one', r.status === 403, `status ${r.status}`);
    r = await req('/', { headers: TUNNEL });
    ok('tunnel, no accounts: the page still loads (to say why)', r.status === 200, `status ${r.status}`);
    r = await req('/api/remote/status', { headers: TUNNEL });
    ok('tunnel, no accounts: it is told so, without the address',
       r.body.viaTunnel === true && r.body.needsAccounts === true && !r.body.tunnelUrl, JSON.stringify(r.body));
    r = await raw('/api/remote/status', { Host: 'remote.example.org' });
    ok('tunnel, no accounts: by its host name alone, too', JSON.parse(r.body).needsAccounts === true, r.body);
    r = await req('/api/transport/stop_all', { method: 'POST', headers: TUNNEL, token: awayToken });
    ok('tunnel, no accounts: no control, browser or not', r.status === 403, `status ${r.status}`);
    r = await raw('/api/project', { Host: 'remote.example.org' });
    ok('tunnel, no accounts: …by its host name alone, too', r.status === 403, `status ${r.status}`);
    r = await req('/api/users', { method: 'POST', headers: TUNNEL,
                                  body: { name: 'intruder', password: 'intruder-password' } });
    ok('tunnel, no accounts: nobody makes one from the internet', r.status === 403, `status ${r.status}`);
    r = await req('/api/remote', { headers: TUNNEL });
    ok('tunnel, no accounts: settings refused', r.status === 403, `status ${r.status}`);
    const tunWs = await connect({ headers: TUNNEL });
    ok('tunnel, no accounts: no socket', !tunWs.opened && tunWs.status === 403, `${tunWs.status}`);
    close(tunWs);
    await req('/api/remote', { method: 'PATCH', body: { tunnelHost: null } });
    r = await raw('/api/health', { Host: 'remote.example.org' });
    ok('tunnel: a closed tunnel\'s host is foreign again', r.status === 403, `status ${r.status}`);
    r = await req('/api/transport/stop_all', { method: 'POST' });
    ok('a client without a web Origin (Companion) is unaffected', r.status === 200);
    const companion = await connect();
    ok('…and still opens a socket', companion.opened);
    close(companion);
    r = await req('/api/remote', { method: 'PATCH', body: { enabled: true } });
    ok('no accounts: it cannot be switched on again', r.status === 409, `status ${r.status}`);

    // ---- restart ------------------------------------------------------------
    await req('/api/remote', { method: 'PATCH', body: { allowedHosts: ['show.example.org'],
                                                               tunnelHost: 'remote.example.org' } });
    await stop();
    ok('server restarts', await start());
    r = await req('/api/remote');
    ok('on/off, the host names and the tunnel host survive a restart',
       r.body.enabled === true && JSON.stringify(r.body.allowedHosts) === '["show.example.org"]' &&
       r.body.tunnelHost === 'remote.example.org', JSON.stringify(r.body));

    // ---- a file from the PIN version ------------------------------------------
    await stop();
    fs.writeFileSync(path.join(DATA_DIR, 'remote-access.json'), JSON.stringify({
      version: 1, enabled: true, pin: '424242', trustProxy: true, allowedHosts: [],
      tunnelHost: '', devices: [{ id: 'ab12', name: 'Old phone', hash: 'x', createdAt: 1, lastUsedAt: 1 }],
    }));
    ok('server starts on a PIN-era file', await start());
    r = await req('/api/remote');
    ok('…still on, without the PIN or the devices',
       r.body.enabled === true && !('pin' in r.body) && !('devices' in r.body), JSON.stringify(r.body));
    r = await req('/api/transport/stop_all', { method: 'POST', headers: PHONE,
                                              token: 'lpd1_ab12.whatever' });
    ok('…and a phone needs an account, whatever its old token', r.status === 403, `status ${r.status}`);
    await req('/api/remote', { method: 'PATCH', body: { enabled: false } });
  } finally {
    await stop();
    fs.rmSync(DATA_DIR, { recursive: true, force: true });
    if (!process.argv[3]) fs.rmSync(WEB_ROOT, { recursive: true, force: true });
  }
  console.log(failures ? `\n${failures} FAILED` : '\nALL PASSED');
  process.exit(failures ? 1 : 0);
})();
