// =====================================================================
// phone-mixer-tests.mjs  —  the phone mixer's horizontal fader
// ---------------------------------------------------------------------
// usage:  node client/tests/phone-mixer-tests.mjs      (from the repo root)
//
// Guards app/utils/phoneFader.ts, the arithmetic behind PhoneFader.vue:
//   * the same law as the desk's fader (linear dB, 0.5 dB steps, clamped);
//   * a drag moves the level by distance, never to where the finger landed;
//   * a vertical swipe belongs to the list, not the fader;
//   * the level readout.
// Loaded the same way as phone-remote-tests.mjs: the shipped .ts copied to a
// temp .mts, types stripped by Node.
// =====================================================================
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'phone-mixer-'));
const mts = path.join(tmp, 'phoneFader.mts');
fs.copyFileSync(path.join(here, '..', 'app', 'utils', 'phoneFader.ts'), mts);
const F = await import(pathToFileURL(mts).href);

let failures = 0, passes = 0;
const eq = (got, want, msg) => {
  if (Object.is(got, want)) passes++;
  else { failures++; console.error(`FAIL ${msg}: got ${JSON.stringify(got)}, want ${JSON.stringify(want)}`); }
};

const MIN = -60, MAX = 12;
eq(F.dbToPos(-60, MIN, MAX), 0, 'floor at the left');
eq(F.dbToPos(12, MIN, MAX), 1, 'top at the right');
eq(F.dbToPos(0, MIN, MAX), 60 / 72, 'unity where the desk has it');
eq(F.dbToPos(40, MIN, MAX), 1, 'clamped above');

eq(F.snapDb(-3.26, MIN, MAX), -3.5, 'half-dB steps');
eq(F.snapDb(-0.2, MIN, MAX), 0, 'no -0');
eq(F.snapDb(99, MIN, MAX), 12, 'clamped to the top');

// 288 px of track for 72 dB: 0.25 dB a pixel.
eq(F.dragDb(-10, 40, 288, MIN, MAX), 0, '40 px right is +10 dB');
eq(F.snapDb(F.dragDb(-10, -400, 288, MIN, MAX), MIN, MAX), -60, 'dragging past the end stops at the floor');
eq(F.dragDb(-10, 0, 288, MIN, MAX), -10, 'no movement, no change');
eq(F.dragDb(-10, 8, 288, MIN, MAX, 0.25), -9.5, 'fine drag is a quarter as fast');
eq(F.dragDb(F.dragDb(-10, 1, 288, MIN, MAX, 0.1), 1, 288, MIN, MAX, 0.1), -9.95, 'small fine moves add up');

eq(F.gestureAxis(3, 2), 'undecided', 'a touch that has not moved yet');
eq(F.gestureAxis(12, 3), 'fader', 'sideways takes the fader');
eq(F.gestureAxis(3, 14), 'scroll', 'up or down scrolls the list');
eq(F.gestureAxis(10, 10), 'scroll', 'a diagonal is the list\'s: a fader must be meant');

eq(F.formatGain(-60, MIN), '-∞', 'the floor reads -∞');
eq(F.formatGain(0, MIN), '0.0', 'unity');
eq(F.formatGain(3.5, MIN), '+3.5', 'a sign above unity');
eq(F.formatGain(-12.26, MIN), '-12.3', 'one decimal');

fs.rmSync(tmp, { recursive: true, force: true });
console.log(`phone-mixer: ${passes} passed, ${failures} failed`);
process.exit(failures ? 1 : 0);
