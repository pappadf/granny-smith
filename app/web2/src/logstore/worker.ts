// The log store's worker: the store (store.ts) off the page's thread.  It
// takes the batches of core log messages the page transfers, answers the
// views' queries, and reports the store's meta after changes.

import { LogStore } from './store';
import { META_INTERVAL_MS, type FromWorker, type ToWorker } from './protocol';

const store = new LogStore();
let metaTimer: ReturnType<typeof setTimeout> | null = null;

// Reports the meta soon (coalesced)
function scheduleMeta(): void {
  if (metaTimer !== null) return;
  metaTimer = setTimeout(() => {
    metaTimer = null;
    post({ type: 'meta', meta: store.meta() });
  }, META_INTERVAL_MS);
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
      store.ingestBatch(new Uint8Array(m.buf));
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
        const value = await fn.apply(store, m.args);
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
