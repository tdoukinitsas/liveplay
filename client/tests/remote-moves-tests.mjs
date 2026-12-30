// usage:  node client/tests/remote-moves-tests.mjs      (from the repo root)
//
// A Remote fader must stay where the finger left it: the server's late echoes
// of the same drag are ignored until it confirms the last move, and a move
// nobody confirms doesn't freeze the fader for good
// (client/app/utils/remoteMoves.ts).
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const src = path.join(here, '..', 'app', 'utils', 'remoteMoves.ts');
const tmp = path.join(fs.mkdtempSync(path.join(os.tmpdir(), 'liveplay-moves-')), 'remoteMoves.mts');
fs.copyFileSync(src, tmp);
const { RemoteMoves, ACK_TIMEOUT_MS } = await import(pathToFileURL(tmp).href);
fs.rmSync(path.dirname(tmp), { recursive: true, force: true });

let failures = 0;
const check = (ok, msg) => { console.log(`${ok ? 'PASS' : 'FAIL'}  ${msg}`); if (!ok) failures++; };

const m = new RemoteMoves('me');
check(!m.isWaiting('vox'), 'an untouched fader follows the server');
const first = m.sent('vox', 0);
const last = m.sent('vox', 40);
check(last > first, 'numbers rise');
m.confirm({ vox: { me: first } });
check(m.isWaiting('vox'), 'an in-between move confirmed is not the last one');
m.confirm({ vox: { other: last + 5 } });
check(m.isWaiting('vox'), "another window's number means nothing here");
m.confirm(undefined);
m.confirm({ gtr: { me: last } });
check(m.isWaiting('vox'), 'nor does another fader being confirmed');
m.confirm({ vox: { me: last, other: 1 } });
check(!m.isWaiting('vox'), 'the last move confirmed: follow the server again');

m.sent('vox', 1000);
m.sent('gtr', 2000);
check(!m.expire(1000 + ACK_TIMEOUT_MS - 1) && m.isWaiting('vox'), 'not given up early');
check(m.expire(1000 + ACK_TIMEOUT_MS) && !m.isWaiting('vox') && m.isWaiting('gtr'), 'given up on its own time only');
m.clear();
check(!m.isWaiting('gtr'), 'a lost connection forgets them all');

console.log(failures ? `\n${failures} check(s) failed` : '\nAll checks passed');
process.exit(failures ? 1 : 0);
