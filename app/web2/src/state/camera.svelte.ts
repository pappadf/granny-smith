// Camera state — the browser side of the AV video-in path (C side:
// src/platform/wasm/em_camera.c).
//
// Transport: em_camera.c owns a static double-buffered frame slot pair
// behind a control block (bus/shmLayout.ts) in the shared wasm heap and
// announces its address once via Module.onVideoInReady. This module reads
// the layout from the block, writes each decoded webcam frame into the
// NON-active slot through the live heap views, flips `active`, then bumps
// `seq`; the emulator worker copies out of the active slot at field cadence
// and retries a copy a completed frame overlapped (a seqlock on `seq` -- the
// slot flip alone does not rule a tear out). Staleness is at most one frame.
//
// Lifecycle & privacy: the camera light is on only while the guest actually
// captures. `enabled` is the user's master toggle (the click is also the
// user gesture getUserMedia wants); `guestActive` follows the VDC clock via
// Module.onVideoInState. The MediaStreamTrack is attached only while BOTH
// hold; a permission-priming getUserMedia runs at enable time and is
// stopped immediately when the guest is not capturing.

import { gsEval, getModuleHeap } from '@/bus/emulator';
import {
  CAM_MAGIC,
  CAM_VERSION,
  CAM_W_ACTIVE,
  CAM_W_CONNECTED,
  CAM_W_HEIGHT,
  CAM_W_SEQ,
  CAM_W_SLOT_BYTES,
  CAM_W_SLOT_OFF,
  CAM_W_WIDTH,
  lazyShmBlock,
} from '@/bus/shmLayout';
import { coalesced } from '@/lib/serialize';
import { machine } from './machine.svelte';
import { showNotification, toastShown } from './toasts.svelte';
import { findClass } from '@/lib/objectFind';

// The machine's video digitizer node (an AV model's; where the model puts it), for its
// \`source\`.
async function videoInPath(): Promise<string> {
  return (await findClass(gsEval, 'av_digitizer')) ?? 'machine.cuda.i2c.digitizer';
}

interface CameraState {
  // The user's master toggle (the toolbar button).
  enabled: boolean;
  // The guest's capture engine is running (VDC clock ungated).
  guestActive: boolean;
  // A MediaStreamTrack is attached and frames are being delivered.
  live: boolean;
}

export const camera: CameraState = $state({
  enabled: false,
  guestActive: false,
  live: false,
});

// Shared-heap transport, announced by em_camera.c at startup; the layout
// comes from its control block.
let shmPtr = 0;
let shmW = 640;
let shmH = 480;
let slotOff = 0;
let slotBytes = 0;

let stream: MediaStream | null = null;
let videoEl: HTMLVideoElement | null = null;
let canvasEl: HTMLCanvasElement | null = null;
let pumpStop: (() => void) | null = null;

// --- Module callbacks (attached in bus/emulator.ts) ------------------------

// The block's address arrives while the module is still starting, so it is
// read (and checked) on first use.
const block = lazyShmBlock({
  magic: CAM_MAGIC,
  version: CAM_VERSION,
  onMismatch() {
    // Leave the camera off, and say why.
    console.error('[camera] frame transport layout not recognised; camera disabled');
    showNotification(
      'Camera unavailable: this emulator build has a different frame layout',
      'error',
    );
  },
  onClaim(i32, w) {
    slotOff = Atomics.load(i32, w + CAM_W_SLOT_OFF);
    slotBytes = Atomics.load(i32, w + CAM_W_SLOT_BYTES);
    shmW = Atomics.load(i32, w + CAM_W_WIDTH);
    shmH = Atomics.load(i32, w + CAM_W_HEIGHT);
  },
});

export function onVideoInReady(ptr: number): void {
  block.announce(ptr);
  shmPtr = 0;
}

// The transport's heap views, once its control block has been read and
// found to be the layout this build speaks; null otherwise.
function transport(): ReturnType<typeof getModuleHeap> {
  const heap = getModuleHeap();
  if (!heap) return null;
  shmPtr = block.claim(heap.i32);
  return shmPtr ? heap : null;
}

export function onVideoInState(active: boolean): void {
  camera.guestActive = active;
  void syncStream();
}

// --- Header helpers ---------------------------------------------------------

function setConnected(v: boolean): void {
  const heap = transport();
  if (!heap) return;
  Atomics.store(heap.i32, (shmPtr >> 2) + CAM_W_CONNECTED, v ? 1 : 0);
}

function resetSlots(): void {
  const heap = transport();
  if (!heap) return;
  Atomics.store(heap.i32, (shmPtr >> 2) + CAM_W_ACTIVE, -1); // active = none
}

// --- The frame pump ---------------------------------------------------------

// Copy one decoded frame into the non-active slot and flip. Cover-crops the
// camera image to the 4:3 target so arbitrary webcam aspect ratios fill the
// guest frame.
function pushFrame(ctx: CanvasRenderingContext2D, video: HTMLVideoElement): void {
  const heap = transport();
  if (!heap) return;
  const vw = video.videoWidth;
  const vh = video.videoHeight;
  if (!vw || !vh) return;
  const targetAspect = shmW / shmH;
  let sw = vw;
  let sh = vh;
  if (vw / vh > targetAspect) sw = Math.round(vh * targetAspect);
  else sh = Math.round(vw / targetAspect);
  const sx = (vw - sw) >> 1;
  const sy = (vh - sh) >> 1;
  ctx.drawImage(video, sx, sy, sw, sh, 0, 0, shmW, shmH);
  const img = ctx.getImageData(0, 0, shmW, shmH);

  const hdr = shmPtr >> 2;
  const activeIdx = Atomics.load(heap.i32, hdr + CAM_W_ACTIVE);
  const writeIdx = activeIdx === 0 ? 1 : 0; // never touch the active slot
  const slotPtr = shmPtr + slotOff + writeIdx * slotBytes;
  heap.u8.set(img.data, slotPtr);
  Atomics.store(heap.i32, hdr + CAM_W_ACTIVE, writeIdx); // flip
  Atomics.add(heap.i32, hdr + CAM_W_SEQ, 1); // seq++: the reader's seqlock
}

function startPump(video: HTMLVideoElement): void {
  if (!transport()) return; // the frame geometry below comes from the block
  canvasEl ??= document.createElement('canvas');
  // Every start: transport() may have re-read a different geometry since
  // the canvas was made (assigning an unchanged size is cheap).
  if (canvasEl.width !== shmW) canvasEl.width = shmW;
  if (canvasEl.height !== shmH) canvasEl.height = shmH;
  const ctx = canvasEl.getContext('2d', { willReadFrequently: true });
  if (!ctx) return;
  let stopped = false;
  // Prefer requestVideoFrameCallback (fires per camera frame); fall back to
  // requestAnimationFrame on browsers without it.
  type RVFCVideo = HTMLVideoElement & { requestVideoFrameCallback?: (cb: () => void) => number };
  const rvfc = (video as RVFCVideo).requestVideoFrameCallback?.bind(video);
  const step = (): void => {
    if (stopped) return;
    pushFrame(ctx, video);
    if (rvfc) rvfc(step);
    else requestAnimationFrame(step);
  };
  if (rvfc) rvfc(step);
  else requestAnimationFrame(step);
  pumpStop = () => {
    stopped = true;
  };
}

// --- Stream lifecycle -------------------------------------------------------

async function acquireStream(): Promise<MediaStream | null> {
  try {
    return await navigator.mediaDevices.getUserMedia({
      video: { width: { ideal: shmW }, height: { ideal: shmH } },
      audio: false,
    });
  } catch {
    return null;
  }
}

function stopStream(): void {
  pumpStop?.();
  pumpStop = null;
  if (stream) {
    for (const t of stream.getTracks()) t.stop();
    stream = null;
  }
  if (videoEl) {
    videoEl.srcObject = null;
    videoEl = null;
  }
  camera.live = false;
}

// Reconcile the physical camera with (enabled && guestActive).
//
// Serialised, as the microphone's is: the guest's capture gate and the
// user's toggle can fire together, and two overlapping runs each saw no
// stream across the getUserMedia await, each acquired one, and each started
// a pump -- the first camera was never stopped, its light stayed on, and two
// pumps wrote the slots.
// lib/serialize.ts coalesces them: the final run matches the latest intent.
const syncStream = coalesced(() => syncStreamInner());

async function syncStreamInner(): Promise<void> {
  const want = camera.enabled && camera.guestActive;
  if (want && !stream) {
    const s = await acquireStream();
    // The toggle may have flipped while the permission prompt was up.
    if (!s) {
      if (camera.enabled) {
        showNotification('Camera unavailable — permission denied or no device', 'warning');
        await disconnectCamera();
      }
      return;
    }
    if (!(camera.enabled && camera.guestActive)) {
      for (const t of s.getTracks()) t.stop();
      return;
    }
    stream = s;
    // The host took the camera away: unplugged, permission revoked, or claimed
    // by another program. Our own stop() does not fire this. A `mute` is
    // deliberately not treated as a loss: the track is still ours, and the
    // browser unmutes it by itself when the source delivers again.
    s.getVideoTracks()[0]?.addEventListener('ended', () => {
      if (stream === s) void loseCamera();
    });
    const video = document.createElement('video');
    videoEl = video;
    video.muted = true;
    video.playsInline = true;
    video.srcObject = s;
    try {
      await video.play();
    } catch {
      /* autoplay of a muted camera element does not reject in practice */
    }
    // The toggle may have gone off during play(): stopStream() released this
    // stream, and there is nothing to pump (the module's videoEl is null by
    // then).
    if (stream !== s) return;
    startPump(video);
    camera.live = true;
  } else if (!want && stream) {
    stopStream();
  }
}

// --- The master toggle ------------------------------------------------------

// User intent: connect/disconnect the camera from the guest's video input.
// Connecting selects the `host` source on machine.cuda.i2c.digitizer (the DMSD then
// reports signal lock); the physical camera attaches only while the guest
// captures (syncStream).
export async function setCameraEnabled(on: boolean): Promise<void> {
  if (on) {
    camera.enabled = true;
    // `connected` goes true on the toggle, not on the first frame: the guest
    // reads it (as the DMSD's signal-lock bit) to decide whether to START
    // capturing, and frames only flow once capture is running — gating it on
    // frames would deadlock. Until the first frame lands the active slot is
    // -1, so the digitizer captures black rather than stale pixels.
    resetSlots();
    setConnected(true);
    await gsEval(`${await videoInPath()}.source`, ['host']);
    // Prime the permission prompt under the click's user gesture, then
    // release the device again if the guest is not capturing yet.
    await syncStream();
    if (!camera.guestActive && camera.enabled) {
      const s = await acquireStream();
      if (s) {
        for (const t of s.getTracks()) t.stop();
      } else {
        showNotification('Camera unavailable — permission denied or no device', 'warning');
        await disconnectCamera();
      }
    }
  } else {
    await loseCamera();
  }
}

// Disconnect the camera from the guest's video input, saying nothing: the
// caller has said why, or there is no guest left to care.
async function disconnectCamera(): Promise<void> {
  camera.enabled = false;
  setConnected(false);
  stopStream();
  await gsEval(`${await videoInPath()}.source`, ['none']);
}

// The "camera disconnected" notice last shown (its toast id), 0 for none.
let lostNotice = 0;

// A connected camera goes away, by the toolbar button or because its host
// track ended. A guest that is capturing carries on without a video signal,
// so say so, once at a time. (A guest that starts capturing with no camera
// raises no notice: Video Monitor captures whenever its window is open.)
async function loseCamera(): Promise<void> {
  if (camera.enabled && camera.guestActive && machine.videoIn && !toastShown(lostNotice)) {
    lostNotice = showNotification(
      'The camera was disconnected while the Mac is capturing video — click the camera button to reconnect',
      'warning',
    );
  }
  await disconnectCamera();
}

// Re-apply the user's camera intent after a (re)boot: machine.cuda.i2c.digitizer
// resets to `none` with the machine, while `camera.enabled` is UI intent
// that survives it. Called from initEmulator once capabilities are known.
export async function reapplyCameraSource(restored = false): Promise<void> {
  if (!machine.videoIn) {
    // The new machine has no digitizer: drop the stream and the intent.
    if (camera.enabled) await disconnectCamera();
    camera.guestActive = false;
    return;
  }
  if (camera.enabled) {
    setConnected(true);
    await gsEval(`${await videoInPath()}.source`, ['host']);
  } else if (restored) {
    await reconnectRestoredCamera();
  }
}

// A restored machine whose camera was connected when it was saved (its
// source is `host` again, but a reloaded page starts with the toggle off,
// so the guest found no camera): connect it again when the browser already
// lets this page use it, else say how to (a permission prompt needs a click).
async function reconnectRestoredCamera(): Promise<void> {
  const src = await gsEval(`${await videoInPath()}.source`);
  if (src !== 'host') return;
  let granted = false;
  try {
    const st = await navigator.permissions?.query({ name: 'camera' as PermissionName });
    granted = st?.state === 'granted';
  } catch {
    // This browser cannot say: ask the user
  }
  if (granted) {
    // (a device that fails now says so itself)
    await setCameraEnabled(true);
    return;
  }
  showNotification(
    'The camera was connected when this machine was saved. Click “Connect camera” in the toolbar to connect it again.',
    'info',
  );
}
