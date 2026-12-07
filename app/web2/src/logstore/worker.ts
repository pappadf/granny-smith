// The log store's worker: the store (store.ts) off the page's thread.  It
// takes the batches of core log messages the page transfers (acknowledging
// each once stored: the page's flow control), answers the views' queries,
// and reports the store's meta after changes.

import { LogStore } from './store';
import { META_INTERVAL_MS, type FromWorker, type ToWorker } from './protocol';

const store = new LogStore();
let metaTimer: ReturnType<typeof setTimeout> | null = null;
let metaAt = -Infinity; // when the meta was last reported (performance.now)

// Reports the meta now
function postMeta(): void {
  if (metaTimer !== null) clearTimeout(metaTimer);
  metaTimer = null;
  metaAt = performance.now();
  post({ type: 'meta', meta: store.meta() });
}

// Reports the meta at most every META_INTERVAL_MS.  Under a steady stream
// of batches a timer would wait behind them (message tasks run first), so
// a change past the interval reports at once; a quieter one at the end of it
function scheduleMeta(): void {
  const wait = metaAt + META_INTERVAL_MS - performance.now();
  if (wait <= 0) postMeta();
  else if (metaTimer === null) metaTimer = setTimeout(postMeta, wait);
}

function post(m: FromWorker): void {
  (self as unknown as Worker).postMessage(m);
}

store.onChange = scheduleMeta;

// Collects the transferable buffers of a result (typed arrays are moved,
// not copied, which matters for the pivot's columns)
function transferables(
  v: unknown,
  out: Transferable[] = [],
  seen = new Set<unknown>(),
): Transferable[] {
  if (!v || typeof v !== 'object' || seen.has(v)) return out;
  seen.add(v);
  if (ArrayBuffer.isView(v)) {
    const buf = v.buffer as ArrayBuffer;
    if (!out.includes(buf) && v.byteOffset === 0 && v.byteLength === buf.byteLength) out.push(buf);
    return out;
  }
  if (v instanceof Map) {
    for (const x of v.values()) transferables(x, out, seen);
    return out;
  }
  for (const x of Object.values(v)) transferables(x, out, seen);
  return out;
}

self.onmessage = async (ev: MessageEvent<ToWorker>) => {
  const m = ev.data;
  switch (m.type) {
    case 'batch':
      store.ingestBatch(new Uint8Array(m.buf, 0, m.len));
      post({ type: 'ack', bytes: m.len });
      scheduleMeta();
      break;
    case 'settings':
      store.setSettings(m.settings);
      scheduleMeta();
      break;
    case 'countOnly':
      store.setCountOnly(m.keys, m.on);
      scheduleMeta();
      break;
    case 'clear':
      store.clear();
      scheduleMeta();
      break;
    case 'query': {
      try {
        const fn = (store as unknown as Record<string, (...a: unknown[]) => unknown>)[m.method];
        // A long query (an export) reports its progress under its id
        const args =
          m.method === 'exportBlob'
            ? [
                ...m.args,
                (done: number, total: number) => post({ type: 'progress', id: m.id, done, total }),
              ]
            : m.args;
        const value = await fn.apply(store, args);
        (self as unknown as Worker).postMessage(
          { type: 'result', id: m.id, ok: true, value } satisfies FromWorker,
          transferables(value),
        );
      } catch (e) {
        post({ type: 'result', id: m.id, ok: false, error: String(e) });
      }
      break;
    }
  }
};
