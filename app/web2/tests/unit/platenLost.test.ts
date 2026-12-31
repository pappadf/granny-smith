// The LaserWriter's interpreter worker that cannot be loaded, or dies: the
// page says so at once, tells the core through the ring's status word, and
// starts a new worker when the core asks again.
import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest';

const { heap, attachSharedWorker } = vi.hoisted(() => ({
  heap: new SharedArrayBuffer(4096),
  attachSharedWorker: vi.fn(() => true),
}));
vi.mock('@/bus/emulator', () => ({
  attachSharedWorker,
  getModule: () => ({}),
  heapBuffer: () => heap,
}));

import { onPrinterAttach } from '@/printer/platen';
import { C_STATUS, STATUS_LOST } from '@/printer/platenProtocol';
import { toasts, _resetForTests } from '@/state/toasts.svelte';

const CTRL = 64;
const status = () => new Int32Array(heap, CTRL)[C_STATUS];
const toastText = () => [...toasts.active, ...toasts.queued].map((t) => t.msg);

class FakeWorker {
  static all: FakeWorker[] = [];
  onmessage: ((ev: { data: unknown }) => void) | null = null;
  onerror: ((ev: { message: string }) => void) | null = null;
  terminate = vi.fn();
  postMessage = vi.fn();
  constructor() {
    FakeWorker.all.push(this);
  }
}

beforeEach(() => {
  FakeWorker.all = [];
  new Int32Array(heap).fill(0);
  attachSharedWorker.mockClear();
  _resetForTests();
  vi.stubGlobal('Worker', FakeWorker);
  vi.spyOn(console, 'warn').mockImplementation(() => {});
});
afterEach(() => vi.unstubAllGlobals());

describe('the interpreter worker', () => {
  it('that cannot be loaded is reported, and the next request starts another', () => {
    onPrinterAttach(CTRL, '1.0');
    FakeWorker.all[0].onerror!({ message: '' });
    expect(toastText().some((m) => /LaserWriter interpreter unavailable/.test(m))).toBe(true);
    expect(status()).toBe(STATUS_LOST);

    onPrinterAttach(CTRL, '1.0');
    expect(FakeWorker.all.length).toBe(2);
    FakeWorker.all[1].onmessage!({ data: { type: 'ready' } });
    expect(attachSharedWorker).toHaveBeenCalledWith(FakeWorker.all[1], CTRL, '__platen');
  });

  it('that was replaced is not heard any more', () => {
    onPrinterAttach(CTRL, '1.0');
    onPrinterAttach(CTRL, '1.0');
    expect(FakeWorker.all[0].terminate).toHaveBeenCalled();
    FakeWorker.all[0].onmessage!({ data: { type: 'lost', reason: 'late' } });
    expect(toastText()).toEqual([]);
    expect(status()).toBe(0);
  });

  it('says when an error ended the job, and offers what there is', () => {
    URL.createObjectURL = () => 'blob:doc';
    URL.revokeObjectURL = () => {};
    onPrinterAttach(CTRL, '1.0');
    const EMPTY = new Uint8Array(0);
    const say = (doc: object) =>
      FakeWorker.all[0].onmessage!({
        data: { type: 'document', jobId: 1, title: 'Two', name: '1-Two.pdf', pdf: EMPTY, ...doc },
      });
    const error = 'PostScript error: undefined in nosuchoperator';
    say({ pages: 0, error });
    expect(toastText()).toEqual([`Not printed: Two — ${error}`]);
    say({ pages: 2, error });
    expect(toastText()[1]).toBe(`Printed only in part: Two — ${error}`);
    expect(toasts.active[1].actions?.map((a) => a.label)).toEqual(['Open', 'Save']);
    say({ pages: 2 });
    expect(toastText()).toContain('Printed: Two');
  });
});
