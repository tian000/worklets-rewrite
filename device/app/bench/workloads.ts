/**
 * Device workloads on the upstream react-native-worklets API. Same matrix and
 * payloads as the host harness (src/workloads), so results compare across
 * levels. Inputs for "fresh" cases are pre-built in pools outside the timer.
 */
import {
  createSynchronizable,
  createWorkletRuntime,
  runOnRuntimeAsync,
  runOnRuntimeSync,
  type WorkletRuntime,
} from 'react-native-worklets';

import { distribution, type Distribution } from '../../../src/harness/stats';
import { mixedPayload, tinyCapture, wideObject } from '../../../src/workloads/payloads';

export interface DeviceRecordBody {
  workload: { id: string; kind: 'latency' | 'scenario'; mode?: 'sync' | 'async'; captures?: 'fresh' | 'reused' | 'none'; description: string };
  method: { warmupSamples: number; samples: number; opsPerSample: number; timer: string };
  msPerOp: Distribution | null;
  rawSampleMs: number[];
  metrics: Record<string, number>;
  notes: string[];
}

export interface RunOptions {
  samples: number;
  warmup: number;
  only?: string[];
}

const SYNC_OPS = 10;
const ASYNC_OPS = 1;

const noop = () => {
  'worklet';
};
const echo = (value: unknown) => {
  'worklet';
  return value;
};
const captureWorklet = (value: unknown) => () => {
  'worklet';
  return value;
};

type Op = { work: (...args: any[]) => unknown; args: unknown[] };

interface Latency {
  id: string;
  mode: 'sync' | 'async';
  captures: 'fresh' | 'reused' | 'none';
  description: string;
  /** Build all inputs for `count` operations before timing. */
  prepare(count: number): (i: number) => Op;
}

function matrix(): Latency[] {
  const out: Latency[] = [];
  for (const mode of ['sync', 'async'] as const) {
    const L = (id: string, captures: Latency['captures'], description: string, prepare: Latency['prepare']) =>
      out.push({ id: `${mode}/${id}/${captures}`, mode, captures, description, prepare });

    L('noop', 'none', 'Empty worklet, no arguments. Fixed per-call cost.', () => () => ({ work: noop, args: [] }));
    L('tiny-capture', 'fresh', 'New one-number capture per call.', (n) => {
      const pool = Array.from({ length: n }, (_, i) => captureWorklet(tinyCapture(i).value));
      return (i) => ({ work: pool[i], args: [] });
    });
    for (const captures of ['fresh', 'reused'] as const) {
      L('arguments-roundtrip', captures, 'Mixed payload passed as an argument and returned.', (n) => {
        const reused = mixedPayload(1);
        const pool = captures === 'fresh' ? Array.from({ length: n }, (_, i) => mixedPayload(1000 + i)) : [];
        return (i) => ({ work: echo, args: [captures === 'fresh' ? pool[i] : reused] });
      });
      L('closure-roundtrip', captures, 'Mixed payload captured by the worklet and returned.', (n) => {
        const reused = captureWorklet(mixedPayload(2));
        const pool = captures === 'fresh' ? Array.from({ length: n }, (_, i) => captureWorklet(mixedPayload(5000 + i))) : [];
        return (i) => ({ work: captures === 'fresh' ? pool[i] : reused, args: [] });
      });
      L('wide-object', captures, '256-key flat object passed as an argument and returned.', (n) => {
        const reused = wideObject(256, 1);
        const pool = captures === 'fresh' ? Array.from({ length: n }, (_, i) => wideObject(256, 1000 + i)) : [];
        return (i) => ({ work: echo, args: [captures === 'fresh' ? pool[i] : reused] });
      });
    }
  }
  return out;
}

async function runLatency(rt: WorkletRuntime, w: Latency, opts: RunOptions): Promise<DeviceRecordBody> {
  const ops = w.mode === 'sync' ? SYNC_OPS : ASYNC_OPS;
  const total = (opts.warmup + opts.samples) * ops;
  const next = w.prepare(total);
  const raw: number[] = [];
  let k = 0;
  for (let s = 0; s < opts.warmup + opts.samples; s++) {
    const start = performance.now();
    if (w.mode === 'sync') {
      for (let i = 0; i < ops; i++) {
        const { work, args } = next(k++);
        runOnRuntimeSync(rt, work, ...args);
      }
    } else {
      for (let i = 0; i < ops; i++) {
        const { work, args } = next(k++);
        await runOnRuntimeAsync(rt, work, ...args);
      }
    }
    const elapsed = performance.now() - start;
    if (s >= opts.warmup) raw.push(elapsed);
  }
  return {
    workload: { id: w.id, kind: 'latency', mode: w.mode, captures: w.captures, description: w.description },
    method: { warmupSamples: opts.warmup, samples: opts.samples, opsPerSample: ops, timer: 'performance.now' },
    msPerOp: distribution(raw.map((ms) => ms / ops)),
    rawSampleMs: raw,
    metrics: {},
    notes: [
      w.mode === 'sync' ? `Each sample is ${ops} runOnRuntimeSync calls; the distribution describes batch averages.` : 'Each sample is one runOnRuntimeAsync call with one request outstanding.',
      'Fresh inputs are pre-built in a pool before timing.',
    ],
  };
}

function heapBytes(): number {
  const stats = (globalThis as { HermesInternal?: { getInstrumentedStats?: () => Record<string, number> } }).HermesInternal?.getInstrumentedStats?.();
  return stats?.js_heapSize ?? NaN;
}

function gc() {
  (globalThis as { gc?: () => void }).gc?.();
}

async function scenarios(rt: WorkletRuntime): Promise<DeviceRecordBody[]> {
  const out: DeviceRecordBody[] = [];
  const scenario = (id: string, description: string, metrics: Record<string, number>, notes: string[]): DeviceRecordBody => ({
    workload: { id, kind: 'scenario', description },
    method: { warmupSamples: 0, samples: 1, opsPerSample: 1, timer: 'performance.now' },
    msPerOp: null,
    rawSampleMs: [],
    metrics,
    notes,
  });

  {
    gc();
    const before = heapBytes();
    const start = performance.now();
    for (let i = 0; i < 20_000; i++) {
      await runOnRuntimeAsync(rt, captureWorklet({ i, label: `item-${i}`, list: [i, i + 1] }));
    }
    const elapsed = performance.now() - start;
    gc();
    out.push(
      scenario(
        'scenario/closure-churn-retention',
        'Family 1 (leaks): 20,000 one-shot worklets with fresh captures, then GC. Reports RN-runtime heap growth.',
        { calls: 20_000, totalMs: elapsed, rnHeapBefore: before, rnHeapAfter: heapBytes(), rnHeapDeltaBytes: heapBytes() - before },
        ['Heap is the React Native runtime only (Hermes js_heapSize); native memory and the worker runtime are not included.', typeof (globalThis as { gc?: unknown }).gc === 'function' ? 'GC forced.' : 'gc() unavailable; heap numbers include garbage.']
      )
    );
  }

  {
    const cell = createSynchronizable(0);
    const read = () => {
      'worklet';
      return cell.getBlocking();
    };
    let stale = 0;
    const start = performance.now();
    for (let i = 1; i <= 100_000; i++) {
      cell.setBlocking(i);
      if (i % 1000 === 0 && runOnRuntimeSync(rt, read) !== i) stale++;
    }
    const elapsed = performance.now() - start;
    out.push(
      scenario(
        'scenario/shared-write-storm',
        'Family 2: 100,000 setBlocking writes to a Synchronizable from RN, a worklet reading it every 1,000 writes.',
        { writes: 100_000, totalMs: elapsed, nsPerWriteIncludingReads: (elapsed * 1e6) / 100_000, staleReads: stale },
        ['staleReads must be 0.']
      )
    );
  }

  {
    const thrower = (msg: string) => {
      'worklet';
      throw new TypeError(msg);
    };
    const double = (n: number) => {
      'worklet';
      return n * 2;
    };
    let intact = 0;
    let healthy = 0;
    for (let i = 0; i < 1000; i++) {
      try {
        await runOnRuntimeAsync(rt, thrower, 'boom');
      } catch (e) {
        if (e instanceof Error && e.message.includes('boom')) intact++;
      }
      if ((await runOnRuntimeAsync(rt, double, i)) === i * 2) healthy++;
    }
    out.push(
      scenario('scenario/error-containment', 'Family 5: 1,000 throwing worklets interleaved with normal ones.', { errorsIntact: intact, healthyAfterError: healthy }, ['Both should be 1000.'])
    );
  }
  return out;
}

export async function runAll(opts: RunOptions, emit: (r: DeviceRecordBody) => void, log: (msg: string) => void): Promise<void> {
  const rt = createWorkletRuntime({ name: 'bench' });
  const wanted = (id: string) => !opts.only || opts.only.some((s) => id.includes(s));
  for (const w of matrix()) {
    if (!wanted(w.id)) continue;
    log(`running ${w.id}`);
    emit(await runLatency(rt, w, opts));
  }
  if (wanted('scenario/')) {
    log('running scenarios');
    for (const r of await scenarios(rt)) if (wanted(r.workload.id)) emit(r);
  }
}
