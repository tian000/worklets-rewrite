/**
 * The contract every rewrite candidate implements.
 *
 * It models the observable behaviour of a cross-runtime worklet system
 * (run code on another runtime/thread, pass data both ways, share mutable
 * cells) without assuming any particular implementation. Benchmarks and
 * conformance tests only talk to this interface.
 *
 * Worklets here are explicit: a self-contained `body` function plus a
 * `captures` object. The body must not reference anything from its
 * enclosing scope; everything it needs arrives through `captures` or
 * arguments. A backend may move the body by source text (`body.toString()`),
 * by a build-time id, or by calling it in place.
 */

export interface Worklet<C extends object, A extends unknown[], R> {
  /** Stable identifier for the code, e.g. a build-time hash. */
  readonly id: string;
  /** Self-contained function. Must not close over outer variables. */
  readonly body: (captures: C, ...args: A) => R;
  /** Data the body needs. A new object per call models a "fresh" closure. */
  readonly captures: C;
}

export function worklet<C extends object, A extends unknown[], R>(
  id: string,
  body: (captures: C, ...args: A) => R,
  captures: C
): Worklet<C, A, R> {
  return { id, body, captures };
}

/**
 * A mutable cell visible from every runtime. In the current Worklets this
 * is a shared value. Candidates decide representation (atomics, snapshots,
 * messages); the contract only requires that a value set on one side is
 * visible to the next operation that starts after the set returned.
 */
export interface SharedCell<T> {
  get(): T;
  set(value: T): void;
}

export interface Runtime {
  readonly name: string;
}

/** Lifetime scope for cross-runtime handles (design doc §5.1). */
export interface Scope {
  close(): void;
}

export interface BackendStats {
  /** Cross-runtime objects currently retained (handles, registry entries, cache entries). */
  liveHandles: number;
  /** Optional backend-specific counters, reported verbatim in results. */
  [key: string]: number;
}

export interface Backend {
  readonly name: string;
  readonly version: string;

  createRuntime(name: string): Promise<Runtime>;

  /** Tear down one runtime. Later calls on it must throw or reject. */
  destroyRuntime(runtime: Runtime): Promise<void>;

  /** Run on `runtime` and block the caller until it returns or throws. */
  runSync<C extends object, A extends unknown[], R>(
    runtime: Runtime,
    work: Worklet<C, A, R>,
    ...args: A
  ): R;

  /** Run on `runtime`; settle when it returns or throws. Calls on one runtime run in FIFO order. */
  runAsync<C extends object, A extends unknown[], R>(
    runtime: Runtime,
    work: Worklet<C, A, R>,
    ...args: A
  ): Promise<R>;

  /** Numeric cell. Can be placed in a worklet's captures and read/written inside it. */
  makeSharedNumber(initial: number): SharedCell<number>;

  /** Optional ownership scope; handles created while it is open are released on close. */
  openScope?(): Scope;

  stats(): BackendStats;

  /** Tear down runtimes. Calls after dispose must throw or reject. */
  dispose(): Promise<void>;
}

/** Error shape that must survive a round trip (name, message; stack optional). */
export interface SerializedError {
  name: string;
  message: string;
  stack?: string;
}
