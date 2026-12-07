// The page's side of the log store: feeds the worker (logstore/worker.ts)
// the core's log messages as they come off the mailbox, and gives the views
// the store's meta (reactive) and its queries (async).
//
// Messages are batched ({u32 len} + message, padded to 4) and each batch is
// transferred, so the page copies a record once, from the ring into the
// batch.  Where there is no Worker (the unit tests) the store runs in the page.
//
// Flow control: the worker acknowledges each batch once it has stored it.
// While more than MAX_BACKLOG bytes are sent and not yet acknowledged,
// logRecordHold tells the mailbox to leave the core's log records in the
// event ring; the ring fills and the core waits (log.md, "Sinks") instead of
// the records piling up in this page or in the worker's message queue.

import { LogStore } from '@/logstore/store';
import type { FromWorker, QueryMethod, ToWorker } from '@/logstore/protocol';
import type { StoreMeta, StoreSettings } from '@/logstore/types';
import type {
  ColumnsQuery,
  Columns,
  RowQuery,
  SequenceQuery,
  SequenceRow,
  SpanQuery,
  SpanRow,
  StreamWindow,
  WindowQuery,
} from '@/logstore/store';
import type { Binned } from '@/logstore/rollup';
import type { ExportQuery, ExportResult } from '@/logstore/export';
import type { Row, SiteInfo, SourceInfo } from '@/logstore/types';

interface LogStoreState {
  meta: StoreMeta | null;
  // Queries sent to the store and not yet answered (a view whose own query
  // is among them is still waiting for its answer)
  querying: number;
  // The page is holding the core's records back until the store catches up
  held: boolean;
}

// What the views read reactively.  The meta is replaced whole on each
// report and only read, so it is kept raw rather than deeply proxied
let metaRaw = $state.raw<StoreMeta | null>(null);
let queryingCount = $state(0);
let heldNow = $state(false);
export const logStore: LogStoreState = {
  get meta() {
    return metaRaw;
  },
  set meta(m: StoreMeta | null) {
    metaRaw = m;
  },
  get querying() {
    return queryingCount;
  },
  set querying(n: number) {
    queryingCount = n;
  },
  get held() {
    return heldNow;
  },
  set held(h: boolean) {
    heldNow = h;
  },
};

// The longest a batch waits before it is sent
const FLUSH_MS = 16;
// A batch is sent at once past this many bytes
const FLUSH_BYTES = 1 << 20;
// Bytes of records sent to the worker and not yet stored past which the
// page stops taking records from the core, and below which it takes them
// again
const MAX_BACKLOG = 4 << 20;
const RESUME_BACKLOG = 2 << 20;

let worker: Worker | null = null;
let local: LogStore | null = null;
// The batch being filled: {u32 len} + message, padded to 4
let batch = new Uint8Array(FLUSH_BYTES + (64 << 10));
let batchView = new DataView(batch.buffer);
let batchLen = 0;
let flushTimer: ReturnType<typeof setTimeout> | null = null;
// Bytes sent to the worker and not yet acknowledged
let inFlight = 0;
// The mailbox's reader, waiting for the backlog to shrink
let resumers: Array<() => void> = [];
let nextId = 1;
// eslint-disable-next-line svelte/prefer-svelte-reactivity -- not reactive state
const waiting = new Map<
  number,
  {
    resolve: (v: unknown) => void;
    reject: (e: Error) => void;
    progress?: (done: number, total: number) => void;
  }
>();

// Starts the worker (or the in-page store) once
function ensure(): void {
  if (worker || local) return;
  if (typeof Worker === 'function' && typeof window !== 'undefined' && !import.meta.env?.VITEST) {
    try {
      worker = new Worker(new URL('../logstore/worker.ts', import.meta.url), {
        type: 'module',
        name: 'logstore',
      });
      worker.onmessage = (ev: MessageEvent<FromWorker>) => onWorker(ev.data);
      worker.onerror = (e) => {
        console.error('[logstore] worker error', e.message);
        // Nothing will be acknowledged: never hold the core for it
        acked(inFlight);
      };
      return;
    } catch (e) {
      console.warn('[logstore] worker failed to start; the store runs in the page', e);
      worker = null;
    }
  }
  local = new LogStore();
  local.onChange = () => publishLocal();
}

// The worker stored `bytes` of the batches sent: past the hold's low mark
// the mailbox takes records again
function acked(bytes: number): void {
  inFlight = Math.max(0, inFlight - bytes);
  if (inFlight > RESUME_BACKLOG || !resumers.length) return;
  const rs = resumers;
  resumers = [];
  logStore.held = false;
  for (const r of rs) r();
}

function onWorker(m: FromWorker): void {
  if (m.type === 'meta') {
    logStore.meta = m.meta;
    return;
  }
  if (m.type === 'ack') {
    acked(m.bytes);
    return;
  }
  const w = waiting.get(m.id);
  if (!w) return;
  if (m.type === 'progress') {
    w.progress?.(m.done, m.total);
    return;
  }
  waiting.delete(m.id);
  if (m.ok) w.resolve(m.value);
  else w.reject(new Error(m.error));
}

let localTimer: ReturnType<typeof setTimeout> | null = null;
// The in-page store's meta, coalesced like the worker's
function publishLocal(): void {
  if (localTimer !== null) return;
  localTimer = setTimeout(() => {
    localTimer = null;
    if (local) logStore.meta = local.meta();
  }, 0);
}

function send(m: ToWorker, transfer: Transferable[] = []): void {
  ensure();
  if (worker) worker.postMessage(m, transfer);
  else if (local) {
    switch (m.type) {
      case 'batch':
        local.ingestBatch(new Uint8Array(m.buf, 0, m.len));
        break;
      case 'settings':
        local.setSettings(m.settings);
        break;
      case 'countOnly':
        local.setCountOnly(m.keys, m.on);
        break;
      case 'clear':
        local.clear();
        break;
      case 'query':
        break;
    }
    publishLocal();
  }
}

// A fresh batch of at least `bytes`
function newBatch(bytes: number): void {
  batch = new Uint8Array(Math.max(bytes, FLUSH_BYTES + (64 << 10)));
  batchView = new DataView(batch.buffer);
  batchLen = 0;
}

// Sends the pending messages as one batch
export function flushLogRecords(): void {
  if (flushTimer !== null) {
    clearTimeout(flushTimer);
    flushTimer = null;
  }
  if (!batchLen) return;
  const buf = batch.buffer;
  const len = batchLen;
  newBatch(0);
  if (worker) inFlight += len;
  send({ type: 'batch', buf, len }, [buf]);
}

// Takes one log message from the core (the mailbox's record listener).  The
// message may be a view of the ring, valid only during the call: it is
// copied into the batch here
export function pushLogRecord(msg: Uint8Array): void {
  ensure();
  const need = 4 + ((msg.byteLength + 3) & ~3);
  if (batchLen + need > batch.byteLength) {
    flushLogRecords();
    if (need > batch.byteLength) newBatch(need);
  }
  batchView.setUint32(batchLen, msg.byteLength, true);
  batch.set(msg, batchLen + 4);
  batchLen += need; // the padding is zero: a batch starts zeroed
  if (batchLen >= FLUSH_BYTES) flushLogRecords();
  else if (flushTimer === null) flushTimer = setTimeout(flushLogRecords, FLUSH_MS);
}

// The mailbox asks before each log record whether to take it (log.md,
// "Sinks"): not while the worker has more than MAX_BACKLOG to store.  The
// records stay in the ring and the core waits for room; `wait` resolves when
// the worker has caught up
export const logRecordHold = {
  held(): boolean {
    if (!worker || inFlight + batchLen < MAX_BACKLOG) return false;
    // What is batched goes now, so the worker has it while the core waits
    flushLogRecords();
    if (inFlight <= RESUME_BACKLOG) return false;
    logStore.held = true;
    return true;
  },
  wait(): Promise<void> {
    if (inFlight <= RESUME_BACKLOG) {
      logStore.held = false;
      return Promise.resolve();
    }
    return new Promise<void>((r) => resumers.push(r));
  },
};

// Calls a store method in the worker (or the page); `progress` hears a long
// one's progress (an export)
async function call<T>(
  method: QueryMethod,
  args: unknown[],
  progress?: (done: number, total: number) => void,
): Promise<T> {
  flushLogRecords();
  ensure();
  logStore.querying++;
  try {
    if (local) {
      const fn = (local as unknown as Record<string, (...a: unknown[]) => unknown>)[method];
      if (progress) args = [...args, progress];
      return (await fn.apply(local, args)) as T;
    }
    const id = nextId++;
    return await new Promise<T>((resolve, reject) => {
      waiting.set(id, { resolve: resolve as (v: unknown) => void, reject, progress });
      worker!.postMessage({ type: 'query', id, method, args } satisfies ToWorker);
    });
  } finally {
    logStore.querying--;
  }
}

function query<T>(method: QueryMethod, ...args: unknown[]): Promise<T> {
  return call<T>(method, args);
}

// The queries
export const logQuery = {
  rows: (q: RowQuery) => query<Row[]>('rows', q),
  rowsBySeq: (stream: number, seqs: number[]) => query<(Row | null)[]>('rowsBySeq', stream, seqs),
  window: (q: WindowQuery) => query<StreamWindow[]>('window', q),
  binned: (streams: number[], t0: number, t1: number, width: number) =>
    query<Binned | null>('binned', streams, t0, t1, width),
  spansIn: (q: SpanQuery) => query<SpanRow[]>('spansIn', q),
  sequence: (q: SequenceQuery) => query<{ rows: SequenceRow[]; truncated: boolean }>('sequence', q),
  columns: (q: ColumnsQuery) => query<Columns>('columns', q),
  describe: (stream: number) =>
    query<{ site: SiteInfo; source: SourceInfo | undefined } | undefined>('describe', stream),
  // An export built in the store, a page of rows at a time, as a Blob
  exportBlob: (q: ExportQuery, progress?: (done: number, total: number) => void) =>
    call<ExportResult>('exportBlob', [q], progress),
};

// Changes the store's budgets or which end it keeps
export function setLogStoreSettings(settings: Partial<StoreSettings>): void {
  send({ type: 'settings', settings });
}

// Makes the streams with these keys (LogStore.streamKey), or every stream
// of the sites with these keys (LogStore.siteKey), count-only, or not
export function setLogCountOnly(keys: string[], on: boolean): void {
  send({ type: 'countOnly', keys, on });
}

// Empties the store of its records (the Logs panel's Clear); the sites and
// sources stay defined, so the records still to come are kept
export function clearLogStore(): void {
  flushLogRecords();
  send({ type: 'clear' });
}

// The site of a stream, from the meta
export function siteOfStream(meta: StoreMeta, stream: number): SiteInfo | undefined {
  const st = meta.streams[stream];
  return st ? meta.sites.find((s) => s.id === st.site) : undefined;
}

// The source of a stream, from the meta
export function sourceOfStream(meta: StoreMeta, stream: number): SourceInfo | undefined {
  const st = meta.streams[stream];
  return st ? meta.sources.find((s) => s.id === st.source) : undefined;
}

// Tests: drop the in-page store and the pending messages
export function resetLogStoreForTests(): void {
  newBatch(0);
  if (flushTimer !== null) clearTimeout(flushTimer);
  flushTimer = null;
  local = null;
  inFlight = 0;
  logStore.meta = null;
}
