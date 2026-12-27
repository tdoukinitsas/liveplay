// Fine scrubbing for every fader (the Remote pane's, the mixer's, the phone
// mixer's), as on a phone's audio player. Pure, for client/tests/scrub-rate-tests.mjs.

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
