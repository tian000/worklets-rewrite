// host-jsi regression gates (docs/GATES.md). Implementation-agnostic: they use
// only the __core contract (v2) and the host's own measurements (__host), and
// emit one {"type":"gate"} record per gate. Absolute checks are decided here;
// relative checks (against the reference core) are decided by
// scripts/gates-compare.mjs.
/* global __core, __host, __emit, __log, __done, __args, gc */

const EMPTY = {};
const RUN_WORKLET_ARG = '(function (c) { return c.w(1); })';
const RUN_BATCH = '(function (c) { let s = 0; for (let i = 0; i < c.ws.length; i++) s += c.ws[i](1); return s; })';
const GC = '(function () { if (typeof gc === "function") gc(); })';
// Hermes' own counters for the runtime a worklet runs in (the host enables HermesInternal in every
// runtime it creates): total bytes ever allocated, and live bytes.
const TARGET_STATS = '(function () { var s = HermesInternal.getInstrumentedStats(); return [s.js_totalAllocatedBytes, s.js_allocatedBytes]; })';

function targetStats(rt) {
  const [total, live] = __core.runSync(rt, TARGET_STATS, EMPTY);
  return { total, live };
}

function gate(id, description, metrics, ok, reason) {
  return { type: 'gate', id: `desktop/${id}`, description, metrics, absolute: { ok, ...(reason ? { reason } : {}) } };
}

/** Yield to the host's main loop (the only way host callbacks and promise settlements run). */
function yieldToLoop(rt) {
  return __core.runAsync(rt, '(function () {})', EMPTY);
}

function gcAll(runtimes) {
  for (let pass = 0; pass < 3; pass++) {
    gc();
    for (const rt of runtimes) __core.runSync(rt, GC, EMPTY);
  }
}

function memory() {
  const m = __host.memory();
  return { footprintKb: m.footprintKb, mallocInUseKb: m.mallocInUseKb };
}

function slope(points) {
  // Least-squares slope of y over x.
  const n = points.length;
  if (n < 2) return 0;
  const mx = points.reduce((s, p) => s + p[0], 0) / n;
  const my = points.reduce((s, p) => s + p[1], 0) / n;
  let num = 0;
  let den = 0;
  for (const [x, y] of points) {
    num += (x - mx) * (y - my);
    den += (x - mx) * (x - mx);
  }
  return den ? num / den : 0;
}

/**
 * A graph of 21 worklets, 4 levels deep, each carrying a small constant table: the shape of
 * Reanimated's helpers (an animation's style updater calling interpolation, color and easing
 * helpers that call each other). Every call returns a deterministic number.
 */
function buildGraph(seed) {
  const table = (k) => Array.from({ length: 24 }, (_, i) => ((k + 1) * (i + 3) + seed) % 97);
  let level = Array.from({ length: 8 }, (_, k) =>
    __core.makeWorklet('(function (c, x) { return x + c.k + c.t[c.k % c.t.length]; })', { k: k + 1, t: table(k) })
  );
  for (const width of [6, 4, 2, 1]) {
    const next = [];
    for (let k = 0; k < width; k++) {
      const a = level[(2 * k) % level.length];
      const b = level[(2 * k + 1) % level.length];
      next.push(__core.makeWorklet('(function (c, x) { return c.a(x) + c.b(x) * c.k - c.t[0]; })', { a, b, k: k + 2, t: table(k + 10) }));
    }
    level = next;
  }
  return level[0];
}

// --- desktop/native-access-during-sync: native code using a runtime while synchronous calls run on it ---

async function gateNativeAccessDuringSync(opts) {
  const id = 'native-access-during-sync';
  const description = 'Native code calls the UI runtime directly from its home thread (as Reanimated does for events) while the JS thread makes synchronous calls into it. No two threads may ever be inside the runtime at once.';
  const conc = __host.concurrency();
  if (!conc.enabled) return gate(id, description, {}, false, 'host not started with --detect-concurrency');
  const ui = __core.uiRuntime();
  const cell = __core.makeSharedNumber(0);
  const before = conc.violations;
  let stress = null;
  if (!__host.nativeStress(ui, opts.stressMs, (r) => (stress = r))) {
    return gate(id, description, {}, false, 'core does not implement runNative for the UI runtime');
  }
  const touch = '(function (c, n) { const o = { n: n, tag: "sync" }; globalThis.__syncLast = o; c.cell.set(n); return globalThis.__syncLast.n * 2 + 1; })';
  let syncCalls = 0;
  let wrong = 0;
  const start = performance.now();
  while (performance.now() - start < opts.stressMs) {
    for (let i = 0; i < 50; i++, syncCalls++) {
      if (__core.runSync(ui, touch, { cell }, syncCalls) !== syncCalls * 2 + 1) wrong++;
    }
    await yieldToLoop(ui);
  }
  const waitStart = performance.now();
  while (!stress && performance.now() - waitStart < 15000) await yieldToLoop(ui);
  const after = __host.concurrency();
  const violations = after.violations - before;
  const metrics = { syncCalls, wrongResults: wrong, nativeCalls: stress ? stress.calls : 0, nativeBursts: stress ? stress.bursts : 0, violations, durationMs: opts.stressMs };
  if (!stress) return gate(id, description, metrics, false, 'native stress never finished (deadlock?)');
  if (stress.error) return gate(id, description, metrics, false, `native code failed: ${stress.error}`);
  if (violations > 0) return gate(id, description, metrics, false, `two threads were inside the UI runtime at once (${violations}x). First:\n${after.first}`);
  if (wrong > 0) return gate(id, description, metrics, false, `${wrong} synchronous calls returned a wrong value`);
  if (stress.calls === 0 || syncCalls === 0) return gate(id, description, metrics, false, 'no overlap was exercised');
  return gate(id, description, metrics, true);
}

// --- desktop/many-worklets: memory per distinct worklet ----------------------------------------------

function gateManyWorklets(opts) {
  const id = 'many-worklets';
  const description = `${opts.worklets} distinct worklets, each run once on the UI runtime: live memory per worklet after GC.`;
  const ui = __core.uiRuntime();
  __core.runSync(ui, RUN_BATCH, { ws: [__core.makeWorklet('(function (c, x) { return x; })', EMPTY)] }); // warm the runner
  gcAll([ui]);
  const m0 = memory();
  let checksum = 0;
  let expected = 0;
  for (let base = 0; base < opts.worklets; base += 50) {
    const ws = [];
    for (let k = base; k < Math.min(base + 50, opts.worklets); k++) {
      // Distinct source per worklet, like distinct functions in an app.
      ws.push(__core.makeWorklet(`(function (c, x) { /* w${k} */ var y = x * ${k + 1} + c.base; return y % ${(k % 13) + 7}; })`, { base: k }));
      expected += (1 * (k + 1) + k) % ((k % 13) + 7);
    }
    checksum += __core.runSync(ui, RUN_BATCH, { ws });
  }
  gcAll([ui]);
  const m1 = memory();
  const metrics = {
    worklets: opts.worklets,
    footprintDeltaKb: m1.footprintKb - m0.footprintKb,
    mallocDeltaKb: m1.mallocInUseKb - m0.mallocInUseKb,
    footprintPerWorkletKb: (m1.footprintKb - m0.footprintKb) / opts.worklets,
    mallocPerWorkletKb: (m1.mallocInUseKb - m0.mallocInUseKb) / opts.worklets,
  };
  if (checksum !== expected) return gate(id, description, metrics, false, `wrong results (checksum ${checksum}, expected ${expected})`);
  // Absolute backstop; the real check is relative to the reference core (gates-compare).
  // Sanitizer builds inflate memory (shadow memory) and replace malloc: record only.
  if (opts.sanitizer) return gate(id, description, { ...metrics, memoryChecksSkipped: 1 }, true);
  if (metrics.footprintPerWorkletKb > opts.maxKbPerWorklet) {
    return gate(id, description, metrics, false, `${metrics.footprintPerWorkletKb.toFixed(1)} KB per worklet (backstop ${opts.maxKbPerWorklet} KB)`);
  }
  return gate(id, description, metrics, true);
}

// --- desktop/resend-shared-graph: re-sending a closure that captures a shared worklet graph ----------

function gateResendSharedGraph(opts) {
  const id = 'resend-shared-graph';
  const description = 'A new outer worklet per send that captures the same 21-worklet graph (like a new mapper per render capturing Reanimated helpers), vs. the same sends with a freshly built graph each time. Re-sending a graph the target already has must not cost like a new one.';
  const ui = __core.uiRuntime();
  const outerCode = '(function (c, x) { return c.root(x) + c.i; })';
  const shared = buildGraph(1);
  const sharedOuters = Array.from({ length: opts.sends }, (_, i) => __core.makeWorklet(outerCode, { root: shared, i }));
  const freshOuters = Array.from({ length: opts.freshSends }, (_, i) => __core.makeWorklet(outerCode, { root: buildGraph(1), i }));
  // Warm both paths (code compiled, graph seen once).
  __core.runSync(ui, RUN_WORKLET_ARG, { w: sharedOuters[0] });
  __core.runSync(ui, RUN_WORKLET_ARG, { w: freshOuters[0] });

  let mismatches = 0;
  const reference = __core.runSync(ui, RUN_WORKLET_ARG, { w: sharedOuters[0] }) - 0;
  // Bytes the TARGET runtime allocates per send: a graph it already has should cost almost
  // nothing there; one it rebuilds costs the whole graph. Deterministic, unlike timing.
  let a0 = targetStats(ui);
  let t = performance.now();
  const sharedTimes = [];
  for (let i = 1; i < opts.sends; i++) {
    const s = performance.now();
    if (__core.runSync(ui, RUN_WORKLET_ARG, { w: sharedOuters[i] }) !== reference + i) mismatches++;
    sharedTimes.push(performance.now() - s);
  }
  const sharedMs = (performance.now() - t) / (opts.sends - 1);
  const sharedBytes = (targetStats(ui).total - a0.total) / (opts.sends - 1);
  a0 = targetStats(ui);
  t = performance.now();
  for (let i = 1; i < opts.freshSends; i++) {
    if (__core.runSync(ui, RUN_WORKLET_ARG, { w: freshOuters[i] }) !== reference + i) mismatches++;
  }
  const freshMs = (performance.now() - t) / (opts.freshSends - 1);
  const freshBytes = (targetStats(ui).total - a0.total) / (opts.freshSends - 1);
  const firstTenth = sharedTimes.slice(0, Math.floor(sharedTimes.length / 10));
  const lastTenth = sharedTimes.slice(-Math.floor(sharedTimes.length / 10));
  const avg = (xs) => xs.reduce((a, b) => a + b, 0) / xs.length;
  const metrics = {
    sends: opts.sends,
    targetBytesPerSharedSend: sharedBytes,
    targetBytesPerFreshSend: freshBytes,
    sharedToFreshBytes: sharedBytes / freshBytes,
    sharedMsPerSend: sharedMs,
    freshMsPerSend: freshMs,
    sharedToFreshMs: sharedMs / freshMs,
    lateToEarlyRatio: avg(lastTenth) / avg(firstTenth),
    mismatches,
  };
  if (mismatches) return gate(id, description, metrics, false, `${mismatches} sends returned a wrong value`);
  if (metrics.sharedToFreshBytes > opts.maxSharedToFresh) {
    return gate(id, description, metrics, false, `re-sending the shared graph allocates ${(metrics.sharedToFreshBytes * 100).toFixed(0)}% of what a new graph does on the target (limit ${opts.maxSharedToFresh * 100}%): captured worklets are rebuilt on every send`);
  }
  if (metrics.lateToEarlyRatio > opts.maxLateToEarly) {
    return gate(id, description, metrics, false, `sends got ${metrics.lateToEarlyRatio.toFixed(2)}x slower over the run (limit ${opts.maxLateToEarly}x)`);
  }
  return gate(id, description, metrics, true);
}

// --- desktop/long-session-retention: long-session retention ------------------------------------------

async function gateRetention(opts) {
  const id = 'long-session-retention';
  const description = `${opts.rounds} one-shot worklets with fresh data, each capturing the shared helper graph, sent asynchronously to the UI runtime; memory after GC must level off.`;
  const ui = __core.uiRuntime();
  const shared = buildGraph(2);
  const outerCode = '(function (c, x) { return c.root(x) + c.data.list.length + c.data.i; })';
  const samples = [];
  let wrong = 0;
  gcAll([ui]);
  const m0 = memory();
  for (let i = 0; i < opts.rounds; i++) {
    const data = { i, label: `item-${i}`, list: Array.from({ length: 20 }, (_, k) => i + k), nested: { at: i, tags: ['a', 'b', 'c'] } };
    const w = __core.makeWorklet(outerCode, { root: shared, data });
    const got = await __core.runAsync(ui, RUN_WORKLET_ARG, { w });
    if (typeof got !== 'number') wrong++;
    if ((i + 1) % opts.sampleEvery === 0) {
      gcAll([ui]);
      const m = memory();
      samples.push([i + 1, m.footprintKb, m.mallocInUseKb, targetStats(ui).live / 1024]);
    }
  }
  const tail = samples.filter(([round]) => round > opts.rounds / 2);
  const footprintSlope = slope(tail.map(([r, f]) => [r, f]));
  const mallocSlope = slope(tail.map(([r, , m]) => [r, m]));
  const uiHeapSlope = slope(tail.map(([r, , , h]) => [r, h]));
  const last = samples[samples.length - 1];
  const metrics = {
    rounds: opts.rounds,
    footprintGrowthKb: last[1] - m0.footprintKb,
    mallocGrowthKb: last[2] - m0.mallocInUseKb,
    uiLiveHeapKbEnd: last[3],
    footprintKbPerRoundSecondHalf: footprintSlope,
    mallocKbPerRoundSecondHalf: mallocSlope,
    uiLiveHeapBytesPerRoundSecondHalf: uiHeapSlope * 1024,
    wrongResults: wrong,
    ...prefix(__core.stats()),
  };
  if (wrong) return gate(id, description, metrics, false, `${wrong} sends returned a wrong value`);
  if (opts.sanitizer) metrics.memoryChecksSkipped = 1;
  if (!opts.sanitizer && mallocSlope > opts.maxKbPerRound) {
    return gate(id, description, metrics, false, `native memory keeps growing: ${mallocSlope.toFixed(2)} KB per round in the second half (limit ${opts.maxKbPerRound} KB)`);
  }
  if (metrics.uiLiveHeapBytesPerRoundSecondHalf > opts.maxUiHeapBytesPerRound) {
    return gate(id, description, metrics, false, `the UI runtime's live JS heap keeps growing: ${metrics.uiLiveHeapBytesPerRoundSecondHalf.toFixed(0)} bytes per round after GC (limit ${opts.maxUiHeapBytesPerRound})`);
  }
  return gate(id, description, metrics, true);
}

// --- desktop/code-cache-after-gc: code cache survives GC across virtualized unmount/remount ----------

function gateCodeCacheAfterGc(opts) {
  const id = 'code-cache-after-gc';
  const description = `${opts.codeCacheWorklets} distinct worklets run on the UI runtime, then dropped and GC'd on both runtimes, then re-created with the same code (virtualized remount). Remount must reuse compiled code instead of recompiling on the UI thread.`;
  const ui = __core.uiRuntime();
  __core.runSync(ui, RUN_BATCH, { ws: [__core.makeWorklet('(function (c, x) { return x; })', EMPTY)] });
  const sources = Array.from({ length: opts.codeCacheWorklets }, (_, k) =>
    `(function (c, x) { /* cc_${k} */ var a = x + c.base + ${k + 1}; var b = (a * 3 + ${(k % 17) + 5}) % 997; var d = (b * 7 - ${k + 3}) ^ ${(k * 13) & 255}; var e = (d + a + b) % 251; return e + c.base; })`
  );

  gcAll([ui]);
  let a0 = targetStats(ui);
  let t0 = performance.now();
  let coldChecksum = 0;
  {
    const coldWs = sources.map((src, k) => __core.makeWorklet(src, { base: k }));
    coldChecksum = __core.runSync(ui, RUN_BATCH, { ws: coldWs });
  }
  const coldMs = performance.now() - t0;
  const coldTargetBytes = targetStats(ui).total - a0.total;

  // Drop all references to the first batch and collect both runtimes.
  gcAll([ui]);

  a0 = targetStats(ui);
  t0 = performance.now();
  let remountChecksum = 0;
  {
    const remountWs = sources.map((src, k) => __core.makeWorklet(src, { base: k }));
    remountChecksum = __core.runSync(ui, RUN_BATCH, { ws: remountWs });
  }
  const remountMs = performance.now() - t0;
  const remountTargetBytes = targetStats(ui).total - a0.total;

  const coldTargetBytesPerWorklet = coldTargetBytes / opts.codeCacheWorklets;
  const remountTargetBytesPerWorklet = remountTargetBytes / opts.codeCacheWorklets;
  const remountToColdBytes = coldTargetBytes > 0 ? remountTargetBytes / coldTargetBytes : 1;
  const metrics = {
    worklets: opts.codeCacheWorklets,
    coldMsPerWorklet: coldMs / opts.codeCacheWorklets,
    remountMsPerWorklet: remountMs / opts.codeCacheWorklets,
    coldTargetBytesPerWorklet,
    remountTargetBytesPerWorklet,
    remountToColdBytes,
    checksumMatch: coldChecksum === remountChecksum ? 1 : 0,
  };
  if (coldChecksum !== remountChecksum) return gate(id, description, metrics, false, `checksum mismatch (${remountChecksum} vs ${coldChecksum})`);
  if (remountToColdBytes > opts.maxRemountToColdBytes) {
    return gate(id, description, metrics, false, `remount after GC allocated ${(remountToColdBytes * 100).toFixed(0)}% of cold-compile bytes on target (limit ${opts.maxRemountToColdBytes * 100}%): compiled code was evicted on GC`);
  }
  return gate(id, description, metrics, true);
}

// --- desktop/external-memory-pressure: external memory pressure triggers GC for discarded native handles ---

function gateExternalMemoryPressure(opts) {
  const id = 'external-memory-pressure';
  const description = `${opts.pressureRounds} rounds creating a 1 MiB captured payload worklet and immediately discarding the JS handle without calling gc(). Native memory must be reclaimed automatically via external memory pressure.`;
  const ui = __core.uiRuntime();
  const code = '(function (c) { return c.buf.byteLength; })';
  // Warm once and collect before measuring.
  __core.runSync(ui, RUN_WORKLET_ARG, { w: __core.makeWorklet(code, { buf: new ArrayBuffer(1024) }) });
  gcAll([ui]);
  const m0 = memory();
  const bufSize = opts.pressureBytesPerRound;
  let peakMallocDeltaKb = 0;
  let peakFootprintDeltaKb = 0;
  for (let i = 0; i < opts.pressureRounds; i++) {
    const buf = new ArrayBuffer(bufSize);
    new Uint8Array(buf)[0] = i & 255;
    // Discard the returned handle immediately; do NOT call gc().
    __core.makeWorklet(code, { buf, i });
    const m = memory();
    const md = m.mallocInUseKb - m0.mallocInUseKb;
    const fd = m.footprintKb - m0.footprintKb;
    if (md > peakMallocDeltaKb) peakMallocDeltaKb = md;
    if (fd > peakFootprintDeltaKb) peakFootprintDeltaKb = fd;
  }
  const mEnd = memory();
  const endMallocDeltaKb = mEnd.mallocInUseKb - m0.mallocInUseKb;
  const endFootprintDeltaKb = mEnd.footprintKb - m0.footprintKb;
  const totalAllocatedKb = (opts.pressureRounds * bufSize) / 1024;
  const metrics = {
    rounds: opts.pressureRounds,
    totalAllocatedKb,
    peakMallocDeltaKb,
    endMallocDeltaKb,
    peakFootprintDeltaKb,
    endFootprintDeltaKb,
    uncollectedFraction: totalAllocatedKb > 0 ? endMallocDeltaKb / totalAllocatedKb : 0,
  };
  if (opts.sanitizer) return gate(id, description, { ...metrics, memoryChecksSkipped: 1 }, true);
  if (endMallocDeltaKb > opts.maxUncollectedKb) {
    return gate(id, description, metrics, false, `${(endMallocDeltaKb / 1024).toFixed(1)} MB of ${(totalAllocatedKb / 1024).toFixed(0)} MB discarded native payloads stayed uncollected without manual gc() (limit ${(opts.maxUncollectedKb / 1024).toFixed(0)} MB): missing setExternalMemoryPressure`);
  }
  return gate(id, description, metrics, true);
}

// --- desktop/large-data-tick-churn: structured object-array live-tick churn (chart candles) ----------

function gateLargeDataTickChurn(opts) {
  const id = 'large-data-tick-churn';
  const description = `${opts.tickRounds} fresh ${opts.tickCandles}-element OHLCV object arrays sent to the UI runtime: measures serialization latency, UI-runtime allocation per tick, and post-GC native retention.`;
  const ui = __core.uiRuntime();
  const sumCandles = '(function (c) { var arr = c.candles; var s = 0; for (var i = 0; i < arr.length; i++) s += arr[i].c; return s; })';
  const makeCandles = (tick) => {
    const out = new Array(opts.tickCandles);
    for (let i = 0; i < opts.tickCandles; i++) {
      const base = 100 + ((tick * 13 + i * 7) % 50);
      out[i] = { t: 1700000000 + tick * 60 + i, o: base, h: base + 2.5, l: base - 1.5, c: base + 1.0, v: 1000 + i };
    }
    return out;
  };
  // Warm once
  __core.runSync(ui, sumCandles, { candles: makeCandles(0) });
  gcAll([ui]);
  const m0 = memory();
  const a0 = targetStats(ui);
  const times = [];
  let wrong = 0;
  for (let tick = 1; tick <= opts.tickRounds; tick++) {
    const candles = makeCandles(tick);
    const t0 = performance.now();
    const got = __core.runSync(ui, sumCandles, { candles });
    times.push(performance.now() - t0);
    if (!Number.isFinite(got) || got <= 0) wrong++;
  }
  const targetBytesPerTick = (targetStats(ui).total - a0.total) / opts.tickRounds;
  gcAll([ui]);
  const m1 = memory();
  const sorted = [...times].sort((a, b) => a - b);
  const p95TickMs = sorted[Math.min(sorted.length - 1, Math.floor(sorted.length * 0.95))];
  const msPerTick = times.reduce((a, b) => a + b, 0) / times.length;
  const metrics = {
    ticks: opts.tickRounds,
    candles: opts.tickCandles,
    msPerTick,
    p95TickMs,
    targetBytesPerTick,
    mallocDeltaKb: m1.mallocInUseKb - m0.mallocInUseKb,
    wrongResults: wrong,
  };
  if (wrong) return gate(id, description, metrics, false, `${wrong} ticks returned an invalid sum`);
  return gate(id, description, metrics, true);
}

function prefix(stats) {
  const out = {};
  for (const k of Object.keys(stats)) out[`backend.${k}`] = stats[k];
  return out;
}

async function main() {
  const opts = Object.assign(
    {
      only: null,
      stressMs: 4000,
      worklets: 1500,
      maxKbPerWorklet: 48,
      sends: 1000,
      freshSends: 200,
      maxSharedToFresh: 0.5,
      maxLateToEarly: 1.5,
      rounds: 2000,
      sampleEvery: 250,
      maxKbPerRound: 2,
      maxUiHeapBytesPerRound: 128,
      codeCacheWorklets: 60,
      maxRemountToColdBytes: 0.6,
      pressureRounds: 40,
      pressureBytesPerRound: 1024 * 1024,
      maxUncollectedKb: 28 * 1024,
      tickRounds: 40,
      tickCandles: 300,
      sanitizer: false,
    },
    JSON.parse(__args)
  );
  const wanted = (gid) => !opts.only || opts.only.some((s) => gid.includes(s));
  const gates = [
    ['native-access-during-sync', () => gateNativeAccessDuringSync(opts)],
    ['many-worklets', () => gateManyWorklets(opts)],
    ['resend-shared-graph', () => gateResendSharedGraph(opts)],
    ['long-session-retention', () => gateRetention(opts)],
    ['code-cache-after-gc', () => gateCodeCacheAfterGc(opts)],
    ['external-memory-pressure', () => gateExternalMemoryPressure(opts)],
    ['large-data-tick-churn', () => gateLargeDataTickChurn(opts)],
  ];
  for (const [gid, run] of gates) {
    if (!wanted(gid)) continue;
    let record;
    try {
      record = await run();
    } catch (e) {
      record = gate(gid, 'threw', {}, false, `threw: ${e && e.message ? e.message : e}`);
    }
    __emit(JSON.stringify(record));
  }
}

main().then(
  () => __done(0),
  (e) => {
    __log(`gates failed: ${e && e.stack ? e.stack : e}`);
    __done(1);
  }
);
