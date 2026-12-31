// Microphone state — the browser side of the AV audio-in path
// (C side: src/platform/wasm/em_audio_in.c; the guest-side contract is
// docs/internals/machines/av/singer.md).
//
// Transport: em_audio_in.c owns a lock-free SPSC ring + atomic header in the
// shared wasm heap and announces its address once via Module.onAudioInReady.
// This module writes captured mono int16 into the ring and bumps `wr`; the
// emulator worker reads and bumps `rd`. Audio cannot use the camera's
// latest-wins slot flip — the guest pulls whole 10 ms half-buffers on the
// Singer's frame cadence while the browser produces on its own, so the two
// rates have to be decoupled by a queue.
//
// Lifecycle & privacy: `enabled` is the user's master toggle (the click is
// also the user gesture getUserMedia wants); `guestActive` follows pSndInEn
// via Module.onAudioInState. The MediaStreamTrack attaches the first time
// the guest listens with the toggle on, and then stays until the toggle goes
// off -- not until the guest stops listening, because a recognizer's
// endpointer stops and starts input all the time (see syncStreamInner). So
// the recording indicator does not light on the toggle alone, but it stays
// lit between utterances.
//
// Capture settings matter more than they look. The browser's own
// echoCancellation / noiseSuppression / autoGainControl are all turned OFF
// on purpose: they are voice-call processing, and an AGC in front of the
// emulator is precisely the defect that made recorded test assets unusable
// (levels 6-12 dB hot with the dynamics flattened, which Apple's recognizer
// rejects).
// The C side then applies the PlainTalk microphone's own characteristics.

import { getModuleHeap } from '@/bus/emulator';
import {
  MIC_MAGIC,
  MIC_VERSION,
  MIC_W_CONNECTED,
  MIC_W_JS_PEAK,
  MIC_W_JS_RMS,
  MIC_W_LABEL_LEN,
  MIC_W_LABEL_OFF,
  MIC_W_OVERRUNS,
  MIC_W_RATE,
  MIC_W_RD,
  MIC_W_RESET_REQ,
  MIC_W_RING_LEN,
  MIC_W_RING_OFF,
  MIC_W_UNDERRUNS,
  MIC_W_WR,
  lazyShmBlock,
} from '@/bus/shmLayout';
import { coalesced } from '@/lib/serialize';
import { micRingSlot } from './micRing';
import { gsEval } from '@/bus/emulator';
import { opfs } from '@/bus/opfs';
import { machine } from './machine.svelte';
import { showNotification, toastShown } from './toasts.svelte';
import { exposeDebug } from '@/lib/debugGlobal';
import { findClass } from '@/lib/objectFind';

// The machine's sound input node (under whichever codec the model has), for its
// \`source\`.
async function audioInPath(): Promise<string> {
  return (await findClass(gsEval, 'audio_in')) ?? 'machine.board.psc.sound.audioin';
}

export interface AudioInputDevice {
  id: string;
  label: string;
}

interface MicrophoneState {
  // The user's master toggle (the toolbar button).
  enabled: boolean;
  // The guest has sound input running (Singer pSndInEn).
  guestActive: boolean;
  // A MediaStreamTrack is attached and samples are flowing.
  live: boolean;
  // Selectable capture devices, and the one the user picked ('' = system
  // default). Without this the machine is stuck with whatever getUserMedia
  // considers default, and that is routinely NOT the user's microphone: a
  // dock's unplugged headset jack, an HDMI input, a monitor source. Such a
  // device is live and well-behaved — it simply delivers its own dither at
  // about -80 dBFS forever, which is indistinguishable from a broken
  // capture path anywhere downstream, and cost several rounds of chasing
  // bugs in the emulator that were never there.
  devices: AudioInputDevice[];
  deviceId: string;
}

export const microphone: MicrophoneState = $state({
  enabled: false,
  guestActive: false,
  live: false,
  devices: [],
  deviceId: '',
});

// Shared-heap transport, announced by em_audio_in.c at startup; the layout
// (bus/shmLayout.ts) comes from its control block, read on first use -- the
// address arrives while the module is still starting.
let shmPtr = 0;
let ringLen = 0;
let ringOff = 0;
let labelOff = 0;
let labelMax = 0;

let stream: MediaStream | null = null;
// Frames captured since the user turned the microphone on. The ring's own
// `wr` counts only what was queued while the guest recorded, since the page
// loaded -- not "has the browser been delivering audio?" -- and a diagnostic
// that reads like the second while meaning the first is how a dead capture
// path gets mistaken for a failing recognizer.
let capturedTotal = 0;
let audioCtx: AudioContext | null = null;
let node: AudioWorkletNode | ScriptProcessorNode | null = null;
let source: MediaStreamAudioSourceNode | null = null;

// --- Module callbacks (attached in bus/emulator.ts) ------------------------

// em_audio_in_init passes a third argument, the codec rate the C side would
// prefer. It deliberately does NOT construct the AudioContext — see
// buildGraph — so it is not taken as a parameter here at all; the rate
// actually negotiated travels the other way instead, via resetRing.
export function onAudioInReady(ptr: number): void {
  block.announce(ptr);
  shmPtr = 0;
}

// The transport's control block, checked on first use (bus/shmLayout.ts).
const block = lazyShmBlock({
  magic: MIC_MAGIC,
  version: MIC_VERSION,
  onMismatch() {
    // Leave the microphone off, and say why.
    console.error('[mic] sample transport layout not recognised; microphone disabled');
    showNotification(
      'Microphone unavailable: this emulator build has a different ring layout',
      'error',
    );
  },
  onClaim(i32, w) {
    ringOff = Atomics.load(i32, w + MIC_W_RING_OFF);
    ringLen = Atomics.load(i32, w + MIC_W_RING_LEN);
    labelOff = Atomics.load(i32, w + MIC_W_LABEL_OFF);
    labelMax = Atomics.load(i32, w + MIC_W_LABEL_LEN) - 1;
  },
});

// The transport's heap views, once its control block has been read and
// found to be the layout this build speaks; null otherwise.
function transport(): ReturnType<typeof getModuleHeap> {
  const heap = getModuleHeap();
  if (!heap) return null;
  shmPtr = block.claim(heap.i32);
  return shmPtr ? heap : null;
}

// Expose the counters for the e2e spec (and for anyone debugging in the
// console). Cheap, and the alternative is guessing at which layer is dead.
if (typeof window !== 'undefined') {
  exposeDebug('__micStats', () => micStats());
  exposeDebug('__micLive', () => ({
    enabled: microphone.enabled,
    guestActive: microphone.guestActive,
    live: microphone.live,
    ctx: audioCtx ? audioCtx.state + '@' + audioCtx.sampleRate : 'none',
    node: node ? node.constructor.name : 'none',
  }));
}

// The "no microphone" notice last shown (its toast id), 0 for none.
let noMicNotice = 0;

// Say that the guest records without a microphone. Once at a time, whichever
// way it came about: a guest that opens sound input can switch the codec's
// input on and off several times in a row (Video Monitor does), and while
// one notice is on screen or queued a second says nothing new.
function notifyNoMicrophone(msg: string): void {
  if (!machine.audioIn || toastShown(noMicNotice)) return;
  noMicNotice = showNotification(msg, 'warning');
}

export function onAudioInState(active: boolean): void {
  const started = active && !microphone.guestActive;
  microphone.guestActive = active;
  // The guest has started recording. If no microphone is connected it will
  // capture the codec's own noise floor, and its recorder gains that up into
  // full-scale white noise — a result indistinguishable from a broken
  // capture path, with nothing anywhere to say the microphone was simply
  // never connected. Say so. The connection stays a deliberate user act
  // (attaching a microphone because the guest asked would be exactly the
  // wrong default), but silence about it is not a defensible one.
  if (started && !microphone.enabled) {
    notifyNoMicrophone(
      'The Mac is recording, but no microphone is connected — click the microphone button in the toolbar',
    );
  }
  void syncStream();
}

// --- Header helpers ---------------------------------------------------------

function setConnected(v: boolean): void {
  const heap = transport();
  if (!heap) return;
  Atomics.store(heap.i32, (shmPtr >> 2) + MIC_W_CONNECTED, v ? 1 : 0);
}

// Drop anything queued and tell the C side what rate is actually arriving.
// The drop is REQUESTED: the consumer honours it (rd = wr) where `rd` has its
// one writer (zeroing `wr` and `rd` here would race a pull on the worker).
// The producer writes only its own words.
function resetRing(rate: number): void {
  const heap = transport();
  if (!heap) return;
  const hdr = shmPtr >> 2;
  Atomics.store(heap.i32, hdr + MIC_W_RATE, rate | 0);
  Atomics.store(heap.i32, hdr + MIC_W_JS_RMS, 0);
  Atomics.store(heap.i32, hdr + MIC_W_JS_PEAK, 0);
  Atomics.add(heap.i32, hdr + MIC_W_RESET_REQ, 1);
}

// Publish the capture device's name where the emulator's level meter prints
// it. getUserMedia takes the SYSTEM DEFAULT input, which on a machine with
// several is often not the microphone the user means — and a wrong-but-live
// device delivers exactly what a broken ring would: full-rate quanta of
// near-silence. The meter cannot distinguish those; the device name can.
function publishLabel(text: string): void {
  const heap = transport();
  if (!heap) return;
  const bytes = new TextEncoder().encode(text);
  const n = Math.min(bytes.length, labelMax);
  for (let i = 0; i < n; i++) heap.u8[shmPtr + labelOff + i] = bytes[i];
  heap.u8[shmPtr + labelOff + n] = 0;
}

// Live transport counters, for the toolbar tooltip. Without these, "the
// capture path is dead" and "the audio is wrong" are indistinguishable from
// outside — the guest amplifies silence into full-scale white noise, so both
// sound the same.
export function micStats(): {
  ptr: number;
  rate: number;
  produced: number;
  consumed: number;
  underruns: number;
  overruns: number;
  captured: number;
} {
  const heap = transport();
  if (!heap)
    return {
      ptr: shmPtr,
      rate: 0,
      produced: 0,
      consumed: 0,
      underruns: 0,
      overruns: 0,
      captured: capturedTotal,
    };
  const hdr = shmPtr >> 2;
  return {
    ptr: shmPtr,
    rate: Atomics.load(heap.i32, hdr + MIC_W_RATE),
    produced: Atomics.load(heap.i32, hdr + MIC_W_WR) >>> 0,
    consumed: Atomics.load(heap.i32, hdr + MIC_W_RD) >>> 0,
    underruns: Atomics.load(heap.i32, hdr + MIC_W_UNDERRUNS),
    overruns: Atomics.load(heap.i32, hdr + MIC_W_OVERRUNS),
    captured: capturedTotal, // since the user turned the microphone on
  };
}

// Append one block of mono samples. The producer writes ONLY `wr` — it must
// never touch `rd`, or the ring has two writers on the same index and the
// lock-free claim is false. A producer that gets ahead is the consumer's
// problem to notice, and it does (em_audio_in.c drops its own backlog).
function pushSamples(block: Float32Array): void {
  const heap = transport();
  if (!heap || !ringLen) return;
  // Mic live but the guest is not recording: keep the graph up (rebuilding it
  // is what broke recognition) and simply do not queue audio it never asked
  // for. Cheap, and it leaves the ring exactly where the guest left it.
  if (!microphone.guestActive) return;
  const hdr = shmPtr >> 2;
  const wr = Atomics.load(heap.i32, hdr + MIC_W_WR);
  const n = Math.min(block.length, ringLen);
  const base = (shmPtr + ringOff) >> 1; // int16 index of ring[0]
  // Measure what the WORKLET handed us, before our conversion or the ring:
  // the single number that says whether the browser is capturing at all.
  let sum = 0;
  let peak = 0;
  for (let i = 0; i < n; i++) {
    const v = block[i];
    const s = v < -1 ? -32768 : v > 1 ? 32767 : Math.round(v * 32767);
    heap.i16[base + micRingSlot(wr, i, ringLen)] = s;
    sum += s * s;
    if (Math.abs(s) > peak) peak = Math.abs(s);
  }
  if (n) {
    Atomics.store(heap.i32, hdr + MIC_W_JS_RMS, Math.round(Math.sqrt(sum / n)));
    Atomics.store(heap.i32, hdr + MIC_W_JS_PEAK, peak);
  }
  Atomics.store(heap.i32, hdr + MIC_W_WR, (wr + n) | 0);
  capturedTotal += n;
}

// --- Capture graph ----------------------------------------------------------

// A tiny worklet: hand each render quantum's mono channel to the main thread.
// Copying through a port message keeps the ring writer on one thread, which
// is what makes the single-producer claim on the C side true.
// A tap must reach the destination to be rendered at all; a zeroed gain
// gets it there without the user hearing themselves.
function muteToDestination(ctx: AudioContext): GainNode {
  const mute = ctx.createGain();
  mute.gain.value = 0;
  mute.connect(ctx.destination);
  return mute;
}

async function buildGraph(s: MediaStream): Promise<boolean> {
  // Use the browser's NATIVE rate. Asking for the codec's 24 kHz instead
  // looks tidier — it keeps the C side at 1:1 — but a real capture device
  // routed into a context whose sampleRate does not match the track's
  // delivers SILENCE: the graph runs, the worklet is pulled, full quanta
  // arrive, and every sample is ~0. Chromium's fake device adopts whatever
  // rate is requested, so an e2e against it passes while every real
  // microphone fails, which is exactly how this survived being "verified".
  // The rate actually negotiated is published to the C side, which resamples.
  const ctx = new AudioContext();
  try {
    await ctx.resume();
  } catch {
    /* resume is best-effort; the click that got us here is the gesture */
  }
  audioCtx = ctx;
  source = ctx.createMediaStreamSource(s);
  resetRing(ctx.sampleRate);

  try {
    // Page-relative, like the icon sprite: an origin-rooted path 404s under
    // deploy subpaths, and a blob: URL is rejected outright under the
    // cross-origin isolation SharedArrayBuffer needs.
    await ctx.audioWorklet.addModule('gs-mic-tap.js');
    const wn = new AudioWorkletNode(ctx, 'gs-mic-tap', {
      numberOfInputs: 1,
      numberOfOutputs: 1,
      outputChannelCount: [1],
    });
    wn.port.onmessage = (e: MessageEvent<Float32Array>) => pushSamples(e.data);
    source.connect(wn);
    // A node with no path to the destination is NOT part of the rendering
    // graph, so its process() is never called and not one sample is
    // captured. Built with numberOfOutputs: 0 and left dangling, this tap
    // silently produced nothing — and because the guest's recorder gains up
    // hard, the silence came back as full-scale white noise rather than as
    // silence, which is a much more misleading symptom. Route it to the
    // destination through a zeroed gain, exactly as the fallback below
    // already did for the same reason.
    wn.connect(muteToDestination(ctx));
    node = wn;
    return true;
  } catch {
    // Fall back for browsers without AudioWorklet. ScriptProcessorNode is
    // deprecated but still the only universally available tap.
    try {
      const sp = ctx.createScriptProcessor(1024, 1, 1);
      sp.onaudioprocess = (e) => pushSamples(e.inputBuffer.getChannelData(0));
      source.connect(sp);
      sp.connect(muteToDestination(ctx));
      node = sp;
      return true;
    } catch {
      return false;
    }
  }
}

async function acquireStream(): Promise<MediaStream | null> {
  const audio: MediaTrackConstraints = {
    channelCount: 1,
    // See the header: browser voice processing must stay out of the way.
    echoCancellation: false,
    noiseSuppression: false,
    autoGainControl: false,
  };
  // `exact`, deliberately: a device the user chose explicitly must not be
  // silently swapped for the default when it is busy or unplugged. Failing
  // loudly and falling back below is honest; capturing the wrong device is
  // the failure this whole selection exists to prevent.
  if (microphone.deviceId) audio.deviceId = { exact: microphone.deviceId };
  try {
    return await navigator.mediaDevices.getUserMedia({ audio, video: false });
  } catch (e) {
    // Permission refused (or its question closed): no device would do, and
    // the choice is kept for when it is allowed.
    const refused = ['NotAllowedError', 'SecurityError'].includes((e as Error)?.name);
    if (refused || !microphone.deviceId) return null;
    // The chosen device is gone (undocked, unplugged). Say so, drop back to
    // the default rather than leaving the user with no microphone at all.
    showNotification('Selected microphone unavailable — using the system default', 'warning');
    microphone.deviceId = '';
    try {
      return await navigator.mediaDevices.getUserMedia({
        audio: { ...audio, deviceId: undefined },
        video: false,
      });
    } catch {
      return null;
    }
  }
}

// Enumerate capture devices. Labels are blank until permission has been
// granted at least once, so this is worth re-running after a connect.
export async function refreshAudioInputs(): Promise<void> {
  try {
    const devs = await navigator.mediaDevices.enumerateDevices();
    microphone.devices = devs
      .filter((d) => d.kind === 'audioinput')
      .map((d, i) => ({ id: d.deviceId, label: d.label || `Input ${i + 1}` }));
  } catch {
    microphone.devices = [];
  }
}

// Switch capture device. Re-acquires immediately when a stream is attached,
// so the change is audible at once rather than at the next recording.
export async function setMicrophoneDevice(id: string): Promise<void> {
  if (id === microphone.deviceId) return;
  microphone.deviceId = id;
  if (stream) {
    stopStream();
    await syncStream();
  }
}

function stopStream(): void {
  if (node) {
    node.disconnect();
    if ('port' in node) node.port.onmessage = null;
    else (node as ScriptProcessorNode).onaudioprocess = null;
    node = null;
  }
  source?.disconnect();
  source = null;
  if (audioCtx) {
    void audioCtx.close().catch(() => {});
    audioCtx = null;
  }
  if (stream) {
    for (const t of stream.getTracks()) t.stop();
    stream = null;
  }
  microphone.live = false;
  capturedTotal = 0; // a new session starts when the user turns the mic back on
}

// Reconcile the physical microphone with the user's toggle alone. It is
// deliberately NOT gated on guestActive -- see syncStreamInner.
//
// Serialised, and it matters: the two callers — the user's toggle and the
// guest's pSndInEn gate — routinely fire within a tick of each other, and
// two overlapping runs each build a graph, then one's stopStream() closes
// the other's AudioContext mid-construction. That surfaced as
// "Construction of ScriptProcessorNode is not useful when context is
// closed", a failed buildGraph, and the toggle switching itself back off.
// lib/serialize.ts coalesces them: the final run matches the latest intent.
const syncStream = coalesced(() => syncStreamInner());

async function syncStreamInner(): Promise<void> {
  // The USER's toolbar toggle owns the stream; the guest's DMA state does NOT.
  // Casper's endpointer opens and closes input DMA continuously while it
  // listens -- that is what an endpointer does -- and binding the capture
  // graph to it tore down the MediaStream, AudioContext and worklet on every
  // close, paid an async getUserMedia round-trip before a single sample could
  // flow again on every open, and reset the ring counters each time. The
  // utterance arrived shredded across those gaps and recognition failed, with
  // `produced` reporting time-since-last-rebuild rather than the session.
  // `guestActive` now gates only whether samples are WRITTEN (see pushSamples),
  // and when the stream first ATTACHES: the check after acquireStream below.
  const want = microphone.enabled;
  if (want && !stream) {
    const s = await acquireStream();
    if (!s) {
      if (microphone.enabled) {
        showNotification('Microphone unavailable — permission denied or no device', 'warning');
        await disconnectMicrophone();
      }
      return;
    }
    // Attach only once the guest is listening (the toggle alone does not
    // light the recording indicator), and not if the toggle went off while
    // the permission prompt was up.  An acquire that stops here straight
    // away is the permission prompt under the click's gesture -- the only
    // one: setMicrophoneEnabled does not prime a second time.
    if (!(microphone.enabled && microphone.guestActive)) {
      for (const t of s.getTracks()) t.stop();
      return;
    }
    stream = s;
    const t0 = s.getAudioTracks()[0];
    if (t0) {
      // The host took the device away: unplugged, permission revoked, or
      // claimed by another program. Our own stop() does not fire this. A
      // `mute` is deliberately not treated as a loss: the track is still
      // ours, and the browser unmutes it by itself when the source delivers
      // again, often within a moment.
      t0.addEventListener('ended', () => {
        if (stream === s) void loseMicrophone();
      });
      const st = t0.getSettings() as Record<string, unknown>;
      publishLabel(`${t0.label}${t0.muted ? ' [MUTED]' : ''}`);
      console.log(
        `[gs mic] track "${t0.label}" enabled=${t0.enabled} muted=${t0.muted} state=${t0.readyState}`,
        st,
      );
    }
    // Permission is granted now, so the device labels are finally readable;
    // populate the picker from here rather than at startup.
    await refreshAudioInputs();
    const built = await buildGraph(s);
    // The microphone went away during the awaits above (the toggle, or the
    // host track ended): release what buildGraph made after that.
    if (stream !== s) {
      stopStream();
      return;
    }
    if (!built) {
      showNotification('Microphone unavailable — no audio capture path', 'warning');
      await disconnectMicrophone();
      return;
    }
    microphone.live = true;
  } else if (!want && stream) {
    stopStream();
  }
}

// --- The master toggle ------------------------------------------------------

// User intent: connect/disconnect the microphone from the guest's sound
// input. Connecting selects the `host` source on the audioin node (the Singer
// then reports a microphone present); the device itself attaches once the
// guest starts recording (syncStream).
export async function setMicrophoneEnabled(on: boolean): Promise<void> {
  if (on) {
    microphone.enabled = true;
    // `connected` goes true on the toggle, not on the first sample: the
    // guest reads it as the mic-present sense to decide whether to START
    // recording, and samples only flow once recording runs — gating it on
    // samples would deadlock. Until the first block lands the ring is empty
    // and the seam reports "no source", so the guest records the codec's own
    // noise floor rather than stale audio.
    setConnected(true);
    await gsEval(`${await audioInPath()}.source`, ['host']);
    // Under the click's user gesture: attaches the device if the guest is
    // recording, and otherwise asks for permission and releases it again.
    await syncStream();
  } else {
    await loseMicrophone();
  }
}

// Disconnect the microphone from the guest's sound input, saying nothing:
// the caller has said why, or there is no guest left to care.
async function disconnectMicrophone(): Promise<void> {
  microphone.enabled = false;
  setConnected(false);
  stopStream();
  await gsEval(`${await audioInPath()}.source`, ['none']);
}

// A connected microphone goes away, by the toolbar button or because its host
// track ended. A guest that is recording carries on with the codec's noise
// floor (see onAudioInState), so say so.
async function loseMicrophone(): Promise<void> {
  if (microphone.enabled && microphone.guestActive) {
    notifyNoMicrophone(
      'The microphone was disconnected while the Mac is recording — click the microphone button to reconnect',
    );
  }
  await disconnectMicrophone();
}

// the audioin node.inject monitor: the worker names the injected OPFS file
// and we play the same file through the host speakers, so a demo audience
// hears what the guest was just fed. Fully decoupled from the emulator's
// own audio path — this is an ordinary WebAudio one-shot from OPFS.
let monitorCtx: AudioContext | null = null;
export async function onAudioInInjected(path: string): Promise<void> {
  try {
    const blob = await opfs.readFile(path);
    const bytes = await blob.arrayBuffer();
    monitorCtx ??= new AudioContext();
    if (monitorCtx.state === 'suspended') await monitorCtx.resume();
    const audio = await monitorCtx.decodeAudioData(bytes);
    const src = monitorCtx.createBufferSource();
    src.buffer = audio;
    src.connect(monitorCtx.destination);
    src.start();
  } catch (e) {
    showNotification(`Injected, but could not monitor '${path}' on the speakers`, 'warning');
    console.warn('audioin inject monitor:', e);
  }
}

// Re-apply the user's microphone intent after a (re)boot: the audioin node
// resets to `none` with the machine, while `microphone.enabled` is UI intent
// that survives it. Called from initEmulator once capabilities are known.
export async function reapplyMicrophoneSource(restored = false): Promise<void> {
  if (!machine.audioIn) {
    // The new machine has no audio input: drop the stream and the intent.
    if (microphone.enabled) await disconnectMicrophone();
    microphone.guestActive = false;
    return;
  }
  if (microphone.enabled) {
    setConnected(true);
    await gsEval(`${await audioInPath()}.source`, ['host']);
  } else if (restored) {
    await reconnectRestoredMicrophone();
  }
}

// A restored machine whose microphone was connected when it was saved (its
// source is `host` again, but a reloaded page starts with the toggle off,
// so the guest found no microphone): connect it again when the browser already
// lets this page use it, else say how to (a permission prompt needs a click).
async function reconnectRestoredMicrophone(): Promise<void> {
  const src = await gsEval(`${await audioInPath()}.source`);
  if (src !== 'host') return;
  let granted = false;
  try {
    const st = await navigator.permissions?.query({ name: 'microphone' as PermissionName });
    granted = st?.state === 'granted';
  } catch {
    // This browser cannot say: ask the user
  }
  if (granted) {
    // (a device that fails now says so itself)
    await setMicrophoneEnabled(true);
    return;
  }
  showNotification(
    'The microphone was connected when this machine was saved. Click “Connect microphone” in the toolbar to connect it again.',
    'info',
  );
}
