// =====================================================================
// utils/remoteGrid.ts
// ---------------------------------------------------------------------
// Geometry of the Remote pane's raster, and the fader taper. Pure: no Vue,
// no server, so the pane, its editor and the tests read it the same way
// (client/tests/remote-grid-tests.mjs runs it as shipped).
//
// The raster is a fixed number of columns at any screen width, with square-
// ish rows, so a layout composed on a tablet keeps its shape on a phone: it
// only gets smaller. A control is a rectangle of whole cells; two controls
// never share a cell. Moving or growing one onto others pushes them down,
// the way a row of tiles makes room on a phone's home screen, rather than
// refusing the move or letting them overlap.
// =====================================================================
import type { RemoteCell, RemoteControl } from '~/types/remote';

export const overlaps = (a: RemoteCell, b: RemoteCell): boolean =>
  a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;

const clampInt = (v: number, lo: number, hi: number): number =>
  Math.max(lo, Math.min(hi, Math.round(Number.isFinite(v) ? v : lo)));

/** In range: as wide as the raster at most, inside its columns and rows. */
export function clampCell(c: RemoteCell, columns: number, maxRows: number, maxRowSpan: number): RemoteCell {
  const w = clampInt(c.w, 1, columns);
  const h = clampInt(c.h, 1, maxRowSpan);
  return {
    x: clampInt(c.x, 0, columns - w),
    y: clampInt(c.y, 0, maxRows - h),
    w,
    h,
  };
}

/** How many rows the controls reach down to. */
export const rowsUsed = (controls: readonly RemoteCell[]): number =>
  controls.reduce((m, c) => Math.max(m, c.y + c.h), 0);

/**
 * The first place a w×h control fits, reading the raster like a page: row by
 * row, left to right. null when the raster is full to its last row.
 */
export function firstFreeSpot(
  controls: readonly RemoteCell[],
  columns: number,
  w: number,
  h: number,
  maxRows: number,
): { x: number; y: number } | null {
  const width = Math.min(Math.max(1, w), columns);
  for (let y = 0; y + h <= maxRows; y++) {
    for (let x = 0; x + width <= columns; x++) {
      const cell = { x, y, w: width, h };
      if (!controls.some(c => overlaps(c, cell))) return { x, y };
    }
  }
  return null;
}

/**
 * Make room after a control moved or changed size: it stays where it was
 * put, and every control it now overlaps goes down, just far enough, pushing
 * whatever is below in turn. Untouched controls keep their places. With no
 * `fixedId` (the raster narrowed), every control is fitted in reading order.
 *
 * Returns null when there is no room left below (the last row would be
 * passed), so the caller can refuse the move instead of losing a control.
 */
export function settle<T extends RemoteControl>(
  controls: readonly T[],
  fixedId: string | null,
  columns: number,
  maxRows: number,
  maxRowSpan: number,
): T[] | null {
  const fitted = controls.map(c => ({ ...c, ...clampCell(c, columns, maxRows, maxRowSpan) }));
  const placed: T[] = [];
  const fixed = fixedId ? fitted.find(c => c.id === fixedId) : undefined;
  if (fixed) placed.push(fixed);
  const rest = fitted
    .filter(c => c !== fixed)
    .sort((a, b) => a.y - b.y || a.x - b.x);
  for (const c of rest) {
    let y = c.y;
    while (placed.some(p => overlaps(p, { ...c, y }))) y++;
    if (y + c.h > maxRows) return null;
    placed.push({ ...c, y });
  }
  // Back in the order they came in, which is the order the editor lists them.
  const byId = new Map(placed.map(c => [c.id, c]));
  return controls.map(c => byId.get(c.id)!);
}

/**
 * A drag of (dx, dy) pixels, in whole cells. A cell is `cell` px plus a `gap`
 * px gutter; it snaps once the pointer is past the middle of the next one.
 */
export const cellsFor = (px: number, cell: number, gap: number): number =>
  cell + gap > 0 ? Math.round(px / (cell + gap)) : 0;

// ---- Fader taper ----------------------------------------------------------
// The X32 / X Air fader law, the same as the server's (xair.cpp): four
// straight segments, 0 = -inf, 0.75 = 0 dB, 1 = +10 dB. It gives the top
// 40 dB most of the travel, which is where a hand on a fader spends its time.
// A range outside -90…+10 dB (a plugin with its own) is drawn linearly.
const SILENCE_DB = -90;

function xFader(db: number): number {
  if (db <= SILENCE_DB) return 0;
  let f: number;
  if (db < -60) f = (db + 90) / 480;
  else if (db < -30) f = (db + 70) / 160;
  else if (db < -10) f = (db + 50) / 80;
  else f = (db + 30) / 40;
  return Math.min(1, Math.max(0, f));
}

function xDb(f: number): number {
  f = Math.min(1, Math.max(0, f));
  if (f >= 0.5) return f * 40 - 30;
  if (f >= 0.25) return f * 80 - 50;
  if (f >= 0.0625) return f * 160 - 70;
  return f * 480 - 90;
}

const usesXLaw = (min: number, max: number) => min >= SILENCE_DB && max <= 10 && max > min;

/** dB → 0…1 along the fader's travel. */
export function dbToTravel(db: number, min: number, max: number): number {
  if (!Number.isFinite(db)) return 0;
  const v = Math.min(max, Math.max(min, db));
  if (usesXLaw(min, max)) {
    const lo = xFader(min), hi = xFader(max);
    return hi > lo ? (xFader(v) - lo) / (hi - lo) : 0;
  }
  return max > min ? (v - min) / (max - min) : 0;
}

/** 0…1 along the fader's travel → dB, rounded to 0.1. */
export function travelToDb(t: number, min: number, max: number): number {
  const p = Math.min(1, Math.max(0, Number.isFinite(t) ? t : 0));
  let db: number;
  if (usesXLaw(min, max)) {
    const lo = xFader(min), hi = xFader(max);
    db = xDb(lo + p * (hi - lo));
  } else {
    db = min + p * (max - min);
  }
  return Math.min(max, Math.max(min, Math.round(db * 10) / 10));
}

/**
 * How much of the finger's travel the fader takes, by how far the finger has
 * strayed sideways from where it took hold: the further away, the finer. The
 * first step is wider than a thumb wanders on its own.
 */
export function scrubRate(strayPx: number): { rate: number; label: string } {
  const d = Math.abs(strayPx);
  if (d >= 150) return { rate: 0.1, label: '⅒×' };
  if (d >= 100) return { rate: 0.25, label: '¼×' };
  if (d >= 50) return { rate: 0.5, label: '½×' };
  return { rate: 1, label: '' };
}

/** "-12.5", "+3.0", "0.0", or "-∞" at the bottom of a fader that has silence there. */
export function formatDb(db: number | undefined, min: number): string {
  if (db === undefined || !Number.isFinite(db)) return '—';
  if (db <= min && min <= SILENCE_DB) return '-∞';
  const r = Math.round(db * 10) / 10;
  return `${r > 0 ? '+' : ''}${r.toFixed(1)}`;
}

/**
 * A short id for a new control: unique in the layout, and safe in a URL
 * (the fire route takes it as a path segment).
 */
export function newControlId(taken: ReadonlySet<string>): string {
  for (;;) {
    const id = `c${Math.random().toString(36).slice(2, 10)}`;
    if (!taken.has(id)) return id;
  }
}
