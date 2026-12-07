/**
 * Behaviour every backend must have before its benchmark numbers count.
 * Select the backend with BACKEND=<reference|worker|candidate-name|path>.
 */
import assert from 'node:assert/strict';
import { after, before, describe, test } from 'node:test';
import { worklet, type Backend, type Runtime } from '../src/contract/backend.ts';
import { loadBackend } from '../src/backends/load.ts';
import { mixedPayload, UNICODE_SAMPLE, wideObject, deepChain } from '../src/workloads/payloads.ts';

const SPEC = process.env.BACKEND ?? 'reference';

const echoArg = worklet('t-echo-arg', (_c: object, v: unknown) => v, {});
const echoCap = (value: unknown) => worklet('t-echo-cap', (c: { value: unknown }) => c.value, { value });

describe(`conformance: ${SPEC}`, () => {
  let b: Backend;
  let rt: Runtime;

  before(async () => {
    b = await loadBackend(SPEC);
    rt = await b.createRuntime('conformance');
  });
  after(async () => {
    await b.dispose();
  });

  describe('values', () => {
    for (const mode of ['sync', 'async'] as const) {
      const run = (w: typeof echoArg, ...a: unknown[]) =>
        mode === 'sync' ? b.runSync(rt, w, ...(a as [unknown])) : b.runAsync(rt, w, ...(a as [unknown]));

      test(`${mode}: Unicode text including NUL and astral characters`, async () => {
        assert.equal(await run(echoArg, UNICODE_SAMPLE), UNICODE_SAMPLE);
      });

      test(`${mode}: special numbers keep -0, NaN and infinities`, async () => {
        const out = (await run(echoArg, [-0, NaN, Infinity, -Infinity, 1e-308])) as number[];
        assert.ok(Object.is(out[0], -0));
        assert.ok(Number.isNaN(out[1]));
        assert.deepEqual(out.slice(2), [Infinity, -Infinity, 1e-308]);
      });

      test(`${mode}: undefined and null properties are preserved`, async () => {
        const out = (await run(echoArg, { a: undefined, b: null })) as Record<string, unknown>;
        assert.ok('a' in out);
        assert.equal(out.a, undefined);
        assert.equal(out.b, null);
      });

      test(`${mode}: mixed payload round-trips with typed arrays, offsets and DataView`, async () => {
        const src = mixedPayload(7);
        const out = (await run(echoArg, src)) as typeof src;
        assert.deepEqual(out.rows, src.rows);
        assert.equal(out.title, src.title);
        assert.ok(out.bytes instanceof Uint8Array);
        assert.equal(out.bytes.byteOffset, src.bytes.byteOffset);
        assert.deepEqual([...out.bytes], [...src.bytes]);
        assert.ok(out.halfWords instanceof Uint16Array);
        assert.deepEqual([...out.halfWords], [...src.halfWords]);
        assert.ok(out.view instanceof DataView);
        assert.equal(out.view.byteLength, src.view.byteLength);
        assert.equal(out.view.getUint8(3), src.view.getUint8(3));
        assert.ok(out.emptyBuffer instanceof ArrayBuffer);
        assert.equal(out.emptyBuffer.byteLength, 0);
      });

      test(`${mode}: wide and deep objects`, async () => {
        assert.deepEqual(await run(echoArg, wideObject(512)), wideObject(512));
        const deep = deepChain(500);
        assert.deepEqual(await run(echoArg, deep), deep);
      });

      test(`${mode}: captured values are delivered`, async () => {
        const src = mixedPayload(3);
        const w = echoCap(src);
        const out = (await (mode === 'sync' ? b.runSync(rt, w) : b.runAsync(rt, w))) as typeof src;
        assert.deepEqual(out.rows, src.rows);
      });
    }
  });

  describe('isolation', () => {
    test('mutating the result does not affect the source', () => {
      const src = { list: [1, 2, 3] };
      const out = b.runSync(rt, echoArg, src) as typeof src;
      out.list.push(4);
      assert.deepEqual(src.list, [1, 2, 3]);
    });

    test('a worklet cannot mutate the caller’s argument', () => {
      const src = { n: 1 };
      const mutate = worklet('t-mutate', (_c: object, o: { n: number }) => {
        o.n = 99;
        return o.n;
      }, {});
      assert.equal(b.runSync(rt, mutate, src), 99);
      assert.equal(src.n, 1);
    });

    test('bodies cannot reach variables outside the worklet', () => {
      const outside = 42;
      const leaky = worklet('t-leaky', () => outside, {});
      assert.throws(() => b.runSync(rt, leaky), ReferenceError);
    });
  });

  describe('errors', () => {
    const thrower = worklet('t-throw', (c: { kind: string }) => {
      if (c.kind === 'type') throw new TypeError('bad type');
      if (c.kind === 'range') throw new RangeError('bad range');
      throw new Error('plain');
    }, { kind: 'type' });

    test('sync errors keep name and message', () => {
      assert.throws(() => b.runSync(rt, thrower), { name: 'TypeError', message: 'bad type' });
      assert.throws(() => b.runSync(rt, { ...thrower, captures: { kind: 'range' } }), {
        name: 'RangeError',
        message: 'bad range',
      });
    });

    test('async errors reject with name and message', async () => {
      await assert.rejects(b.runAsync(rt, thrower), { name: 'TypeError', message: 'bad type' });
    });

    test('runtime keeps working after an error', async () => {
      assert.throws(() => b.runSync(rt, thrower));
      assert.equal(b.runSync(rt, echoArg, 5), 5);
      assert.equal(await b.runAsync(rt, echoArg, 6), 6);
    });

    test('non-cloneable results fail as errors, not crashes', async () => {
      const fnResult = worklet('t-fn-result', () => () => 1, {});
      assert.throws(() => b.runSync(rt, fnResult));
      await assert.rejects(b.runAsync(rt, fnResult));
      assert.equal(b.runSync(rt, echoArg, 1), 1);
    });
  });

  describe('ordering', () => {
    test('async calls on one runtime complete in FIFO order', async () => {
      const order: number[] = [];
      const id = worklet('t-id', (_c: object, n: number) => n, {});
      await Promise.all(
        Array.from({ length: 200 }, (_, i) => b.runAsync(rt, id, i).then((n) => order.push(n)))
      );
      assert.deepEqual(order, Array.from({ length: 200 }, (_, i) => i));
    });

    test('a sync call after queued async calls sees their effects', async () => {
      const cell = b.makeSharedNumber(0);
      const bump = worklet('t-bump', (c: { cell: { get(): number; set(v: number): void } }) => {
        c.cell.set(c.cell.get() + 1);
      }, { cell });
      const pending = Array.from({ length: 50 }, () => b.runAsync(rt, bump));
      const read = worklet('t-read', (c: { cell: { get(): number } }) => c.cell.get(), { cell });
      assert.equal(b.runSync(rt, read), 50);
      await Promise.all(pending);
    });
  });

  describe('shared numbers', () => {
    test('host writes are visible to the next worklet call', () => {
      const cell = b.makeSharedNumber(1.5);
      const read = worklet('t-read2', (c: { cell: { get(): number } }) => c.cell.get(), { cell });
      assert.equal(b.runSync(rt, read), 1.5);
      cell.set(-0);
      assert.ok(Object.is(b.runSync(rt, read), -0));
      cell.set(NaN);
      assert.ok(Number.isNaN(b.runSync(rt, read)));
    });

    test('worklet writes are visible to the host', async () => {
      const cell = b.makeSharedNumber(0);
      const write = worklet('t-write', (c: { cell: { set(v: number): void } }, v: number) => c.cell.set(v), { cell });
      b.runSync(rt, write, 123.25);
      assert.equal(cell.get(), 123.25);
      await b.runAsync(rt, write, 7);
      assert.equal(cell.get(), 7);
    });
  });

  describe('lifecycle', () => {
    test('a second runtime is independent', async () => {
      const other = await b.createRuntime('conformance-2');
      assert.equal(await b.runAsync(other, echoArg, 'x'), 'x');
    });

    test('calls on a destroyed runtime fail; other runtimes keep working', async () => {
      const doomed = await b.createRuntime('to-destroy');
      assert.equal(b.runSync(doomed, echoArg, 1), 1);
      await b.destroyRuntime(doomed);
      assert.throws(() => b.runSync(doomed, echoArg, 1));
      await assert.rejects(b.runAsync(doomed, echoArg, 1));
      assert.equal(b.runSync(rt, echoArg, 2), 2);
    });

    test('calls after dispose fail', async () => {
      const own = await loadBackend(SPEC);
      const ownRt = await own.createRuntime('to-dispose');
      await own.dispose();
      assert.throws(() => own.runSync(ownRt, echoArg, 1));
      await assert.rejects(own.runAsync(ownRt, echoArg, 1));
    });

    test('stats() reports a numeric liveHandles', () => {
      assert.equal(typeof b.stats().liveHandles, 'number');
    });
  });
});
