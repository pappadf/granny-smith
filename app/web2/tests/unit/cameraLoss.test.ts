// A connected camera that goes away while the guest captures video
// (state/camera.svelte.ts): by the toolbar toggle, or because its host track
// ended.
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

import { CAM_MAGIC, CAM_VERSION, CAM_W_CONNECTED } from '@/bus/shmLayout';
import {
  camera,
  onVideoInReady,
  onVideoInState,
  reapplyCameraSource,
  setCameraEnabled,
} from '@/state/camera.svelte';
import { machine } from '@/state/machine.svelte';
import { toasts, _resetForTests as resetToasts, dismissToast } from '@/state/toasts.svelte';

const SHM = 1024;
const connected = () => heap.i32[(SHM >> 2) + CAM_W_CONNECTED];
const all = () => [...toasts.active, ...toasts.queued];
const lost = () => all().filter((t) => /disconnected while the Mac is capturing/.test(t.msg));
const flush = async () => {
  for (let i = 0; i < 4; i++) await new Promise((r) => setTimeout(r, 0));
};

// A MediaStreamTrack: stop() ends it without an event, the host ends it with one.
class FakeTrack extends EventTarget {
  readyState = 'live';
  stop(): void {
    this.readyState = 'ended';
  }
  hostEnds(): void {
    this.readyState = 'ended';
    this.dispatchEvent(new Event('ended'));
  }
}
let tracks: FakeTrack[] = [];
const track = () => tracks[tracks.length - 1];
let playGate: Promise<void> | null = null;

beforeEach(async () => {
  tracks = [];
  playGate = null;
  heap.i32[SHM >> 2] = CAM_MAGIC;
  heap.i32[(SHM >> 2) + 1] = CAM_VERSION;
  onVideoInReady(SHM);
  Object.defineProperty(navigator, 'mediaDevices', {
    configurable: true,
    value: {
      getUserMedia: vi.fn(async () => {
        const t = new FakeTrack();
        tracks.push(t);
        return { getTracks: () => [t], getVideoTracks: () => [t] };
      }),
    },
  });
  vi.spyOn(HTMLMediaElement.prototype, 'play').mockImplementation(async () => {
    if (playGate) await playGate;
  });
  Object.defineProperty(HTMLMediaElement.prototype, 'srcObject', {
    configurable: true,
    set() {},
    get: () => null,
  });
  resetToasts();
  machine.videoIn = true;
  onVideoInState(true);
  await setCameraEnabled(true);
  await flush();
  expect(camera.live).toBe(true);
  expect(connected()).toBe(1);
  expect(all()).toHaveLength(0);
});

afterEach(async () => {
  onVideoInState(false);
  await setCameraEnabled(false);
  await flush();
  vi.restoreAllMocks();
});

function expectDisconnected(): void {
  expect(camera.enabled).toBe(false);
  expect(camera.live).toBe(false);
  expect(connected()).toBe(0);
  expect(gsEval.mock.lastCall?.[1]).toEqual(['none']);
  expect(tracks.every((t) => t.readyState === 'ended')).toBe(true);
}

describe('losing the camera', () => {
  it('by the toolbar toggle while the guest captures: a notice', async () => {
    await setCameraEnabled(false);
    expectDisconnected();
    expect(lost()).toHaveLength(1);
  });

  it('by the host track ending while the guest captures: disconnected, with a notice', async () => {
    track().hostEnds();
    await flush();
    expectDisconnected();
    expect(lost()).toHaveLength(1);
  });

  it('while the guest does not capture: disconnected, and no notice', async () => {
    onVideoInState(false);
    await flush();
    await setCameraEnabled(false);
    expectDisconnected();
    expect(all()).toHaveLength(0);
  });

  it('says so once at a time', async () => {
    track().hostEnds();
    await flush();
    await setCameraEnabled(true);
    await setCameraEnabled(false);
    expect(all()).toHaveLength(1);
    dismissToast(all()[0].id);
    await setCameraEnabled(true);
    track().hostEnds();
    await flush();
    expect(lost()).toHaveLength(1);
  });

  it('a muted track is not a loss', async () => {
    track().dispatchEvent(new Event('mute'));
    await flush();
    expect(camera.enabled).toBe(true);
    expect(camera.live).toBe(true);
    expect(connected()).toBe(1);
    expect(all()).toHaveLength(0);
  });

  it('a track of an earlier capture no longer counts', async () => {
    const old = track();
    onVideoInState(false);
    await flush();
    onVideoInState(true);
    await flush();
    expect(track()).not.toBe(old);
    old.hostEnds();
    await flush();
    expect(camera.live).toBe(true);
    expect(all()).toHaveLength(0);
  });

  it('a track that ends while its video starts leaves nothing running', async () => {
    onVideoInState(false);
    await flush();
    let release!: () => void;
    playGate = new Promise<void>((r) => (release = r));
    onVideoInState(true);
    await flush();
    track().hostEnds();
    release();
    await flush();
    expectDisconnected();
    expect(lost()).toHaveLength(1);
  });

  it('a camera that cannot be acquired says only that', async () => {
    await setCameraEnabled(false);
    resetToasts();
    vi.mocked(navigator.mediaDevices.getUserMedia).mockRejectedValue(new Error('denied'));
    await setCameraEnabled(true);
    expect(camera.enabled).toBe(false);
    expect(all().map((t) => t.msg)).toEqual([
      'Camera unavailable — permission denied or no device',
    ]);
  });

  it('a new machine without video input drops the camera silently', async () => {
    machine.videoIn = false;
    await reapplyCameraSource();
    expectDisconnected();
    expect(all()).toHaveLength(0);
  });
});
