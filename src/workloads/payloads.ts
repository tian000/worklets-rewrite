/**
 * Payload generators. Shapes are chosen to exercise what a serializer has
 * to get right and what it pays for: many small nodes, repeated keys,
 * non-ASCII text, special numbers, binary data with offsets.
 */

/** Unicode scalars only (no lone surrogates): ASCII, NUL, combining mark, Greek, CJK, emoji, max scalar. */
export const UNICODE_SAMPLE = 'plain\u0000text é Ωμέγα 漢字 🦀🧪 \u{10ffff}';

export interface Row {
  id: number;
  label: string;
  values: number[];
  active: boolean;
  missing: undefined;
  empty: null;
}

export interface MixedPayload {
  seed: number;
  title: string;
  rows: Row[];
  special: number[];
  bytes: Uint8Array;
  halfWords: Uint16Array;
  doubles: Float64Array;
  view: DataView;
  emptyBuffer: ArrayBuffer;
}

/** Representative mixed payload: 32 rows of repeated-key objects plus ~4 KiB of binary data. */
export function mixedPayload(seed = 0): MixedPayload {
  const backing = new ArrayBuffer(4096);
  const all = new Uint8Array(backing);
  for (let i = 0; i < all.length; i++) {
    all[i] = (i * 31 + seed) & 0xff;
  }
  const rows: Row[] = [];
  for (let i = 0; i < 32; i++) {
    rows.push({
      id: seed * 1000 + i,
      label: `${UNICODE_SAMPLE}#${i}`,
      values: [i, -i, i / 3, seed],
      active: (i & 1) === 0,
      missing: undefined,
      empty: null,
    });
  }
  return {
    seed,
    title: UNICODE_SAMPLE.repeat(8),
    rows,
    special: [0, -0, 0.1, -1e308, Infinity, -Infinity, NaN, Number.MAX_SAFE_INTEGER],
    bytes: new Uint8Array(backing, 5, 300),
    halfWords: new Uint16Array(new Uint16Array([1, 2, 65535, 0, 7]).buffer, 2, 3),
    doubles: new Float64Array([-0, 1.5, NaN, Infinity]),
    view: new DataView(backing, 9, 21),
    emptyBuffer: new ArrayBuffer(0),
  };
}

/** Wide flat object: many keys, scalar values. Stresses key handling. */
export function wideObject(keys = 256, seed = 0): Record<string, number> {
  const out: Record<string, number> = {};
  for (let i = 0; i < keys; i++) {
    out[`key_${i}`] = i + seed;
  }
  return out;
}

/** Deep chain. Stresses recursion depth and per-node overhead. */
export function deepChain(depth = 200): { next: unknown; depth: number } {
  let node: { next: unknown; depth: number } = { next: null, depth: 0 };
  for (let i = 1; i < depth; i++) {
    node = { next: node, depth: i };
  }
  return node;
}

/** Tiny capture: one number. Stresses fixed per-call cost. */
export function tinyCapture(seed = 0): { value: number } {
  return { value: seed };
}
