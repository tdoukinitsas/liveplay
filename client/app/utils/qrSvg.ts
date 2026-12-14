import { encode } from 'uqr';

// A QR code as one SVG path (no innerHTML, crisp at any size), with its size
// in modules. Empty for empty text.
export function qrSvg(text: string): { size: number; path: string } {
  if (!text) return { size: 0, path: '' };
  const q = encode(text, { ecc: 'M', border: 2 });
  let path = '';
  q.data.forEach((row, y) => row.forEach((on, x) => { if (on) path += `M${x} ${y}h1v1h-1z`; }));
  return { size: q.size, path };
}
