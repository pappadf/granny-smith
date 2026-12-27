// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// em_audio_in.c
// Browser microphone → AV Singer codec input: the WASM overrides of the
// platform_audio_in_* seam (platform_hooks.h) and the shared-heap sample
// transport.  The conditioning that makes an arbitrary browser microphone
// behave like the Apple PlainTalk microphone the guest software was written
// for, and the rate conversion, are platform-neutral (core audio_in.c).
//
// Transport — a lock-free SPSC ring behind a control block
// (em_shm_layout.h) in the shared wasm heap, the audio analogue of
// em_camera.c's double-buffered frame slots.  Audio cannot use a slot flip:
// the guest pulls whole half-buffers (240 frames = 10 ms) on the Singer's
// frame cadence while the browser produces on its own, so the two rates must
// be decoupled by a queue rather than a latest-wins slot.  The MAIN THREAD
// (an AudioWorklet callback) writes mono int16 and bumps `wr`; the
// WORKER-side platform_audio_in_frames reads and bumps `rd`.  Single producer,
// single consumer, no locks: each index is written by exactly one side and
// read by the other -- including a reset, which the producer only REQUESTS
// (reset_req) and the consumer carries out (rd = wr).  The index arithmetic
// is em_mic_ring.c.  Static storage keeps the address stable under
// ALLOW_MEMORY_GROWTH.
//
// Why the conditioning is C and not JS: it is the same chain the offline
// asset generator applies, so the PlainTalk contract is expressed once, in
// one language, and the live path and the recorded assets arrive at the
// guest looking alike.  JS is left with capture only.

#include "audio_in.h"
#include "em.h"
#include "em_mic_ring.h"
#include "em_shm_layout.h"
#include "platform_hooks.h"

#include "system.h"

#include <emscripten.h>
#include <emscripten/threading.h>
#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// A power of two (the index is masked on both sides, em_mic_ring.h), twice
// the largest half-buffer a guest can program (the Singer's
// SINGER_MAX_FRAMES, 16384), so one request is at most half the ring; 1.36 s
// at the codec's default rate -- far more than the ~10 ms the guest consumes
// per frame, so a scheduling hiccup on either side costs latency rather than
// a dropout.  (It was 24576, less than two maximal half-buffers, which made
// the backlog-drop arithmetic incoherent for large ones.)
#define GS_MIC_RING      32768u
#define GS_MIC_RATE      24000u // the rate JS is asked to deliver (Singer default)
#define GS_MIC_LABEL_LEN 64

typedef struct mic_shm {
    uint32_t magic, version;
    uint32_t ring_off, ring_len;
    uint32_t label_off, label_len;
    _Atomic int32_t connected; // main thread: a track is attached and live
    _Atomic uint32_t wr; // producer index (main thread), free-running
    _Atomic uint32_t rd; // consumer index (worker), free-running
    _Atomic int32_t rate; // the rate the producer is actually delivering
    // Diagnostics, surfaced in the UI.  Worth their four bytes each: with
    // no counters, "no audio" and "wrong audio" look identical from the
    // outside, and the guest AMPLIFIES silence into full-scale white noise
    // (its recorder gains up hard), so a dead capture path sounds exactly
    // like a corrupted one.  That cost two wrong diagnoses.
    _Atomic uint32_t underruns; // consumer found less than a frame's worth
    _Atomic uint32_t overruns; // producer outran us; backlog was dropped
    // Level of the raw Float32 blocks as JS receives them from the worklet,
    // in int16 counts, BEFORE anything of ours touches them.  This is the
    // one measurement that splits "the browser is handing us silence" from
    // "we are losing it between the worklet and the ring" — everything else
    // in this header is downstream of the write.
    _Atomic int32_t js_rms;
    _Atomic int32_t js_peak;
    _Atomic uint32_t reset_req; // producer: bump to ask for the backlog to go
    _Atomic uint32_t reset_ack; // consumer: the last request carried out
    // The capture device the browser actually chose, NUL-terminated ASCII,
    // written once by JS at attach.  getUserMedia picks the system default,
    // and a default that is not the user's microphone (a monitor source, an
    // HDMI input, a muted device) yields a perfectly healthy stream of
    // near-silence — indistinguishable, from inside the ring, from a bug in
    // this file.  Naming the device is what tells those apart.
    char label[GS_MIC_LABEL_LEN];
    int16_t ring[GS_MIC_RING]; // mono samples; stereo is made at the seam
} mic_shm_t;

_Static_assert((GS_MIC_RING & (GS_MIC_RING - 1)) == 0, "the mic ring is a power of two");
_Static_assert(offsetof(mic_shm_t, ring_off) == GS_MIC_W_RING_OFF * 4, "mic layout");
_Static_assert(offsetof(mic_shm_t, label_off) == GS_MIC_W_LABEL_OFF * 4, "mic layout");
_Static_assert(offsetof(mic_shm_t, connected) == GS_MIC_W_CONNECTED * 4, "mic layout");
_Static_assert(offsetof(mic_shm_t, wr) == GS_MIC_W_WR * 4, "mic layout");
_Static_assert(offsetof(mic_shm_t, rd) == GS_MIC_W_RD * 4, "mic layout");
_Static_assert(offsetof(mic_shm_t, rate) == GS_MIC_W_RATE * 4, "mic layout");
_Static_assert(offsetof(mic_shm_t, underruns) == GS_MIC_W_UNDERRUNS * 4, "mic layout");
_Static_assert(offsetof(mic_shm_t, js_peak) == GS_MIC_W_JS_PEAK * 4, "mic layout");
_Static_assert(offsetof(mic_shm_t, reset_req) == GS_MIC_W_RESET_REQ * 4, "mic layout");
_Static_assert(offsetof(mic_shm_t, reset_ack) == GS_MIC_W_RESET_ACK * 4, "mic layout");

static mic_shm_t g_mic = {
    .magic = GS_MIC_MAGIC,
    .version = GS_MIC_VERSION,
    .ring_off = offsetof(mic_shm_t, ring),
    .ring_len = GS_MIC_RING,
    .label_off = offsetof(mic_shm_t, label),
    .label_len = GS_MIC_LABEL_LEN,
    .rate = GS_MIC_RATE,
};

// Announce the transport to the main thread once at startup; JS reads the
// layout from the control block and writes samples through Module.HEAP16.
// The microphone's conditioning and rate conversion (audio_in.c)
static audio_in_dsp_t g_dsp;

void em_audio_in_init(void) {
    // clang-format off
    MAIN_THREAD_ASYNC_EM_ASM(
        { if (typeof Module.onAudioInReady === 'function') Module.onAudioInReady($0); },
        (uint32_t)(uintptr_t)&g_mic);
    // clang-format on
}

// ===========================================================================
// platform_audio_in_* seam overrides (weak defaults in core/platform_hooks.c)
// ===========================================================================

bool platform_audio_in_connected(void) {
    return atomic_load_explicit(&g_mic.connected, memory_order_relaxed) != 0;
}

// Fill `frames` interleaved stereo pairs at `rate` Hz.  Returns false with
// the buffer untouched when nothing is attached, so the caller keeps its
// silence (and singer.c's converter noise floor) rather than a click.
bool platform_audio_in_frames(int16_t *lr, uint32_t frames, uint32_t rate) {
    if (!platform_audio_in_connected() || !frames)
        return false;

    uint32_t producer_rate = (uint32_t)atomic_load_explicit(&g_mic.rate, memory_order_relaxed);
    if (!producer_rate)
        producer_rate = GS_MIC_RATE;

    uint32_t rd = atomic_load_explicit(&g_mic.rd, memory_order_relaxed);
    uint32_t wr = atomic_load_explicit(&g_mic.wr, memory_order_acquire);

    // The producer asked for the backlog to go (its capture graph was
    // rebuilt): carry that out here, where `rd` has its one writer.  The
    // producer used to zero both indices itself, racing this function.
    uint32_t req = atomic_load_explicit(&g_mic.reset_req, memory_order_acquire);
    if (req != atomic_load_explicit(&g_mic.reset_ack, memory_order_relaxed)) {
        rd = wr;
        // A new capture graph is a new microphone (or rate): the conditioner
        // re-seeds gain, floor and shelf from its first block (primed is
        // cleared with the filters' states), and the resampler forgets the
        // old device's tail.
        audio_in_reset(&g_dsp);
        atomic_store_explicit(&g_mic.rd, rd, memory_order_release);
        atomic_store_explicit(&g_mic.reset_ack, req, memory_order_release);
    }

    // How many producer samples this request consumes: the producer runs at
    // the AudioContext's native rate (44.1 or 48 kHz, almost always), so
    // this is the ratio the resampler below brings down to the guest's.
    uint64_t need64 = ((uint64_t)frames * producer_rate + rate / 2) / rate;
    uint32_t need = (uint32_t)(need64 > UINT32_MAX ? UINT32_MAX : need64);

    // The browser captures on WALL time and the guest consumes on EMULATED
    // time, so the two clocks drift by definition.  When the producer gets
    // ahead, drop the backlog and take the freshest samples: the alternative
    // is unbounded latency between speaking and the guest hearing it.  The
    // CONSUMER does this, never the producer — `rd` has exactly one writer,
    // which is what makes the lock-free claim true.  (em_mic_ring.c.)
    mic_take_t take = mic_ring_take(wr, rd, GS_MIC_RING, need);
    if (take.overrun)
        atomic_fetch_add_explicit(&g_mic.overruns, 1, memory_order_relaxed);
    need = take.need;
    rd = take.start;

    // Underrun: the producer has not caught up (a tab throttled in the
    // background, or the very first frames after attach).  Report "no
    // source" rather than emitting a partial buffer of garbage — the caller
    // then presents silence for this frame and tries again on the next.
    if (!take.ok) {
        atomic_fetch_add_explicit(&g_mic.underruns, 1, memory_order_relaxed);
        return false;
    }

    // Pull into a scratch block, condition it, then fan mono out to both
    // channels.  The PlainTalk plug's middle contact drives the left AND
    // right inputs with the same blended signal, so identical channels is
    // what the hardware actually presents — not a simplification.
    static int16_t block[GS_MIC_RING / 2];
    for (uint32_t i = 0; i < need; i++)
        block[i] = g_mic.ring[mic_ring_slot(rd + i, GS_MIC_RING)];
    atomic_store_explicit(&g_mic.rd, rd + need, memory_order_release);

    audio_in_process(&g_dsp, block, need, lr, frames, producer_rate, rate);
    return true;
}

// Report the capture side's own state for the audioin node's level meter:
// whether the browser is delivering at all, how the ring is tracking, and
// where the conditioner's normaliser has settled.  The guest-side level says
// only that audio is missing; this says which side lost it.
bool platform_audio_in_debug(char *buf, size_t buflen) {
    uint32_t wr = atomic_load_explicit(&g_mic.wr, memory_order_relaxed);
    uint32_t rd = atomic_load_explicit(&g_mic.rd, memory_order_relaxed);
    snprintf(buf, buflen,
             "| host: conn %d in %u out %u lag %u under %u over %u @%dHz gain %.2f floor %.0f "
             "shelf %.2f bal %.2f | JS rms %d peak %d src \"%.48s\"",
             atomic_load_explicit(&g_mic.connected, memory_order_relaxed) != 0, wr, rd, wr - rd,
             atomic_load_explicit(&g_mic.underruns, memory_order_relaxed),
             atomic_load_explicit(&g_mic.overruns, memory_order_relaxed),
             (int)atomic_load_explicit(&g_mic.rate, memory_order_relaxed), (double)g_dsp.cond.gain,
             (double)g_dsp.cond.floor_est, (double)g_dsp.cond.shelf, (double)g_dsp.cond.bal_est,
             (int)atomic_load_explicit(&g_mic.js_rms, memory_order_relaxed),
             (int)atomic_load_explicit(&g_mic.js_peak, memory_order_relaxed), g_mic.label[0] ? g_mic.label : "?");
    return true;
}

// the audioin node.inject: name the injected file to the UI so it can play
// the same OPFS file through the host speakers (a demo affordance — the
// audience hears what the guest was just fed).  The path is copied into a
// static buffer because the async main-thread JS runs after this call
// returns and the caller's string may be gone by then.
void platform_audio_in_injected(const char *path) {
    static char keep[512];
    snprintf(keep, sizeof keep, "%s", path);
    // clang-format off
    MAIN_THREAD_ASYNC_EM_ASM(
        { if (typeof Module.onAudioInInjected === 'function') Module.onAudioInInjected(UTF8ToString($0)); },
        (uint32_t)(uintptr_t)keep);
    // clang-format on
}

// The guest gated sound input (pSndInEn): let JS attach or release the
// microphone track, so the browser's recording indicator is lit only while
// the guest is genuinely listening — the same privacy discipline the camera
// path follows.
void platform_audio_in_state(bool active) {
    // clang-format off
    MAIN_THREAD_ASYNC_EM_ASM(
        { if (typeof Module.onAudioInState === 'function') Module.onAudioInState(!!$0); },
        active ? 1 : 0);
    // clang-format on
}
