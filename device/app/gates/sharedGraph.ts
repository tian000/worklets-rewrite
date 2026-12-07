/**
 * A graph of 20 module-level worklets, 4 levels deep, shared by every row of the
 * device/mount-churn gate. This mirrors how Reanimated's own helpers are captured
 * by each new style worklet: a fresh outer closure per render that captures the
 * same nested worklets every time.
 */

// Level 1: 10 leaves.
export function leaf0(x: number) { 'worklet'; return x + 1; }
export function leaf1(x: number) { 'worklet'; return x * 2; }
export function leaf2(x: number) { 'worklet'; return x - 3; }
export function leaf3(x: number) { 'worklet'; return x / 4; }
export function leaf4(x: number) { 'worklet'; return x % 5; }
export function leaf5(x: number) { 'worklet'; return Math.abs(x); }
export function leaf6(x: number) { 'worklet'; return Math.min(x, 600); }
export function leaf7(x: number) { 'worklet'; return Math.max(x, -700); }
export function leaf8(x: number) { 'worklet'; return x * x * 0.001; }
export function leaf9(x: number) { 'worklet'; return Math.round(x * 10) / 10; }

// Level 2: 6 mids, each combining two leaves.
export function mid0(x: number) { 'worklet'; return leaf0(x) + leaf1(x); }
export function mid1(x: number) { 'worklet'; return leaf2(x) * leaf3(x); }
export function mid2(x: number) { 'worklet'; return leaf4(x) - leaf5(x); }
export function mid3(x: number) { 'worklet'; return leaf6(x) + leaf7(x); }
export function mid4(x: number) { 'worklet'; return leaf8(x) + leaf9(x); }
export function mid5(x: number) { 'worklet'; return leaf0(leaf9(x)); }

// Level 3: 3 uppers, each combining two mids.
export function upper0(x: number) { 'worklet'; return mid0(x) + mid1(x); }
export function upper1(x: number) { 'worklet'; return mid2(x) + mid3(x); }
export function upper2(x: number) { 'worklet'; return mid4(x) + mid5(x); }

// Level 4: the root every style worklet captures.
export function sharedRoot(x: number) {
  'worklet';
  return Math.abs(upper0(x) + upper1(x) + upper2(x)) % 200;
}
