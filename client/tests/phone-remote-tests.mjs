// =====================================================================
// phone-remote-tests.mjs  —  the browser side of phone remote
// ---------------------------------------------------------------------
// usage:  node client/tests/phone-remote-tests.mjs      (from the repo root)
//
// Guards the client half of phone remote that has no server to hide behind:
//
//   * a browser finds its server at the page's own address, including behind a
//     reverse proxy that mounts LivePlay under a path, and never outside http(s);
//   * the device name sent at pairing is a plain description, never more than
//     the browser already says about itself;
//   * Show Mode is followed by default on the desktop and NOT in a browser, and
//     a stored choice beats either default;
//   * a one-time hand-over code is only taken from an address fragment of
//     exactly its own shape (#handover=lph1_…).
//
// The server half (PIN, lockout, device tokens, Host allow-list) is covered by
// server/tests/remote_access_test.cpp and server/tests/e2e/remote-access-e2e.js.
//
// The modules are TypeScript in a package that is not "type": "module", so each
// is copied verbatim to a temp .mts and imported from there (Node strips the
// types) — the assertions run against the shipped text, not a copy.
// =====================================================================
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'phone-remote-'));
async function load(rel) {
  const mts = path.join(tmp, path.basename(rel).replace(/\.ts$/, '.mts'));
  fs.copyFileSync(path.join(here, '..', 'app', rel), mts);
  return import(pathToFileURL(mts).href);
}
const R = await load('utils/phoneRemote.ts');
const U = await load('composables/useUiMode.ts');

let failures = 0, passes = 0;
const check = (ok, msg) => { if (ok) passes++; else { failures++; console.error('FAIL', msg); } };
const eq = (got, want, msg) => check(got === want, `${msg}: got ${JSON.stringify(got)}, want ${JSON.stringify(want)}`);

// ---- pageServerBase ----------------------------------------------------
const loc = (href) => { const u = new URL(href); return { protocol: u.protocol, origin: u.origin, pathname: u.pathname }; };
eq(R.pageServerBase(loc('http://192.168.1.20:4480/')), 'http://192.168.1.20:4480', 'served at the root');
eq(R.pageServerBase(loc('http://192.168.1.20:4480/index.html')), 'http://192.168.1.20:4480', 'file name dropped');
eq(R.pageServerBase(loc('https://venue.example/liveplay/')), 'https://venue.example/liveplay', 'proxy subpath kept');
eq(R.pageServerBase(loc('https://venue.example/liveplay/index.html')), 'https://venue.example/liveplay', 'proxy subpath, file dropped');
eq(R.pageServerBase(loc('https://venue.example/a/b/')), 'https://venue.example/a/b', 'nested subpath');
eq(R.pageServerBase(loc('file:///C:/app/.output/public/index.html')), null, 'file:// is not a server');
eq(R.pageServerBase(undefined), null, 'no location (Node) is not a server');
// What the page is told is the base a REST path is appended to: no trailing slash.
check(!/\/$/.test(R.pageServerBase(loc('http://h:1/x/')) ?? ''), 'no trailing slash');

// ---- guessDeviceName ---------------------------------------------------
const UA = {
  iphone:  'Mozilla/5.0 (iPhone; CPU iPhone OS 18_1 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.1 Mobile/15E148 Safari/604.1',
  ipad:    'Mozilla/5.0 (iPad; CPU OS 17_0 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/17.0 Mobile/15E148 Safari/604.1',
  pixel:   'Mozilla/5.0 (Linux; Android 15; Pixel 9) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Mobile Safari/537.36',
  tab:     'Mozilla/5.0 (Linux; Android 14; SM-X710) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36',
  firefox: 'Mozilla/5.0 (Android 15; Mobile; rv:133.0) Gecko/133.0 Firefox/133.0',
  edge:    'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36 Edg/131.0.0.0',
};
eq(R.guessDeviceName(UA.iphone), 'Safari on iPhone', 'iPhone');
eq(R.guessDeviceName(UA.ipad), 'Safari on iPad', 'iPad');
eq(R.guessDeviceName(UA.pixel), 'Chrome on Android phone', 'Android phone');
eq(R.guessDeviceName(UA.tab), 'Chrome on Android tablet', 'Android tablet');
eq(R.guessDeviceName(UA.firefox), 'Firefox on Android phone', 'Firefox');
eq(R.guessDeviceName(UA.edge), 'Edge on Windows', 'Edge before Chrome');
eq(R.guessDeviceName(''), 'Browser', 'nothing known');
for (const ua of Object.values(UA)) {
  const n = R.guessDeviceName(ua);
  check(n.length <= 64 && !/\d/.test(n), `"${n}" is short and carries no version or model number`);
}

// ---- Show Mode: who follows ------------------------------------------
eq(U.defaultFollowShowMode(false), true, 'desktop follows by default (unchanged behaviour)');
eq(U.defaultFollowShowMode(true), false, 'a browser keeps its own by default');
eq(U.readFollowShowMode(null, false), true, 'nothing stored, desktop');
eq(U.readFollowShowMode(null, true), false, 'nothing stored, browser');
eq(U.readFollowShowMode('1', true), true, 'a browser that chose to follow');
eq(U.readFollowShowMode('0', false), false, 'a desktop that opted out');
eq(U.readFollowShowMode('yes', false), true, 'garbage means the default (desktop)');
eq(U.readFollowShowMode('yes', true), false, 'garbage means the default (browser)');

const code = 'lph1_' + 'A1b2-_'.repeat(7) + 'x';
eq(R.takeHandoverCode('#handover=' + code), code, 'a hand-over code');
eq(R.takeHandoverCode('#handover=' + code + '&x=1'), null, 'nothing may trail the code');
eq(R.takeHandoverCode('#handover=lpd1_abc.def' + 'x'.repeat(30)), null, 'a device token is not a hand-over code');
eq(R.takeHandoverCode('#handover=lph1_short'), null, 'too short');
eq(R.takeHandoverCode('#/settings/remote'), null, 'a settings route');
eq(R.takeHandoverCode(''), null, 'no fragment');
eq(R.takeHandoverCode(undefined), null, 'no location');

fs.rmSync(tmp, { recursive: true, force: true });
console.log(`phone-remote: ${passes} passed, ${failures} failed`);
process.exit(failures ? 1 : 0);
