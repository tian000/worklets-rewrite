/**
 * Device regression gates (docs/GATES.md, the `device/*` rows). They use only the public
 * react-native-worklets / react-native-reanimated API, so they run against any
 * implementation. Memory and per-thread CPU are measured from outside the app by
 * device/scripts/run-gates.mjs at the `ctx.sample(label)` points; `phases` tell the
 * driver which sample pairs to diff.
 */
import React, { useEffect, useLayoutEffect, useRef, useState } from 'react';
import { StyleSheet, Text, View } from 'react-native';
import Animated, {
  makeMutable,
  scrollTo,
  useAnimatedRef,
  useAnimatedScrollHandler,
  useAnimatedStyle,
  useFrameCallback,
  useSharedValue,
  type SharedValue,
} from 'react-native-reanimated';
import { createSerializable, runOnUI, runOnUIAsync, runOnUISync, scheduleOnRN, scheduleOnUI } from 'react-native-worklets';

import { GATE_WORKLETS, GATE_WORKLET_COUNT } from './generatedWorklets';
import { sharedRoot } from './sharedGraph';

export type Phase = { name: string; from: string; to: string };
export type GateResult = {
  metrics: Record<string, number>;
  absolute: { ok: boolean; reason?: string };
  phases: Phase[];
};
export type GateContext = {
  sample(label: string): Promise<void>;
  log(text: string): void;
};
export type GateProps = { ctx: GateContext; onDone(result: GateResult): void };

// `performance` exists on React Native's runtime but not in this app's type environment.
const now = (): number => (globalThis as any).performance.now();
const sleep = (ms: number) => new Promise<void>((resolve) => setTimeout(resolve, ms));
const nextFrame = () => new Promise<void>((resolve) => requestAnimationFrame(() => resolve()));

/** Best-effort GC on the RN runtime and the UI runtime (not every build exposes `gc`). */
async function collect() {
  (globalThis as any).gc?.();
  await runOnUIAsync(() => {
    'worklet';
    (globalThis as any).gc?.();
  });
  (globalThis as any).gc?.();
  await sleep(3000);
}

// --- device/events-during-sync: native events delivered on the UI thread while JS makes synchronous UI calls ---

const EVENTS_DURATION_MS = 45_000;

export function EventsDuringSyncGate({ ctx, onDone }: GateProps) {
  const ref = useAnimatedRef<Animated.ScrollView>();
  const scrollEvents = useSharedValue(0);
  const counter = useSharedValue(0);
  const phase = useSharedValue(0);
  const running = useSharedValue(false);

  const onScroll = useAnimatedScrollHandler({
    onScroll: (event) => {
      scrollEvents.value += 1;
      // Touch the event payload so handling it does real work on the UI runtime.
      phase.value = (phase.value + event.contentOffset.y) % 1000;
    },
  });

  // Scroll every frame from the UI thread so native scroll events keep arriving.
  useFrameCallback((frame) => {
    if (!running.value) return;
    const y = (Math.sin(frame.timestamp / 120) + 1) * 1500;
    scrollTo(ref, 0, y, false);
  });

  useEffect(() => {
    let cancelled = false;
    (async () => {
      await sleep(500);
      await ctx.sample('start');
      running.value = true;
      const start = now();
      let syncCalls = 0;
      let inconsistentReads = 0;
      let expected = runOnUISync(() => {
        'worklet';
        return counter.value;
      });
      while (!cancelled && now() - start < EVENTS_DURATION_MS) {
        for (let i = 0; i < 50; i++) {
          const seen = runOnUISync(() => {
            'worklet';
            const v = counter.value;
            counter.value = v + 1;
            return v;
          });
          if (seen !== expected) inconsistentReads++;
          expected = seen + 1;
          syncCalls++;
        }
        await sleep(0);
      }
      running.value = false;
      const durationMs = now() - start;
      const events = runOnUISync(() => {
        'worklet';
        return scrollEvents.value;
      });
      await ctx.sample('end');
      if (cancelled) return;
      const ok = events > 0 && inconsistentReads === 0;
      onDone({
        metrics: { syncCalls, scrollEvents: events, inconsistentReads, durationMs },
        absolute: ok ? { ok } : { ok, reason: events === 0 ? 'no scroll events reached the UI runtime' : `${inconsistentReads} inconsistent reads` },
        phases: [{ name: '', from: 'start', to: 'end' }],
      });
    })();
    return () => {
      cancelled = true;
    };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  return (
    <Animated.ScrollView ref={ref} onScroll={onScroll} scrollEventThrottle={1} style={styles.fill}>
      {Array.from({ length: 60 }, (_, i) => (
        <View key={i} style={[styles.row, { backgroundColor: i % 2 ? '#dde' : '#edd' }]} />
      ))}
    </Animated.ScrollView>
  );
}

// --- device/many-worklets: many distinct worklets, each run once on the UI runtime ---

const BATCH = 50;

export function ManyWorkletsGate({ ctx, onDone }: GateProps) {
  useEffect(() => {
    (async () => {
      await sleep(500);
      await collect();
      await ctx.sample('before');
      let checksum = 0;
      for (let start = 0; start < GATE_WORKLETS.length; start += BATCH) {
        const batch = GATE_WORKLETS.slice(start, start + BATCH);
        checksum += await runOnUIAsync((fns: Array<(x: number) => number>, base: number) => {
          'worklet';
          let s = 0;
          for (let i = 0; i < fns.length; i++) s += fns[i](base + i);
          return s;
        }, batch, start);
      }
      await collect();
      await ctx.sample('after');
      onDone({
        metrics: { worklets: GATE_WORKLET_COUNT, checksumFinite: Number.isFinite(checksum) ? 1 : 0 },
        absolute: Number.isFinite(checksum) ? { ok: true } : { ok: false, reason: 'worklets returned a non-finite checksum' },
        phases: [{ name: '', from: 'before', to: 'after' }],
      });
    })();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);
  return <Text>running {GATE_WORKLET_COUNT} worklets</Text>;
}

// --- device/mount-churn: mount churn of rows whose style worklets capture a shared worklet graph ---

const ROWS = 200;
// 30 cycles, memory sampled after GC at 10, 20 and 30: a leak is a steady climb after warm-up, while
// heaps that are still sizing themselves (or freed lazily) level off. Judge the late slope, not the
// growth after cycle 1 (that penalizes an implementation that starts lean and fills its heap later).
const CYCLES = 30;
const CHECKPOINTS = [10, 20, 30];

function ChurnRow({ index }: { index: number }) {
  const sv = useSharedValue(index);
  const style = useAnimatedStyle(() => ({ width: 10 + sharedRoot(sv.value), height: 2 }));
  return <Animated.View style={[styles.churnRow, style]} />;
}

function ChurnList({ onCommitted }: { onCommitted(): void }) {
  // A parent's layout effect runs after all its children's: the whole list is committed.
  useLayoutEffect(() => {
    onCommitted();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);
  return (
    <View>
      {Array.from({ length: ROWS }, (_, i) => (
        <ChurnRow key={i} index={i} />
      ))}
    </View>
  );
}

export function MountChurnGate({ ctx, onDone }: GateProps) {
  const [cycle, setCycle] = useState(0);
  const [mounted, setMounted] = useState(false);
  const committed = useRef<(() => void) | null>(null);

  useEffect(() => {
    (async () => {
      await sleep(500);
      await collect();
      await ctx.sample('before');
      const mountMs: number[] = [];
      for (let c = 1; c <= CYCLES; c++) {
        const t0 = now();
        const done = new Promise<void>((resolve) => (committed.current = resolve));
        setCycle(c);
        setMounted(true);
        await done;
        // Mapper setup reaches the UI runtime after commit; wait until the UI queue drained.
        await runOnUIAsync(() => {
          'worklet';
          return 0;
        });
        await nextFrame();
        mountMs.push(now() - t0);
        setMounted(false);
        await nextFrame();
        await nextFrame();
        if (CHECKPOINTS.includes(c)) {
          await collect();
          await ctx.sample(`c${c}`);
        }
      }
      const sorted = [...mountMs].sort((a, b) => a - b);
      onDone({
        metrics: { cycles: CYCLES, rows: ROWS, mountMsMedian: sorted[Math.floor(sorted.length / 2)], mountMsMax: sorted[sorted.length - 1] },
        absolute: { ok: true },
        phases: [
          { name: '', from: 'before', to: `c${CYCLES}` },
          { name: 'late', from: `c${CHECKPOINTS[0]}`, to: `c${CYCLES}` },
          { name: 'mid', from: `c${CHECKPOINTS[0]}`, to: `c${CHECKPOINTS[1]}` },
        ],
      });
    })();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  return (
    <View style={styles.fill}>
      <Text>mount churn, cycle {cycle}</Text>
      {mounted ? <ChurnList key={cycle} onCommitted={() => committed.current?.()} /> : null}
    </View>
  );
}

// --- device/live-data: fresh arrays assigned to many shared values while the UI thread animates ---

const VIEWS = 20;
const ARRAY_LENGTH = 300;
const TICK_MS = 250;
const MEASURE_MS = 10_000;
// Frame-time histogram bucket upper bounds (ms); the last bucket is open-ended.
const BUCKETS = [8, 12, 17, 25, 34, 50, 100, 1e9];

function freshArray(seed: number) {
  const out = new Array<number>(ARRAY_LENGTH);
  for (let i = 0; i < ARRAY_LENGTH; i++) out[i] = ((seed * 31 + i * 17) % 400) + Math.random();
  return out;
}

function LiveView({ data }: { data: SharedValue<number[]> }) {
  const style = useAnimatedStyle(() => {
    const a = data.value;
    let s = 0;
    for (let i = 0; i < a.length; i++) s += a[i];
    return { width: 20 + ((s / a.length) % 250) };
  });
  return <Animated.View style={[styles.liveRow, style]} />;
}

export function LiveDataGate({ ctx, onDone }: GateProps) {
  const [values] = useState(() => Array.from({ length: VIEWS }, (_, i) => makeMutable(freshArray(i))));
  const measuring = useSharedValue(false);
  const frames = useSharedValue(0);
  const total = useSharedValue(0);
  const worst = useSharedValue(0);
  const histogram = useSharedValue<number[]>(BUCKETS.map(() => 0));

  useFrameCallback((frame) => {
    if (!measuring.value || frame.timeSincePreviousFrame == null) return;
    const dt = frame.timeSincePreviousFrame;
    frames.value += 1;
    total.value += dt;
    if (dt > worst.value) worst.value = dt;
    const h = histogram.value.slice();
    let b = 0;
    while (dt > BUCKETS[b]) b++;
    h[b] += 1;
    histogram.value = h;
  });

  useEffect(() => {
    let tick = 0;
    const interval = setInterval(() => {
      tick++;
      for (let i = 0; i < values.length; i++) values[i].value = freshArray(tick * VIEWS + i);
    }, TICK_MS);
    (async () => {
      await sleep(1000);
      await ctx.sample('start');
      runOnUI(() => {
        'worklet';
        measuring.value = true;
      })();
      await sleep(MEASURE_MS);
      const summary = runOnUISync(() => {
        'worklet';
        measuring.value = false;
        return { frames: frames.value, total: total.value, worst: worst.value, histogram: histogram.value.slice() };
      });
      await ctx.sample('end');
      clearInterval(interval);
      const target = summary.frames * 0.95;
      let acc = 0;
      let p95 = BUCKETS[BUCKETS.length - 1];
      for (let b = 0; b < BUCKETS.length; b++) {
        acc += summary.histogram[b];
        if (acc >= target) {
          p95 = b === BUCKETS.length - 1 ? summary.worst : BUCKETS[b];
          break;
        }
      }
      const fps = summary.total > 0 ? (summary.frames * 1000) / summary.total : 0;
      onDone({
        metrics: {
          fps,
          frames: summary.frames,
          avgFrameMs: summary.frames > 0 ? summary.total / summary.frames : 0,
          p95FrameMs: p95,
          worstFrameMs: summary.worst,
          views: VIEWS,
          arrayLength: ARRAY_LENGTH,
        },
        absolute: fps > 0 ? { ok: true } : { ok: false, reason: 'no frames measured' },
        phases: [{ name: '', from: 'start', to: 'end' }],
      });
    })();
    return () => clearInterval(interval);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  return (
    <View style={styles.fill}>
      {values.map((v, i) => (
        <LiveView key={i} data={v} />
      ))}
    </View>
  );
}

// --- Diagnostic (opt-in): the mount-churn growth curve, with each runtime's own live heap ---

const CURVE_CYCLES = 40;
const CURVE_EVERY = 5;

function jsHeap(): [number, number] {
  const s = (globalThis as any).HermesInternal?.getInstrumentedStats?.();
  return s ? [s.js_allocatedBytes, s.js_heapSize] : [-1, -1];
}

/**
 * Same rows as device/mount-churn, 40 cycles, sampled every 5 after GC. Besides the driver's process
 * memory it records the RN and UI runtimes' live JS heap (Hermes counters), so growth can be
 * attributed: a growing live heap is retention in that runtime; flat heaps with growing native
 * memory point at native-side retention; a curve that levels off is garbage, not a leak.
 */
export function MountChurnCurveGate({ ctx, onDone }: GateProps) {
  const [cycle, setCycle] = useState(0);
  const [mounted, setMounted] = useState(false);
  const committed = useRef<(() => void) | null>(null);

  useEffect(() => {
    (async () => {
      await sleep(500);
      await collect();
      await ctx.sample('before');
      const metrics: Record<string, number> = {
        cycles: CURVE_CYCLES,
        rows: ROWS,
        rnGcAvailable: typeof (globalThis as any).gc === 'function' ? 1 : 0,
        uiGcAvailable: (await runOnUIAsync(() => {
          'worklet';
          return typeof (globalThis as any).gc === 'function' ? 1 : 0;
        })) as number,
      };
      const record = async (label: string) => {
        const [rnLive, rnHeap] = jsHeap();
        const [uiLive, uiHeap] = (await runOnUIAsync(() => {
          'worklet';
          const st = (globalThis as any).HermesInternal?.getInstrumentedStats?.();
          return st ? [st.js_allocatedBytes, st.js_heapSize] : [-1, -1];
        })) as [number, number];
        metrics[`${label}.rnLiveKb`] = rnLive / 1024;
        metrics[`${label}.rnHeapKb`] = rnHeap / 1024;
        metrics[`${label}.uiLiveKb`] = uiLive / 1024;
        metrics[`${label}.uiHeapKb`] = uiHeap / 1024;
        // Optional implementation diagnostics (only builds that expose them; ignored otherwise).
        const rnDebug = (globalThis as any).__workletsModuleProxy?.__debugStats?.();
        const uiDebug = (await runOnUIAsync(() => {
          'worklet';
          return (globalThis as any).__workletsModuleProxy?.__debugStats?.() ?? null;
        })) as Record<string, number> | null;
        for (const [k, v] of Object.entries(rnDebug ?? {})) metrics[`${label}.rn.${k}`] = v as number;
        for (const [k, v] of Object.entries(uiDebug ?? {})) metrics[`${label}.ui.${k}`] = v as number;
      };
      await record('before');
      const phases = [];
      for (let c = 1; c <= CURVE_CYCLES; c++) {
        const done = new Promise<void>((resolve) => (committed.current = resolve));
        setCycle(c);
        setMounted(true);
        await done;
        await runOnUIAsync(() => {
          'worklet';
          return 0;
        });
        await nextFrame();
        setMounted(false);
        await nextFrame();
        await nextFrame();
        if (c % CURVE_EVERY === 0) {
          await collect();
          await ctx.sample(`c${c}`);
          await record(`c${c}`);
          phases.push({ name: `c${c}`, from: 'before', to: `c${c}` });
        }
      }
      onDone({ metrics, absolute: { ok: true }, phases });
    })();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  return (
    <View style={styles.fill}>
      <Text>mount churn curve, cycle {cycle}</Text>
      {mounted ? <ChurnList key={cycle} onCommitted={() => committed.current?.()} /> : null}
    </View>
  );
}

// --- device/code-cache-after-gc: code cache survives GC across virtualized unmount/remount ---

const CODE_CACHE_COUNT = 60;

export function CodeCacheAfterGcGate({ ctx, onDone }: GateProps) {
  useEffect(() => {
    (async () => {
      await sleep(500);
      await collect();
      await ctx.sample('before');
      const slice = GATE_WORKLETS.slice(0, CODE_CACHE_COUNT);
      const readUiTotalAlloc = () =>
        runOnUISync(() => {
          'worklet';
          const st = (globalThis as any).HermesInternal?.getInstrumentedStats?.();
          return st ? (st.js_totalAllocatedBytes as number) : 0;
        });

      const a0 = readUiTotalAlloc();
      const t0 = now();
      const coldChecksum = await runOnUIAsync((fns: Array<(x: number) => number>) => {
        'worklet';
        let s = 0;
        for (let i = 0; i < fns.length; i++) s += fns[i](i);
        return s;
      }, slice);
      const coldMs = now() - t0;
      const coldUiAllocBytes = Math.max(0, readUiTotalAlloc() - a0);

      // Force GC on both runtimes; a weak-only code cache drops compiled code here.
      await collect();

      const a1 = readUiTotalAlloc();
      const t1 = now();
      const remountChecksum = await runOnUIAsync((fns: Array<(x: number) => number>) => {
        'worklet';
        let s = 0;
        for (let i = 0; i < fns.length; i++) s += fns[i](i);
        return s;
      }, slice);
      const remountMs = now() - t1;
      const remountUiAllocBytes = Math.max(0, readUiTotalAlloc() - a1);

      await ctx.sample('after');
      const remountToColdUiBytes = coldUiAllocBytes > 0 ? remountUiAllocBytes / coldUiAllocBytes : 0;
      const ok = coldChecksum === remountChecksum && Number.isFinite(coldChecksum);
      onDone({
        metrics: {
          worklets: CODE_CACHE_COUNT,
          coldMs,
          remountMs,
          coldUiAllocKb: coldUiAllocBytes / 1024,
          remountUiAllocKb: remountUiAllocBytes / 1024,
          remountToColdUiBytes,
        },
        absolute: ok ? { ok } : { ok, reason: `checksum mismatch (${remountChecksum} vs ${coldChecksum})` },
        phases: [{ name: '', from: 'before', to: 'after' }],
      });
    })();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);
  return <Text>code cache after GC ({CODE_CACHE_COUNT} worklets)</Text>;
}

// --- device/external-memory-pressure: external memory pressure triggers GC for discarded native Serializables ---

const PRESSURE_ROUNDS = 30;
const PRESSURE_OBJECTS = 100;
const PRESSURE_KEYS = 100;

function makePressurePayload(seed: number) {
  const arr = new Array<Record<string, number>>(PRESSURE_OBJECTS);
  for (let i = 0; i < PRESSURE_OBJECTS; i++) {
    const obj: Record<string, number> = {};
    for (let k = 0; k < PRESSURE_KEYS; k++) obj[`k${k}`] = seed + i * 0.1 + k;
    arr[i] = obj;
  }
  return arr;
}

export function ExternalMemoryPressureGate({ ctx, onDone }: GateProps) {
  useEffect(() => {
    (async () => {
      await sleep(500);
      await collect();
      await ctx.sample('before');
      const t0 = now();
      for (let r = 0; r < PRESSURE_ROUNDS; r++) {
        // Discard the returned SerializableRef immediately; do NOT call gc().
        createSerializable(makePressurePayload(r));
        if (r % 5 === 4) await sleep(0);
      }
      const createMs = now() - t0;
      await ctx.sample('beforeGc');
      await collect();
      await ctx.sample('afterGc');
      onDone({
        metrics: { rounds: PRESSURE_ROUNDS, objectsPerRound: PRESSURE_OBJECTS, keysPerObject: PRESSURE_KEYS, createMs },
        absolute: { ok: true },
        phases: [
          { name: 'beforeGc', from: 'before', to: 'beforeGc' },
          { name: 'afterGc', from: 'before', to: 'afterGc' },
        ],
      });
    })();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);
  return <Text>external memory pressure ({PRESSURE_ROUNDS} rounds)</Text>;
}

// --- device/large-data-tick-churn: structured OHLCV object-array live-tick churn (chart candles) ---

type Candle = { t: number; o: number; h: number; l: number; c: number; v: number };
const TICK_VIEWS = 20;
const TICK_CANDLES = 300;

function freshCandles(seed: number): Candle[] {
  const out = new Array<Candle>(TICK_CANDLES);
  for (let i = 0; i < TICK_CANDLES; i++) {
    const base = 100 + ((seed * 13 + i * 7) % 50);
    out[i] = { t: 1700000000 + seed * 60 + i, o: base, h: base + 2.5, l: base - 1.5, c: base + 1.0, v: 1000 + i };
  }
  return out;
}

function LiveCandleView({ data }: { data: SharedValue<Candle[]> }) {
  const style = useAnimatedStyle(() => {
    const arr = data.value;
    let s = 0;
    for (let i = 0; i < arr.length; i++) s += arr[i].c;
    return { width: 20 + ((s / arr.length) % 250) };
  });
  return <Animated.View style={[styles.liveRow, style]} />;
}

export function LargeDataTickChurnGate({ ctx, onDone }: GateProps) {
  const [values] = useState(() => Array.from({ length: TICK_VIEWS }, (_, i) => makeMutable(freshCandles(i))));
  const measuring = useSharedValue(false);
  const frames = useSharedValue(0);
  const total = useSharedValue(0);
  const worst = useSharedValue(0);
  const histogram = useSharedValue<number[]>(BUCKETS.map(() => 0));

  useFrameCallback((frame) => {
    if (!measuring.value || frame.timeSincePreviousFrame == null) return;
    const dt = frame.timeSincePreviousFrame;
    frames.value += 1;
    total.value += dt;
    if (dt > worst.value) worst.value = dt;
    const h = histogram.value.slice();
    let b = 0;
    while (dt > BUCKETS[b]) b++;
    h[b] += 1;
    histogram.value = h;
  });

  useEffect(() => {
    let tick = 0;
    const interval = setInterval(() => {
      tick++;
      for (let i = 0; i < values.length; i++) values[i].value = freshCandles(tick * TICK_VIEWS + i);
    }, TICK_MS);
    (async () => {
      await sleep(1000);
      await ctx.sample('start');
      runOnUI(() => {
        'worklet';
        measuring.value = true;
      })();
      await sleep(MEASURE_MS);
      const summary = runOnUISync(() => {
        'worklet';
        measuring.value = false;
        return { frames: frames.value, total: total.value, worst: worst.value, histogram: histogram.value.slice() };
      });
      await ctx.sample('end');
      clearInterval(interval);
      const target = summary.frames * 0.95;
      let acc = 0;
      let p95 = BUCKETS[BUCKETS.length - 1];
      for (let b = 0; b < BUCKETS.length; b++) {
        acc += summary.histogram[b];
        if (acc >= target) {
          p95 = b === BUCKETS.length - 1 ? summary.worst : BUCKETS[b];
          break;
        }
      }
      const fps = summary.total > 0 ? (summary.frames * 1000) / summary.total : 0;
      onDone({
        metrics: {
          fps,
          frames: summary.frames,
          avgFrameMs: summary.frames > 0 ? summary.total / summary.frames : 0,
          p95FrameMs: p95,
          worstFrameMs: summary.worst,
          views: TICK_VIEWS,
          candles: TICK_CANDLES,
        },
        absolute: fps > 0 ? { ok: true } : { ok: false, reason: 'no frames measured' },
        phases: [{ name: '', from: 'start', to: 'end' }],
      });
    })();
    return () => clearInterval(interval);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  return (
    <View style={styles.fill}>
      {values.map((v, i) => (
        <LiveCandleView key={i} data={v} />
      ))}
    </View>
  );
}

// --- device/warm-cache-and-roundtrip: warm serializable cache hits and steady scheduleOnUI <-> scheduleOnRN round-trips ---

const WARM_BATCH = 50;
const WARM_SAMPLES = 400;
const RT_WARMUP = 50;
const RT_SAMPLES = 300;

function medianOf(xs: number[]): number {
  const s = [...xs].sort((a, b) => a - b);
  const m = Math.floor(s.length / 2);
  return s.length % 2 ? s[m] : (s[m - 1] + s[m]) / 2;
}

function p95Of(xs: number[]): number {
  const s = [...xs].sort((a, b) => a - b);
  return s[Math.min(s.length - 1, Math.max(0, Math.ceil(s.length * 0.95) - 1))];
}

export function WarmCacheAndRoundtripGate({ ctx, onDone }: GateProps) {
  useEffect(() => {
    (async () => {
      await sleep(500);
      await ctx.sample('start');

      // 1. Warm cache hit on a plain JS function
      const jsFn = (x: number) => x + 1;
      for (let i = 0; i < 200; i++) createSerializable(jsFn);
      const jsFnUs: number[] = [];
      for (let i = 0; i < WARM_SAMPLES; i++) {
        const t0 = now();
        for (let b = 0; b < WARM_BATCH; b++) createSerializable(jsFn);
        jsFnUs.push(((now() - t0) * 1000) / WARM_BATCH);
      }

      // 2. Warm cache hit on a plain object
      const plainObj = { a: 1, b: 'two', c: [3, 4, 5] };
      for (let i = 0; i < 200; i++) createSerializable(plainObj);
      const plainUs: number[] = [];
      for (let i = 0; i < WARM_SAMPLES; i++) {
        const t0 = now();
        for (let b = 0; b < WARM_BATCH; b++) createSerializable(plainObj);
        plainUs.push(((now() - t0) * 1000) / WARM_BATCH);
      }

      // 3. Steady scheduleOnUI -> scheduleOnRN round-trips
      const ping = () =>
        new Promise<number>((resolve) => {
          const t0 = now();
          const done = () => resolve((now() - t0) * 1000);
          scheduleOnUI(() => {
            'worklet';
            scheduleOnRN(done);
          });
        });
      for (let i = 0; i < RT_WARMUP; i++) await ping();
      const rtUs: number[] = [];
      for (let i = 0; i < RT_SAMPLES; i++) rtUs.push(await ping());

      await ctx.sample('end');
      onDone({
        metrics: {
          warmHitJsFnUs: medianOf(jsFnUs),
          warmHitPlainUs: medianOf(plainUs),
          roundTripUs: medianOf(rtUs),
          roundTripP95Us: p95Of(rtUs),
        },
        absolute: { ok: true },
        phases: [{ name: '', from: 'start', to: 'end' }],
      });
    })();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);
  return <Text>warm cache &amp; round-trip</Text>;
}

export const GATES: Array<{ id: string; Component: React.ComponentType<GateProps> }> = [
  { id: 'device/events-during-sync', Component: EventsDuringSyncGate },
  { id: 'device/many-worklets', Component: ManyWorkletsGate },
  { id: 'device/mount-churn', Component: MountChurnGate },
  { id: 'device/live-data', Component: LiveDataGate },
  { id: 'device/code-cache-after-gc', Component: CodeCacheAfterGcGate },
  { id: 'device/external-memory-pressure', Component: ExternalMemoryPressureGate },
  { id: 'device/large-data-tick-churn', Component: LargeDataTickChurnGate },
  { id: 'device/warm-cache-and-roundtrip', Component: WarmCacheAndRoundtripGate },
  { id: 'device/mount-churn-curve', Component: MountChurnCurveGate },
];

const styles = StyleSheet.create({
  fill: { flex: 1, alignSelf: 'stretch' },
  row: { height: 120 },
  churnRow: { backgroundColor: '#88a', marginVertical: 1 },
  liveRow: { height: 14, backgroundColor: '#a88', marginVertical: 2 },
});
