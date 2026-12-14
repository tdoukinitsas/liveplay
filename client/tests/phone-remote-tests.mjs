// =====================================================================
// phone-remote-tests.mjs  —  the browser side of phone remote
// ---------------------------------------------------------------------
// usage:  node client/tests/phone-remote-tests.mjs      (from the repo root)
//
// Guards the client half of phone remote that has no server to hide behind:
//
//   * a browser finds its server at the page's own address, including behind a
//     reverse proxy that mounts LivePlay under a path, and never outside http(s);
//   * Show Mode is followed by default on the desktop and NOT in a browser, and
//     a stored choice beats either default;
//   * an iPhone home-screen app fills the screen, although iOS reports its
//     viewport a status bar short.
//
// The server half (off by default, Host allow-list, the tunnel) is covered by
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

// ---- Show Mode: who follows ------------------------------------------
eq(U.defaultFollowShowMode(false), true, 'desktop follows by default (unchanged behaviour)');
eq(U.defaultFollowShowMode(true), false, 'a browser keeps its own by default');
eq(U.readFollowShowMode(null, false), true, 'nothing stored, desktop');
eq(U.readFollowShowMode(null, true), false, 'nothing stored, browser');
eq(U.readFollowShowMode('1', true), true, 'a browser that chose to follow');
eq(U.readFollowShowMode('0', false), false, 'a desktop that opted out');
eq(U.readFollowShowMode('yes', false), true, 'garbage means the default (desktop)');
eq(U.readFollowShowMode('yes', true), false, 'garbage means the default (browser)');

// ---- iPhone home-screen app: full height -----------------------------
// iOS reports a black-translucent standalone app's viewport a status bar short;
// the app is given the screen's height instead.
const iphone = (o) => ({ standalone: true, innerWidth: 393, innerHeight: 793, screenWidth: 393, screenHeight: 852, ...o });
eq(R.standaloneAppHeight(iphone({ standalone: false })), 'clear', 'a browser tab is left alone');
eq(R.standaloneAppHeight(iphone({})), 852, 'a status bar short: the whole screen');
eq(R.standaloneAppHeight(iphone({ innerHeight: 852 })), 852, 'nothing short: still the whole screen');
eq(R.standaloneAppHeight(iphone({ innerHeight: 500 })), 'keep', 'the keyboard is up: leave the height alone');
eq(R.standaloneAppHeight(iphone({ innerWidth: 320 })), 'clear', 'not full width (Split View): let the stylesheet decide');
eq(R.standaloneAppHeight(iphone({ innerWidth: 852, innerHeight: 393 })), 393, 'landscape: the short side');
eq(R.standaloneAppHeight(iphone({ innerWidth: 852, innerHeight: 373 })), 393, 'landscape a bar short: the short side');
eq(R.standaloneAppHeight({ standalone: true, innerWidth: 1024, innerHeight: 1346, screenWidth: 1024, screenHeight: 1366 }), 1366, 'an iPad');

fs.rmSync(tmp, { recursive: true, force: true });
console.log(`phone-remote: ${passes} passed, ${failures} failed`);
process.exit(failures ? 1 : 0);
