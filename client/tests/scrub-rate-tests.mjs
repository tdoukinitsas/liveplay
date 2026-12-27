// usage:  node client/tests/scrub-rate-tests.mjs      (from the repo root)
//
// Straying sideways from a fader makes it finer, in steps, never coarser and
// never stuck (client/app/utils/scrubRate.ts).
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const src = path.join(here, '..', 'app', 'utils', 'scrubRate.ts');
const tmp = path.join(fs.mkdtempSync(path.join(os.tmpdir(), 'liveplay-scrub-')), 'scrubRate.mts');
fs.copyFileSync(src, tmp);
const { scrubRate } = await import(pathToFileURL(tmp).href);
fs.rmSync(path.dirname(tmp), { recursive: true, force: true });

let failures = 0;
const check = (ok, msg) => { console.log(`${ok ? 'PASS' : 'FAIL'}  ${msg}`); if (!ok) failures++; };

check(scrubRate(0).rate === 1 && scrubRate(49).rate === 1 && scrubRate(0).label === '',
  "a thumb's own wander changes nothing");
check([50, 100, 150].every(d => scrubRate(d).rate < scrubRate(d - 1).rate && scrubRate(d).label), 'further away is finer, and says so');
check([60, 120, 400].every(d => scrubRate(-d).rate === scrubRate(d).rate), 'to either side alike');
check(scrubRate(5000).rate > 0, 'and never stuck');

console.log(failures ? `\n${failures} check(s) failed` : '\nAll checks passed');
process.exit(failures ? 1 : 0);
