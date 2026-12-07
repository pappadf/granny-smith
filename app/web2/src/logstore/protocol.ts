// Messages between the page and the log store's worker (worker.ts).
//
// The page batches the core's log messages ({u32 len} + message, padded to
// 4) and transfers each batch (its first `len` bytes are messages); the
// worker acknowledges each once stored, which is how the page bounds what
// it has sent and not yet seen stored (state/logStore's flow control).
// Queries name a store method and its arguments and are answered by id; a
// long one (an export) reports its progress under the same id.  The worker
// reports the store's meta after changes, at most every META_INTERVAL_MS.

import type { StoreMeta, StoreSettings } from './types';

export const META_INTERVAL_MS = 200;

// The store methods a page may call (LogStore's async and sync queries)
export type QueryMethod =
  | 'rows'
  | 'rowsBySeq'
  | 'window'
  | 'binned'
  | 'spansIn'
  | 'sequence'
  | 'columns'
  | 'describe'
  | 'exportBlob';

export type ToWorker =
  | { type: 'batch'; buf: ArrayBuffer; len: number }
  | { type: 'query'; id: number; method: QueryMethod; args: unknown[] }
  | { type: 'settings'; settings: Partial<StoreSettings> }
  | { type: 'countOnly'; keys: string[]; on: boolean }
  | { type: 'clear' };

export type FromWorker =
  | { type: 'meta'; meta: StoreMeta }
  | { type: 'ack'; bytes: number }
  | { type: 'progress'; id: number; done: number; total: number }
  | { type: 'result'; id: number; ok: true; value: unknown }
  | { type: 'result'; id: number; ok: false; error: string };
