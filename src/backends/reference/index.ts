import type { Backend, BackendStats, Runtime, SharedCell, Worklet } from '../../contract/backend.ts';
import { compileBody, DisposedError, reviveError, serializeError } from '../common.ts';

/**
 * Reference backend: single thread, no caching, structured clone for every
 * crossing. It is the correctness oracle for conformance tests and the
 * floor for "how cheap can a copy be on this engine". It is not a model of
 * any real implementation's performance.
 */

class RefCell implements SharedCell<number> {
  #value: number;
  constructor(initial: number) {
    this.#value = initial;
  }
  get(): number {
    return this.#value;
  }
  set(value: number): void {
    this.#value = value;
  }
}

interface RefRuntime extends Runtime {
  destroyed: boolean;
  /** FIFO of queued async jobs. runSync drains it first, so sync calls observe earlier async calls. */
  queue: Array<() => void>;
  scheduled: boolean;
}

function drain(rt: RefRuntime): void {
  rt.scheduled = false;
  while (rt.queue.length > 0) {
    rt.queue.shift()!();
  }
}

function cloneCaptures(captures: object): Record<string, unknown> {
  // SharedCells may only appear as top-level capture properties (contract).
  const cells: Record<string, RefCell> = {};
  const plain: Record<string, unknown> = {};
  for (const [k, v] of Object.entries(captures)) {
    if (v instanceof RefCell) {
      cells[k] = v;
    } else {
      plain[k] = v;
    }
  }
  return { ...structuredClone(plain), ...cells };
}

export class ReferenceBackend implements Backend {
  readonly name: string = 'reference';
  readonly version: string = '1';
  #disposed = false;
  #code = new Map<string, (...args: unknown[]) => unknown>();

  async createRuntime(name: string): Promise<Runtime> {
    this.#check();
    const rt: RefRuntime = { name, queue: [], scheduled: false, destroyed: false };
    return rt;
  }

  #check(rt?: Runtime): void {
    if (this.#disposed || (rt as RefRuntime | undefined)?.destroyed) {
      throw new DisposedError();
    }
  }

  async destroyRuntime(rt: Runtime): Promise<void> {
    const runtime = rt as RefRuntime;
    runtime.destroyed = true;
    drain(runtime);
  }

  #fn(work: Worklet<object, unknown[], unknown>): (...args: unknown[]) => unknown {
    const source = work.body.toString();
    const key = `${work.id}\u0000${source}`;
    let fn = this.#code.get(key);
    if (!fn) {
      fn = compileBody(source);
      this.#code.set(key, fn);
    }
    return fn;
  }

  #invoke(work: Worklet<object, unknown[], unknown>, args: unknown[]): unknown {
    const fn = this.#fn(work);
    const captures = cloneCaptures(work.captures);
    const clonedArgs = structuredClone(args);
    let result: unknown;
    try {
      result = fn(captures, ...clonedArgs);
    } catch (e) {
      throw reviveError(serializeError(e));
    }
    return structuredClone(result);
  }

  runSync<C extends object, A extends unknown[], R>(rt: Runtime, work: Worklet<C, A, R>, ...args: A): R {
    this.#check(rt);
    drain(rt as RefRuntime);
    return this.#invoke(work as unknown as Worklet<object, unknown[], unknown>, args) as R;
  }

  runAsync<C extends object, A extends unknown[], R>(rt: Runtime, work: Worklet<C, A, R>, ...args: A): Promise<R> {
    try {
      this.#check(rt);
    } catch (e) {
      return Promise.reject(e);
    }
    const runtime = rt as RefRuntime;
    return new Promise<R>((resolve, reject) => {
      runtime.queue.push(() => {
        try {
          this.#check(runtime);
          resolve(this.#invoke(work as unknown as Worklet<object, unknown[], unknown>, args) as R);
        } catch (e) {
          reject(e);
        }
      });
      if (!runtime.scheduled) {
        runtime.scheduled = true;
        setImmediate(() => drain(runtime));
      }
    });
  }

  makeSharedNumber(initial: number): SharedCell<number> {
    return new RefCell(initial);
  }

  stats(): BackendStats {
    return { liveHandles: 0, codeEntries: this.#code.size };
  }

  async dispose(): Promise<void> {
    this.#disposed = true;
    this.#code.clear();
  }
}

export function createBackend(): Backend {
  return new ReferenceBackend();
}
