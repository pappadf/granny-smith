import { beforeEach, afterEach, describe, expect, it, vi } from 'vitest';

const h = vi.hoisted(() => ({
  gsEval: vi.fn(async () => true),
  notify: vi.fn(() => 7),
  shown: false,
  written: '',
}));
vi.mock('@/bus/emulator', () => ({
  gsEval: h.gsEval,
  gsOk: () => true,
  gsErrorText: String,
  setRemoteRequestHandler: () => {},
}));
vi.mock('@/bus/upload', () => ({
  streamToOpfs: async (_path: string, data: Uint8Array | ReadableStream) => {
    try {
      h.written = await new Response(data as ReadableStream).text();
      return true;
    } catch {
      return false;
    }
  },
}));
vi.mock('@/state/toasts.svelte', () => ({
  showNotification: h.notify,
  toastShown: () => h.shown,
}));

import { onRemoteRequest, SILENCE_MS } from '@/bus/remoteAfp';

let id = 100;
const ask = (op: string, uri: string) => onRemoteRequest({ id: ++id, op, uri, dest: '/d' });
const answers = () =>
  h.gsEval.mock.calls.map((c) => (c as unknown[])[1]) as [number, number, string][];

// A server that sends `chunks`, one every `gap` ms, then ends or stays silent
function server(chunks: string[], gap: number, ends: boolean) {
  return vi.fn(async (_url: string, init: { signal: AbortSignal }) => {
    let i = 0;
    const body = new ReadableStream<Uint8Array>({
      start: (c) => init.signal.addEventListener('abort', () => c.error(new Error('aborted'))),
      pull: async (c) => {
        await new Promise((r) => setTimeout(r, gap));
        if (init.signal.aborted) return;
        if (i < chunks.length) c.enqueue(new TextEncoder().encode(chunks[i++]));
        else if (ends) c.close();
        else await new Promise(() => {});
      },
    });
    return new Response(body);
  });
}

beforeEach(() => {
  vi.useFakeTimers();
  h.gsEval.mockClear();
  h.notify.mockClear();
  h.shown = false;
});
afterEach(() => {
  vi.useRealTimers();
  vi.unstubAllGlobals();
});

describe('a request to archive.org', () => {
  it('that is never answered is given up, with a notice', async () => {
    vi.stubGlobal(
      'fetch',
      vi.fn(
        (_url: string, init: { signal: AbortSignal }) =>
          new Promise((_ok, fail) =>
            init.signal.addEventListener('abort', () => fail(new Error('aborted'))),
          ),
      ),
    );
    ask('list', 'ia:item/quiet');
    await vi.advanceTimersByTimeAsync(SILENCE_MS - 1);
    expect(answers()).toEqual([]);
    await vi.advanceTimersByTimeAsync(1);
    expect(answers()).toEqual([[id, 1, 'archive.org did not answer for 30 seconds']]);
    expect(h.notify).toHaveBeenCalledTimes(1);
  });

  it('may take longer than that while its data keeps coming', async () => {
    vi.stubGlobal('fetch', server(['a', 'b', 'c'], SILENCE_MS - 1000, true));
    ask('fetch', 'ia:file/item/f');
    await vi.advanceTimersByTimeAsync(5 * SILENCE_MS);
    expect(answers()).toEqual([[id, 0, '']]);
    expect(h.written).toBe('abc');
    expect(h.notify).not.toHaveBeenCalled();
  });

  it('that falls silent halfway is given up', async () => {
    vi.stubGlobal('fetch', server(['a'], 10, false));
    ask('fetch', 'ia:file/item/f');
    await vi.advanceTimersByTimeAsync(SILENCE_MS + 100);
    expect(answers()).toEqual([[id, 1, 'archive.org did not answer for 30 seconds']]);
  });

  it('without a network says so once, while the notice is up', async () => {
    vi.stubGlobal('fetch', vi.fn().mockRejectedValue(new TypeError('Failed to fetch')));
    ask('list', 'ia:item/offline');
    await vi.advanceTimersByTimeAsync(1);
    h.shown = true;
    ask('list', 'ia:item/offline');
    await vi.advanceTimersByTimeAsync(1);
    expect(answers().map((a) => a[2])).toEqual([
      'archive.org cannot be reached',
      'archive.org cannot be reached',
    ]);
    expect(h.notify).toHaveBeenCalledTimes(1);
    expect((h.notify.mock.calls[0] as unknown[])[0]).toContain('a folder could not be opened');
  });
});
