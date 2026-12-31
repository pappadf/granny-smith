// A connected microphone that goes away while the guest records
// (state/microphone.svelte.ts): by the toolbar toggle, or because its host
// track ended.
import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest';

const heap = vi.hoisted(() => {
  const buf = new SharedArrayBuffer(65536);
  return {
    i32: new Int32Array(buf),
    i16: new Int16Array(buf),
    u8: new Uint8Array(buf),
  };
});
const gsEval = vi.hoisted(() =>
  vi.fn<(path: string, args?: unknown[]) => Promise<null>>(async () => null),
);
vi.mock('@/bus/emulator', () => ({ gsEval, getModuleHeap: () => heap }));

import { MIC_MAGIC, MIC_VERSION, MIC_W_CONNECTED, MIC_W_RING_LEN } from '@/bus/shmLayout';
import {
  microphone,
  onAudioInReady,
  onAudioInState,
  setMicrophoneDevice,
  setMicrophoneEnabled,
} from '@/state/microphone.svelte';
import { machine } from '@/state/machine.svelte';
import { toasts, _resetForTests as resetToasts, dismissToast } from '@/state/toasts.svelte';

const SHM = 1024;
const connected = () => heap.i32[(SHM >> 2) + MIC_W_CONNECTED];
const all = () => [...toasts.active, ...toasts.queued];
const lost = () => all().filter((t) => /disconnected while the Mac is recording/.test(t.msg));
const flush = async () => {
  for (let i = 0; i < 4; i++) await new Promise((r) => setTimeout(r, 0));
};

// A MediaStreamTrack: stop() ends it without an event, the host ends it with one.
class FakeTrack extends EventTarget {
  label = 'Fake microphone';
  enabled = true;
  muted = false;
  readyState = 'live';
  getSettings = () => ({});
  stop(): void {
    this.readyState = 'ended';
  }
  hostEnds(): void {
    this.readyState = 'ended';
    this.dispatchEvent(new Event('ended'));
  }
  setMuted(muted: boolean): void {
    this.muted = muted;
    this.dispatchEvent(new Event(muted ? 'mute' : 'unmute'));
  }
}
let tracks: FakeTrack[] = [];
const track = () => tracks[tracks.length - 1];

let contexts: FakeContext[] = [];
let moduleGate: Promise<void> | null = null;
const fakeNode = () => ({ connect() {}, disconnect() {}, gain: { value: 1 } });
class FakeContext {
  sampleRate = 48000;
  state = 'running';
  destination = {};
  audioWorklet = {
    addModule: async () => {
      if (moduleGate) await moduleGate;
    },
  };
  constructor() {
    contexts.push(this);
  }
  resume = async () => {};
  close = async () => {
    this.state = 'closed';
  };
  createGain = fakeNode;
  createMediaStreamSource = fakeNode;
}
class FakeWorkletNode {
  port = { onmessage: null };
  connect(): void {}
  disconnect(): void {}
}

beforeEach(async () => {
  tracks = [];
  contexts = [];
  moduleGate = null;
  heap.i32[SHM >> 2] = MIC_MAGIC;
  heap.i32[(SHM >> 2) + 1] = MIC_VERSION;
  heap.i32[(SHM >> 2) + MIC_W_RING_LEN] = 1024;
  onAudioInReady(SHM);
  vi.stubGlobal('AudioContext', FakeContext);
  vi.stubGlobal('AudioWorkletNode', FakeWorkletNode);
  vi.spyOn(console, 'log').mockImplementation(() => {});
  Object.defineProperty(navigator, 'mediaDevices', {
    configurable: true,
    value: {
      enumerateDevices: async () => [],
      getUserMedia: vi.fn(async () => {
        const t = new FakeTrack();
        tracks.push(t);
        return { getTracks: () => [t], getAudioTracks: () => [t] };
      }),
    },
  });
  resetToasts();
  machine.audioIn = true;
  await setMicrophoneEnabled(true);
  onAudioInState(true);
  await flush();
  expect(microphone.live).toBe(true);
  expect(connected()).toBe(1);
  expect(all()).toHaveLength(0);
});

afterEach(async () => {
  onAudioInState(false);
  await setMicrophoneEnabled(false);
  microphone.deviceId = '';
  await flush();
  vi.unstubAllGlobals();
  vi.restoreAllMocks();
});

function expectDisconnected(): void {
  expect(microphone.enabled).toBe(false);
  expect(microphone.live).toBe(false);
  expect(connected()).toBe(0);
  expect(gsEval.mock.lastCall?.[1]).toEqual(['none']);
  expect(tracks.every((t) => t.readyState === 'ended')).toBe(true);
  expect(contexts.every((c) => c.state === 'closed')).toBe(true);
}

describe('losing the microphone', () => {
  it('by the toolbar toggle while the guest records: a notice', async () => {
    await setMicrophoneEnabled(false);
    expectDisconnected();
    expect(lost()).toHaveLength(1);
  });

  it('by the host track ending while the guest records: disconnected, with a notice', async () => {
    track().hostEnds();
    await flush();
    expectDisconnected();
    expect(lost()).toHaveLength(1);
  });

  it('while the guest does not record: disconnected, and no notice', async () => {
    onAudioInState(false);
    track().hostEnds();
    await flush();
    expectDisconnected();
    expect(all()).toHaveLength(0);
  });

  it('says so once at a time, together with the notice at the start of a recording', async () => {
    track().hostEnds();
    await flush();
    onAudioInState(false); // a recognizer stops and starts input all the time
    onAudioInState(true);
    await setMicrophoneEnabled(true);
    await setMicrophoneEnabled(false);
    expect(all()).toHaveLength(1);
    dismissToast(all()[0].id);
    await setMicrophoneEnabled(true);
    track().hostEnds();
    await flush();
    expect(lost()).toHaveLength(1);
  });

  it('a muted track is not a loss', async () => {
    track().setMuted(true);
    await flush();
    expect(microphone.enabled).toBe(true);
    expect(microphone.live).toBe(true);
    track().setMuted(false);
    await flush();
    expect(connected()).toBe(1);
    expect(all()).toHaveLength(0);
  });

  it('choosing another device is not a loss, and the old track no longer counts', async () => {
    const old = track();
    await setMicrophoneDevice('other');
    expect(track()).not.toBe(old);
    expect(old.readyState).toBe('ended');
    old.hostEnds();
    await flush();
    expect(microphone.live).toBe(true);
    expect(all()).toHaveLength(0);
  });

  it('a track that ends while the capture graph is built leaves nothing running', async () => {
    let release!: () => void;
    moduleGate = new Promise<void>((r) => (release = r));
    const switched = setMicrophoneDevice('other');
    await flush();
    track().hostEnds();
    release();
    await switched;
    await flush();
    expectDisconnected();
    expect(all()).toHaveLength(1);
    expect(lost()).toHaveLength(1);
  });

  it('a refused permission keeps the chosen device and tries no other', async () => {
    await setMicrophoneDevice('usb');
    await setMicrophoneEnabled(false);
    resetToasts();
    const gum = vi.mocked(navigator.mediaDevices.getUserMedia);
    gum.mockClear();
    gum.mockRejectedValue(new DOMException('denied', 'NotAllowedError'));
    await setMicrophoneEnabled(true);
    expect(gum).toHaveBeenCalledOnce();
    expect(microphone.deviceId).toBe('usb');
    expect(all().map((t) => t.msg)).toEqual([
      'Microphone unavailable — permission denied or no device',
    ]);
  });

  it('a device that cannot be acquired says only that', async () => {
    vi.mocked(navigator.mediaDevices.getUserMedia).mockRejectedValue(new Error('denied'));
    await setMicrophoneDevice('');
    await setMicrophoneEnabled(false);
    resetToasts();
    await setMicrophoneEnabled(true);
    expect(microphone.enabled).toBe(false);
    expect(all().map((t) => t.msg)).toEqual([
      'Microphone unavailable — permission denied or no device',
    ]);
  });
});
