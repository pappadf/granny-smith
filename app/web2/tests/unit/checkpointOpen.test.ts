// Welcome's "Open Checkpoint...": a picked file that carries the checkpoint
// signature is staged through the transfer window and loaded, then the staging
// copy removed; anything else is refused by name without touching the core.
import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest';
import { bridge } from '../helpers/bridgeMock';

const heap = { u8: new Uint8Array(1 << 16), i16: new Int16Array(1), i32: new Int32Array(1) };
// The core's start-up: ready unless a test holds it back.
const core = vi.hoisted(() => ({ ready: true, started: Promise.resolve() }));

vi.mock('@/bus/emulator', async () => ({
  ...(await (await import('../helpers/bridgeMock')).emulatorModule()),
  getModuleHeap: () => heap,
  isModuleReady: () => core.ready,
  whenModuleReady: () => core.started,
}));
vi.mock('@/bus/boot', () => ({
  reconcileUiWithMachine: vi.fn(async () => {}),
  prepareFreshMachine: vi.fn(async () => {}),
}));

const { pickAndLoadCheckpoint, acceptFiles } = await import('@/bus/upload');
const { machine } = await import('@/state/machine.svelte');
const { dialogs, answerConfirm } = await import('@/state/dialogs.svelte');
const { toasts, _resetForTests } = await import('@/state/toasts.svelte');
const { reconcileUiWithMachine } = await import('@/bus/boot');

// jsdom's Blob has no arrayBuffer(); the browser's does.
if (!Blob.prototype.arrayBuffer) {
  Blob.prototype.arrayBuffer = function (this: Blob) {
    return new Promise<ArrayBuffer>((resolve) => {
      const r = new FileReader();
      r.onload = () => resolve(r.result as ArrayBuffer);
      r.readAsArrayBuffer(this);
    });
  };
}

// The OS dialog, answered with `file` as soon as the picker opens it.
function pickerAnswers(file: File): void {
  vi.spyOn(HTMLInputElement.prototype, 'click').mockImplementation(function (
    this: HTMLInputElement,
  ) {
    Object.defineProperty(this, 'files', { value: [file] });
    this.dispatchEvent(new Event('change'));
  });
}

const written: string[] = [];

beforeEach(() => {
  bridge.reset();
  _resetForTests();
  written.length = 0;
  bridge.reply('files.xfer_buffer', 1024);
  bridge.reply('files.xfer_size', 4096);
  bridge.reply('files.xfer_write', (args: unknown) => {
    written.push((args as [string])[0]);
    return true;
  });
  bridge.reply('checkpoint.load', true);
  bridge.reply('files.rm', null);
  core.ready = true;
  core.started = Promise.resolve();
});
afterEach(() => vi.restoreAllMocks());

const checkpoint = () =>
  new File([new TextEncoder().encode('GSCHKPT3'), new Uint8Array(100)], 'saved-state-1.bin');

describe('Open Checkpoint...', () => {
  it('stages the file, loads it, removes the staging copy', async () => {
    pickerAnswers(checkpoint());
    await pickAndLoadCheckpoint();
    const staged = written[0];
    expect(staged).toMatch(/^\/opfs\/upload\/\.scratch\/.*saved-state-1\.bin$/);
    const load = bridge.calls.find((c) => c.path === 'checkpoint.load');
    expect(load?.args).toEqual([staged]);
    expect(bridge.calls.find((c) => c.path === 'files.rm')?.args).toEqual([staged]);
    expect(reconcileUiWithMachine).toHaveBeenCalledWith('restore');
    expect(toasts.active.some((t) => /Checkpoint loaded/.test(t.msg))).toBe(true);
  });

  it('a file picked while the core is still starting loads once it is up', async () => {
    let up!: () => void;
    core.ready = false;
    core.started = new Promise((resolve) => (up = resolve));
    pickerAnswers(checkpoint());
    const opening = pickAndLoadCheckpoint();
    await new Promise((r) => setTimeout(r, 0));
    expect(bridge.paths()).toEqual([]);
    core.ready = true;
    up();
    await opening;
    expect(bridge.calls.some((c) => c.path === 'checkpoint.load')).toBe(true);
    expect(toasts.active.some((t) => /Checkpoint loaded/.test(t.msg))).toBe(true);
  });

  it('refuses a file that is not a checkpoint, before touching the core', async () => {
    pickerAnswers(new File([new Uint8Array(64)], 'plus.rom'));
    await pickAndLoadCheckpoint();
    expect(bridge.paths()).toEqual([]);
    expect(toasts.active.some((t) => /not a Granny Smith checkpoint/.test(t.msg))).toBe(true);
  });

  it('a failed load says so', async () => {
    bridge.reply('checkpoint.load', { error: 'wrong machine' });
    pickerAnswers(checkpoint());
    await pickAndLoadCheckpoint();
    expect(
      toasts.active.some((t) => /Could not load the checkpoint .*: wrong machine/.test(t.msg)),
    ).toBe(true);
  });

  // A Save State opened where its ROM is not stored stores the ROM it
  // carries, by content id, like a loaded ROM.
  it('stores the ROM the checkpoint carries when this browser lacks it', async () => {
    const stored = new Set<string>();
    bridge.reply('machine.rom.id', '4d1f8172');
    bridge.reply('machine.rom.name', 'Macintosh Plus');
    bridge.reply('files.path_exists', (args: unknown) => stored.has((args as [string])[0]));
    bridge.reply('machine.rom.save', true);
    bridge.reply('machine.rom.identify', {
      recognised: true,
      supported: true,
      intact: true,
      id: '4d1f8172',
      name: 'Macintosh Plus',
    });
    bridge.reply('files.mkdir', true);
    bridge.reply('files.mv', (args: unknown) => {
      stored.add((args as [string, string])[1]);
      return null;
    });
    pickerAnswers(checkpoint());
    await pickAndLoadCheckpoint();
    const save = bridge.calls.find((c) => c.path === 'machine.rom.save');
    expect(save?.args?.[0]).toMatch(/^\/opfs\/upload\/\.scratch\/.*4d1f8172/);
    const mv = bridge.calls.find((c) => c.path === 'files.mv');
    expect(mv?.args).toEqual([save?.args?.[0], '/opfs/images/rom/4d1f8172']);
    expect(
      toasts.active.some((t) =>
        /Checkpoint loaded .*its ROM \(Macintosh Plus\) is now stored/.test(t.msg),
      ),
    ).toBe(true);
  });

  it('leaves a ROM that is stored already alone', async () => {
    bridge.reply('machine.rom.id', '4d1f8172');
    bridge.reply('files.path_exists', true);
    pickerAnswers(checkpoint());
    await pickAndLoadCheckpoint();
    expect(bridge.paths()).not.toContain('machine.rom.save');
    expect(toasts.active.some((t) => /is now stored/.test(t.msg))).toBe(false);
  });

  it('a file dropped on a live machine loads only once confirmed', async () => {
    machine.status = 'running';
    try {
      const refused = acceptFiles([checkpoint()]);
      await vi.waitFor(() => expect(dialogs.current?.kind).toBe('confirm'));
      answerConfirm(false);
      await refused;
      expect(bridge.paths()).not.toContain('checkpoint.load');
      const taken = acceptFiles([checkpoint()]);
      await vi.waitFor(() => expect(dialogs.current?.kind).toBe('confirm'));
      answerConfirm(true);
      await taken;
      expect(bridge.paths()).toContain('checkpoint.load');
    } finally {
      machine.status = 'no-machine';
    }
  });
});
