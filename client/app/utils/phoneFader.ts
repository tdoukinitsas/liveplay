// Pure helpers for the phone mixer's horizontal fader (PhoneFader.vue), kept
// apart so the client tests can import them without Nuxt
// (client/tests/phone-mixer-tests.mjs).
//
// Same law as the desk's vertical fader (CanvasFader.vue, utils/meterScale.ts):
// linear in dB across FADER_MIN_DB..FADER_MAX_DB, 0.5 dB steps.

/** Position 0..1 along the track for a level. */
export function dbToPos(db: number, minDb: number, maxDb: number): number {
  return Math.max(0, Math.min(1, (db - minDb) / (maxDb - minDb)));
}

/** Snap to the fader's step and clamp to its range; never -0. */
export function snapDb(db: number, minDb: number, maxDb: number, step = 0.5): number {
  const v = Math.max(minDb, Math.min(maxDb, Math.round(db / step) * step));
  return Object.is(v, -0) ? 0 : Number(v.toFixed(2));
}

/**
 * The level after a relative drag of `dx` px on a track `trackPx` wide. The
 * finger moves the level by how far it travels, never to where it landed, so
 * touching a fader to scroll past it cannot jump the mix.
 */
export function dragDb(startDb: number, dx: number, trackPx: number,
                       minDb: number, maxDb: number, fine = false): number {
  const perPx = ((maxDb - minDb) / Math.max(1, trackPx)) * (fine ? 0.25 : 1);
  return snapDb(startDb + dx * perPx, minDb, maxDb, fine ? 0.1 : 0.5);
}

/**
 * Whose gesture is it? A fader sits in a list that scrolls vertically, so the
 * first few pixels decide: sideways is the fader's, up or down is the list's.
 * 'undecided' until the finger has moved far enough to tell.
 */
export function gestureAxis(dx: number, dy: number, slop = 8): 'fader' | 'scroll' | 'undecided' {
  const ax = Math.abs(dx);
  const ay = Math.abs(dy);
  if (ax < slop && ay < slop) return 'undecided';
  return ax > ay * 1.2 ? 'fader' : 'scroll';
}

/** A level as the phone mixer writes it: "-∞" at the floor, one decimal, a sign above 0. */
export function formatGain(db: number, minDb: number): string {
  if (db <= minDb) return '-∞';
  const v = Math.round(db * 10) / 10;
  return (v > 0 ? '+' : '') + v.toFixed(1);
}
