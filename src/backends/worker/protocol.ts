import type { MessagePort } from 'node:worker_threads';
import type { SerializedError } from '../../contract/backend.ts';

/** Placeholder for a SharedCell inside captures: the cell's shared 8-byte buffer. */
export interface CellRef {
  __cell: SharedArrayBuffer;
}

export interface CallRequest {
  kind: 'call';
  reqId: number;
  sync: boolean;
  codeId: string;
  /** Sent only the first time this runtime sees `codeId`. */
  source?: string;
  capId: number;
  /** Sent only the first time this runtime sees `capId`. */
  captures?: Record<string, unknown>;
  args: unknown[];
}

export interface ReleaseRequest {
  kind: 'release';
  capIds: number[];
}

export type Request = CallRequest | ReleaseRequest;

export type Response =
  | { reqId: number; ok: true; value: unknown }
  | { reqId: number; ok: false; error: SerializedError };

export interface WorkerInit {
  syncPort: MessagePort;
  flag: SharedArrayBuffer;
}
