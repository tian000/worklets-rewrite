import { MessageChannel, receiveMessageOnPort, Worker, type MessagePort } from 'node:worker_threads';
import type { Backend, BackendStats, Runtime, SharedCell, Worklet } from '../../contract/backend.ts';
import { bitsToNumber, DisposedError, numberToBits, reviveError } from '../common.ts';
import type { CallRequest, CellRef, Request, Response } from './protocol.ts';

/**
 * Worker baseline: each runtime is a Node worker thread with its own V8
 * isolate, so every call really crosses threads and heaps. It deliberately
 * follows the *current* design's shape so candidates have something
 * realistic to beat:
 *
 * - code is sent by source once per runtime and cached by id;
 * - captures are cached per runtime by object identity (WeakMap) and only
 *   released when the host GC finalizes the captures object;
 * - shared numbers live in SharedArrayBuffers accessed with Atomics.
 *
 * It is a host stand-in, not a measurement of Hermes or any shipped library.
 */

const SYNC_TIMEOUT_MS = 10_000;

class HostCell implements SharedCell<number> {
  readonly buffer = new SharedArrayBuffer(8);
  #bits = new BigInt64Array(this.buffer);
  constructor(initial: number) {
    this.set(initial);
  }
  get(): number {
    return bitsToNumber(Atomics.load(this.#bits, 0));
  }
  set(value: number): void {
    Atomics.store(this.#bits, 0, numberToBits(value));
  }
}

interface WorkerRuntime extends Runtime {
  worker: Worker;
  syncPort: MessagePort;
  flag: Int32Array;
  codeSent: Set<string>;
  capIds: WeakMap<object, number>;
  pending: Map<number, { resolve(v: unknown): void; reject(e: unknown): void }>;
  closed: boolean;
}

export class WorkerBackend implements Backend {
  readonly name: string = 'worker-baseline';
  readonly version: string = '1';
  #disposed = false;
  #runtimes = new Set<WorkerRuntime>();
  #nextReq = 1;
  #nextCap = 1;
  #liveCaptures = 0;
  #releasesSent = 0;
  #finalizer = new FinalizationRegistry<{ rt: WorkerRuntime; capId: number }>(({ rt, capId }) => {
    this.#liveCaptures--;
    if (!rt.closed) {
      this.#releasesSent++;
      rt.worker.postMessage({ kind: 'release', capIds: [capId] } satisfies Request);
    }
  });

  async createRuntime(name: string): Promise<Runtime> {
    this.#check();
    const { port1, port2 } = new MessageChannel();
    const flag = new SharedArrayBuffer(4);
    const worker = new Worker(new URL('./worker.ts', import.meta.url), {
      workerData: { syncPort: port2, flag },
      transferList: [port2],
      name,
    });
    const rt: WorkerRuntime = {
      name,
      worker,
      syncPort: port1,
      flag: new Int32Array(flag),
      codeSent: new Set(),
      capIds: new WeakMap(),
      pending: new Map(),
      closed: false,
    };
    worker.on('message', (res: Response) => {
      const p = rt.pending.get(res.reqId);
      if (!p) return;
      rt.pending.delete(res.reqId);
      if (res.ok) p.resolve(res.value);
      else p.reject(reviveError(res.error));
    });
    worker.on('error', (err) => {
      for (const p of rt.pending.values()) p.reject(err);
      rt.pending.clear();
    });
    await new Promise<void>((resolve, reject) => {
      worker.once('online', resolve);
      worker.once('error', reject);
    });
    this.#runtimes.add(rt);
    return rt;
  }

  #check(rt?: Runtime): void {
    if (this.#disposed || (rt as WorkerRuntime | undefined)?.closed) throw new DisposedError();
  }

  async destroyRuntime(runtime: Runtime): Promise<void> {
    const rt = runtime as WorkerRuntime;
    if (rt.closed) return;
    rt.closed = true;
    this.#runtimes.delete(rt);
    for (const p of rt.pending.values()) p.reject(new DisposedError());
    rt.pending.clear();
    rt.syncPort.close();
    await rt.worker.terminate();
  }

  #request(rt: WorkerRuntime, work: Worklet<object, unknown[], unknown>, args: unknown[], sync: boolean): CallRequest {
    const req: CallRequest = {
      kind: 'call',
      reqId: this.#nextReq++,
      sync,
      codeId: work.id,
      capId: 0,
      args,
    };
    if (!rt.codeSent.has(work.id)) {
      req.source = work.body.toString();
      rt.codeSent.add(work.id);
    }
    let capId = rt.capIds.get(work.captures);
    if (capId === undefined) {
      capId = this.#nextCap++;
      rt.capIds.set(work.captures, capId);
      this.#liveCaptures++;
      this.#finalizer.register(work.captures, { rt, capId });
      const encoded: Record<string, unknown> = {};
      for (const [k, v] of Object.entries(work.captures)) {
        encoded[k] = v instanceof HostCell ? ({ __cell: v.buffer } satisfies CellRef) : v;
      }
      req.captures = encoded;
    }
    req.capId = capId;
    return req;
  }

  runSync<C extends object, A extends unknown[], R>(runtime: Runtime, work: Worklet<C, A, R>, ...args: A): R {
    this.#check(runtime);
    const rt = runtime as WorkerRuntime;
    const req = this.#request(rt, work as unknown as Worklet<object, unknown[], unknown>, args, true);
    Atomics.store(rt.flag, 0, 0);
    rt.worker.postMessage(req);
    const waited = Atomics.wait(rt.flag, 0, 0, SYNC_TIMEOUT_MS);
    if (waited === 'timed-out') {
      throw new Error(`runSync on "${rt.name}" timed out after ${SYNC_TIMEOUT_MS} ms (deadlock or runaway worklet)`);
    }
    const received = receiveMessageOnPort(rt.syncPort);
    if (!received) {
      throw new Error('runSync woke without a response');
    }
    const res = received.message as Response;
    if (!res.ok) throw reviveError(res.error);
    return res.value as R;
  }

  runAsync<C extends object, A extends unknown[], R>(runtime: Runtime, work: Worklet<C, A, R>, ...args: A): Promise<R> {
    try {
      this.#check(runtime);
    } catch (e) {
      return Promise.reject(e);
    }
    const rt = runtime as WorkerRuntime;
    const req = this.#request(rt, work as unknown as Worklet<object, unknown[], unknown>, args, false);
    return new Promise<R>((resolve, reject) => {
      rt.pending.set(req.reqId, { resolve: resolve as (v: unknown) => void, reject });
      rt.worker.postMessage(req);
    });
  }

  makeSharedNumber(initial: number): SharedCell<number> {
    return new HostCell(initial);
  }

  stats(): BackendStats {
    return { liveHandles: this.#liveCaptures, releasesSent: this.#releasesSent, runtimes: this.#runtimes.size };
  }

  async dispose(): Promise<void> {
    this.#disposed = true;
    await Promise.all([...this.#runtimes].map((rt) => this.destroyRuntime(rt)));
  }
}

export function createBackend(): Backend {
  return new WorkerBackend();
}
