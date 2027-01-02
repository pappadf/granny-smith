// The console state: each createConsole() is independent, runs its queue
// one job at a time, and dispose() stops it for good -- the model's frame
// cancelled, a job in flight finishing without touching the state.
import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest';

const runs: string[] = [];
let release: (() => void) | null = null;
let failWith: string | null = null;
// machine.scheduler.running after a line, and what Ctrl-C did.
let schedRunning: boolean | null = null;
let interruptDid = 'nothing';
// Who listens for the core's events.
const listeners = new Set<(ev: unknown) => void>();
const adoptTypedMachine = vi.hoisted(() => vi.fn(async () => {}));

vi.mock('@/bus/boot', () => ({ adoptTypedMachine }));
vi.mock('@/bus/emulator', () => ({
  getRuntimePrompt: () => 'gs>',
  isModuleReady: () => true,
  whenModuleReady: async () => {},
  shellInterrupt: async () => interruptDid,
  onCoreEvent: (cb: (ev: unknown) => void) => {
    listeners.add(cb);
    return () => listeners.delete(cb);
  },
  // shell.highlight: the first word is a method.
  gsEval: async (path: string, args: unknown[]) =>
    path === 'shell.highlight'
      ? [{ start: 0, end: String(args[0]).indexOf(' '), class: 'method' }]
      : path === 'machine.scheduler.running'
        ? schedRunning
        : null,
  gsEvalLine: async (line: string) => {
    runs.push(line);
    await new Promise<void>((r) => (release = r));
    return failWith;
  },
}));

import { createConsole, type Console } from '@/state/console.svelte';
import { machine } from '@/state/machine.svelte';

const nextFrame = () => new Promise((r) => requestAnimationFrame(() => r(null)));
const texts = (c: Console) => c.state.entries.map((e) => [e.kind, e.text]);

let c: Console;
beforeEach(() => {
  runs.length = 0;
  release = null;
  failWith = null;
  schedRunning = null;
  interruptDid = 'nothing';
  machine.status = 'no-machine';
  machine.poweredOff = false;
  c = createConsole();
});
afterEach(() => c.dispose());

describe('createConsole', () => {
  it('instances do not share entries or queues', async () => {
    const other = createConsole();
    c.notice('mine');
    await nextFrame();
    expect(texts(c)).toEqual([['text', 'mine']]);
    expect(texts(other)).toEqual([]);
    other.dispose();
  });

  it('runs submissions in order and reports each job done', async () => {
    const done = vi.fn();
    c.onJobDone(done);
    c.submit('echo one');
    c.submit('echo two');
    await vi.waitFor(() => expect(runs).toEqual(['echo one']));
    expect(c.state.queued).toBe(1);
    expect(c.state.runningSince).not.toBeNull();
    release?.();
    await vi.waitFor(() => expect(runs).toEqual(['echo one', 'echo two']));
    release?.();
    await vi.waitFor(() => expect(done).toHaveBeenCalledTimes(2));
    expect(c.state.runningSince).toBeNull();
    expect(c.state.prompt).toBe('gs>');
    await nextFrame();
    expect(texts(c)).toEqual([
      ['command', 'echo one'],
      ['command', 'echo two'],
    ]);
  });

  it('a line run before its colours came back gets them (S1018-78)', async () => {
    const own = [{ from: 0, to: 4, cls: 'keyword' }];
    c.submit('echo "fast" 42');
    c.submit('echo two', own);
    await vi.waitFor(() => expect(runs).toEqual(['echo "fast" 42']));
    release?.();
    await vi.waitFor(() => expect(runs).toEqual(['echo "fast" 42', 'echo two']));
    release?.();
    await nextFrame();
    const spans = c.state.entries.filter((e) => e.kind === 'command').map((e) => e.spans);
    expect(spans).toEqual([[{ from: 0, to: 4, cls: 'method' }], own]);
  });

  it('shows why a line failed when the core did not print it', async () => {
    failWith = 'mailbox request failed: lost';
    c.submit('echo one');
    await vi.waitFor(() => expect(runs).toEqual(['echo one']));
    release?.();
    await vi.waitFor(() => expect(c.state.runningSince).toBeNull());
    await nextFrame();
    expect(texts(c)).toEqual([
      ['command', 'echo one'],
      ['text', 'Command failed: mailbox request failed: lost'],
    ]);
  });

  it('dispose cancels the pending frame', async () => {
    const cancel = vi.spyOn(globalThis, 'cancelAnimationFrame');
    c.notice('never shown');
    c.dispose();
    expect(cancel).toHaveBeenCalled();
    cancel.mockRestore();
    await nextFrame();
    expect(texts(c)).toEqual([]);
    c.model.push({ kind: 'print', line: 'late' });
    await nextFrame();
    expect(texts(c)).toEqual([]);
  });

  it('a job in flight at dispose ends without touching the state', async () => {
    const done = vi.fn();
    c.onJobDone(done);
    c.submit('echo one');
    c.submit('echo two');
    await vi.waitFor(() => expect(runs).toEqual(['echo one']));
    const since = c.state.runningSince;
    c.dispose();
    release?.();
    await new Promise((r) => setTimeout(r, 10));
    expect(runs).toEqual(['echo one']);
    expect(done).not.toHaveBeenCalled();
    expect(c.state.runningSince).toBe(since);
    c.submit('echo three');
    expect(runs).toEqual(['echo one']);
  });

  it('interrupt drops the queue and says when there is nothing to stop', async () => {
    c.submit('echo one');
    c.submit('echo two');
    await vi.waitFor(() => expect(runs).toEqual(['echo one']));
    await c.interrupt();
    expect(c.state.queued).toBe(0);
    release?.();
    await nextFrame();
    expect(texts(c)).toContainEqual([
      'text',
      '^C  (nothing to interrupt; Pause stops the machine)',
    ]);
    expect(runs).toEqual(['echo one']);
  });

  // Decision 21: a side effect that pauses the machine is said, not silent.
  it('says when a line left a running machine paused', async () => {
    machine.status = 'running';
    schedRunning = false;
    c.submit('reset');
    await vi.waitFor(() => expect(runs).toEqual(['reset']));
    release?.();
    await vi.waitFor(() =>
      expect(texts(c)).toContainEqual(['text', 'machine paused — run to continue']),
    );
  });

  it('a line that put a machine in, from Home too, has the page show it', async () => {
    schedRunning = false;
    c.submit('machine.boot model=plus');
    await vi.waitFor(() => expect(runs).toHaveLength(1));
    for (const l of listeners) l({ kind: 'state', event: 'machine_booted' });
    release?.();
    await vi.waitFor(() =>
      expect(texts(c)).toContainEqual(['text', 'machine paused — run to continue']),
    );
    expect(adoptTypedMachine).toHaveBeenCalledTimes(1);
    expect(listeners.size).toBe(0);
  });

  it('says nothing for a line that asked to stop, or a machine left running', async () => {
    machine.status = 'running';
    schedRunning = false;
    c.submit('stop');
    await vi.waitFor(() => expect(runs).toEqual(['stop']));
    release?.();
    schedRunning = true;
    c.submit('reset');
    await vi.waitFor(() => expect(runs).toEqual(['stop', 'reset']));
    release?.();
    await nextFrame();
    await nextFrame();
    expect(texts(c).map((t) => t[1])).not.toContain('machine paused — run to continue');
  });

  it("Ctrl-C that stops the terminal's run says so", async () => {
    interruptDid = 'stopped';
    await c.interrupt();
    await nextFrame();
    expect(texts(c)).toContainEqual(['text', '^C  break (paused)']);
  });

  it('run answers the error its job printed, or null', async () => {
    const bad = c.run('machine.cpu.d0 = zzz');
    await vi.waitFor(() => expect(runs).toEqual(['machine.cpu.d0 = zzz']));
    c.model.push({ kind: 'job_start', job: 7 });
    c.model.push({ kind: 'error', job: 7, lines: ['machine.cpu.d0 must be uint, got string'] });
    c.model.push({ kind: 'job_end', job: 7 });
    release?.();
    expect(await bad).toBe('machine.cpu.d0 must be uint, got string');
    const good = c.run('machine.cpu.d0 = 1 + 1');
    await vi.waitFor(() => expect(runs).toHaveLength(2));
    release?.();
    expect(await good).toBeNull();
  });
});
