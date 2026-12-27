// usage:  node client/tests/tunnel-tests.js        (from the repo root)
//
// The phone-remote tunnel (electron/tunnel.js): reading cloudflared's output,
// the host names and assets it accepts, and the manager's life cycle against a
// stand-in cloudflared and a stand-in audio server. Nothing here reaches
// Cloudflare.
const fs = require('fs');
const os = require('os');
const path = require('path');
const http = require('http');
const {
  ASSETS, assetKey, assetFor, parseRelease, parseQuickTunnelUrl, isConnectedLine,
  normalizeHostname, hostOf, backoffMs, TunnelManager, ingressServiceFor, serviceIsLocal, originFailure,
} = require('../electron/tunnel');

let failures = 0;
const check = (name, actual, expected) => {
  const a = JSON.stringify(actual);
  const e = JSON.stringify(expected);
  const pass = a === e;
  console.log(`${pass ? 'PASS' : 'FAIL'}  ${name}${pass ? '' : `   got ${a}, wanted ${e}`}`);
  if (!pass) failures++;
};
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
async function until(fn, ms = 8000) {
  const end = Date.now() + ms;
  while (Date.now() < end) { if (fn()) return true; await sleep(50); }
  return false;
}

// ---- pure helpers -----------------------------------------------------
check('quick address read from the box',
  parseQuickTunnelUrl('INF |  https://Plain-words-here.trycloudflare.com                |'),
  'https://plain-words-here.trycloudflare.com');
check('the API host is not an address', parseQuickTunnelUrl('POST https://api.trycloudflare.com/tunnel'), null);
check('a look-alike is not one', parseQuickTunnelUrl('https://a.trycloudflare.com.example.org'), null);
check('no address', parseQuickTunnelUrl('INF Requesting new quick Tunnel on trycloudflare.com...'), null);
check('connected line', isConnectedLine('INF Registered tunnel connection connIndex=0'), true);

// What the dashboard routes a named tunnel to, from cloudflared's log line.
const cfgLine = (ingress) =>
  `2026-12-13T18:00:00Z INF Updated to new configuration config=${JSON.stringify(JSON.stringify({ ingress, 'warp-routing': { enabled: false } }))} version=2`;
check('route read from the log', ingressServiceFor(cfgLine([
  { hostname: 'other.example.org', service: 'http://localhost:80' },
  { hostname: 'Remote.Example.org', service: 'https://localhost:4480' },
  { service: 'http_status:404' }]), 'remote.example.org'), 'https://localhost:4480');
check('wildcard route', ingressServiceFor(cfgLine([{ hostname: '*.example.org', service: 'http://127.0.0.1:4480' }]),
  'remote.example.org'), 'http://127.0.0.1:4480');
check('no route for the host', ingressServiceFor(cfgLine([{ service: 'http_status:404' }]), 'remote.example.org'), null);
check('other lines are not routes', ingressServiceFor('INF Registered tunnel connection', 'remote.example.org'), undefined);
check('localhost is the audio server', serviceIsLocal('http://localhost:4480', 4480), true);
check('127.0.0.1 is the audio server', serviceIsLocal('http://127.0.0.1:4480/', 4480), true);
check('https is not', serviceIsLocal('https://localhost:4480', 4480), false);
check('another port is not', serviceIsLocal('http://localhost:8080', 4480), false);
check('another machine is not', serviceIsLocal('http://192.168.1.20:4480', 4480), false);
check('a failed request is read', originFailure(
  'ERR  error="Unable to reach the origin service. The service may be down or it may not be responding to traffic from cloudflared: dial tcp [::1]:4480: connect: connection refused" cfRay=8f1-AMS event=1 ingressRule=0 originService=http://localhost:4480'),
  { service: 'http://localhost:4480' });
check('other errors are not', originFailure('ERR failed to connect to the edge'), null);
check('other line', isConnectedLine('INF Starting metrics server'), false);

check('host name kept', normalizeHostname('remote.example.org'), 'remote.example.org');
check('scheme, path and port dropped', normalizeHostname(' HTTPS://Remote.Example.org:443/x?y '), 'remote.example.org');
check('trailing dot dropped', normalizeHostname('remote.example.org.'), 'remote.example.org');
check('an IP is refused', normalizeHostname('192.168.1.5'), '');
check('a single label is refused', normalizeHostname('localhost'), '');
check('junk is refused', normalizeHostname('remote example.org'), '');
check('empty', normalizeHostname(''), '');
check('hostOf', hostOf('https://Plain.trycloudflare.com/'), 'plain.trycloudflare.com');
check('hostOf junk', hostOf('nope'), '');

check('backoff starts at 2 s', backoffMs(0), 2000);
check('backoff doubles', backoffMs(3), 16000);
check('backoff caps at a minute', backoffMs(20), 60000);

check('Windows on ARM runs the x64 build', assetKey('win32', 'arm64'), 'win32-x64');
check('mac asset is an archive', assetFor('darwin', 'arm64').archive, true);
check('no asset for an unknown platform', assetFor('freebsd', 'x64'), null);

const LIN = 'cloudflared-linux-amd64';
const H1 = 'ab'.repeat(32), H2 = 'cd'.repeat(32);
check('release read, GitHub digest first', parseRelease({ tag_name: '2026.12.0',
  assets: [{ name: 'other', digest: `sha256:${H2}` }, { name: LIN, digest: `sha256:${H1.toUpperCase()}` }], body: `${LIN}: ${H2}` }, LIN),
  { version: '2026.12.0', sha256: H1 });
check('else the hash in the release notes', parseRelease({ tag_name: '2026.12.0', assets: [{ name: LIN }],
  body: `### SHA256\n${LIN}.deb: ${H1}\n${LIN}: ${H2}\n` }, LIN), { version: '2026.12.0', sha256: H2 });
check('no hash is said so', parseRelease({ tag_name: '2026.12.0', assets: [{ name: LIN }] }, LIN).sha256, '');
check('no such asset', parseRelease({ tag_name: '2026.12.0', assets: [] }, LIN), null);
check('a tag that is no version is refused', parseRelease({ tag_name: '../../x', assets: [{ name: LIN }] }, LIN), null);
check('junk is no release', parseRelease(null, LIN), null);

// ---- the manager --------------------------------------------------------
const fakeSafeStorage = {
  isEncryptionAvailable: () => true,
  encryptString: (s) => Buffer.from(`enc:${s}`),
  decryptString: (b) => { const s = b.toString(); if (!s.startsWith('enc:')) throw new Error('bad'); return s.slice(4); },
};
const blocker = { started: 0, stopped: 0, start() { this.started++; return 7; }, stop() { this.stopped++; } };

// A stand-in cloudflared: prints what the real one prints, records its
// arguments and TUNNEL_TOKEN, and dies once on its first run when asked to.
const FAKE = `#!/usr/bin/env node
const fs = require('fs');
const out = process.env.FAKE_OUT;
fs.appendFileSync(out, JSON.stringify({ argv: process.argv.slice(2), token: process.env.TUNNEL_TOKEN || null }) + '\\n');
const named = process.argv.includes('run');
if (!named && process.env.FAKE_LIMIT) {
  process.stderr.write('ERR Error unmarshaling QuickTunnel response: status_code="429 Too Many Requests"\\n');
  process.exit(1);
}
if (process.env.FAKE_CRASH_ONCE && !fs.existsSync(out + '.crashed')) {
  fs.writeFileSync(out + '.crashed', '');
  process.stderr.write('ERR failed to connect to the edge\\n');
  process.exit(1);
}
if (named) process.stderr.write('INF Registered tunnel connection connIndex=0\\n');
else {
  // A new address each run, its line in two pieces, and connected only later.
  const n = fs.readFileSync(out, 'utf-8').trim().split('\\n').length;
  process.stderr.write('INF Requesting new quick Tunnel on trycloudflare.com...\\nINF |  https://quick-');
  setTimeout(() => process.stderr.write('run-' + n + '.trycloudflare.com  |\\n'), 100);
  setTimeout(() => process.stderr.write('INF Registered tunnel connection connIndex=0\\n'), 500);
  if (process.env.FAKE_DIE) setTimeout(() => process.exit(1), 900);
}
if (named && process.env.FAKE_SERVICE) {
  const cfg = JSON.stringify({ ingress: [{ hostname: 'remote.example.org', service: process.env.FAKE_SERVICE },
                                         { service: 'http_status:404' }] });
  process.stderr.write('INF Updated to new configuration config=' + JSON.stringify(cfg) + ' version=1\\n');
}
if (named && process.env.FAKE_ORIGIN_ERR) setTimeout(() => process.stderr.write(
  'ERR  error="Unable to reach the origin service. The service may be down: dial tcp 127.0.0.1:1: connect: connection refused" cfRay=abc-AMS event=1 ingressRule=0 originService=' + process.env.FAKE_ORIGIN_ERR + '\\n'), 300);
setInterval(() => {}, 1000);
`;

async function managerTests() {
  if (process.platform === 'win32') { console.log('SKIP  manager life cycle (needs a script as cloudflared)'); return; }

  // The audio server: answers /api/health and records PATCH /api/remote.
  const patches = [];
  const server = http.createServer((req, res) => {
    if (req.url === '/api/health') { res.end('{}'); return; }
    if (req.url === '/api/remote' && req.method === 'PATCH') {
      let body = '';
      req.on('data', (c) => { body += c; });
      req.on('end', () => { patches.push(JSON.parse(body).tunnelHost); res.end('{}'); });
      return;
    }
    res.statusCode = 404; res.end();
  });
  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const port = server.address().port;

  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'liveplay-tunnel-'));
  // Cloudflare's releases: the one offered now, and what was asked of it.
  const sha = 'c'.repeat(64);
  const gh = { release: { version: '2026.1.0', sha256: sha }, asked: 0, downloads: [], fail: '' };
  const fetchRelease = async () => { gh.asked++; if (gh.fail === 'check') throw new Error('offline'); return { ...gh.release }; };
  const download = async (url, dest) => {
    gh.downloads.push(url);
    if (gh.fail === 'download') throw new Error('checksum mismatch');
    if (!dest.endsWith('.tgz')) { fs.writeFileSync(dest, FAKE); return; }
    const src = fs.mkdtempSync(path.join(os.tmpdir(), 'liveplay-cf-'));
    fs.writeFileSync(path.join(src, 'cloudflared'), FAKE);
    require('child_process').execFileSync('tar', ['-czf', dest, '-C', src, 'cloudflared']);
    fs.rmSync(src, { recursive: true, force: true });
  };
  const cfDir = path.join(dir, 'cloudflared');
  const versions = () => fs.readdirSync(cfDir).filter((n) => /^\d{4}\./.test(n));
  const lastCheckedDaysAgo = (days) => {
    const f = path.join(cfDir, 'current.json');
    fs.writeFileSync(f, JSON.stringify({ ...JSON.parse(fs.readFileSync(f, 'utf-8')), checkedAt: Date.now() - days * 864e5 }));
  };
  const out = path.join(dir, 'runs.jsonl');
  process.env.FAKE_OUT = out;
  const runs = () => (fs.existsSync(out) ? fs.readFileSync(out, 'utf-8').trim().split('\n').filter(Boolean).map(JSON.parse) : []);

  const quiet = { warn() {}, log() {} };
  let serverInfo = { local: true, port };
  const make = () => new TunnelManager({
    dir, fetchRelease, download, safeStorage: fakeSafeStorage, powerSaveBlocker: blocker,
    getServer: () => serverInfo, log: quiet,
  });

  const cfgFile = path.join(dir, 'liveplay-tunnel.json');
  const saved = () => JSON.parse(fs.readFileSync(cfgFile, 'utf-8'));

  // which kind of tunnel a config means
  check('a fresh install offers the quick tunnel', make().snapshot().config.mode, 'quick');
  fs.writeFileSync(cfgFile, JSON.stringify({ enabled: false, hostname: 'remote.example.org', token: 'x' }));
  check('a config without a mode keeps its named tunnel', make().snapshot().config.mode, 'named');
  fs.rmSync(cfgFile);

  // quick: no host name, no token
  process.env.TUNNEL_TOKEN = 'someone-elses';
  const t = make();
  check('off by default', t.snapshot().status, 'off');
  check('nothing fetched before it is started', gh.asked, 0);
  const seen = [];
  t.on('status', (x) => seen.push([x.status, x.url]));
  await t.start();
  await until(() => t.snapshot().status === 'online');
  check('quick tunnel online at its address', t.snapshot().url, 'https://quick-run-1.trycloudflare.com');
  check('no address shown before it is connected', seen.some(([st, u]) => st !== 'online' && u), false);
  check('downloaded from Cloudflare', gh.downloads[0].startsWith('https://github.com/cloudflare/cloudflared/releases/download/2026.1.0/'), true);
  check('version reported', t.snapshot().version, '2026.1.0');
  check('points at the audio server', runs().at(-1).argv.slice(-2), ['--url', `http://127.0.0.1:${port}`]);
  check('ignores any user config', runs().at(-1).argv.includes('--config'), true);
  check('no token handed over', runs().at(-1).token, null);
  delete process.env.TUNNEL_TOKEN;
  await until(() => patches.at(-1) === 'quick-run-1.trycloudflare.com');
  check('server told the quick host', patches.at(-1), 'quick-run-1.trycloudflare.com');
  await t.stop();
  check('server told it is gone', patches.at(-1), null);

  // it dies: the address is gone, and the next run has another
  process.env.FAKE_DIE = '1';
  await t.start();
  await until(() => t.snapshot().status === 'restarting');
  delete process.env.FAKE_DIE;
  check('no address while restarting', t.snapshot().url, null);
  await until(() => patches.at(-1) === null);
  check('a dead quick address is taken back', patches.at(-1), null);
  await until(() => t.snapshot().status === 'online');
  check('back at a new address', t.snapshot().url, 'https://quick-run-3.trycloudflare.com');
  await until(() => patches.at(-1) === 'quick-run-3.trycloudflare.com');
  check('server told the new one', patches.at(-1), 'quick-run-3.trycloudflare.com');
  await t.stop();

  process.env.FAKE_LIMIT = '1';
  await t.start();
  await until(() => t.snapshot().status === 'restarting');
  check('a rate limit is explained', t.snapshot().error, 'rateLimited');
  delete process.env.FAKE_LIMIT;
  await t.stop();

  // named: needs both
  let ran = runs().length;
  await t.setConfig({ mode: 'named' });
  check('mode saved', saved().mode, 'named');
  await t.start();
  check('no start without a host name and token', t.snapshot().error, 'namedIncomplete');
  check('and nothing run', runs().length, ran);
  await t.stop();
  let badMode = '';
  try { await t.setConfig({ mode: 'other' }); } catch (e) { badMode = e.message.split(':')[0]; }
  check('an unknown mode is refused', badMode, 'mode');
  blocker.started = 0; blocker.stopped = 0;

  // the token is a secret
  let threw = '';
  try { await t.setConfig({ token: 'short' }); } catch (e) { threw = e.message.split(':')[0]; }
  check('a malformed token is refused', threw, 'token');
  threw = '';
  try { await t.setConfig({ hostname: '10.0.0.1' }); } catch (e) { threw = e.message.split(':')[0]; }
  check('an IP as host name is refused', threw, 'hostname');

  const token = 'eyJhIjoiYWJjIiwidCI6ImRlZiIsInMiOiJnaGkifQ==';
  await t.setConfig({ hostname: 'https://Remote.Example.org/', token });
  const stored = fs.readFileSync(path.join(dir, 'liveplay-tunnel.json'), 'utf-8');
  check('token not stored in the clear', stored.includes(token), false);
  check('config file is private', (fs.statSync(path.join(dir, 'liveplay-tunnel.json')).mode & 0o077), 0);
  check('renderer never sees the token', JSON.stringify(t.snapshot()).includes(token), false);
  check('renderer sees that there is one', t.snapshot().config.hasToken, true);
  check('host name normalized', t.snapshot().config.hostname, 'remote.example.org');

  await t.start();
  await until(() => t.snapshot().status === 'online');
  check('tunnel online', t.snapshot().url, 'https://remote.example.org');
  check('token handed over in the environment', runs().at(-1).token, token);
  check('token not on the command line', runs().at(-1).argv.join(' ').includes(token), false);
  check('runs the named tunnel', runs().at(-1).argv.at(-1), 'run');
  check('never asks for a quick tunnel', runs().at(-1).argv.includes('--url'), false);
  check('ignores any user config', runs().at(-1).argv.includes('--config'), true);
  await until(() => patches.at(-1) === 'remote.example.org');
  check('server told the host', patches.at(-1), 'remote.example.org');
  check('server copy confirmed', t.snapshot().serverSynced, true);
  check('computer kept awake', blocker.started, 1);
  check('enabled is remembered',
    JSON.parse(fs.readFileSync(path.join(dir, 'liveplay-tunnel.json'), 'utf-8')).enabled, true);
  check('no warning without a route line', t.snapshot().warning, null);
  await t.stop();
  check('stopped', t.snapshot().status, 'off');
  check('server told the host is gone', patches.at(-1), null);
  check('sleep allowed again', blocker.stopped, 1);

  // the dashboard routes the host name to the wrong place
  process.env.FAKE_SERVICE = 'https://localhost:4480';
  await t.start();
  await until(() => t.snapshot().warning !== null);
  check('a wrong route is reported', t.snapshot().warning,
    { code: 'wrongService', service: 'https://localhost:4480', host: 'remote.example.org',
      expected: `http://127.0.0.1:${port}` });
  await t.stop();
  check('stopping clears the warning', t.snapshot().warning, null);

  // the route is right, yet a request does not get through
  process.env.FAKE_SERVICE = `http://localhost:${port}`;
  process.env.FAKE_ORIGIN_ERR = `http://localhost:${port}`;
  await t.start();
  await until(() => t.snapshot().warning !== null);
  check('a failed request is reported', t.snapshot().warning?.code, 'originUnreachable');
  delete process.env.FAKE_ORIGIN_ERR;
  await t.stop();
  await t.start();
  await until(() => t.snapshot().status === 'online');
  await new Promise((r) => setTimeout(r, 500));
  check('a right route warns of nothing', t.snapshot().warning, null);
  delete process.env.FAKE_SERVICE;

  // a new manager (the app restarted) picks the config back up
  await t.shutdown();
  const t2 = make();
  check('host name survives a restart', t2.snapshot().config.hostname, 'remote.example.org');
  check('token survives a restart', t2.snapshot().config.hasToken, true);
  t2.autostart();
  await until(() => t2.snapshot().status === 'online');
  check('autostart brings it back', t2.snapshot().status, 'online');
  await t2.stop();

  // crash → restart with backoff, at the same address
  process.env.FAKE_CRASH_ONCE = '1';
  const patchesBefore = patches.length;
  const before = runs().length;
  await t2.start();
  await until(() => t2.snapshot().status === 'restarting', 3000);
  check('a crash is noticed', t2.snapshot().status, 'restarting');
  check('and explained', t2.snapshot().error, 'network');
  await until(() => t2.snapshot().status === 'online', 6000);
  check('restarted after the backoff', t2.snapshot().status, 'online');
  check('ran twice', runs().length - before, 2);
  check('the server kept the address through the crash',
    patches.slice(patchesBefore).includes(null), false);
  delete process.env.FAKE_CRASH_ONCE;
  await t2.stop();
  await t2.setConfig({ token: '' });
  check('token cleared', t2.snapshot().config.hasToken, false);

  // refusals
  serverInfo = { local: false, port };
  const t3 = make();
  await t3.start();
  check('no tunnel to a remote server', t3.snapshot().error, 'remoteMode');
  await t3.stop();
  serverInfo = { local: true, port };

  await t3.setConfig({ hostname: '' });
  await t3.start();
  check('needs host and token', t3.snapshot().error, 'namedIncomplete');
  await t3.stop();

  // cloudflared's version is its own, not LivePlay's
  const t4 = make();
  await t4.setConfig({ mode: 'quick' });
  const cycle = async () => { await t4.start(); await until(() => ['online', 'error'].includes(t4.snapshot().status)); const s = t4.snapshot(); await t4.stop(); return s; };
  gh.release = { version: '2026.2.0', sha256: sha };
  gh.asked = 0;
  check('checked today: the same version', (await cycle()).version, '2026.1.0');
  check('and not asked again', gh.asked, 0);
  lastCheckedDaysAgo(2);
  gh.fail = 'check';
  check('no answer: runs what it has', [(await cycle()).status, t4.snapshot().version], ['online', '2026.1.0']);
  gh.fail = 'download';
  check('a bad download: runs what it has', [(await cycle()).status, t4.snapshot().version], ['online', '2026.1.0']);
  gh.fail = '';
  gh.release.sha256 = '';
  check('no checksum: not taken', (await cycle()).version, '2026.1.0');
  gh.release.sha256 = sha;
  await t4.start();
  await until(() => t4.snapshot().status === 'online');
  check('updated on start', t4.snapshot().version, '2026.2.0');
  check('the old copy is removed', versions(), ['2026.2.0']);
  gh.release = { version: '2026.3.0', sha256: sha };
  lastCheckedDaysAgo(2);
  t4.proc.kill();
  await until(() => t4.snapshot().status === 'restarting');
  await until(() => t4.snapshot().status === 'online');
  check('a crash restarts the same version', t4.snapshot().version, '2026.2.0');
  await t4.stop();

  fs.rmSync(cfDir, { recursive: true });
  gh.fail = 'check';
  check('first use offline is explained', (await cycle()).error, 'download');
  gh.fail = '';
  gh.release.sha256 = '';
  check('nothing runs without a checksum', (await cycle()).error, 'unverified');

  server.close();
  fs.rmSync(dir, { recursive: true, force: true });
}

managerTests().then(() => {
  console.log(failures ? `\n${failures} check(s) failed` : '\nAll checks passed');
  process.exit(failures ? 1 : 0);
}, (e) => { console.error(e); process.exit(1); });
