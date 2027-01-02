// The Terminal console's state, outliving the component: the entry list
// (lib/consoleModel fed by bus/logSink's records), the queue of submitted
// input, and the job it runs.  ConsoleView.svelte renders it; SYSTEM echoes
// into it (consoleEcho).
//
// Submitting queues the text; the queue runs one script job at a time
// (gsEvalLine), so what is typed while a command runs is run after it, in
// order.  The `command` entry is added when its job starts, so each
// command's output follows it.
//
// The app's console is created when this module loads, so no record the
// core sends before the Terminal first opens is lost.  Tests build their
// own with createConsole().

import { ConsoleModel, type ConsoleEntry } from '@/lib/consoleModel';
import { bumpImagesRevision } from '@/state/images.svelte';
import { loadHighlight, type HlSpan } from '@/lib/highlight';
import { machine } from '@/state/machine.svelte';
import {
  gsEval,
  gsEvalLine,
  getRuntimePrompt,
  isModuleReady,
  onCoreEvent,
  whenModuleReady,
  shellInterrupt,
} from '@/bus/emulator';

// A line that stops the machine on purpose: `stop`, `machine.scheduler.stop`.
const STOP_LINE = /(^|[^\w.])(stop|machine\.scheduler\.stop)\b/;

export interface ConsoleState {
  entries: readonly ConsoleEntry[];
  prompt: string;
  // When the running job started (ms, performance.now()), or null.
  runningSince: number | null;
  // Submissions waiting behind the running one.
  queued: number;
}

export interface Console {
  readonly state: ConsoleState;
  readonly model: ConsoleModel;
  // Queue `text`; `spans` are the input's syntax colours for it, kept on
  // its command entry.
  submit(text: string, spans?: readonly HlSpan[]): void;
  // Queue `text` like submit; resolves when its job is over, to why it
  // failed (the error it printed, or a transport failure), or null.
  run(text: string): Promise<string | null>;
  // Ctrl+C without a selection.
  interrupt(): Promise<void>;
  // A line of the console's own (a notice, not the core's output).
  notice(text: string): void;
  // The prompt from the last job's result.
  refreshPrompt(): void;
  // Called after every job; returns the unsubscribe.
  onJobDone(cb: () => void): () => void;
  // Drops the queue and the listeners, cancels the model's frame; a job
  // in flight finishes without touching the state.
  dispose(): void;
}

const hasFrame = typeof requestAnimationFrame === 'function';
const frame = (fn: () => void): number =>
  hasFrame ? requestAnimationFrame(() => fn()) : (setTimeout(fn, 16) as unknown as number);
const cancelFrame = (id: number): void => (hasFrame ? cancelAnimationFrame(id) : clearTimeout(id));

export function createConsole(): Console {
  // The entry list is replaced whole each frame, never changed in place: not
  // a deep proxy, which would cost thousands of signals a frame.
  let entries = $state.raw<readonly ConsoleEntry[]>([]);
  const state = $state({
    get entries(): readonly ConsoleEntry[] {
      return entries;
    },
    prompt: '',
    runningSince: null as number | null,
    queued: 0,
  });
  const model = new ConsoleModel({
    schedule: frame,
    cancel: cancelFrame,
    onFlush: (list) => (entries = list),
  });
  const queue: Array<{
    text: string;
    spans?: readonly HlSpan[];
    done?: (failed: string | null) => void;
  }> = [];
  let jobDone: Array<() => void> = [];
  let pumping = false;
  let disposed = false;

  function refreshPrompt(): void {
    state.prompt = getRuntimePrompt() ?? '';
  }

  function notice(text: string): void {
    model.push({ kind: 'print', line: text });
  }

  // A line that left a running machine paused says so (reset, restart and
  // quit can, as a side effect): the screen would otherwise just freeze.
  // Not for a line that asked for it (stop), nor a machine that switched
  // itself off (the status bar says "Powered off").
  async function notePaused(text: string): Promise<void> {
    if (STOP_LINE.test(text) || machine.poweredOff) return;
    if ((await gsEval('machine.scheduler.running')) === false)
      notice('machine paused — run to continue');
  }

  async function pump(): Promise<void> {
    if (pumping) return;
    pumping = true;
    try {
      while (queue.length && !disposed) {
        if (!isModuleReady()) await whenModuleReady();
        if (disposed) return;
        const { text, spans, done } = queue.shift()!;
        state.queued = queue.length;
        // Submitted before the input's colours came back (typed and run at
        // once, pasted and run): ask for them now.
        const hl = spans ?? (text.trim() === 'clear' ? undefined : await loadHighlight(text));
        if (disposed) return;
        model.command(text, hl);
        // `clear` is the console's own: no round trip.
        if (text.trim() === 'clear') {
          model.clear();
          done?.(null);
          continue;
        }
        const from = model.mark();
        state.runningSince = performance.now();
        const wasRunning = machine.status === 'running';
        let replaced = false;
        const unsubscribe = onCoreEvent((ev) => {
          if (ev.kind === 'state' && ev.event === 'machine_booted') replaced = true;
        });
        const failed = await gsEvalLine(text).finally(unsubscribe);
        if (disposed) return;
        if (failed) notice(`Command failed: ${failed}`);
        state.runningSince = null;
        done?.(failed ?? (model.errorsSince(from) || null));
        // Loaded when needed: bus/boot imports the bridge, which imports this.
        if (replaced) await (await import('@/bus/boot')).adoptTypedMachine();
        if (wasRunning || replaced) await notePaused(text);
        if (disposed) return;
        refreshPrompt();
        // A line that may have changed the stored files (files.create, cp,
        // rm, …) re-scans the Images panel, which otherwise kept its old
        // listing until it was reopened.
        if (/\b(files\.|cp|mv|rm|mkdir)\b|\/opfs\/images/.test(text)) bumpImagesRevision();
        for (const cb of jobDone) cb();
      }
    } finally {
      pumping = false;
    }
  }

  return {
    state,
    model,
    refreshPrompt,
    notice,
    submit(text, spans) {
      if (disposed || !text.trim()) return;
      queue.push({ text, spans });
      state.queued = queue.length;
      void pump();
    },
    run(text) {
      if (disposed || !text.trim()) return Promise.resolve(null);
      return new Promise((done) => {
        queue.push({ text, done });
        state.queued = queue.length;
        void pump();
      });
    },
    // Drop the type-ahead, then cancel the running job, else stop a run
    // this console started; otherwise say so.
    async interrupt() {
      queue.length = 0;
      state.queued = 0;
      if (!isModuleReady()) return;
      try {
        const did = await shellInterrupt();
        if (did === 'nothing') notice('^C  (nothing to interrupt; Pause stops the machine)');
        // A run the terminal started (its `run`) was stopped: say so, as
        // Ctrl-C meant to copy would otherwise pause the machine silently.
        else if (did === 'stopped') notice('^C  break (paused)');
      } catch (err) {
        notice(`Interrupt failed: ${err instanceof Error ? err.message : String(err)}`);
      }
    },
    onJobDone(cb) {
      jobDone.push(cb);
      return () => {
        jobDone = jobDone.filter((f) => f !== cb);
      };
    },
    dispose() {
      disposed = true;
      queue.length = 0;
      jobDone = [];
      model.dispose();
    },
  };
}

// The app's console.
export const appConsole = createConsole();

// A statement another surface ran on the user's behalf (dimmed).
export function consoleEcho(text: string): void {
  appConsole.model.echo(text);
}

export function consoleSubmit(text: string, spans?: readonly HlSpan[]): void {
  appConsole.submit(text, spans);
}

// Run a statement in the Terminal on another surface's behalf, and answer
// why it failed (null when it did not): SYSTEM shows it at the field.
export function consoleRun(text: string): Promise<string | null> {
  return appConsole.run(text);
}

// Called after every console job (SYSTEM re-reads what it shows).
export function onConsoleJobDone(cb: () => void): () => void {
  return appConsole.onJobDone(cb);
}
