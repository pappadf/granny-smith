// Thumbnails of the emulated screen for the Timeline's frame lane, keyed by
// guest time.  When the store's screen-frame stream moves on (a frame
// record arrived), the screen canvas is drawn small and kept with the guest
// time of that newest frame: at most MAX_RATE a second of wall time, at
// most MAX_FRAMES in all (the oldest go first), cleared at a new epoch.

import { untrack } from 'svelte';
import { logStore } from '@/state/logStore.svelte';
import type { StoreMeta } from '@/logstore/types';

// One thumbnail
export interface FrameThumb {
  time: number; // guest ns
  url: string; // an image (data URL)
}

// The most thumbnails kept
export const MAX_FRAMES = 600;
// The most taken per second of wall time
const MAX_RATE = 4;
// A thumbnail's width in pixels
const THUMB_W = 96;

// The thumbnails held, and the epoch they belong to
interface FramesState {
  thumbs: FrameThumb[]; // oldest first
  epoch: number;
}

export const logFrames: FramesState = $state({ thumbs: [], epoch: 0 });

let started = false;
let lastWall = 0;
let lastTime = -Infinity;
let scratch: HTMLCanvasElement | null = null;

// The newest frame record's guest time in the meta, NaN when none
export function newestFrame(meta: StoreMeta): number {
  let t = NaN;
  for (const st of meta.streams) {
    const site = meta.sites.find((s) => s.id === st.site);
    if (site?.cls === 'screen' && site.event === 'frame' && !(st.tmax <= t)) t = st.tmax;
  }
  return t;
}

// Draws the screen canvas small; null when there is none or it cannot be read
function capture(): string | null {
  if (typeof document === 'undefined') return null;
  const screen = document.getElementById('screen');
  if (!(screen instanceof HTMLCanvasElement) || !screen.width || !screen.height) return null;
  try {
    scratch ??= document.createElement('canvas');
    const h = Math.max(1, Math.round((THUMB_W * screen.height) / screen.width));
    scratch.width = THUMB_W;
    scratch.height = h;
    const ctx = scratch.getContext('2d');
    if (!ctx) return null;
    ctx.drawImage(screen, 0, 0, THUMB_W, h);
    return scratch.toDataURL('image/jpeg', 0.7);
  } catch {
    return null;
  }
}

// Adds a thumbnail, dropping the oldest past the bound
export function addFrame(time: number, url: string): void {
  logFrames.thumbs.push({ time, url });
  if (logFrames.thumbs.length > MAX_FRAMES)
    logFrames.thumbs.splice(0, logFrames.thumbs.length - MAX_FRAMES);
}

// The thumbnail shown at a guest time: the newest taken at or before it
// (or the first, before any)
export function frameAt(time: number): FrameThumb | null {
  const a = logFrames.thumbs;
  if (!a.length) return null;
  let lo = 0;
  let hi = a.length;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (a[mid].time <= time) lo = mid + 1;
    else hi = mid;
  }
  return a[Math.max(0, lo - 1)];
}

// Looks at a new meta: a new epoch clears, a newer frame is captured
function onMeta(meta: StoreMeta | null): void {
  if (!meta) return;
  if (meta.epoch !== logFrames.epoch) {
    logFrames.epoch = meta.epoch;
    logFrames.thumbs = [];
    lastTime = -Infinity;
  }
  const t = newestFrame(meta);
  if (!(t > lastTime)) return;
  const now = Date.now();
  if (now - lastWall < 1000 / MAX_RATE) return;
  const url = capture();
  if (!url) return;
  lastWall = now;
  lastTime = t;
  addFrame(t, url);
}

// Starts following the store's meta (once)
export function startFrameCapture(): void {
  if (started || typeof window === 'undefined') return;
  started = true;
  $effect.root(() => {
    $effect(() => {
      const meta = logStore.meta;
      untrack(() => onMeta(meta));
    });
  });
}
