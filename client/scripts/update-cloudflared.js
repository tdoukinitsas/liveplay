#!/usr/bin/env node
// =====================================================================
// update-cloudflared.js — pin the cloudflared release the app downloads
// ---------------------------------------------------------------------
// The desktop app fetches cloudflared on first use of the phone-remote tunnel
// and runs it only if its SHA-256 matches electron/cloudflared-release.json.
// This script writes that file: it downloads every release asset the app may
// need (electron/tunnel.js → ASSETS), hashes it, and, where GitHub's API is
// reachable, checks the hash against the one Cloudflare lists in the release
// notes. A mismatch aborts without writing anything.
//
//   node scripts/update-cloudflared.js            # latest release
//   node scripts/update-cloudflared.js 2026.12.0  # a given release
//
// Review the diff and commit it like any other dependency bump.
// =====================================================================
'use strict';

const fs = require('fs');
const path = require('path');
const https = require('https');
const crypto = require('crypto');
const { ASSETS } = require('../electron/tunnel');

const REPO = 'cloudflare/cloudflared';
const OUT = path.join(__dirname, '..', 'electron', 'cloudflared-release.json');

function get(url, { redirects = 5, follow = true, accept } = {}) {
  return new Promise((resolve, reject) => {
    const headers = { 'User-Agent': 'LivePlay-release-pin' };
    if (accept) headers.Accept = accept;
    https.get(url, { headers, timeout: 60000 }, (res) => {
      if (res.statusCode >= 300 && res.statusCode < 400 && res.headers.location) {
        res.resume();
        if (!follow) { resolve({ status: res.statusCode, location: res.headers.location }); return; }
        if (redirects <= 0) { reject(new Error(`${url}: too many redirects`)); return; }
        get(new URL(res.headers.location, url).toString(), { redirects: redirects - 1, follow, accept })
          .then(resolve, reject);
        return;
      }
      resolve({ status: res.statusCode, res });
    }).on('error', reject).on('timeout', function () { this.destroy(new Error(`${url}: timed out`)); });
  });
}

async function latestVersion() {
  const r = await get(`https://github.com/${REPO}/releases/latest`, { follow: false });
  const m = /\/releases\/tag\/([^/?#]+)/.exec(r.location || '');
  if (!m) throw new Error('could not find the latest release; pass a version, e.g. 2026.12.0');
  return decodeURIComponent(m[1]);
}

async function sha256Of(url) {
  const { status, res } = await get(url);
  if (status !== 200) { res && res.resume(); throw new Error(`${url}: HTTP ${status}`); }
  const hash = crypto.createHash('sha256');
  let bytes = 0;
  for await (const chunk of res) { hash.update(chunk); bytes += chunk.length; }
  return { sha256: hash.digest('hex'), bytes };
}

// "cloudflared-linux-amd64: 0123…" lines in the release notes, if reachable.
async function publishedHashes(version) {
  try {
    const { status, res } = await get(`https://api.github.com/repos/${REPO}/releases/tags/${version}`,
      { accept: 'application/vnd.github+json' });
    if (status !== 200) { res && res.resume(); return null; }
    let body = '';
    for await (const chunk of res) body += chunk;
    const notes = String(JSON.parse(body).body || '');
    const out = {};
    for (const m of notes.matchAll(/(cloudflared-[\w.-]+)\s*:\s*([0-9a-f]{64})/gi)) out[m[1]] = m[2].toLowerCase();
    return Object.keys(out).length ? out : null;
  } catch {
    return null;
  }
}

async function main() {
  const arg = process.argv[2];
  if (arg && !/^\d{4}\.\d{1,2}\.\d+$/.test(arg)) throw new Error(`not a cloudflared version: ${arg}`);
  const version = arg || await latestVersion();
  console.log(`cloudflared ${version}`);

  const published = await publishedHashes(version);
  if (!published) console.warn('  (release notes not reachable: hashes are from the download only)');

  const sha256 = {};
  for (const [key, file] of Object.entries(ASSETS)) {
    const url = `https://github.com/${REPO}/releases/download/${version}/${file}`;
    const { sha256: digest, bytes } = await sha256Of(url);
    if (published && published[file] && published[file] !== digest) {
      throw new Error(`${file}: downloaded ${digest}, release notes say ${published[file]}`);
    }
    const note = published && published[file] ? 'matches release notes' : 'unchecked';
    console.log(`  ${key.padEnd(13)} ${digest}  ${(bytes / 1e6).toFixed(1)} MB  ${note}`);
    sha256[key] = digest;
  }

  fs.writeFileSync(OUT, `${JSON.stringify({ version, sha256 }, null, 2)}\n`);
  console.log(`wrote ${path.relative(process.cwd(), OUT)}`);
}

main().catch((e) => { console.error(`update-cloudflared: ${e.message}`); process.exit(1); });
