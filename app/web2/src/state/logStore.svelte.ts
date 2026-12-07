// The page's side of the log store: feeds the worker (logstore/worker.ts)
// the core's log messages as they come off the mailbox, and gives the views
// the store's meta (reactive) and its queries (async).
//
// Messages are batched ({u32 len} + message, padded to 4) and each batch is
// transferred, so the page copies a record once.  Where there is no Worker
// (the unit tests) the store runs in the page.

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
import type { Row, SiteInfo, SourceInfo } from '@/logstore/types';

interface LogStoreState {
  meta: StoreMeta | null;
}

// What the views read reactively
export const logStore: LogStoreState = $state({ meta: null });

// The longest a batch waits before it is sent
const FLUSH_MS = 16;
// A batch is sent at once past this many bytes
const FLUSH_BYTES = 1 << 20;

let worker: Worker | null = null;
let local: LogStore | null = null;
let pending: Uint8Array[] = [];
let pendingBytes = 0;
let flushTimer: ReturnType<typeof setTimeout> | null = null;
let nextId = 1;
// eslint-disable-next-line svelte/prefer-svelte-reactivity -- not reactive state
const waiting = new Map<number, { resolve: (v: unknown) => void; reject: (e: Error) => void }>();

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
      worker.onerror = (e) => console.error('[logstore] worker error', e.message);
      return;
    } catch (e) {
      console.warn('[logstore] worker failed to start; the store runs in the page', e);
      worker = null;
    }
  }
  local = new LogStore();
  local.onChange = () => publishLocal();
}

function onWorker(m: FromWorker): void {
  if (m.type === 'meta') {
    logStore.meta = m.meta;
    return;
  }
  const w = waiting.get(m.id);
  if (!w) return;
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
        local.ingestBatch(new Uint8Array(m.buf));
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

// Sends the pending messages as one batch
export function flushLogRecords(): void {
  if (flushTimer !== null) {
    clearTimeout(flushTimer);
    flushTimer = null;
  }
  if (!pending.length) return;
  let size = 0;
  for (const m of pending) size += 4 + ((m.byteLength + 3) & ~3);
  const buf = new Uint8Array(size);
  const view = new DataView(buf.buffer);
  let pos = 0;
  for (const m of pending) {
    view.setUint32(pos, m.byteLength, true);
    buf.set(m, pos + 4);
    pos += 4 + ((m.byteLength + 3) & ~3);
  }
  pending = [];
  pendingBytes = 0;
  send({ type: 'batch', buf: buf.buffer }, [buf.buffer]);
}

// Takes one log message from the core (the mailbox's record listener)
export function pushLogRecord(msg: Uint8Array): void {
  ensure();
  pending.push(msg);
  pendingBytes += msg.byteLength;
  if (pendingBytes >= FLUSH_BYTES) flushLogRecords();
  else if (flushTimer === null) flushTimer = setTimeout(flushLogRecords, FLUSH_MS);
}

// Calls a store method in the worker (or the page)
async function query<T>(method: QueryMethod, ...args: unknown[]): Promise<T> {
  flushLogRecords();
  ensure();
  if (local) {
    const fn = (local as unknown as Record<string, (...a: unknown[]) => unknown>)[method];
    return (await fn.apply(local, args)) as T;
  }
  const id = nextId++;
  return new Promise<T>((resolve, reject) => {
    waiting.set(id, { resolve: resolve as (v: unknown) => void, reject });
    worker!.postMessage({ type: 'query', id, method, args } satisfies ToWorker);
  });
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
  pending = [];
  pendingBytes = 0;
  if (flushTimer !== null) clearTimeout(flushTimer);
  flushTimer = null;
  local = null;
  logStore.meta = null;
}
