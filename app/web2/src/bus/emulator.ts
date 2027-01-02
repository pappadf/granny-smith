// Real emulator bus — boots the WASM Module and exposes `gsEval` over the
// mailbox in shared memory (src/core/mailbox/mailbox.h; bus/mailbox.ts).
//
// THREADING — read before adding any new JS→C call site.
//
// With -sPROXY_TO_PTHREAD, main() / shell_init() / scheduler / device state
// all live on the WORKER thread. Direct Module.ccall from the main thread
// races that state. Every JS→C call MUST route through the SAB-backed
// bridge slot (`pending=1`, single in-flight). See docs/guide/web.md.

import { logRecordHold, pushLogRecord } from '@/state/logStore.svelte';
import { gsErrorText, gsOk, gsReason, type GsError } from '@/lib/gsResult';
import {
  machine,
  setSchedulerMode,
  setCpuSpeed,
  setCheckpointSaved,
  noteCheckpointFailed,
  setCheckpointAuto,
  setDriveActivity,
  setPerfStats,
  type SchedulerMode,
} from '@/state/machine.svelte';
import { onFloppyDriveChange, onScsiMediaChange } from '@/state/images.svelte';
import { onVideoInReady, onVideoInState } from '@/state/camera.svelte';
import { onAudioInReady, onAudioInState, onAudioInInjected } from '@/state/microphone.svelte';
import { showNotification } from '@/state/toasts.svelte';
import { offerGpu } from '@/gpu/gpuLost';
import {
  onVoodooGpuAttach,
  onVoodooGpuDetach,
  onVoodooGpuOverlay,
  whenVoodooGpuReady,
} from '@/gpu/voodoo2Gpu.svelte';
import {
  hideRage128Overlay,
  isRage128Ctrl,
  onRage128GpuAttach,
  onRage128GpuDetach,
} from '@/gpu/rage128Gpu.svelte';

// The core's GPU transport seam is one for both 3D takeovers (platform_gpu_*,
// em_gpu.c; Module.onGpuAttach / onGpuDetach / onGpuOverlay): an attach goes
// to the worker whose MAGIC its control block carries, and the display
// path's "hide the overlay" covers both.
function onGpuAttach(ctrl: number): void {
  if (isRage128Ctrl(ctrl)) onRage128GpuAttach(ctrl);
  else onVoodooGpuAttach(ctrl);
}
function onGpuDetach(ctrl: number): void {
  if (!onRage128GpuDetach(ctrl)) onVoodooGpuDetach(ctrl);
}
function onGpuOverlay(visible: number): void {
  if (!visible) hideRage128Overlay();
  onVoodooGpuOverlay(visible);
}
import { onPrinterAttach } from '@/printer/platen';
import { setPrinterStatus } from '@/state/printer.svelte';
import { applyRecorderEvent } from '@/state/recorder.svelte';
import { onDownloadChunk } from './download';
// The audio-out worklet, bundled on its own (em_audio.c loads it).
import gsAudioWorkletUrl from '@/audio/gsAudio.worklet.ts?worker&url';
import { audioTargetLatencyFromQuery } from '@/audio/latency';
import { claimMachine } from '@/lib/machineId';
import {
  collectLogLines,
  routePrintLine,
  routeErrorLine,
  routeConsole,
  routeLogPrint,
} from './logSink';
import { utf16ToUtf8, utf8ToUtf16 } from '@/lib/utf8';
import { bridgeBusy } from '@/state/activity.svelte';
import {
  Mailbox,
  PATH_MAX,
  ARGS_MAX,
  EVT_STATE,
  EVT_NOTIFY,
  EVT_LOG,
  type MailboxFailure,
} from './mailbox';
import { exposeDebug } from '@/lib/debugGlobal';

// The client id this page writes into every request (the daemon and the
// script runner will have their own).
const CLIENT_PAGE = 1;

// Minimal Emscripten module surface — enough to type-check what bus uses.
interface EmscriptenModule {
  // The linked memory (a shared Memory in the pthread build).
  wasmMemory?: WebAssembly.Memory;
  HEAP16: Int16Array<ArrayBufferLike>;
  HEAP32: Int32Array<ArrayBufferLike>;
  HEAPU8: Uint8Array<ArrayBufferLike>;
  FS: {
    writeFile(path: string, data: Uint8Array<ArrayBufferLike>): void;
    unlink(path: string): void;
    mkdir(path: string): void;
    stat(path: string): unknown;
    readdir(path: string): string[];
    readFile(path: string): Uint8Array<ArrayBufferLike>;
    // Streaming write API (Emscripten legacy-compat FS surface). open() returns
    // a stream handle; write() copies `length` bytes from `buffer[offset..]` to
    // the file at `position`. Used to stage uploads chunk-by-chunk into OPFS on
    // the worker without buffering the whole file. See bus/upload.ts.
    open(path: string, flags: string): unknown;
    write(
      stream: unknown,
      buffer: Uint8Array<ArrayBufferLike>,
      offset: number,
      length: number,
      position?: number,
    ): number;
    read(
      stream: unknown,
      buffer: Uint8Array<ArrayBufferLike>,
      offset: number,
      length: number,
      position?: number,
    ): number;
    close(stream: unknown): void;
  };
  _get_mailbox(): number;
  // The emulator thread's breadcrumbs (breadcrumb.h): 32 words
  _get_breadcrumbs(): number;
  // Returns the bytes written, excluding the terminating NUL.
  stringToUTF8(s: string, ptr: number, max: number): number;
  UTF8ToString(ptr: number): string;
}

interface EmscriptenModuleConfig {
  canvas: HTMLCanvasElement;
  mainScriptUrlOrBlob?: string;
  locateFile?(path: string): string;
  print?(s: string): void;
  printErr?(s: string): void;
  // Called by the glue's abort() (needs "onAbort" in INCOMING_MODULE_JS_API).
  onAbort?(what: unknown): void;
  onVideoInReady?(ptr: number): void;
  onVideoInState?(active: boolean): void;
  onAudioInReady?(ptr: number): void;
  onAudioInState?(active: boolean): void;
  onAudioInInjected?(path: string): void;
  onGpuAttach?(ctrl: number, bytes: number): void;
  onGpuDetach?(ctrl: number): void;
  onGpuOverlay?(visible: number): void;
  onPrinterAttach?(ctrl: number, version: string): void;
  // The audio-out AudioWorklet module (em_audio.c addModule()s it).
  gsAudioWorkletUrl?: string;
  // The audio-out latency target in seconds (?audio_latency=; em_audio.c
  // keeps its default when unset).
  gsAudioTargetLatency?: number;
}

type CreateModule = (config: EmscriptenModuleConfig) => Promise<EmscriptenModule>;

let Module: EmscriptenModule | null = null;
let moduleReady = false;
// The mailbox: the control block and two rings in the wasm heap through
// which every request travels (bus/mailbox.ts).  Bound in bootstrap once
// the module is up; null before that and after a crash.
let mailbox: Mailbox | null = null;

// Single-source-of-truth ready signal. Consumers `await whenModuleReady()`
// rather than polling isModuleReady() — bootstrap() resolves this exactly
// when moduleReady flips to true (and the machine.register bridge call
// has completed), and REJECTS it when the emulator cannot start: a bridge
// version mismatch, a module that fails to load, or a worker that never
// comes up.  Before this, a failure left the promise pending forever — URL
// media never ran, the New Machine dialog stayed on "Scanning ROMs…", and a
// worker that never started produced no message at all.
export type BootState =
  { phase: 'starting' } | { phase: 'ready' } | { phase: 'failed'; reason: string };
let bootState: BootState = { phase: 'starting' };
let resolveReady: (() => void) | null = null;
let rejectReady: ((e: Error) => void) | null = null;
const readyPromise: Promise<void> = new Promise((res, rej) => {
  resolveReady = res;
  rejectReady = rej;
});
// A failure may land before anyone awaits: never report it as unhandled.
readyPromise.catch(() => undefined);

export function whenModuleReady(): Promise<void> {
  return readyPromise;
}

export function getBootState(): BootState {
  return bootState;
}

// Mark the boot failed, once, and say why to every waiter — including
// automation, which waits on window.__gsReady or __gsBootError.
function failBoot(reason: string): void {
  if (bootState.phase !== 'starting') return;
  bootState = { phase: 'failed', reason };
  (window as unknown as { __gsBootError?: string }).__gsBootError = reason;
  rejectReady?.(new Error(reason));
}

// The worker sets the mailbox's READY word once it can dispatch.  A pthread
// that never starts (a stale worker script, a crash at load) never sets it,
// and nothing else would ever notice.  Wait in slices and fail after this
// much *visible* time: a background tab throttles the worker, so hidden time
// is not evidence of anything.
const WORKER_READY_BUDGET_MS = 30_000;
async function waitForWorkerReady(): Promise<void> {
  if (!Module || !mailbox) throw new Error('emulator module not loaded');
  let visibleMs = 0;
  while (!mailbox.isReady()) {
    const slice = 1_000;
    const outcome = await mailbox.waitReady(slice);
    if (outcome !== 'timed-out') continue;
    if (document.visibilityState === 'visible') visibleMs += slice;
    if (visibleMs >= WORKER_READY_BUDGET_MS)
      throw new Error(
        `the emulator worker did not start within ${WORKER_READY_BUDGET_MS / 1000} s`,
      );
  }
}

// Run-state mirror so we can ignore redundant transitions.
let isRunningUI = false;

// --- Bootstrap ----------------------------------------------------------

// How long page startup waits for the WebGPU adapter's answer (typically
// tens of milliseconds, overlapped with the worker's start-up); an answer
// that takes longer counts as no adapter.
const GPU_ANSWER_TIMEOUT_MS = 2000;

// Initialise the WASM module. The canvas is handed to Emscripten; subsequent
// resize callbacks update machine.screen so ScreenView can reflow.
export async function bootstrap(canvas: HTMLCanvasElement): Promise<void> {
  if (moduleReady || bootState.phase === 'failed') return;
  try {
    await bootstrapModule(canvas);
  } catch (e) {
    failBoot(e instanceof Error ? e.message : String(e));
    throw e;
  }
}

// bootstrap()'s body: load the module, check the bridge, wait for the worker.
async function bootstrapModule(canvas: HTMLCanvasElement): Promise<void> {
  const bust = Date.now();
  // Resolve main.mjs / main.wasm against the document base URL, not
  // origin-rooted. Dynamic `import()` resolves relative URLs against
  // the importing module's URL, not the document — so a bare
  // `./main.mjs` from inside the Vite-bundled chunk under
  // /gs-pages/latest/assets/ ends up at /gs-pages/latest/assets/main.mjs
  // (404). Hand it a fully-qualified URL instead so it works under
  // any deploy path. main.wasm is fetched via Emscripten's locateFile
  // (regular fetch — resolves against document.baseURI naturally) but
  // we treat it the same way for consistency.
  const url = new URL(`main.mjs?v=${bust}`, document.baseURI).href;
  const mod = (await import(/* @vite-ignore */ url)) as { default: CreateModule };
  const createModule = mod.default;

  Module = await createModule({
    canvas,
    // Pthread workers must load the exact same main.mjs URL as the main
    // thread. Without this, Emscripten spawns them with
    // `new URL('main.mjs', import.meta.url)` — the literal filename, which
    // drops the `?v=` cache-buster. The main thread then runs the freshly
    // deployed module while the worker gets a stale `main.mjs` from the
    // browser/CDN cache (GitHub Pages caches for 600 s), and instantiating
    // the new wasm against the old worker JS crashes the worker at load
    // ("__emscripten_thread_crashed is not a function").
    mainScriptUrlOrBlob: url,
    locateFile: (p: string) =>
      p.endsWith('.wasm') ? new URL(`main.wasm?v=${bust}`, document.baseURI).href : p,
    print: (line: string) => routePrintLine(line),
    printErr: routeErrLine,
    onAbort: (what: unknown) => markBridgeDead(`Aborted(${String(what ?? '')})`),
    onVideoInReady,
    onVideoInState,
    onAudioInReady,
    onAudioInState,
    onAudioInInjected,
    onGpuAttach,
    onGpuDetach,
    onGpuOverlay,
    onPrinterAttach,
    gsAudioWorkletUrl,
    gsAudioTargetLatency: audioTargetLatencyFromQuery(window.location.search),
  });

  // Bind the mailbox (throws on a MAGIC / VERSION mismatch: page and core
  // out of step).  The control block is laid out by a constructor in the
  // core, so it is valid before main() runs.
  // The rings are static and below the boot-time heap size; a transfer
  // buffer (a download chunk) is anywhere in the heap, so the mailbox reads
  // those through the memory as it is at that moment.
  mailbox = new Mailbox(Module.HEAP32.buffer, Module._get_mailbox(), CLIENT_PAGE, () =>
    heapBuffer()!,
  );
  mailbox.setLostHandler((why) => markBridgeDead(why));
  mailbox.on(dispatchCoreEvent);
  // The core's log records (src/core/debug/log_wire.h) go to the log store,
  // which the Logs panel's views read.
  mailbox.onRecord(pushLogRecord, logRecordHold);
  // Whether the Voodoo2 takeover has a WebGPU device is host state the
  // core reads when it offers the voodoo2_webgpu card kind and when a card
  // picks its raster backend, so it is written before the page reports
  // ready: nothing can boot, or read the card catalog, before it is known.
  // The GPU worker was started by ScreenView before the module and answers
  // while the emulator worker starts; its time-out runs from when the
  // emulator worker is up, so a slow worker start-up is not counted against
  // the GPU (an answer already in costs nothing).
  // Nothing is sent until the worker says it can dispatch; a worker that
  // never comes up fails the boot here instead of parking the first
  // request forever.
  await waitForWorkerReady();
  // A device lost earlier in this tab is not offered again: a resumed
  // checkpoint would put its card back on WebGPU and fail the same way
  // (gpu/gpuLost.ts).
  mailbox.setGpuAvailable(offerGpu(await whenVoodooGpuReady(GPU_ANSWER_TIMEOUT_MS)));
  moduleReady = true;
  startHeartbeatWatch();

  // Activate per-machine checkpoint directory before anything that opens
  // images. Matches app/web/js/main.js:81-83.
  // Another tab of this browser may hold the stored machine: this one then
  // runs under an identity of its own (lib/machineId.ts claimMachine), so it
  // is not offered, and cannot clear or overwrite, the other tab's state.
  // A machine another version of the page saved is left to that version.
  // (Loaded here: otherBuild imports this module.)
  const { leaveOtherBuildsMachine, otherBuildText } = await import('./otherBuild');
  const build = await gsEval('checkpoint.build');
  const other = typeof build === 'string' ? await leaveOtherBuildsMachine(build) : null;
  const { identity: id, shared } = await claimMachine();
  await gsEval('machine.register', [id.id, id.created]);
  // Each tab is its own machine by design: a neutral note, not a warning.
  if (shared)
    showNotification(
      'This tab runs a separate machine, with its own saved state. The emulator open in another tab keeps its own.',
      'info',
    );

  if (other) showNotification(await otherBuildText(other), 'info');

  // Resolve the public ready signal — the console (and anyone else
  // who needs the bridge live) is awaiting this.
  bootState = { phase: 'ready' };
  resolveReady?.();
}

export function isModuleReady(): boolean {
  return moduleReady;
}

// --- gsEval -------------------------------------------------------------

// The result contract and its predicates: lib/gsResult.ts.
export type { GsError } from '@/lib/gsResult';
export { gsErrorText, gsOk, gsReason, isGsError, isGsObject, printedError } from '@/lib/gsResult';

// A bridge-level failure, distinct from an error the core returned.
function transportError(message: string): GsError {
  return { error: message, transport: true };
}

export async function gsEval(
  path: string,
  args?: unknown[] | Record<string, unknown>,
): Promise<unknown> {
  if (bridgeDead) return transportError(`emulator crashed: ${bridgeDead}`);
  if (!Module || !moduleReady || !mailbox) return transportError('emulator not ready');
  // An array is positional; a plain object binds by declared argument name.
  const argsJson = args === undefined || args === null ? '' : JSON.stringify(args);
  // Refuse before touching the ring: a too-large request is the caller's
  // error, not the mailbox's, so it carries no `transport` flag.
  const tooLarge = requestTooLarge(path || '', argsJson);
  if (tooLarge) return { error: tooLarge };
  return executeMailboxRequest(path || '', argsJson);
}

// gsEval, and what the leaf printed while it ran, the core's log lines first
// (it all still goes to the terminal too).  For a method that answers only `false` and prints why
// ("Error: the checkpoint's image ... is gone"): the caller can tell the
// user the reason instead of "the operation reported failure".
export async function gsEvalOutput(
  path: string,
  args?: unknown[] | Record<string, unknown>,
): Promise<{ result: unknown; output: string }> {
  if (bridgeDead) return { result: transportError(`emulator crashed: ${bridgeDead}`), output: '' };
  if (!Module || !moduleReady || !mailbox)
    return { result: transportError('emulator not ready'), output: '' };
  const argsJson = args === undefined || args === null ? '' : JSON.stringify(args);
  const tooLarge = requestTooLarge(path || '', argsJson);
  if (tooLarge) return { result: { error: tooLarge }, output: '' };
  const out = { text: '' };
  const { result, lines } = await collectLogLines(() =>
    executeMailboxRequest(path || '', argsJson, undefined, out),
  );
  return { result, output: [...lines, out.text].join('\n') };
}

// gsEval for an I/O job (meta.method_info `io`: a copy, an export, an
// extraction, a download): `onProgress` gets `done` of `total` as the core
// reports it, and the answer comes when the work ends.
export async function gsEvalWithProgress(
  path: string,
  args: unknown[] | Record<string, unknown> | undefined,
  onProgress: (done: number, total: number) => void,
): Promise<unknown> {
  if (bridgeDead) return transportError(`emulator crashed: ${bridgeDead}`);
  if (!Module || !moduleReady || !mailbox) return transportError('emulator not ready');
  const argsJson = args === undefined || args === null ? '' : JSON.stringify(args);
  const tooLarge = requestTooLarge(path || '', argsJson);
  if (tooLarge) return { error: tooLarge };
  return executeMailboxRequest(path || '', argsJson, onProgress);
}

// A view of `len` bytes of the core's heap at `ptr`, fresh (a transfer
// buffer named by an event), and the acknowledgement that hands it back.
export function heapBytes(ptr: number, len: number): Uint8Array | null {
  return mailbox ? mailbox.heapBytes(ptr, len) : null;
}
export async function ackTransferBuffer(handle: number): Promise<boolean> {
  return mailbox ? mailbox.ackBuf(handle) : false;
}

// Refuse a request beyond the core's limits (mailbox.h): the core would
// answer it with an error anyway, and refusing here keeps the ring for
// requests that can be served.  Sizes are UTF-8 bytes, not characters.
// Returns the reason, or null when it fits.
const utf8 = new TextEncoder();
export function requestTooLarge(path: string, argsJson: string): string | null {
  const pathBytes = utf8.encode(path).length;
  if (pathBytes > PATH_MAX) return `request path too large (${pathBytes} bytes > ${PATH_MAX})`;
  const argsBytes = utf8.encode(argsJson).length;
  if (argsBytes > ARGS_MAX) return `request arguments too large (${argsBytes} bytes > ${ARGS_MAX})`;
  return null;
}

// --- Slow is not dead --------------------------------------
//
// Every request carries an id, so any number can be in flight and a slow
// one is nobody else's problem: a request that runs long raises a
// status-bar notice; an ordinary request past its deadline fails for its
// caller alone (the late answer, if it ever comes, is dropped by id); and
// a *dead* worker -- a wasm trap or abort, or a heartbeat that stops while
// requests are pending -- fails every request at once.

// Paths that are legitimately long: the notice waits longer for them, and
// they have no deadline.  A script runs for as long as it runs: the answer
// to `shell.run` comes when every machine.scheduler.run(N) in it has ended.
const LONG_REQUEST =
  /^(shell\.(run|eval|lua|script_run)$|checkpoint\.|machine\.(boot|restart|\S*\.image\.export)|files\.images\[\d+\]\.export|files\.(cp|mv|import|export_raw|create|xfer_|udif_|convert|verify|archive\.|download$|path_compare|ls|list|mkdir|cat))/;
const BUSY_AFTER_MS = 5_000;
const BUSY_AFTER_LONG_MS = 30_000;
// An ordinary request still in flight after this long is not slow, it is
// stuck (a script loop that can never finish, until Phase 2 makes scripts
// cancellable): its caller gets a transport error and its id is forgotten.
// Known-long requests have no deadline.
export const DEADLINE_MS = 120_000;

// Count visible time a request has been in flight; raise the notice past its
// threshold.  Background tabs throttle the worker, so hidden time is not
// counted.  Returns a stop function.
export function watchRequest(path: string): () => void {
  const limit = LONG_REQUEST.test(path) ? BUSY_AFTER_LONG_MS : BUSY_AFTER_MS;
  let visibleMs = 0;
  const tick = 1_000;
  const timer = setInterval(() => {
    if (document.visibilityState !== 'visible') return;
    visibleMs += tick;
    if (visibleMs >= limit) {
      bridgeBusy.path = path;
      bridgeBusy.seconds = Math.round(visibleMs / 1000);
    }
  }, tick);
  return () => {
    clearInterval(timer);
    if (bridgeBusy.path === path) bridgeBusy.path = null;
  };
}

// The heartbeat: the core bumps a control word once per tick and once per
// idle-wait slice.  A page with requests pending that sees it stand still
// for this many visible seconds has a wedged worker -- a runaway script,
// a leaf that never returns -- and marks it dead, which fails every
// request at once (bridgeCrash.test.ts covers the crash half, this covers
// the silent one).  Hidden tabs are excluded: the RAF loop legitimately
// stops there.  `sample` is injected so the watch is unit-testable.
//
// A stall is not a death: a core that runs one very long tick, or waits on
// a GPU worker, comes back.  So the watch keeps watching after it fires and
// reports the end (`onResume`, with how long it lasted), and the page keeps
// its UI and its console up meanwhile (onEmulatorStall); each request still
// has its own deadline.
//
// `longOnly` in the sample says every pending request is a known-long one
// (LONG_REQUEST: a checkpoint load, a file copy); `onStall` passes it on, so
// the page can keep a busy core's stall quiet (no lost pointer lock or full
// screen, no switch to the Terminal) until it lasts long enough to be a hang.
export const STALL_AFTER_S = 3;
export function watchHeartbeat(
  sample: () => { heartbeat: number; inFlight: number; longOnly?: boolean },
  onStall: (reason: string, longOnly: boolean) => void,
  onResume?: (stalledMs: number) => void,
): () => void {
  let last = -1;
  let still = 0;
  let stalledAt = -1; // performance.now() the heartbeat stopped, while stalled
  const timer = setInterval(() => {
    if (document.visibilityState !== 'visible') return;
    const s = sample();
    if (s.heartbeat !== last) {
      last = s.heartbeat;
      still = 0;
      if (stalledAt >= 0) {
        const ms = performance.now() - stalledAt;
        stalledAt = -1;
        onResume?.(ms);
      }
      return;
    }
    if (stalledAt >= 0) return;
    if (s.inFlight === 0) {
      still = 0;
      return;
    }
    still++;
    if (still >= STALL_AFTER_S) {
      stalledAt = performance.now() - STALL_AFTER_S * 1_000;
      onStall(
        `emulator not responding: no heartbeat for ${STALL_AFTER_S} s with requests pending`,
        s.longOnly === true,
      );
    }
  }, 1_000);
  return () => clearInterval(timer);
}

const stallListeners: Array<(reason: string, longOnly: boolean) => void> = [];
const resumeListeners: Array<(stalledMs: number) => void> = [];

// The heartbeat stopped with requests pending; the core may come back.
// `longOnly`: every pending request is a known-long one (see watchHeartbeat).
export function onEmulatorStall(cb: (reason: string, longOnly: boolean) => void): void {
  stallListeners.push(cb);
}

// ...and it did, after `stalledMs`.
export function onEmulatorResume(cb: (stalledMs: number) => void): void {
  resumeListeners.push(cb);
}

function startHeartbeatWatch(): void {
  watchHeartbeat(
    () => {
      const pending = mailbox?.inFlightList() ?? [];
      return {
        heartbeat: mailbox?.heartbeat() ?? -1,
        inFlight: pending.length,
        longOnly: pending.length > 0 && pending.every((r) => LONG_REQUEST.test(r.path)),
      };
    },
    (reason, longOnly) => {
      if (bridgeDead) return;
      for (const cb of stallListeners) cb(reason, longOnly);
    },
    (ms) => {
      if (bridgeDead) return;
      for (const cb of resumeListeners) cb(ms);
    },
  );
}

// What the diagnostics read (bus/diagnostics.ts): the mailbox, the
// breadcrumb block's address (0 before the module is up), the core's
// recent events and the last perf event.
export function getMailbox(): Mailbox | null {
  return mailbox;
}
export function breadcrumbsPtr(): number {
  const m = Module as unknown as { _get_breadcrumbs?: () => number } | null;
  return m?._get_breadcrumbs ? m._get_breadcrumbs() >>> 0 : 0;
}
export function recentCoreEvents(): readonly CoreEvent[] {
  return coreEventTrace;
}
export function bridgeDeadReason(): string | null {
  return bridgeDead;
}

// A dead worker: a wasm trap (the glue's worker.onerror prints "worker sent
// an error!") or an explicit abort (Module.onAbort).  Once dead, every
// in-flight and queued request fails at once instead of waiting forever,
// and the page is told so it can say why (onEmulatorCrash).
let bridgeDead: string | null = null;
const crashListeners: Array<(reason: string) => void> = [];

export function onEmulatorCrash(cb: (reason: string) => void): void {
  crashListeners.push(cb);
}

export function markBridgeDead(reason: string): void {
  if (bridgeDead) return;
  bridgeDead = reason;
  machine.status = 'crashed';
  // Fails every pending and future request; the lost handler is this
  // function, and the guard above makes the re-entry a no-op.
  mailbox?.markLost('lost', reason);
  for (const cb of crashListeners) cb(reason);
}

// The renderer's failure (`state:renderer`, em_video.c): it has stopped
// drawing for good and says why.  Kept, so a listener registered after the
// event (main.ts registers once the module is ready, and the renderer comes
// up right after) still hears it.
let rendererFailed: { status: string; detail: string } | null = null;
const rendererListeners: Array<(status: string, detail: string) => void> = [];

export function onRendererFailure(cb: (status: string, detail: string) => void): void {
  rendererListeners.push(cb);
  if (rendererFailed) cb(rendererFailed.status, rendererFailed.detail);
}

function handleRendererFailure(status: string, detail: string): void {
  if (rendererFailed) return;
  rendererFailed = { status, detail };
  for (const cb of rendererListeners) cb(status, detail);
}

// printErr hook: recognise the glue's crash lines, then route as usual.
const WORKER_CRASH = /worker sent an error!|^Aborted\(/;
export function isWorkerCrashLine(line: string): boolean {
  return WORKER_CRASH.test(line);
}
function routeErrLine(line: string): void {
  if (isWorkerCrashLine(line)) markBridgeDead(line);
  routeErrorLine(line);
}

// --- Shell line surface (Terminal pane only) ----------------------------
//
// Only the console (state/console.svelte.ts) runs free-form shell lines,
// through gsEvalLine below; every other component reaches the core through
// typed object-model paths via gsEval (an ESLint rule in eslint.config.js
// keeps bus/* off `shell.run`).

// The prompt, from the last line's result (seeded by seedPrompt).
let cachedPrompt: string | null = null;

// The terminal is its own client: a run it starts (`machine.scheduler.run`) is
// its mode, and its Ctrl-C stops that and nothing else.
export const CLIENT_TERMINAL = 2;

// The terminal's foreground job: the script of the line it last
// submitted, until its result arrives.  Ctrl-C cancels it.
let foregroundJob: number | null = null;

// Runs a terminal line as a script job (REQ_SCRIPT): the answer is the
// shell's new prompt when the job ends -- after every `machine.scheduler.run` in
// it has run to its stop -- or an error, which the interpreter has already
// printed into the job's output.  Resolves when the job is over, to the
// reason the line failed when the console has not already shown it (a
// transport failure, a request the mailbox refused), else null.
export async function gsEvalLine(line: string): Promise<string | null> {
  if (bridgeDead) return `emulator crashed: ${bridgeDead}`;
  if (!moduleReady || !mailbox) return 'emulator not ready';
  const text = (line ?? '').toString();
  if (!text.trim()) return null;
  const stopWatch = watchRequest('terminal line');
  try {
    const r = await mailbox.script(text, CLIENT_TERMINAL, (id) => {
      foregroundJob = id;
      routeConsole({ kind: 'job_start', job: id });
    });
    // The job's output records precede its result on the ring, so what it
    // printed is in by now: the console ends the job (a last line without a
    // newline, a value whose marker never came).
    if (foregroundJob !== null) routeConsole({ kind: 'job_end', job: foregroundJob });
    let res: unknown = r.json;
    try {
      res = JSON.parse(r.json);
    } catch {
      // Not JSON: keep the text as the reason.
    }
    if (r.ok) {
      if (typeof res === 'string') cachedPrompt = res.length ? res : null;
      return null;
    }
    // A script error was printed by the interpreter, and a cancel is the
    // user's own Ctrl-C; anything else never reached the job's output.
    const why = gsErrorText(res);
    return why === 'command failed' || why === 'cancelled' ? null : why;
  } catch (e) {
    if (e === 'deadline') return 'the line did not complete in time';
    if (e === 'lost' || e === 'detached')
      return `emulator crashed: ${bridgeDead ?? 'mailbox lost'}`;
    return `request failed: ${e instanceof Error ? e.message : String(e)}`;
  } finally {
    foregroundJob = null;
    stopWatch();
  }
}

export function getRuntimePrompt(): string | null {
  return cachedPrompt;
}

// Seed the cached prompt from the C-side `shell.prompt` attribute.
// Called by the console on mount so the first prompt is visible
// before any user input. After this, gsEvalLine keeps cachedPrompt in
// sync from each line's result.
export async function seedPrompt(): Promise<void> {
  if (!moduleReady) return;
  const r = await gsEval('shell.prompt');
  if (typeof r === 'string' && r.length) cachedPrompt = r;
}

// Ctrl-C, exactly: cancel the terminal's foreground job if it has one;
// else stop a run the terminal itself started; else nothing (the machine
// running because the toolbar or a resume started it is not the
// terminal's to stop).  Returns what it did.
export async function shellInterrupt(): Promise<'cancelled' | 'stopped' | 'nothing'> {
  if (!moduleReady || !mailbox) return 'nothing';
  if (foregroundJob !== null) {
    const id = foregroundJob;
    await mailbox.cancel(CLIENT_TERMINAL, id);
    return 'cancelled';
  }
  return (await mailbox.modeStop(CLIENT_TERMINAL, CLIENT_TERMINAL)) ? 'stopped' : 'nothing';
}

// One completion candidate, as `shell.complete(…, true)` reports it.
export interface CompletionCandidate {
  text: string;
  kind: string; // object, collection, attr, method, alias, keyword, value, …
  doc: string;
}

export interface CompletionResult {
  candidates: CompletionCandidate[];
  // UTF-16 offsets into the line (the core's are UTF-8 bytes).
  span: { start: number; end: number };
  // Set when the cursor is in an argument of a resolved method.
  context: { method: string | null; argIndex: number | null; argName: string | null };
}

// Tab completion with detail.  `cursor` is a UTF-16 offset.
export async function tabComplete(line: string, cursor: number): Promise<CompletionResult | null> {
  if (!moduleReady) return null;
  const r = await gsEval('shell.complete', [line, utf16ToUtf8(line, cursor), true]);
  if (!r || typeof r !== 'object') return null;
  const obj = r as { candidates?: unknown; span?: unknown; context?: unknown };
  if (!Array.isArray(obj.candidates) || !obj.span || typeof obj.span !== 'object') return null;
  const span = obj.span as { start?: unknown; end?: unknown };
  if (typeof span.start !== 'number' || typeof span.end !== 'number') return null;
  const str = (v: unknown): string | null => (typeof v === 'string' ? v : null);
  const candidates: CompletionCandidate[] = [];
  for (const c of obj.candidates) {
    if (typeof c === 'string') candidates.push({ text: c, kind: '', doc: '' });
    else if (c && typeof c === 'object' && typeof (c as { text?: unknown }).text === 'string') {
      const o = c as Record<string, unknown>;
      candidates.push({
        text: o.text as string,
        kind: str(o.kind) ?? '',
        doc: str(o.doc) ?? '',
      });
    }
  }
  const ctx = (obj.context && typeof obj.context === 'object' ? obj.context : {}) as Record<
    string,
    unknown
  >;
  return {
    candidates,
    span: { start: utf8ToUtf16(line, span.start), end: utf8ToUtf16(line, span.end) },
    context: {
      method: str(ctx.method),
      argIndex: typeof ctx.arg_index === 'number' ? ctx.arg_index : null,
      argName: str(ctx.arg_name),
    },
  };
}

// Whether Enter should continue the input on a new line (an open block,
// bracket or string) rather than submit it.
export async function needsContinuation(text: string): Promise<boolean> {
  if (!moduleReady) return false;
  return (await gsEval('shell.needs_continuation', [text])) === true;
}

// One request through the mailbox: post, await the answer by id, decode.
// A failure of the mailbox itself (deadline, crash) is a transport error;
// the core's own {error} documents pass through as they are.
async function executeMailboxRequest(
  path: string,
  argsJson: string,
  onProgress?: (done: number, total: number) => void,
  printed?: { text: string },
): Promise<unknown> {
  if (!mailbox) return transportError('emulator not ready');
  const stopWatch = watchRequest(path);
  try {
    const deadline = LONG_REQUEST.test(path) ? 0 : DEADLINE_MS;
    const r = await mailbox.request(path, argsJson, deadline, { onProgress });
    // What the leaf printed goes to the terminal, as it did when stdout
    // reached it directly.
    if (r.output) routeConsole({ kind: 'output', text: r.output, job: null });
    if (printed) printed.text = r.output ?? '';
    if (!r.json) return null;
    try {
      return JSON.parse(r.json);
    } catch {
      return r.json;
    }
  } catch (e) {
    const why = e as MailboxFailure | Error;
    if (why === 'deadline')
      return transportError(`'${path}' did not complete within ${DEADLINE_MS / 1000} s`);
    if (why === 'lost' || why === 'detached')
      return transportError(`emulator crashed: ${bridgeDead ?? 'mailbox lost'}`);
    return transportError(
      `mailbox request failed: ${why instanceof Error ? why.message : String(why)}`,
    );
  } finally {
    stopWatch();
  }
}

// --- Events from the core ------------------------------------------------

// What the core emits on its own (src/core/event/event.h), decoded off
// the mailbox's event ring: `kind` is the ring's family, `data` the JSON
// object the emitter wrote, whose `event` names it.  Today: 'state' with
// `mode_started {mode, owner, budget}` and `mode_ended {mode, owner,
// reason, pc, instr_count}` from the scheduler.
export type CoreEventKind = 'state' | 'notify' | 'log';
export interface CoreEvent {
  kind: CoreEventKind;
  event: string;
  data: Record<string, unknown>;
}

const coreEventListeners = new Set<(ev: CoreEvent) => void>();

// Subscribes to core events; returns the unsubscribe.
export function onCoreEvent(cb: (ev: CoreEvent) => void): () => void {
  coreEventListeners.add(cb);
  return () => {
    coreEventListeners.delete(cb);
  };
}

const CORE_EVENT_KINDS: Record<number, CoreEventKind> = {
  [EVT_STATE]: 'state',
  [EVT_NOTIFY]: 'notify',
  [EVT_LOG]: 'log',
};

// The last few events, for automation and the browser console
// (window.__gsCoreEvents): the e2e tests assert on them.  The cap is per
// event name, not overall: a chatty event (the speed figure, re-announced as
// turbo's measured ratio moves) must not push the rare ones a test reads --
// mode_started / mode_ended -- out of the trace.
const CORE_EVENT_TRACE_MAX = 64;
const coreEventTrace: CoreEvent[] = [];

// log.perf_every changed in the core: the page's own monitor follows it
const perfEveryListeners: Array<(seconds: number) => void> = [];
export function onPerfEvery(cb: (seconds: number) => void): void {
  perfEveryListeners.push(cb);
}

export function dispatchCoreEvent(kindWord: number, json: string): void {
  const kind = CORE_EVENT_KINDS[kindWord];
  if (!kind) return;
  let data: Record<string, unknown>;
  try {
    const parsed: unknown = JSON.parse(json);
    if (!parsed || typeof parsed !== 'object') return;
    data = parsed as Record<string, unknown>;
  } catch {
    return;
  }
  const ev: CoreEvent = { kind, event: typeof data.event === 'string' ? data.event : '', data };
  coreEventTrace.push(ev);
  const same = (e: CoreEvent) => e.kind === ev.kind && e.event === ev.event;
  if (coreEventTrace.filter(same).length > CORE_EVENT_TRACE_MAX)
    coreEventTrace.splice(coreEventTrace.findIndex(same), 1);
  if (typeof window !== 'undefined') exposeDebug('__gsCoreEvents', coreEventTrace);
  routeCoreEvent(ev);
  for (const cb of coreEventListeners) cb(ev);
}

const num = (v: unknown): number => (typeof v === 'number' ? v : 0);

// What the page does with each event the core emits (docs/guide/web.md,
// "Events from the core").
function routeCoreEvent(ev: CoreEvent): void {
  const d = ev.data;
  const job = jobOf(d);
  switch (`${ev.kind}:${ev.event}`) {
    case 'state:mode_started':
      handleRunStateChange(true);
      break;
    case 'state:mode_ended':
      handleRunStateChange(false);
      break;
    case 'state:power':
      // The machine switched its own supply off (the Lisa's OS through the
      // COPS) or was switched on again: the status bar says "Powered off"
      // until machine.power.on (or a restart) brings it back.
      if (d.state === 'off') {
        isRunningUI = false;
        machine.poweredOff = true;
        if (machine.status === 'running') machine.status = 'paused';
      } else if (d.state === 'on') {
        machine.poweredOff = false;
      }
      break;
    case 'state:pacing': {
      // Set from anywhere: the toolbar, the Terminal, the System view
      const mode = (Object.keys(CORE_MODE) as SchedulerMode[]).find((m) => CORE_MODE[m] === d.mode);
      if (mode && mode !== machine.scheduler) setSchedulerMode(mode);
      break;
    }
    case 'state:speed':
      setCpuSpeed(num(d.x256) / 256);
      break;
    case 'state:screen':
      if (d.present === false) handleNoDisplay(typeof d.why === 'string' ? d.why : '');
      else handleScreenResize(num(d.width), num(d.height), num(d.par_w), num(d.par_h));
      break;
    case 'state:renderer':
      handleRendererFailure(
        typeof d.status === 'string' ? d.status : '',
        typeof d.detail === 'string' ? d.detail : '',
      );
      break;
    case 'state:perf_every':
      for (const cb of perfEveryListeners) cb(num(d.seconds));
      break;
    case 'state:perf':
      setPerfStats(
        num(d.mips),
        num(d.tps),
        {
          tickMaxMs: num(d.tick_max_ms),
          tickP50Ms: num(d.tick_p50_ms),
          pollMaxMs: num(d.poll_max_ms),
        },
        {
          engine:
            d.engine === 'interpreter' || d.engine === 'predecoded' || d.engine === 'jit'
              ? d.engine
              : '',
          jitPct: num(d.jit_pct),
          jitSupervisor: d.jit_sup === true,
          jitRegions: num(d.jit_regions),
          jitKb: num(d.jit_kb),
          ppc: d.ppc === true,
        },
      );
      break;
    case 'state:recorder':
      // The screen recorder's state: the toolbar button and the status bar
      // follow it, and a finished recording's files are offered.
      applyRecorderEvent(d);
      break;
    case 'notify:floppy':
      onFloppyDriveChange(num(d.drive), d.present === true);
      break;
    case 'notify:media':
      onScsiMediaChange(typeof d.path === 'string' ? d.path : '', num(d.id), d.present === true);
      break;
    case 'notify:drive_activity':
      setDriveActivity(num(d.kind), num(d.state));
      break;
    case 'notify:checkpoint_saved':
      setCheckpointSaved(num(d.elapsed_ms));
      break;
    case 'notify:checkpoint_auto':
      setCheckpointAuto(
        d.on === true,
        d.large_ram === true,
        num(d.limit_mb) || 128,
        d.attached === true,
      );
      break;
    case 'notify:checkpoint_failed':
      // An autosave that did not happen; once per run of failures.
      noteCheckpointFailed(typeof d.error === 'string' ? d.error : '');
      break;
    case 'notify:printer_status':
      if (typeof d.status === 'string')
        setPrinterStatus(
          d.status,
          typeof d.printer === 'string' && d.printer ? d.printer : 'LaserWriter',
        );
      break;
    case 'log:print':
      // The text of a record of a class with stdout on: the console shows it.
      if (typeof d.line === 'string') routeLogPrint(d.line);
      break;
    case 'log:output':
      // A job's printed text, in order: the console shows it.
      if (typeof d.text === 'string') routeConsole({ kind: 'output', text: d.text, job });
      break;
    case 'notify:download_chunk':
      onDownloadChunk(d);
      break;
    case 'notify:afp_remote_request':
      // A remote AFP volume needs a listing or a file (bus/remoteAfp.ts).
      remoteRequestHandler?.(d);
      break;
    // Annotation records in a job's stream, at the positions they describe:
    // the console turns the text around them into value / error entries.
    case 'log:value_begin':
      if (job !== null) routeConsole({ kind: 'value_begin', job });
      break;
    case 'log:value':
      if (job !== null)
        routeConsole({ kind: 'value', job, json: d.truncated ? undefined : d.json });
      break;
    case 'log:error':
      if (job !== null && Array.isArray(d.lines))
        routeConsole({
          kind: 'error',
          job,
          lines: (d.lines as unknown[]).map((l) => String(l)),
          truncated: d.truncated === true,
        });
      break;
    default:
      break;
  }
}

// Who answers the core's remote AFP requests: bus/remoteAfp.ts, once it has
// put its servers on the network (it then also answers the requests made
// before).  Set from there rather than imported here, so this module does
// not pull the upload path in.
let remoteRequestHandler: ((d: Record<string, unknown>) => void) | null = null;
export function setRemoteRequestHandler(fn: ((d: Record<string, unknown>) => void) | null): void {
  remoteRequestHandler = fn;
}

// The job id of a job-stream record, when it carries one.
function jobOf(d: Record<string, unknown>): number | null {
  return typeof d.id === 'number' ? d.id : null;
}

// --- C→JS push callbacks -----------------------------------------------

function handleRunStateChange(running: boolean): void {
  const r = Boolean(running);
  if (r === isRunningUI) return;
  isRunningUI = r;
  // Don't clobber 'stopped' / 'no-machine' here; only mirror running↔paused
  // when we know a machine is live.
  if (r) machine.status = 'running';
  else if (machine.status === 'running') machine.status = 'paused';
}

// After a restore: the restored machine is live, running or paused as it was
// saved, and a restore sends no mode edge to mirror.  boot.ts reads the
// core's run state and sets it here and in machine.status together
// (handleRunStateChange alone would leave 'no-machine' in place).
export function setRunStateMirror(running: boolean): void {
  isRunningUI = running;
}

// The display's geometry, from the core's `screen` event: sent when the shape
// changes and once when a machine is attached, so the page's copy is the only
// one and is never seeded by a read.
function handleScreenResize(w: number, h: number, parW: number, parH: number): void {
  machine.screen.present = true;
  machine.screen.why = '';
  // A display whose mode is not set yet: the last shape stays
  if (!w || !h) return;
  machine.screen.width = w | 0;
  machine.screen.height = h | 0;
  // Pixel aspect ratio (display pixel width:height). 0 => square 1:1.
  machine.screen.parW = parW | 0 || 1;
  machine.screen.parH = parH | 0 || 1;
}

// The machine has no display (the same event with `present: false`): the
// page shows a placeholder, with the core's reason when it gave one.  The
// last shape is kept, so the area does not jump.
function handleNoDisplay(why: string): void {
  machine.screen.present = false;
  machine.screen.why = why;
}

// --- Module access for upload pipeline (FS writes to /tmp) -------------

export function getModule(): EmscriptenModule | null {
  return Module;
}

// The WebGPU device went away after startup: answer "no GPU" from now on,
// so a Voodoo2 created later picks the thread backend at once instead of
// waiting out an attach the page can no longer serve.
export function setGpuUnavailable(): void {
  mailbox?.setGpuAvailable(false);
}

// The wasm memory as a worker is handed it: the shared Memory when the
// build exposes it, else the heap's buffer.  Null before the module loads.
export function getWasmMemory(): WebAssembly.Memory | ArrayBufferLike | null {
  if (!Module) return null;
  return Module.wasmMemory ?? Module.HEAPU8.buffer;
}

// The heap's buffer as it is NOW.  Under ALLOW_MEMORY_GROWTH with pthreads
// a growth on the emulator thread replaces the buffer before this thread's
// Module.HEAP* views catch up, so a block allocated after a growth is only
// reachable through this.
export function heapBuffer(): ArrayBufferLike | null {
  if (!Module) return null;
  return Module.wasmMemory?.buffer ?? Module.HEAPU8.buffer;
}

// Hand `worker` the shared memory and the address of the control block it
// serves ({type: 'attach', memory, ctrl}); the memory, the address and the
// worker are left on window[debugName] (lib/debugGlobal.ts) for a page
// script to inspect when something stalls.  False (nothing posted) when the
// memory is not shared.
export function attachSharedWorker(worker: Worker, ctrl: number, debugName: string): boolean {
  const memory = getWasmMemory();
  if (!(memory instanceof WebAssembly.Memory) && !(memory instanceof SharedArrayBuffer))
    return false;
  exposeDebug(debugName, { memory, ctrl, worker });
  worker.postMessage({ type: 'attach', memory, ctrl });
  return true;
}

// Fresh heap views for direct shared-memory writers (the camera frame
// transport). Fetched per use — under ALLOW_MEMORY_GROWTH the underlying
// buffer can be replaced, so callers must never cache these.  Views over
// the current buffer (heapBuffer) when Module.HEAP* still show an older one.
let grownViews: { u8: Uint8Array; i16: Int16Array; i32: Int32Array } | null = null;
export function getModuleHeap(): { u8: Uint8Array; i16: Int16Array; i32: Int32Array } | null {
  if (!Module || !moduleReady) return null;
  const buf = heapBuffer()!;
  if (Module.HEAPU8.buffer === buf)
    return { u8: Module.HEAPU8, i16: Module.HEAP16, i32: Module.HEAP32 };
  if (grownViews?.u8.buffer !== buf)
    grownViews = { u8: new Uint8Array(buf), i16: new Int16Array(buf), i32: new Int32Array(buf) };
  return grownViews;
}

// --- Lifecycle wrappers --------------------------------------------------

// Toggle the Caps Lock latch: UI state plus an immediate push to the live
// machine (down latches, up releases). The latch is re-asserted after every
// boot/restart, which is how Copland D11E4's diverted boot is reached from
// the UI: turn the latch on, then Restart (or boot the machine).
export async function setCapsLock(on: boolean): Promise<void> {
  machine.capsLock = on;
  if (!isModuleReady() || machine.status === 'no-machine') return;
  const r = await gsEval(on ? 'machine.input.keyboard.down' : 'machine.input.keyboard.up', [
    'capslock',
  ]);
  if (!gsOk(r)) showNotification(`Caps Lock: ${gsReason(r)}`, 'warning');
}

// The status bar's engine menu: the CPU engine the next instructions run on.
// `jit-kernel` translates the PowerPC kernel's code too (jit.supervisor).
// The perf push that follows reports what the core then runs.
export type CpuEngineChoice = 'interpreter' | 'predecoded' | 'jit' | 'jit-kernel';
export async function setCpuEngine(choice: CpuEngineChoice): Promise<void> {
  if (!isModuleReady() || machine.status === 'no-machine') return;
  const steps: [string, number][] =
    choice === 'interpreter'
      ? [['predecode.enabled', 0]]
      : choice === 'predecoded'
        ? [
            ['predecode.enabled', 1],
            ['jit.enabled', 0],
          ]
        : [
            ['predecode.enabled', 1],
            ['jit.supervisor', choice === 'jit-kernel' ? 1 : 0],
            ['jit.enabled', 1],
          ];
  for (const [path, value] of steps) {
    const r = await gsEval(path, [value]);
    if (!gsOk(r)) {
      showNotification(`CPU engine: ${gsReason(r)}`, 'warning');
      return;
    }
  }
  machine.engine = choice === 'jit-kernel' ? 'jit' : choice;
  machine.jitSupervisor = choice === 'jit-kernel';
  if (choice !== 'jit' && choice !== 'jit-kernel') machine.jitPct = 0;
}

export async function pauseEmulator(): Promise<void> {
  const res = await gsEval('machine.scheduler.stop');
  // On success the mode_ended event reflects the new state.
  if (!gsOk(res)) showNotification(`Could not pause: ${gsReason(res)}`, 'error');
}

export async function resumeEmulator(): Promise<void> {
  const res = await gsEval('machine.scheduler.run');
  if (!gsOk(res)) showNotification(`Could not resume: ${gsReason(res)}`, 'error');
}

// UI mode name → core `pacing.mode` value.
export const CORE_MODE: Record<SchedulerMode, string> = {
  live: 'paced',
  accel: 'accelerated',
  turbo: 'turbo',
};

// Push a pacing-mode change to the core and mirror it into UI state. The
// toolbar buttons route through here so they actually reach the scheduler
// (the pre-two-modes buttons only flipped local UI state). `pacing` is the
// host's setting: it takes a mode with no machine running, and every machine
// runs under it.
export async function applySchedulerMode(mode: SchedulerMode): Promise<void> {
  const res = await gsEval('pacing.mode', [CORE_MODE[mode]]);
  if (!gsOk(res)) {
    showNotification(`Could not change the speed: ${gsReason(res)}`, 'warning');
    return;
  }
  setSchedulerMode(mode);
}

// Save State button path. Writes to /tmp/saved-state-<ts>.bin, then triggers
// a browser download via the C-side `download` shell command.

// Measurement builds only (VITE_GS_MEASURE=1 at build time): the
// checkpoint-stall spec probes request latency through the page's own
// gsEval.  Not a shipped surface -- the typed UI path to the object model is
// the terminal (tests/e2e/README.md).
if (import.meta.env.VITE_GS_MEASURE && typeof window !== 'undefined')
  (window as unknown as { __gsEval?: unknown }).__gsEval = gsEval;
