// =====================================================================
// remote-grid-tests.mjs  —  the Remote pane's raster and fader taper
// ---------------------------------------------------------------------
// usage:  node client/tests/remote-grid-tests.mjs      (from the repo root)
//
// Guards the promises made by client/app/utils/remoteGrid.ts:
//
//   * a control is always drawn inside the raster, whatever was stored;
//   * a new control goes in the first free spot, reading like a page;
//   * moving or growing one never leaves two sharing a cell: what is in the
//     way moves down, the rest stays put, and a full raster refuses;
//   * the fader law matches the server's (xair.cpp), so the thumb sits where
//     the desk's own fader does, and the taper round-trips;
//   * straying sideways from a fader makes it finer, in steps, never coarser.
//
// The util is TypeScript in a package that is not "type": "module"; as in
// accent-palette-tests.mjs it is copied verbatim to a temp .mts and imported
// from there, so the assertions run against the shipped text.
// =====================================================================
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const src = path.join(here, '..', 'app', 'utils', 'remoteGrid.ts');
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'remote-grid-'));
const mts = path.join(tmp, 'remoteGrid.mts');
fs.copyFileSync(src, mts);
const G = await import(pathToFileURL(mts).href);

let failures = 0, passes = 0;
const check = (ok, msg) => { if (ok) passes++; else { failures++; console.error('FAIL', msg); } };
const c = (id, x, y, w = 1, h = 1) => ({ id, kind: 'label', label: id, x, y, w, h });
const noOverlap = (list) => list.every((a, i) => list.every((b, j) => i === j || !G.overlaps(a, b)));

// ---- clampCell -------------------------------------------------------
{
  const r = G.clampCell({ x: 3, y: 0, w: 2, h: 1 }, 4, 64, 8);
  check(r.x === 2 && r.w === 2, `hanging off the right edge moves in (${JSON.stringify(r)})`);
  const big = G.clampCell({ x: -3, y: 99, w: 40, h: 40 }, 4, 64, 8);
  check(big.x === 0 && big.w === 4 && big.h === 8 && big.y === 56, `too big fits the raster (${JSON.stringify(big)})`);
  const nan = G.clampCell({ x: NaN, y: undefined, w: 0, h: -2 }, 4, 64, 8);
  check(nan.x === 0 && nan.y === 0 && nan.w === 1 && nan.h === 1, `nonsense becomes the first cell (${JSON.stringify(nan)})`);
}

// ---- firstFreeSpot ---------------------------------------------------
{
  const layout = [c('a', 0, 0, 2, 1), c('b', 3, 0)];
  const s = G.firstFreeSpot(layout, 4, 1, 1, 64);
  check(s.x === 2 && s.y === 0, `1×1 goes in the gap on row 0 (${JSON.stringify(s)})`);
  const s2 = G.firstFreeSpot(layout, 4, 2, 1, 64);
  check(s2.x === 0 && s2.y === 1, `2×1 goes to the next row (${JSON.stringify(s2)})`);
  const full = Array.from({ length: 8 }, (_, i) => c(`f${i}`, i % 4, Math.floor(i / 4)));
  check(G.firstFreeSpot(full, 4, 1, 1, 2) === null, 'a full raster has no spot');
  check(G.firstFreeSpot([], 4, 9, 1, 64).x === 0, 'wider than the raster is narrowed to it');
}

// ---- settle ----------------------------------------------------------
{
  // b sits right of a; a grows onto it: b moves down, c (elsewhere) stays.
  const layout = [c('a', 0, 0, 2, 1), c('b', 2, 0), c('c', 3, 3)];
  const grown = layout.map(x => (x.id === 'a' ? { ...x, w: 3 } : x));
  const r = G.settle(grown, 'a', 4, 64, 8);
  const by = Object.fromEntries(r.map(x => [x.id, x]));
  check(by.a.w === 3 && by.a.x === 0 && by.a.y === 0, 'the control that changed stays where it was put');
  check(by.b.x === 2 && by.b.y === 1, `what it covered moves down just enough (${JSON.stringify(by.b)})`);
  check(by.c.x === 3 && by.c.y === 3, 'controls out of the way stay put');
  check(noOverlap(r), 'no two controls share a cell');
  check(r.map(x => x.id).join() === 'a,b,c', 'the list keeps its order');

  // A chain: moving a onto b pushes b onto d, which moves too.
  const chain = [c('a', 0, 2), c('b', 0, 0, 1, 2), c('d', 0, 2, 1, 1)].slice(1);
  const moved = [{ ...c('a', 0, 1) }, ...chain];
  const r2 = G.settle(moved, 'a', 4, 64, 8);
  check(noOverlap(r2), `a chain of pushes leaves no overlap (${JSON.stringify(r2)})`);

  // Narrowing the raster: every control fitted, none overlapping.
  const wide = [c('a', 0, 0, 3, 1), c('b', 3, 0, 3, 1), c('c', 6, 0, 2, 2)];
  const narrow = G.settle(wide, null, 4, 64, 8);
  check(narrow.every(x => x.x + x.w <= 4), 'narrowed: every control inside the columns');
  check(noOverlap(narrow), `narrowed: no overlap (${JSON.stringify(narrow)})`);

  // No room below: refused rather than a control lost.
  const tight = [c('a', 0, 0), c('b', 0, 1)];
  check(G.settle([{ ...tight[0], h: 2 }, tight[1]], 'a', 1, 2, 8) === null, 'no room left is refused');

  // Idempotent on a valid layout.
  const ok = [c('a', 0, 0, 2, 2), c('b', 2, 0, 2, 1), c('c', 2, 1)];
  check(JSON.stringify(G.settle(ok, null, 4, 64, 8)) === JSON.stringify(ok), 'a valid layout is left alone');
}

// ---- cellsFor ----------------------------------------------------------
check(G.cellsFor(0, 80, 8) === 0, 'no drag, no cells');
check(G.cellsFor(43, 80, 8) === 0 && G.cellsFor(45, 80, 8) === 1, 'snaps past the middle of the next cell');
check(G.cellsFor(-180, 80, 8) === -2, 'negative drags snap too');

// ---- Fader law ---------------------------------------------------------
// The X32 / X Air fader: 0.75 of the full travel is 0 dB, 0.5 is -10, 0.25 is -30.
const near = (a, b, e = 1e-6) => Math.abs(a - b) <= e;
check(near(G.dbToTravel(0, -90, 10), 0.75), '0 dB is at 0.75 of the travel');
check(near(G.dbToTravel(-10, -90, 10), 0.5), '-10 dB is half way');
check(near(G.dbToTravel(-30, -90, 10), 0.25), '-30 dB is a quarter');
check(near(G.dbToTravel(-90, -90, 10), 0) && near(G.dbToTravel(10, -90, 10), 1), 'the ends are the ends');
check(near(G.dbToTravel(99, -90, 10), 1) && G.dbToTravel(NaN, -90, 10) === 0, 'out of range is clamped');
for (const db of [-80, -60, -45.5, -30, -12.3, -3, 0, 4.5, 10]) {
  check(near(G.travelToDb(G.dbToTravel(db, -90, 10), -90, 10), db, 0.05), `${db} dB round-trips`);
}
check(near(G.dbToTravel(-20, -60, 12), 40 / 72), 'a range outside the X law is linear');
check(G.travelToDb(0.5, -90, 10) === -10, 'travel to dB rounds to 0.1');

// ---- scrubRate -------------------------------------------------------
check(G.scrubRate(0).rate === 1 && G.scrubRate(49).rate === 1 && G.scrubRate(0).label === '',
  "a thumb's own wander changes nothing");
check([50, 100, 150].every(d => G.scrubRate(d).rate < G.scrubRate(d - 1).rate), 'further away is finer');
check([60, 120, 400].every(d => G.scrubRate(-d).rate === G.scrubRate(d).rate), 'to either side alike');
check(G.scrubRate(5000).rate > 0, 'and never stuck');

// ---- formatDb ------------------------------------------------------------
check(G.formatDb(-90, -90) === '-∞', 'the bottom of the fader is -∞');
check(G.formatDb(3, -90) === '+3.0' && G.formatDb(-12.34, -90) === '-12.3' && G.formatDb(0, -90) === '0.0', 'dB format');
check(G.formatDb(undefined, -90) === '—', 'unknown is a dash');

// ---- newControlId ----------------------------------------------------------
{
  const taken = new Set();
  for (let i = 0; i < 500; i++) taken.add(G.newControlId(taken));
  check(taken.size === 500, 'ids never repeat');
  check([...taken].every(id => /^c[a-z0-9]{1,8}$/.test(id) && id.length <= 64), 'ids are short and URL-safe');
}

fs.rmSync(tmp, { recursive: true, force: true });
console.log(`${passes} passed, ${failures} failed`);
process.exit(failures ? 1 : 0);
