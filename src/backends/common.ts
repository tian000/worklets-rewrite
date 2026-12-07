import type { SerializedError } from '../contract/backend.ts';

export function serializeError(e: unknown): SerializedError {
  if (e instanceof Error) {
    return { name: e.name, message: e.message, stack: e.stack };
  }
  return { name: 'Error', message: String(e) };
}

const BUILTIN_ERRORS: Record<string, ErrorConstructor> = {
  Error,
  TypeError,
  RangeError,
  SyntaxError,
  ReferenceError,
  EvalError,
  URIError,
};

/** Recreate an error in the caller's runtime, keeping name, message and the remote stack. */
export function reviveError(s: SerializedError): Error {
  const Ctor = BUILTIN_ERRORS[s.name] ?? Error;
  const e = new Ctor(s.message);
  if (e.name !== s.name) {
    e.name = s.name;
  }
  if (s.stack) {
    e.stack = s.stack;
  }
  return e;
}

/**
 * Turn a body's source text into a callable. Both bundled backends move code
 * by source so a body that closes over outer variables fails the same way
 * everywhere (ReferenceError), instead of silently working in-process.
 */
export function compileBody(source: string): (...args: unknown[]) => unknown {
  // eslint-disable-next-line no-new-func
  return new Function(`"use strict"; return (${source});`)() as (...args: unknown[]) => unknown;
}

/** float64 <-> int64 bit conversion for storing numbers in Atomics-capable arrays. */
const scratch = new ArrayBuffer(8);
const scratchF64 = new Float64Array(scratch);
const scratchI64 = new BigInt64Array(scratch);

export function numberToBits(n: number): bigint {
  scratchF64[0] = n;
  return scratchI64[0];
}

export function bitsToNumber(b: bigint): number {
  scratchI64[0] = b;
  return scratchF64[0];
}

export class DisposedError extends Error {
  constructor() {
    super('Backend has been disposed');
    this.name = 'DisposedError';
  }
}
