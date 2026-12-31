// The page side of the emulated LaserWriter's interpreter (the pattern of
// gpu/voodoo2Gpu.svelte.ts): the core's printer bridge allocates a
// shared-memory ring on the first print job and fires
// Module.onPrinterAttach(ctrl, version) from em_main.c; this module starts
// the platen worker (printer/platen.worker.ts) lazily — the interpreter
// module, platen-<version>.js beside main.mjs, is fetched only now — and
// hands it the wasm memory and the control block's address.  The worker
// then talks to the bridge through shared memory only; what comes back
// here is each finished PDF, named <job id>-<title>.pdf, which opens in the
// viewer dialog (the browser's own PDF viewer, state/printer.svelte.ts) --
// or, where the browser has no inline viewer, downloads at once (the blob
// + anchor path platform_download uses).

import { attachSharedWorker, getModule, heapBuffer } from '@/bus/emulator';
import { showNotification } from '@/state/toasts.svelte';
import { showPrintedDocument } from '@/state/printer.svelte';
import { saveBlob } from '@/lib/saveBlob';
import { markRingLost, type DocumentMsg } from './platenRing';

let worker: Worker | null = null;
let ctrlAddr = 0; // the control block `worker` serves

// Module.onPrinterAttach: the core set up its ring at `ctrl` and the
// interpreter library is `version` (names the module file to fetch).  It asks
// again only after a worker was lost, so each request gets a new worker.
export function onPrinterAttach(ctrl: number, version: string): void {
  worker?.terminate();
  worker = null;
  ctrlAddr = ctrl;
  start(version);
}

// The worker is gone.  One that never attached could not tell the core, so
// the page marks the ring lost for it: the waiting job fails now rather than
// at the core's timeout, and the next job asks for a worker again.
function lose(reason: string): void {
  console.warn('[platen] interpreter worker lost:', reason);
  worker?.terminate();
  worker = null;
  const buffer = heapBuffer();
  if (buffer) markRingLost(buffer, ctrlAddr);
  showNotification(`LaserWriter interpreter unavailable: ${reason}`, 'error');
}

// Starts the worker and has it fetch the module.  Both files are
// cache-busted the way main.mjs is, so a deploy never pairs a new page
// with a stale interpreter.
function start(version: string): void {
  const bust = Date.now();
  const moduleUrl = new URL(`platen-${version}.js?v=${bust}`, document.baseURI).href;
  const wasmUrl = new URL(`platen-${version}.wasm?v=${bust}`, document.baseURI).href;
  let w: Worker;
  try {
    w = new Worker(new URL('./platen.worker.ts', import.meta.url), {
      type: 'module',
      name: 'platen',
    });
  } catch (e) {
    lose(`the worker failed to start: ${String(e)}`);
    return;
  }
  worker = w;
  w.onmessage = (ev: MessageEvent<{ type: string; reason?: string } | DocumentMsg>) => {
    if (worker !== w) return; // replaced
    const m = ev.data;
    if (m.type === 'ready') {
      attach(ctrlAddr);
    } else if (m.type === 'document') {
      deliver(m as DocumentMsg);
    } else if (m.type === 'lost') {
      lose((m as { reason?: string }).reason ?? 'unknown');
    }
  };
  w.onerror = (e) => {
    if (worker === w) lose(e.message || 'the worker could not be loaded');
  };
  w.postMessage({ type: 'start', moduleUrl, wasmUrl });
}

// Hands the worker the shared memory and the control block's address.
function attach(ctrl: number): void {
  if (!worker || !getModule()) return;
  // window.__platen: the control block's address and the memory, for a
  // page script to read HEAD/TAIL/STATUS when something stalls.
  if (!attachSharedWorker(worker, ctrl, '__platen'))
    console.warn('[platen] the emulator memory is not shared; cannot attach the interpreter');
}

// A finished document: the viewer where the browser can show a PDF inline
// (navigator.pdfViewerEnabled; a browser that predates the property is
// taken to have one), else the download.  Opening a tab here is no option:
// the document arrives long after the user's last click, so a popup
// blocker would stop it.  A job an error ended before its first page has
// nothing to show.
function deliver(doc: DocumentMsg): void {
  if (doc.error && doc.pages === 0) {
    showNotification(`Not printed: ${doc.title || doc.name} — ${doc.error}`, 'error');
    return;
  }
  if (navigator.pdfViewerEnabled === false) {
    download(doc);
    return;
  }
  try {
    showPrintedDocument(doc);
  } catch (e) {
    console.error('[platen] cannot show the document:', e);
    download(doc);
  }
}

// The automatic download of a finished document.
function download(doc: DocumentMsg): void {
  const blob = new Blob([doc.pdf as BlobPart], { type: 'application/pdf' });
  if (saveBlob(blob, doc.name)) {
    const made = `LaserWriter: ${doc.name} (${doc.pages} page${doc.pages === 1 ? '' : 's'})`;
    if (doc.error) showNotification(`${made}, cut short — ${doc.error}`, 'error');
    else showNotification(made);
  } else {
    showNotification(`LaserWriter: could not save ${doc.name}`, 'error');
  }
}
