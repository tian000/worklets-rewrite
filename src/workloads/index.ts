import { worklet, type Backend, type Runtime } from '../contract/backend.ts';
import { mixedPayload, tinyCapture, wideObject } from './payloads.ts';

/**
 * Latency workloads run many timed samples of `opsPerSample` operations.
 * Each `prepare` builds inputs outside the timer and returns the operation.
 *
 * The matrix (sync|async × noop|arguments|closure × fresh|reused) is the
 * same at every level (Node, host-jsi, device), so a candidate's numbers
 * can be read against each other across levels.
 */
export interface LatencyWorkload {
  kind: 'latency';
  id: string;
  mode: 'sync' | 'async';
  captures: 'fresh' | 'reused' | 'none';
  description: string;
  opsPerSample: number;
  prepare(backend: Backend, runtime: Runtime): (sample: number) => unknown | Promise<unknown>;
}

/**
 * Scenario workloads model a bug family rather than per-call latency.
 * They return metrics (counts, bytes) and may include their own timings.
 */
export interface ScenarioWorkload {
  kind: 'scenario';
  id: string;
  description: string;
  run(backend: Backend, runtime: Runtime): Promise<{ metrics: Record<string, number>; notes: string[] }>;
}

export type Workload = LatencyWorkload | ScenarioWorkload;

const SYNC_OPS = 10;
const ASYNC_OPS = 1;

const noop = worklet('noop', (_c: object) => undefined, {});
const echoArg = worklet('echo-arg', (_c: object, value: unknown) => value, {});
const echoCapture = (captures: { value: unknown }) =>
  worklet('echo-capture', (c: { value: unknown }) => c.value, captures);

function latency(
  id: string,
  mode: 'sync' | 'async',
  captures: LatencyWorkload['captures'],
  description: string,
  prepare: LatencyWorkload['prepare']
): LatencyWorkload {
  return {
    kind: 'latency',
    id: `${mode}/${id}/${captures}`,
    mode,
    captures,
    description,
    opsPerSample: mode === 'sync' ? SYNC_OPS : ASYNC_OPS,
    prepare,
  };
}

type AnyWorklet = ReturnType<typeof echoCapture> | typeof echoArg | typeof noop;

/** Build a sample function that runs `ops` calls. Sync samples never await, so no microtask cost is timed. */
function sampler(
  mode: 'sync' | 'async',
  ops: number,
  next: (sample: number, i: number) => { work: AnyWorklet; arg?: unknown },
  backend: Backend,
  runtime: Runtime
): (sample: number) => unknown | Promise<unknown> {
  if (mode === 'sync') {
    return (sample) => {
      let last: unknown;
      for (let i = 0; i < ops; i++) {
        const { work, arg } = next(sample, i);
        last = backend.runSync(runtime, work as typeof echoArg, arg);
      }
      return last;
    };
  }
  return async (sample) => {
    let last: unknown;
    for (let i = 0; i < ops; i++) {
      const { work, arg } = next(sample, i);
      last = await backend.runAsync(runtime, work as typeof echoArg, arg);
    }
    return last;
  };
}

function matrix(): LatencyWorkload[] {
  const out: LatencyWorkload[] = [];
  for (const mode of ['sync', 'async'] as const) {
    const ops = mode === 'sync' ? SYNC_OPS : ASYNC_OPS;
    const at = (sample: number, i: number) => (sample * ops + i) % FRESH.size;

    out.push(
      latency('noop', mode, 'none', 'Empty worklet, no arguments. Fixed per-call cost.', (b, rt) =>
        sampler(mode, ops, () => ({ work: noop }), b, rt)
      )
    );
    out.push(
      latency('tiny-capture', mode, 'fresh', 'New one-number capture per call. Small-capture fixed cost.', (b, rt) =>
        sampler(mode, ops, (s, i) => ({ work: FRESH.tiny[at(s, i)] }), b, rt)
      )
    );

    for (const captures of ['fresh', 'reused'] as const) {
      const reusedMixed = mixedPayload(1);
      const reusedClosure = echoCapture({ value: mixedPayload(2) });
      const reusedWide = wideObject(256, 1);
      out.push(
        latency('arguments-roundtrip', mode, captures, 'Mixed payload passed as an argument and returned.', (b, rt) =>
          sampler(mode, ops, (s, i) => ({ work: echoArg, arg: captures === 'reused' ? reusedMixed : FRESH.mixed[at(s, i)] }), b, rt)
        )
      );
      out.push(
        latency('closure-roundtrip', mode, captures, 'Mixed payload captured by the worklet and returned.', (b, rt) =>
          sampler(mode, ops, (s, i) => ({ work: captures === 'reused' ? reusedClosure : FRESH.closures[at(s, i)] }), b, rt)
        )
      );
      out.push(
        latency('wide-object', mode, captures, '256-key flat object passed as an argument and returned.', (b, rt) =>
          sampler(mode, ops, (s, i) => ({ work: echoArg, arg: captures === 'reused' ? reusedWide : FRESH.wide[at(s, i)] }), b, rt)
        )
      );
    }
  }
  return out;
}

/**
 * Pre-built pools for "fresh" inputs: allocation happens once, before any
 * timing, and each operation uses an object the backend has never seen.
 * Pools are rebuilt per workload run by `resetFreshPools`.
 */
const FRESH = {
  size: 0,
  mixed: [] as ReturnType<typeof mixedPayload>[],
  wide: [] as ReturnType<typeof wideObject>[],
  closures: [] as ReturnType<typeof echoCapture>[],
  tiny: [] as ReturnType<typeof echoCapture>[],
};

export function resetFreshPools(size: number): void {
  FRESH.size = size;
  FRESH.mixed = Array.from({ length: size }, (_, i) => mixedPayload(1000 + i));
  FRESH.wide = Array.from({ length: size }, (_, i) => wideObject(256, 1000 + i));
  FRESH.closures = Array.from({ length: size }, (_, i) => echoCapture({ value: mixedPayload(5000 + i) }));
  FRESH.tiny = Array.from({ length: size }, (_, i) => echoCapture(tinyCapture(i)));
}

/** Drop pooled inputs so they don't count as retained handles in later workloads. */
export function releaseFreshPools(): void {
  resetFreshPools(0);
}

function gc(): void {
  (globalThis as { gc?: () => void }).gc?.();
}

/** Scenarios map to bug families in docs/DESIGN.md §1. */
function scenarios(): ScenarioWorkload[] {
  return [
    {
      kind: 'scenario',
      id: 'scenario/closure-churn-retention',
      description:
        'Family 1 (leaks): run 20,000 one-shot worklets with fresh captures, drop every reference, force GC, and report what the backend still retains.',
      async run(b, rt) {
        // Let anything left by earlier workloads be collected before taking the baseline.
        for (let i = 0; i < 5; i++) {
          gc();
          await new Promise((r) => setTimeout(r, 20));
        }
        const heapBefore = process.memoryUsage().heapUsed;
        const handlesBefore = b.stats().liveHandles;
        for (let i = 0; i < 20_000; i++) {
          await b.runAsync(rt, echoCapture({ value: { i, label: `item-${i}`, list: [i, i + 1] } }));
        }
        for (let i = 0; i < 5; i++) {
          gc();
          await new Promise((r) => setTimeout(r, 20));
        }
        const handlesAfter = b.stats().liveHandles;
        return {
          metrics: {
            handlesBefore,
            handlesAfter,
            handlesRetainedPerCall: (handlesAfter - handlesBefore) / 20_000,
            heapUsedDeltaBytes: process.memoryUsage().heapUsed - heapBefore,
          },
          notes: [
            'heapUsedDeltaBytes covers the calling (host) heap only and is noisy; liveHandles is the primary signal.',
            (globalThis as { gc?: unknown }).gc ? 'GC forced via --expose-gc.' : 'gc() unavailable: run with --expose-gc for meaningful numbers.',
          ],
        };
      },
    },
    {
      kind: 'scenario',
      id: 'scenario/shared-write-storm',
      description:
        'Family 2 (serialization on writes): 100,000 writes to a shared number from the host, with a worklet reading it every 1,000 writes. Reports ns per write and staleness.',
      async run(b, rt) {
        const cell = b.makeSharedNumber(0);
        const read = worklet('read-cell', (c: { cell: { get(): number } }) => c.cell.get(), { cell });
        let stale = 0;
        const start = performance.now();
        for (let i = 1; i <= 100_000; i++) {
          cell.set(i);
          if (i % 1000 === 0) {
            const seen = b.runSync(rt, read);
            if (seen !== i) stale++;
          }
        }
        const elapsed = performance.now() - start;
        return {
          metrics: { writes: 100_000, totalMs: elapsed, nsPerWriteIncludingReads: (elapsed * 1e6) / 100_000, staleReads: stale },
          notes: ['staleReads must be 0: a read that starts after set() returned has to see the new value.'],
        };
      },
    },
    {
      kind: 'scenario',
      id: 'scenario/error-containment',
      description:
        'Family 5 (fatal errors): 1,000 throwing worklets interleaved with normal ones. Reports whether errors arrive intact and the runtime keeps working.',
      async run(b, rt) {
        const thrower = worklet('throw', (c: { msg: string }) => {
          throw new TypeError(c.msg);
        }, { msg: 'boom' });
        const ok = worklet('ok', (_c: object, n: number) => n * 2, {});
        let intact = 0;
        let healthy = 0;
        for (let i = 0; i < 1000; i++) {
          try {
            await b.runAsync(rt, thrower);
          } catch (e) {
            if (e instanceof Error && e.name === 'TypeError' && e.message === 'boom') intact++;
          }
          if ((await b.runAsync(rt, ok, i)) === i * 2) healthy++;
        }
        return { metrics: { errorsIntact: intact, healthyAfterError: healthy }, notes: ['Both should be 1000.'] };
      },
    },
  ];
}

export function allWorkloads(): Workload[] {
  return [...matrix(), ...scenarios()];
}
