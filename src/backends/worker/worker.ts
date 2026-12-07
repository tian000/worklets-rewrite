import { parentPort, workerData, type MessagePort } from 'node:worker_threads';
import { bitsToNumber, compileBody, numberToBits, serializeError } from '../common.ts';
import type { CallRequest, CellRef, Request, Response } from './protocol.ts';

const { syncPort, flag } = workerData as { syncPort: MessagePort; flag: SharedArrayBuffer };
const flagView = new Int32Array(flag);
const code = new Map<string, (...args: unknown[]) => unknown>();
const captures = new Map<number, Record<string, unknown>>();

class WorkerCell {
  #bits: BigInt64Array;
  constructor(buffer: SharedArrayBuffer) {
    this.#bits = new BigInt64Array(buffer);
  }
  get(): number {
    return bitsToNumber(Atomics.load(this.#bits, 0));
  }
  set(value: number): void {
    Atomics.store(this.#bits, 0, numberToBits(value));
  }
}

function revive(raw: Record<string, unknown>): Record<string, unknown> {
  for (const [k, v] of Object.entries(raw)) {
    if (v && typeof v === 'object' && (v as CellRef).__cell instanceof SharedArrayBuffer) {
      raw[k] = new WorkerCell((v as CellRef).__cell);
    }
  }
  return raw;
}

function call(req: CallRequest): Response {
  try {
    if (req.source !== undefined) {
      code.set(req.codeId, compileBody(req.source));
    }
    if (req.captures !== undefined) {
      captures.set(req.capId, revive(req.captures));
    }
    const fn = code.get(req.codeId);
    const caps = captures.get(req.capId);
    if (!fn || !caps) {
      throw new Error(`Missing ${fn ? 'captures' : 'code'} for request ${req.reqId}`);
    }
    return { reqId: req.reqId, ok: true, value: fn(caps, ...req.args) };
  } catch (e) {
    return { reqId: req.reqId, ok: false, error: serializeError(e) };
  }
}

function send(res: Response, sync: boolean): void {
  const port = sync ? syncPort : parentPort!;
  try {
    port.postMessage(res);
  } catch (e) {
    // Result was not cloneable.
    port.postMessage({ reqId: res.reqId, ok: false, error: serializeError(e) } satisfies Response);
  }
  if (sync) {
    Atomics.store(flagView, 0, 1);
    Atomics.notify(flagView, 0);
  }
}

parentPort!.on('message', (msg: Request) => {
  if (msg.kind === 'release') {
    for (const id of msg.capIds) {
      captures.delete(id);
    }
    return;
  }
  send(call(msg), msg.sync);
});
