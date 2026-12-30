// =====================================================================
// tunnel.js — phone remote away from the venue, over a Cloudflare Tunnel
// ---------------------------------------------------------------------
// The desktop app runs Cloudflare's `cloudflared` next to the audio server so
// a phone can reach the show from anywhere. Two kinds:
//
//   quick  — no Cloudflare account, domain or token: cloudflared asks for a
//            random https://<words>.trycloudflare.com address. It lasts as
//            long as this process; every start gets a new one, so phones scan
//            the code and sign in again.
//   named  — the operator's own tunnel (Cloudflare dashboard → Networking →
//            Tunnels), run with its token, at the operator's own host name,
//            e.g. remote.example.org: the same address every time, so phones
//            stay signed in across restarts.
//
// What this module does NOT decide is who gets in. The server does: every
// request through the tunnel needs an account, and while accounts are off
// nothing but the sign-in page gets through
// (server/include/liveplay/core/remote_access.hpp). This module only keeps the
// pipe up and tells the server the tunnel's host name (PATCH /api/remote
// {tunnelHost}), which the server needs for its Host allow-list.
//
// cloudflared itself comes from Cloudflare's GitHub releases, not with
// LivePlay, and its version does not depend on LivePlay's: starting the tunnel
// looks for the latest release, at most once a day, and checks the download
// against the SHA-256 GitHub lists for it. Nothing runs that does not match.
// With no answer, or a failed download, the copy already here is used. A
// restart after a crash never updates, so nothing changes mid-show. Kept in
// userData, one folder per version.
//
// It is a child of the app: it stops when LivePlay quits and starts again
// when LivePlay starts if it was on. While it runs the computer is kept awake
// (powerSaveBlocker), and if cloudflared dies it is restarted with a backoff.
//
// A named tunnel's token is a credential: stored only encrypted with the
// OS keychain (Electron safeStorage), handed to cloudflared in its
// environment (not its command line, which other users can list), and never
// sent back to the renderer.
// =====================================================================
'use strict';

const fs = require('fs');
const path = require('path');
const http = require('http');
const https = require('https');
const crypto = require('crypto');
const { spawn, execFile } = require('child_process');
const { EventEmitter } = require('events');

const DOWNLOAD_BASE = 'https://github.com/cloudflare/cloudflared/releases/download';
const LATEST_RELEASE = 'https://api.github.com/repos/cloudflare/cloudflared/releases/latest';
const UPDATE_CHECK_MS = 24 * 60 * 60 * 1000;

// Release asset per platform. Windows on ARM runs the x64 build (Cloudflare
// ships no arm64 Windows binary).
const ASSETS = {
  'darwin-arm64': 'cloudflared-darwin-arm64.tgz',
  'darwin-x64': 'cloudflared-darwin-amd64.tgz',
  'linux-x64': 'cloudflared-linux-amd64',
  'linux-arm64': 'cloudflared-linux-arm64',
  'win32-x64': 'cloudflared-windows-amd64.exe',
};

function assetKey(platform, arch) {
  if (platform === 'win32') return 'win32-x64';
  return `${platform}-${arch}`;
}

// This computer's release asset, or null if Cloudflare has nothing for it.
function assetFor(platform, arch) {
  const file = ASSETS[assetKey(platform, arch)];
  if (!file) return null;
  return { file, archive: file.endsWith('.tgz'), exe: platform === 'win32' ? 'cloudflared.exe' : 'cloudflared' };
}

// { version, sha256 } of `file` in GitHub's answer about a release. The hash
// is the one GitHub computed for the asset, else the one Cloudflare lists in
// the release notes ("cloudflared-linux-amd64: 0123…"), else ''. Null when it
// is not a release with that file. The version becomes a folder name and part
// of a URL, so only Cloudflare's own form (2026.12.0) is taken.
function parseRelease(json, file) {
  const version = String(json?.tag_name || '');
  if (!/^\d{4}\.\d{1,2}\.\d{1,4}$/.test(version)) return null;
  const asset = (Array.isArray(json.assets) ? json.assets : []).find((a) => a?.name === file);
  if (!asset) return null;
  const digest = /^sha256:([0-9a-f]{64})$/i.exec(String(asset.digest || ''));
  let sha256 = digest ? digest[1] : '';
  if (!sha256) {
    for (const m of String(json.body || '').matchAll(/(cloudflared-[\w.-]+)\s*:\s*([0-9a-f]{64})\b/gi)) {
      if (m[1] === file) sha256 = m[2];
    }
  }
  return { version, sha256: sha256.toLowerCase() };
}

function fetchLatestRelease(file, { timeoutMs = 10000 } = {}) {
  return new Promise((resolve, reject) => {
    const req = https.get(LATEST_RELEASE, {
      headers: { 'User-Agent': 'LivePlay', Accept: 'application/vnd.github+json' }, timeout: timeoutMs,
    }, (res) => {
      if (res.statusCode !== 200) { res.resume(); reject(new Error(`release check: HTTP ${res.statusCode}`)); return; }
      let body = '';
      res.setEncoding('utf8');
      res.on('data', (c) => { body += c; if (body.length > 4e6) req.destroy(new Error('release check: answer too long')); });
      res.on('error', reject);
      res.on('end', () => {
        let release = null;
        try { release = parseRelease(JSON.parse(body), file); } catch { /* below */ }
        if (release) resolve(release); else reject(new Error(`release check: no usable release with ${file}`));
      });
    });
    req.on('error', reject);
    req.on('timeout', () => req.destroy(new Error('release check timed out')));
  });
}

// The quick tunnel's address, from the box cloudflared logs it in
// ("|  https://plain-words-here.trycloudflare.com  |"). The API host
// cloudflared asks for it is not it.
function parseQuickTunnelUrl(text) {
  const re = /https:\/\/([a-z0-9-]+)\.trycloudflare\.com(?![a-z0-9.-])/gi;
  let m;
  while ((m = re.exec(String(text || '')))) {
    if (m[1].toLowerCase() !== 'api') return `https://${m[1].toLowerCase()}.trycloudflare.com`;
  }
  return null;
}

// cloudflared logs this once per edge connection it holds.
function isConnectedLine(text) {
  return /Registered tunnel connection/i.test(String(text || ''));
}

// A named tunnel's routes come from the Cloudflare dashboard, not from us, and
// cloudflared logs them when it gets them:
//   INF Updated to new configuration config="{\"ingress\":[{\"hostname\":\"a.example.org\",\"service\":\"http://localhost:4480\"},…]}" version=3
// The service routed for `hostname`; null when no route names it; undefined
// when the line is not that one.
function ingressServiceFor(line, hostname) {
  const m = /Updated to new configuration config="((?:[^"\\]|\\.)*)"/.exec(String(line || ''));
  if (!m) return undefined;
  let cfg;
  try { cfg = JSON.parse(JSON.parse(`"${m[1]}"`)); } catch { return undefined; }
  const host = String(hostname || '').toLowerCase();
  for (const rule of Array.isArray(cfg?.ingress) ? cfg.ingress : []) {
    const h = typeof rule?.hostname === 'string' ? rule.hostname.toLowerCase() : '';
    if (!h) continue;
    if (h === host || (h.startsWith('*.') && host.endsWith(h.slice(1)))) return String(rule.service ?? '');
  }
  return null;
}

// Whether a route's service is this computer's audio server. Plain HTTP only:
// an https:// service makes cloudflared speak TLS to a server that does not.
function serviceIsLocal(service, port) {
  const m = /^http:\/\/(localhost|127\.0\.0\.1|\[::1\]):(\d+)\/?$/i.exec(String(service || '').trim());
  return !!m && Number(m[2]) === Number(port);
}

// A request cloudflared could not pass on, which Cloudflare answers with 502:
//   ERR error="Unable to reach the origin service. …: dial tcp [::1]:4480: connect: connection refused" … originService=http://localhost:4480
function originFailure(line) {
  const s = String(line || '');
  if (!/Unable to reach the origin service/i.test(s)) return null;
  const m = /originService=(\S+)/.exec(s);
  return { service: m ? m[1] : null };
}

// A host name typed by the operator: scheme, path and port dropped, lower
// case. '' unless it is a plausible DNS name (never an IP: a tunnel has a name).
function normalizeHostname(input) {
  let s = String(input || '').trim().toLowerCase();
  s = s.replace(/^[a-z][a-z0-9+.-]*:\/\//, '');
  s = s.split(/[/?#]/)[0];
  s = s.replace(/:\d+$/, '').replace(/\.$/, '');
  const label = '[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?';
  const ok = s.length <= 253 && new RegExp(`^(?:${label}\\.)+[a-z]{2,63}$`).test(s);
  return ok ? s : '';
}

function hostOf(url) {
  try { return new URL(url).hostname.toLowerCase(); } catch { return ''; }
}

// 2 s, 4 s, 8 s … up to a minute between restarts.
function backoffMs(attempt) {
  return Math.min(60000, 2000 * 2 ** Math.max(0, attempt));
}

// Download `url` to `dest`, following redirects, hashing as it streams. The
// file only appears at `dest` if its SHA-256 is `sha256`.
function downloadVerified(url, dest, sha256, { onProgress, redirects = 5, timeoutMs = 60000 } = {}) {
  return new Promise((resolve, reject) => {
    const req = https.get(url, { headers: { 'User-Agent': 'LivePlay' }, timeout: timeoutMs }, (res) => {
      const { statusCode, headers } = res;
      if (statusCode >= 300 && statusCode < 400 && headers.location) {
        res.resume();
        if (redirects <= 0) { reject(new Error('too many redirects')); return; }
        const next = new URL(headers.location, url).toString();
        downloadVerified(next, dest, sha256, { onProgress, redirects: redirects - 1, timeoutMs })
          .then(resolve, reject);
        return;
      }
      if (statusCode !== 200) {
        res.resume();
        reject(new Error(`HTTP ${statusCode}`));
        return;
      }
      const total = Number(headers['content-length']) || 0;
      let got = 0;
      const hash = crypto.createHash('sha256');
      const tmp = `${dest}.download`;
      const file = fs.createWriteStream(tmp);
      const fail = (err) => { file.destroy(); fs.rm(tmp, { force: true }, () => reject(err)); };
      res.on('data', (chunk) => {
        hash.update(chunk);
        got += chunk.length;
        if (onProgress && total) onProgress(got / total);
      });
      res.on('error', fail);
      file.on('error', fail);
      file.on('finish', () => {
        file.close((closeErr) => {
          if (closeErr) { fail(closeErr); return; }
          const digest = hash.digest('hex');
          if (digest !== String(sha256).toLowerCase()) {
            fail(new Error(`checksum mismatch (got ${digest})`));
            return;
          }
          try { fs.renameSync(tmp, dest); resolve(); } catch (e) { fail(e); }
        });
      });
      res.pipe(file);
    });
    req.on('error', reject);
    req.on('timeout', () => req.destroy(new Error('download timed out')));
  });
}

function execFileP(cmd, args) {
  return new Promise((resolve, reject) => {
    execFile(cmd, args, { windowsHide: true }, (err, stdout, stderr) => {
      if (err) reject(new Error(String(stderr || err.message).trim())); else resolve(stdout);
    });
  });
}

// ---------------------------------------------------------------------
// The manager
// ---------------------------------------------------------------------
class TunnelManager extends EventEmitter {
  // dir           userData folder for binaries and the config
  // safeStorage   Electron safeStorage (token encryption)
  // powerSaveBlocker  Electron powerSaveBlocker (optional)
  // getServer     () => ({ local: bool, port: number }) — the audio server
  // fetchRelease, download  stand-ins for tests
  constructor({ dir, safeStorage, powerSaveBlocker, getServer,
                platform = process.platform, arch = process.arch, log = console,
                fetchRelease = fetchLatestRelease, download = downloadVerified } = {}) {
    super();
    this.dir = dir;
    this.fetchRelease = fetchRelease;
    this.download = download;
    this.lookForUpdate = true;
    this.safeStorage = safeStorage;
    this.powerSaveBlocker = powerSaveBlocker;
    this.getServer = getServer;
    this.platform = platform;
    this.arch = arch;
    this.log = log;
    this.configPath = path.join(dir, 'liveplay-tunnel.json');
    this.config = this._readConfig();
    this.proc = null;
    this.stopping = false;
    this.attempt = 0;
    this.retryTimer = null;
    this.blockerId = null;
    this.lines = [];
    this.state = { status: 'off', url: null, host: null, error: null, progress: null, serverSynced: false,
                   warning: null, version: null };
    this.warningTimer = null;
  }

  // ---- config ---------------------------------------------------------
  _readConfig() {
    try {
      const c = JSON.parse(fs.readFileSync(this.configPath, 'utf-8'));
      const hostname = normalizeHostname(c.hostname);
      const token = typeof c.token === 'string' ? c.token : '';
      // A file without a mode is from when only named tunnels were offered.
      const mode = ['quick', 'named'].includes(c.mode) ? c.mode : (hostname || token ? 'named' : 'quick');
      return {
        enabled: c.enabled === true,
        mode,
        hostname,
        token,
      };
    } catch {
      return { enabled: false, mode: 'quick', hostname: '', token: '' };
    }
  }

  _writeConfig() {
    fs.mkdirSync(this.dir, { recursive: true });
    const tmp = `${this.configPath}.tmp`;
    fs.writeFileSync(tmp, JSON.stringify(this.config, null, 2), { mode: 0o600 });
    fs.renameSync(tmp, this.configPath);
  }

  // What the renderer may see: never the token.
  publicConfig() {
    const { enabled, mode, hostname, token } = this.config;
    return { enabled, mode, hostname, hasToken: !!token, canStoreToken: this._canEncrypt() };
  }

  snapshot() {
    return { ...this.state, config: this.publicConfig(), version: this.state.version || this._installed()?.version || null };
  }

  _canEncrypt() {
    try { return !!this.safeStorage && this.safeStorage.isEncryptionAvailable(); } catch { return false; }
  }

  _token() {
    if (!this.config.token) return '';
    try { return this.safeStorage.decryptString(Buffer.from(this.config.token, 'base64')); } catch { return ''; }
  }

  // { mode?, hostname?, token? } — token: a string sets it, '' clears it,
  // undefined keeps it. Changing what runs restarts a running tunnel.
  async setConfig(patch = {}) {
    const next = { ...this.config };
    if (patch.mode !== undefined) {
      if (patch.mode !== 'quick' && patch.mode !== 'named') throw new Error('mode: expected quick or named');
      next.mode = patch.mode;
    }
    if (patch.hostname !== undefined) {
      const h = normalizeHostname(patch.hostname);
      if (patch.hostname && !h) throw new Error('hostname: expected a host name like remote.example.org');
      next.hostname = h;
    }
    if (patch.token !== undefined) {
      const t = String(patch.token || '').trim();
      if (!t) next.token = '';
      else {
        if (!/^[A-Za-z0-9+/=_-]{20,4096}$/.test(t)) throw new Error('token: expected the tunnel token from the Cloudflare dashboard');
        if (!this._canEncrypt()) throw new Error('token: this computer has no secure storage for it');
        next.token = this.safeStorage.encryptString(t).toString('base64');
      }
    }
    // A quick tunnel does not use the host name or the token.
    const changed = next.mode !== this.config.mode || (next.mode === 'named' &&
      (next.hostname !== this.config.hostname || next.token !== this.config.token));
    this.config = next;
    this._writeConfig();
    if (changed && this.config.enabled) await this._restart();
    this._emit();
    return this.snapshot();
  }

  // ---- lifecycle --------------------------------------------------------
  async start() {
    this.config.enabled = true;
    this._writeConfig();
    this.attempt = 0;
    this.lookForUpdate = true;
    await this._run();
    return this.snapshot();
  }

  async stop() {
    this.config.enabled = false;
    this._writeConfig();
    await this._halt({ clearServer: true });
    this._setWarning(null);
    this._set({ status: 'off', url: null, host: null, error: null, progress: null });
    return this.snapshot();
  }

  // At app start: bring the tunnel back if it was on.
  autostart() {
    if (this.config.enabled) void this._run();
  }

  // App quitting: stop the child; tell the server the address is gone.
  async shutdown() {
    await this._halt({ clearServer: true });
  }

  // The process is exiting (app.exit skips quit events): end cloudflared now,
  // synchronously, so it does not outlive the app.
  killNow() {
    const proc = this.proc;
    this.proc = null;
    if (proc) { try { proc.kill(); } catch { /* gone */ } }
  }

  async _restart() {
    await this._halt({ clearServer: true });
    this.attempt = 0;
    await this._run();
  }

  async _halt({ clearServer }) {
    if (this.retryTimer) { clearTimeout(this.retryTimer); this.retryTimer = null; }
    const proc = this.proc;
    this.proc = null;
    if (proc) {
      this.stopping = true;
      await new Promise((resolve) => {
        const done = () => resolve();
        proc.once('exit', done);
        try { proc.kill(); } catch { resolve(); }
        setTimeout(() => { try { proc.kill('SIGKILL'); } catch { /* gone */ } resolve(); }, 3000);
      });
      this.stopping = false;
    }
    this._unblockSleep();
    if (clearServer && this.state.serverSynced !== null) await this._syncServer('');
  }

  _scheduleRetry(reason) {
    if (!this.config.enabled || this.retryTimer) return;
    const wait = backoffMs(this.attempt++);
    this._set({ status: 'restarting', error: reason, url: null });
    this.retryTimer = setTimeout(() => { this.retryTimer = null; void this._run(); }, wait);
  }

  async _run() {
    if (this.proc || this.retryTimer) return;
    if (!this.config.enabled) return;
    const server = this.getServer();
    if (!server || !server.local) {
      this._set({ status: 'error', error: 'remoteMode' });
      return;
    }
    if (this.config.mode === 'named' && (!this.config.hostname || !this._token())) {
      this._set({ status: 'error', error: 'namedIncomplete' });
      return;
    }
    if (!(await this._serverUp(server.port))) {
      this._scheduleRetry('serverDown');
      return;
    }
    let bin;
    try {
      bin = await this._ensureBinary();
    } catch (e) {
      this.log.warn('[tunnel] cloudflared unavailable:', e.message);
      this._set({ status: 'error', error: e.code || 'download', detail: e.message, progress: null });
      return;
    }
    this._spawn(bin, server.port);
  }

  _spawn(bin, port) {
    const named = this.config.mode === 'named';
    const emptyConfig = path.join(this.dir, 'cloudflared', 'empty-config.yml');
    try { fs.writeFileSync(emptyConfig, '{}\n'); } catch { /* best effort */ }
    // --config: an empty file, so a ~/.cloudflared/config.yml the operator
    // has for something else can neither break a quick tunnel nor redirect
    // this one. A named tunnel's routes come from the dashboard.
    const args = named
      ? ['tunnel', '--no-autoupdate', '--config', emptyConfig, 'run']
      : ['tunnel', '--no-autoupdate', '--config', emptyConfig, '--url', `http://127.0.0.1:${port}`];
    const env = { ...process.env };
    delete env.TUNNEL_TOKEN;
    if (named) env.TUNNEL_TOKEN = this._token();

    this.lines = [];
    this._set({ status: 'starting', url: null, host: null, error: null, progress: null, serverSynced: false });
    const proc = spawn(bin, args, { env, stdio: ['ignore', 'pipe', 'pipe'], windowsHide: true });
    this.proc = proc;
    this._blockSleep();

    const startTimer = setTimeout(() => {
      if (this.proc === proc && this.state.status === 'starting') {
        this.log.warn('[tunnel] no connection after 45 s; restarting cloudflared');
        try { proc.kill(); } catch { /* gone */ }
      }
    }, 45000);

    this._setWarning(null);
    // Online once connected and, for a quick tunnel, once it has its address.
    let url = named ? `https://${this.config.hostname}` : null;
    let connected = false;
    const partial = { out: '', err: '' };   // a line may arrive in two pieces
    const onText = (from) => (buf) => {
      const lines = (partial[from] + buf.toString()).split(/\r?\n/);
      partial[from] = lines.pop();
      for (const line of lines) {
        if (!line.trim()) continue;
        this.lines.push(line.trim());
        if (named) this._watchRoute(line, port);
        else if (!url) url = parseQuickTunnelUrl(line);
        if (isConnectedLine(line)) connected = true;
      }
      if (this.lines.length > 40) this.lines.splice(0, this.lines.length - 40);
      if (connected && url && this.proc === proc && this.state.status !== 'online') void this._online(url);
    };
    proc.stdout.on('data', onText('out'));
    proc.stderr.on('data', onText('err'));
    proc.on('error', (e) => this.log.warn('[tunnel] cloudflared failed to start:', e.message));
    proc.on('exit', (code) => {
      clearTimeout(startTimer);
      if (this.proc === proc) this.proc = null;
      if (this.stopping || !this.config.enabled) return;
      this.log.warn(`[tunnel] cloudflared exited (${code}); last output:\n${this.lines.slice(-8).join('\n')}`);
      this._unblockSleep();
      // A quick tunnel's address died with it. A named one comes back at the
      // same address, so the server's copy stays.
      if (!named) void this._syncServer('');
      this._scheduleRetry(this._diagnose());
    });
  }

  // Running, but would a phone get through? Says why not when cloudflared
  // shows it: the dashboard routes the host name somewhere else (or nowhere),
  // or a request just failed to reach the audio server (a 502 on the phone).
  _watchRoute(line, port) {
    const expected = `http://127.0.0.1:${port}`;
    const host = this.config.hostname;
    const service = ingressServiceFor(line, host);
    if (service !== undefined) {
      this._setWarning(service !== null && serviceIsLocal(service, port) ? null
        : { code: service === null ? 'noRoute' : 'wrongService', service, host, expected });
      return;
    }
    const failed = originFailure(line);
    if (!failed) return;
    // A wrong route already says why; this one is for a route that looks right.
    const code = this.state.warning?.code;
    if (code === 'noRoute' || code === 'wrongService') return;
    this._setWarning({ code: 'originUnreachable', service: failed.service, host, expected });
    // Passing: the audio server may only have been restarting. Clear it once
    // two minutes go by without another.
    this.warningTimer = setTimeout(() => { this.warningTimer = null; this._setWarning(null); }, 120_000);
    this.warningTimer.unref?.();
  }

  _setWarning(warning) {
    if (this.warningTimer) { clearTimeout(this.warningTimer); this.warningTimer = null; }
    if (JSON.stringify(warning) === JSON.stringify(this.state.warning)) return;
    this._set({ warning });
  }

  // A one-word reason the UI can translate, from what cloudflared said.
  _diagnose() {
    const tail = this.lines.slice(-12).join('\n');
    if (/Unauthorized|invalid token|Invalid tunnel secret|provided token is invalid/i.test(tail)) return 'badToken';
    if (/\b429\b|Too Many Requests/i.test(tail)) return 'rateLimited';
    if (/no such host|dial tcp|connection refused|timeout|failed to connect/i.test(tail)) return 'network';
    return 'exited';
  }

  async _online(url) {
    this.attempt = 0;
    const host = hostOf(url);
    this._set({ status: 'online', url, host, error: null });
    await this._syncServer(host);
  }

  // ---- the audio server -------------------------------------------------
  _serverUp(port) {
    return new Promise((resolve) => {
      const req = http.get({ host: '127.0.0.1', port, path: '/api/health', timeout: 1500 }, (res) => {
        res.resume();
        resolve(res.statusCode === 200);
      });
      req.on('error', () => resolve(false));
      req.on('timeout', () => { req.destroy(); resolve(false); });
    });
  }

  // PATCH /api/remote {tunnelHost} as this machine (loopback, no forwarding
  // headers). With accounts on that needs an administrator; then the renderer,
  // signed in, does it instead (serverSynced: false tells it to).
  _syncServer(host) {
    const server = this.getServer();
    if (!server || !server.local) return Promise.resolve(false);
    const body = JSON.stringify({ tunnelHost: host || null });
    return new Promise((resolve) => {
      const req = http.request({
        host: '127.0.0.1', port: server.port, path: '/api/remote', method: 'PATCH', timeout: 3000,
        headers: { 'Content-Type': 'application/json', 'Content-Length': Buffer.byteLength(body) },
      }, (res) => {
        res.resume();
        const ok = res.statusCode === 200;
        if (!ok) this.log.warn(`[tunnel] server did not take the tunnel host (HTTP ${res.statusCode})`);
        if (host) this._set({ serverSynced: ok });
        resolve(ok);
      });
      req.on('error', () => { if (host) this._set({ serverSynced: false }); resolve(false); });
      req.on('timeout', () => { req.destroy(); });
      req.end(body);
    });
  }

  // ---- cloudflared on disk ---------------------------------------------
  _home(version) { return path.join(this.dir, 'cloudflared', version); }

  // The copy that would run: { version, sha256, checkedAt, bin }, or null.
  _installed() {
    const asset = assetFor(this.platform, this.arch);
    if (!asset) return null;
    try {
      const c = JSON.parse(fs.readFileSync(path.join(this.dir, 'cloudflared', 'current.json'), 'utf-8'));
      if (!/^[\d.]+$/.test(c.version)) return null;
      const bin = path.join(this._home(c.version), asset.exe);
      return this._verified(c, bin) ? { version: c.version, sha256: c.sha256, checkedAt: Number(c.checkedAt) || 0, bin } : null;
    } catch { return null; }
  }

  // Written only after the download matched its checksum.
  _verified({ version, sha256 }, bin) {
    try {
      return fs.existsSync(bin) && !!sha256 &&
        fs.readFileSync(path.join(this._home(version), '.verified'), 'utf-8').trim() === sha256;
    } catch { return false; }
  }

  async _ensureBinary() {
    const asset = assetFor(this.platform, this.arch);
    if (!asset) throw Object.assign(new Error(`no cloudflared for ${this.platform}-${this.arch}`), { code: 'unsupported' });
    const have = this._installed();
    const age = have ? Date.now() - have.checkedAt : Infinity;
    if (have && (!this.lookForUpdate || (age >= 0 && age < UPDATE_CHECK_MS))) return this._use(have);
    try {
      const release = await this.fetchRelease(asset.file);
      if (!/^[0-9a-f]{64}$/.test(release.sha256)) {
        throw Object.assign(new Error(`cloudflared ${release.version} has no published checksum`), { code: 'unverified' });
      }
      return this._use(await this._install(asset, release));
    } catch (e) {
      if (!have) throw e;
      this.log.warn(`[tunnel] no cloudflared update (${e.message}); using ${have.version}`);
      return this._use(have);
    }
  }

  _use({ version, bin }) {
    this.lookForUpdate = false;
    this._set({ version, progress: null });
    return bin;
  }

  async _install(asset, release) {
    const root = path.join(this.dir, 'cloudflared');
    const home = this._home(release.version);
    const bin = path.join(home, asset.exe);
    if (!this._verified(release, bin)) {
      fs.rmSync(home, { recursive: true, force: true });
      fs.mkdirSync(home, { recursive: true });
      const file = path.join(home, asset.file);
      this._set({ status: 'downloading', progress: 0, error: null, version: release.version });
      await this.download(`${DOWNLOAD_BASE}/${release.version}/${asset.file}`, file, release.sha256, {
        onProgress: (p) => this._set({ progress: Math.round(p * 100) / 100 }),
      });
      if (asset.archive) {
        await execFileP('tar', ['-xzf', file, '-C', home]);
        fs.rmSync(file, { force: true });
      } else if (file !== bin) {
        fs.renameSync(file, bin);
      }
      if (this.platform !== 'win32') fs.chmodSync(bin, 0o755);
      fs.writeFileSync(path.join(home, '.verified'), release.sha256);
    }
    const current = path.join(root, 'current.json');
    fs.writeFileSync(`${current}.tmp`, JSON.stringify({ ...release, checkedAt: Date.now() }, null, 2));
    fs.renameSync(`${current}.tmp`, current);
    for (const d of fs.readdirSync(root, { withFileTypes: true })) {
      if (!d.isDirectory() || d.name === release.version || !/^\d{4}\.\d+\.\d+$/.test(d.name)) continue;
      try { fs.rmSync(path.join(root, d.name), { recursive: true, force: true }); } catch { /* in use: next time */ }
    }
    return { version: release.version, bin };
  }

  // ---- misc -----------------------------------------------------------
  _blockSleep() {
    if (this.blockerId !== null || !this.powerSaveBlocker) return;
    try { this.blockerId = this.powerSaveBlocker.start('prevent-app-suspension'); } catch { /* fine */ }
  }

  _unblockSleep() {
    if (this.blockerId === null || !this.powerSaveBlocker) return;
    try { this.powerSaveBlocker.stop(this.blockerId); } catch { /* fine */ }
    this.blockerId = null;
  }

  _set(patch) {
    this.state = { ...this.state, ...patch };
    this._emit();
  }

  _emit() {
    this.emit('status', this.snapshot());
  }
}

module.exports = {
  ASSETS,
  assetKey,
  assetFor,
  parseRelease,
  parseQuickTunnelUrl,
  isConnectedLine,
  ingressServiceFor,
  serviceIsLocal,
  originFailure,
  normalizeHostname,
  hostOf,
  backoffMs,
  downloadVerified,
  TunnelManager,
};
