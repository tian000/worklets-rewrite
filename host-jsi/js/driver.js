// host-jsi driver: same workload matrix and scenarios as the Node harness and
// the device app, against `__core` (see include/bench/Core.h). Emits one JSON
// record body per workload via __emit; host-jsi/scripts/run.mjs adds the
// shared schema fields. `require` here is the bundle's module registry.
/* global __core, __emit, __log, __done, __args, gc */
const { distribution } = require('stats');
const { mixedPayload, tinyCapture, wideObject } = require('payloads');

const W = {
  noop: '(function () {})',
  echo: '(function (c, v) { return v; })',
  capture: '(function (c) { return c.value; })',
  readCell: '(function (c) { return c.cell.get(); })',
  thrower: '(function (c) { throw new TypeError(c.msg); })',
  double: '(function (c, n) { return n * 2; })',
};
const SYNC_OPS = 10;
const ASYNC_OPS = 1;
const EMPTY = {};

function matrix() {
  const out = [];
  for (const mode of ['sync', 'async']) {
    const L = (id, captures, description, prepare) => out.push({ id: `${mode}/${id}/${captures}`, mode, captures, description, prepare });
    L('noop', 'none', 'Empty worklet, no arguments. Fixed per-call cost.', () => () => [W.noop, EMPTY]);
    L('tiny-capture', 'fresh', 'New one-number capture per call.', (n) => {
      const pool = Array.from({ length: n }, (_, i) => ({ value: tinyCapture(i).value }));
      return (i) => [W.capture, pool[i]];
    });
    for (const captures of ['fresh', 'reused']) {
      L('arguments-roundtrip', captures, 'Mixed payload passed as an argument and returned.', (n) => {
        const reused = mixedPayload(1);
        const pool = captures === 'fresh' ? Array.from({ length: n }, (_, i) => mixedPayload(1000 + i)) : [];
        return (i) => [W.echo, EMPTY, captures === 'fresh' ? pool[i] : reused];
      });
      L('closure-roundtrip', captures, 'Mixed payload captured by the worklet and returned.', (n) => {
        const reused = { value: mixedPayload(2) };
        const pool = captures === 'fresh' ? Array.from({ length: n }, (_, i) => ({ value: mixedPayload(5000 + i) })) : [];
        return (i) => [W.capture, captures === 'fresh' ? pool[i] : reused];
      });
      L('wide-object', captures, '256-key flat object passed as an argument and returned.', (n) => {
        const reused = wideObject(256, 1);
        const pool = captures === 'fresh' ? Array.from({ length: n }, (_, i) => wideObject(256, 1000 + i)) : [];
        return (i) => [W.echo, EMPTY, captures === 'fresh' ? pool[i] : reused];
      });
    }
  }
  return out;
}

async function runLatency(rt, w, opts) {
  const ops = w.mode === 'sync' ? SYNC_OPS : ASYNC_OPS;
  const next = w.prepare((opts.warmup + opts.samples) * ops);
  const raw = [];
  let k = 0;
  for (let s = 0; s < opts.warmup + opts.samples; s++) {
    const start = performance.now();
    for (let i = 0; i < ops; i++) {
      const call = next(k++);
      if (w.mode === 'sync') __core.runSync(rt, ...call);
      else await __core.runAsync(rt, ...call);
    }
    const elapsed = performance.now() - start;
    if (s >= opts.warmup) raw.push(elapsed);
  }
  return {
    workload: { id: w.id, kind: 'latency', mode: w.mode, captures: w.captures, description: w.description },
    method: { warmupSamples: opts.warmup, samples: opts.samples, opsPerSample: ops, timer: 'steady_clock (performance.now)' },
    msPerOp: distribution(raw.map((ms) => ms / ops)),
    rawSampleMs: raw,
    metrics: {},
    notes: [w.mode === 'sync' ? `Each sample is ${ops} runSync calls.` : 'Each sample is one runAsync call with one request outstanding.'],
  };
}

function scenario(id, description, metrics, notes) {
  return { workload: { id, kind: 'scenario', description }, method: { warmupSamples: 0, samples: 1, opsPerSample: 1, timer: 'steady_clock (performance.now)' }, msPerOp: null, rawSampleMs: [], metrics, notes };
}

async function scenarios(rt, wanted) {
  const out = [];
  if (wanted('scenario/closure-churn-retention')) {
    gc();
    const start = performance.now();
    for (let i = 0; i < 20000; i++) await __core.runAsync(rt, W.capture, { value: { i, label: `item-${i}`, list: [i, i + 1] } });
    const elapsed = performance.now() - start;
    gc();
    out.push(scenario('scenario/closure-churn-retention', 'Family 1: 20,000 one-shot worklets with fresh captures.', { calls: 20000, totalMs: elapsed, ...prefix(__core.stats()) }, ['liveHandles is the core\'s own count of retained cross-runtime objects.']));
  }
  if (wanted('scenario/shared-write-storm')) {
    const cell = __core.makeSharedNumber(0);
    let stale = 0;
    const start = performance.now();
    for (let i = 1; i <= 100000; i++) {
      cell.set(i);
      if (i % 1000 === 0 && __core.runSync(rt, W.readCell, { cell }) !== i) stale++;
    }
    const elapsed = performance.now() - start;
    out.push(scenario('scenario/shared-write-storm', 'Family 2: 100,000 writes to a shared number, a worklet reading it every 1,000 writes.', { writes: 100000, totalMs: elapsed, nsPerWriteIncludingReads: (elapsed * 1e6) / 100000, staleReads: stale }, ['staleReads must be 0.']));
  }
  if (wanted('scenario/error-containment')) {
    let intact = 0;
    let healthy = 0;
    for (let i = 0; i < 1000; i++) {
      try {
        await __core.runAsync(rt, W.thrower, { msg: 'boom' });
      } catch (e) {
        if (e instanceof TypeError && e.message === 'boom') intact++;
      }
      if ((await __core.runAsync(rt, W.double, EMPTY, i)) === i * 2) healthy++;
    }
    out.push(scenario('scenario/error-containment', 'Family 5: 1,000 throwing worklets interleaved with normal ones.', { errorsIntact: intact, healthyAfterError: healthy }, ['Both should be 1000.']));
  }
  if (wanted('scenario/semantic-conformance')) {
    // Semantic conformance: implementation-agnostic checks over the bench::Core contract.
    const failures = [];
    const check = (name, cond, detail) => {
      if (!cond) failures.push(detail ? `${name}: ${detail}` : name);
    };

    // 1. Wide-object Object.keys / spread {...o} / Array.isArray
    const wide = wideObject(256, 7);
    const wideRes = __core.runSync(
      rt,
      '(function (c, o, arr) {' +
        'const keys = Object.keys(o);' +
        'const spread = { ...o, __extra: 999 };' +
        'const spreadKeys = Object.keys(spread);' +
        'return {' +
          'keyCount: keys.length,' +
          'spreadKeyCount: spreadKeys.length,' +
          'k0: o.key_0, k255: o.key_255,' +
          'spreadExtra: spread.__extra,' +
          'arrIsArray: Array.isArray(arr),' +
          'objIsArray: Array.isArray(o),' +
          'nestedIsArray: Array.isArray(arr[2]),' +
          'spreadObj: { ...o },' +
          'echoArr: [...arr, 4],' +
        '};' +
      '})',
      EMPTY,
      wide,
      [1, 2, [3]]
    );
    check('wide-keys-in-worklet', wideRes.keyCount === 256, `got ${wideRes.keyCount}`);
    check('wide-spread-in-worklet', wideRes.spreadKeyCount === 257 && wideRes.spreadExtra === 999);
    check('wide-values-in-worklet', wideRes.k0 === wide.key_0 && wideRes.k255 === wide.key_255);
    check('wide-returned-keys', Object.keys(wideRes.spreadObj).length === 256 && wideRes.spreadObj.key_128 === wide.key_128);
    check('array-isArray-in-worklet', wideRes.arrIsArray === true && wideRes.objIsArray === false && wideRes.nestedIsArray === true);
    check('array-isArray-returned', Array.isArray(wideRes.echoArr) && wideRes.echoArr.length === 4 && Array.isArray(wideRes.echoArr[2]));

    // 2. Clone isolation on set()/mutation + SharedNumber set()/get()
    const isoSrc = { nested: { n: 1 }, list: [10, 20] };
    const isoOut = __core.runSync(
      rt,
      '(function (c, o) { o.nested.n = 99; o.list.push(30); return o; })',
      EMPTY,
      isoSrc
    );
    check('clone-isolation-worklet-mutation', isoSrc.nested.n === 1 && isoSrc.list.length === 2);
    check('clone-isolation-return-values', isoOut.nested.n === 99 && isoOut.list.length === 3);
    isoOut.nested.n = 200;
    check('clone-isolation-host-mutation', isoSrc.nested.n === 1);

    const cell = __core.makeSharedNumber(1.5);
    check('shared-initial', __core.runSync(rt, W.readCell, { cell }) === 1.5);
    cell.set(-0);
    check('shared-neg-zero', Object.is(__core.runSync(rt, W.readCell, { cell }), -0));
    __core.runSync(rt, '(function (c, v) { c.cell.set(v); })', { cell }, NaN);
    check('shared-nan', Number.isNaN(cell.get()));
    await __core.runAsync(rt, '(function (c, v) { c.cell.set(v); })', { cell }, 42.25);
    check('shared-async-set', cell.get() === 42.25);

    // 3. === diamond identity & ArrayBuffer/TypedArray reuse isolation
    const sharedBuf = new ArrayBuffer(16);
    const v1 = new Uint8Array(sharedBuf, 0, 8);
    const v2 = new Uint8Array(sharedBuf, 4, 8);
    for (let i = 0; i < 8; i++) v1[i] = i + 1;
    const bufRes = __core.runSync(
      rt,
      '(function (c, a, b) {' +
        'const sameBuf = a.buffer === b.buffer;' +
        'const before = b[0];' +
        'a[4] = 0xAA;' +
        'const after = b[0];' +
        'return { sameBuf, before, after, aCopy: a };' +
      '})',
      EMPTY,
      v1,
      v2
    );
    check('diamond-arraybuffer-identity', bufRes.sameBuf === true);
    check('diamond-arraybuffer-aliasing', bufRes.before === 5 && bufRes.after === 0xAA);
    check('arraybuffer-worklet-isolation', v1[4] === 5 && v2[0] === 5);

    v1[4] = 0x55;
    const reuseRes = __core.runSync(rt, '(function (c, a) { return a[4]; })', EMPTY, v1);
    check('arraybuffer-reuse-updated', reuseRes === 0x55);
    check('arraybuffer-prev-return-isolated', bufRes.aCopy[4] === 0xAA);

    const dv = new DataView(sharedBuf, 4, 8);
    const dvByte = __core.runSync(
      rt,
      '(function (c, d) { return d instanceof DataView && d.byteOffset === 4 && d.byteLength === 8 ? d.getUint8(0) : -1; })',
      EMPTY,
      dv
    );
    check('dataview-roundtrip', dvByte === 0x55, `got ${dvByte}`);

    if (typeof __core.makeWorklet === 'function') {
      const leaf = __core.makeWorklet('(function (c, x) { return x + c.k; })', { k: 7 });
      const wDiamond = __core.runSync(
        rt,
        '(function (c) { return { same: c.a === c.b, sum: c.a(3) + c.b(4) }; })',
        { a: leaf, b: leaf }
      );
      check('diamond-worklet-identity', wDiamond.same === true && wDiamond.sum === 21);
    }

    // 4. Circular references: must preserve cycle cleanly OR reject with Error without crashing/poisoning runtime
    const cyc = { tag: 'cycle' };
    cyc.self = cyc;
    let cycHandled = false;
    try {
      const cycOut = __core.runSync(rt, W.echo, EMPTY, cyc);
      cycHandled = !!(cycOut && cycOut.tag === 'cycle' && cycOut.self === cycOut);
    } catch (e) {
      cycHandled = e instanceof Error;
    }
    check('circular-ref-sync', cycHandled);
    check('healthy-after-circular-sync', __core.runSync(rt, W.double, EMPTY, 21) === 42);

    // 5. Error containment (sync + async + non-cloneable return)
    let syncErrOk = false;
    try {
      __core.runSync(rt, W.thrower, { msg: 'sync-boom' });
    } catch (e) {
      syncErrOk = e instanceof TypeError && e.message === 'sync-boom';
    }
    check('error-sync-typeerror', syncErrOk);
    let asyncErrOk = false;
    try {
      await __core.runAsync(rt, W.thrower, { msg: 'async-boom' });
    } catch (e) {
      asyncErrOk = e instanceof TypeError && e.message === 'async-boom';
    }
    check('error-async-typeerror', asyncErrOk);
    let nonCloneOk = false;
    try {
      __core.runSync(rt, '(function () { return function () {}; })', EMPTY);
    } catch (e) {
      nonCloneOk = e instanceof Error;
    }
    check('error-non-cloneable-return', nonCloneOk);
    check('healthy-after-errors', (await __core.runAsync(rt, W.double, EMPTY, 11)) === 22);

    // 6. Cross-runtime calls, isolation, FIFO ordering, and teardown
    const rt2 = __core.createRuntime('conformance-2');
    __core.runSync(rt, '(function () { globalThis.__rtMarker = "rt1"; })', EMPTY);
    __core.runSync(rt2, '(function () { globalThis.__rtMarker = "rt2"; })', EMPTY);
    check(
      'cross-runtime-global-isolation',
      __core.runSync(rt, '(function () { return globalThis.__rtMarker; })', EMPTY) === 'rt1' &&
        __core.runSync(rt2, '(function () { return globalThis.__rtMarker; })', EMPTY) === 'rt2'
    );
    const order = [];
    await Promise.all(Array.from({ length: 32 }, (_, i) => __core.runAsync(rt2, W.echo, EMPTY, i).then((v) => order.push(v))));
    check('cross-runtime-fifo', order.length === 32 && order.every((v, i) => v === i));
    __core.runSync(rt2, '(function (c) { c.cell.set(77); })', { cell });
    check('cross-runtime-shared-cell', __core.runSync(rt, W.readCell, { cell }) === 77);
    __core.destroyRuntime(rt2);
    let destroyedThrew = false;
    try {
      __core.runSync(rt2, W.double, EMPTY, 1);
    } catch (e) {
      destroyedThrew = e instanceof Error;
    }
    check('destroyed-runtime-throws', destroyedThrew);
    check('primary-healthy-after-destroy', __core.runSync(rt, W.double, EMPTY, 9) === 18);

    gc();
    const st = __core.stats();
    check('live-handles-zero', st.liveHandles === 0, `liveHandles=${st.liveHandles}`);

    out.push(
      scenario(
        'scenario/semantic-conformance',
        'Desktop semantic conformance: wide-object keys/spread, Array.isArray, clone isolation, diamond identity, ArrayBuffer reuse, circular refs, error containment, cross-runtime calls.',
        { errors: failures.length, ...prefix(st) },
        failures.length ? failures : ['All semantic conformance checks passed (0 errors).']
      )
    );
    if (failures.length) throw new Error(`semantic-conformance failed (${failures.length}): ${failures.join('; ')}`);
  }
  if (wanted('scenario/deep-wide-key-stress')) {
    // 5,000+ unique-key deeply nested object stress: forces hash-table rehash & cache eviction
    // mid-decode under ASan+UBSan, interleaved with ArrayBuffer reuse and runtime teardown.
    const failures = [];
    const check = (name, cond, detail) => {
      if (!cond) failures.push(detail ? `${name}: ${detail}` : name);
    };
    const LEVELS = 26;
    const KEYS_PER_LEVEL = 200; // 26 * 200 = 5,200 unique payload keys per round
    const ROUNDS = 3;
    const reuseBuf = new ArrayBuffer(1024);
    const reuseView = new Uint8Array(reuseBuf);

    const buildDeepWide = (round) => {
      let leaf = null;
      for (let d = LEVELS - 1; d >= 0; d--) {
        const node = {};
        for (let k = 0; k < KEYS_PER_LEVEL; k++) {
          node[`r${round}_d${d}_k${k}`] = round * 100000 + d * 1000 + k;
        }
        node.__depth = d;
        node.__buf = reuseView;
        node.__next = leaf;
        leaf = node;
      }
      return leaf;
    };

    const inspectDeepWide =
      '(function (c, root, expectedByte) {' +
        'let cur = root;' +
        'let totalKeys = 0;' +
        'let depthCount = 0;' +
        'let bufOk = true;' +
        'let lastSpreadKeys = 0;' +
        'while (cur) {' +
          'const ks = Object.keys(cur);' +
          'totalKeys += ks.length - 3;' + // exclude __depth, __buf, __next
          'if (cur.__depth !== depthCount) bufOk = false;' +
          'if (!(cur.__buf instanceof Uint8Array) || cur.__buf[0] !== expectedByte || cur.__buf[1023] !== ((expectedByte + 1023) & 0xff)) bufOk = false;' +
          'if (!cur.__next) {' +
            'const spread = { ...cur };' +
            'lastSpreadKeys = Object.keys(spread).length;' +
            'cur.__buf[0] = (expectedByte ^ 0xff) & 0xff;' + // mutate worklet copy to test isolation
          '}' +
          'depthCount++;' +
          'cur = cur.__next;' +
        '}' +
        'return { totalKeys, depthCount, bufOk, lastSpreadKeys };' +
      '})';

    const start = performance.now();
    for (let round = 0; round < ROUNDS; round++) {
      const seedByte = (round * 53 + 17) & 0xff;
      for (let i = 0; i < reuseView.length; i++) reuseView[i] = (seedByte + i) & 0xff;
      const payload = buildDeepWide(round);

      // Run on primary runtime
      const r1 = __core.runSync(rt, inspectDeepWide, EMPTY, payload, seedByte);
      check(`round-${round}-primary`, r1.totalKeys === LEVELS * KEYS_PER_LEVEL && r1.depthCount === LEVELS && r1.bufOk && r1.lastSpreadKeys === KEYS_PER_LEVEL + 3, JSON.stringify(r1));
      check(`round-${round}-primary-buf-isolated`, reuseView[0] === seedByte);

      // Interleave ephemeral runtime creation, async decode, and teardown
      const tmpRt = __core.createRuntime(`stress-tmp-${round}`);
      const nextByte = (seedByte + 7) & 0xff;
      for (let i = 0; i < reuseView.length; i++) reuseView[i] = (nextByte + i) & 0xff;
      const r2 = await __core.runAsync(tmpRt, inspectDeepWide, EMPTY, payload, nextByte);
      check(`round-${round}-ephemeral`, r2.totalKeys === LEVELS * KEYS_PER_LEVEL && r2.depthCount === LEVELS && r2.bufOk && r2.lastSpreadKeys === KEYS_PER_LEVEL + 3, JSON.stringify(r2));
      check(`round-${round}-ephemeral-buf-isolated`, reuseView[0] === nextByte);
      __core.destroyRuntime(tmpRt);
    }
    const elapsed = performance.now() - start;
    gc();
    const st = __core.stats();
    check('stress-live-handles-zero', st.liveHandles === 0, `liveHandles=${st.liveHandles}`);

    out.push(
      scenario(
        'scenario/deep-wide-key-stress',
        '5,200 unique-key deeply nested object stress (26 levels x 200 unique keys x 3 rounds) interleaved with ArrayBuffer reuse and runtime teardown.',
        { rounds: ROUNDS, uniqueKeysPerRound: LEVELS * KEYS_PER_LEVEL, totalMs: elapsed, errors: failures.length, ...prefix(st) },
        failures.length ? failures : ['All deep-wide-key stress checks passed (0 errors).']
      )
    );
    if (failures.length) throw new Error(`deep-wide-key-stress failed (${failures.length}): ${failures.join('; ')}`);
  }
  return out;
}

function prefix(stats) {
  const out = {};
  for (const k of Object.keys(stats)) out[`backend.${k}`] = stats[k];
  return out;
}

async function main() {
  const opts = Object.assign({ samples: 200, warmup: 50, only: null }, JSON.parse(__args));
  const wanted = (id) => !opts.only || opts.only.some((s) => id.includes(s));
  const rt = __core.createRuntime('bench');
  for (const w of matrix()) {
    if (!wanted(w.id)) continue;
    __emit(JSON.stringify(await runLatency(rt, w, opts)));
  }
  for (const r of await scenarios(rt, wanted)) __emit(JSON.stringify(r));
  __core.destroyRuntime(rt);
}

main().then(
  () => __done(0),
  (e) => {
    __log(`driver failed: ${e && e.stack ? e.stack : e}`);
    __done(1);
  }
);
