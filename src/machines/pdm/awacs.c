// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// awacs.c
// The AWACS codec and the AMIC sound engine's datapaths — the PDM sound
// block at $50F14000.  AMIC owns everything software-visible (the
// byte register file, the double-buffered DMA engine over fixed window
// offsets, the per-half completion flags); the codec behind the command
// port is a dumb ITT ASCO 2300-family converter whose "expanded command
// set" face takes 16-bit `reg<<12|data12` commands through the $40/hi/lo/
// $C0 busy handshake.  Only registers 0/1/2/4 are ever addressed: input
// mux/gain, mutes/loopthru, headphone attenuation, speaker attenuation.
//
// The input engine fills each half-buffer from the shared audio-in source
// (audio_in.h) when it completes, through the codec's input mux and A/D
// gain.  The output engine renders each half-buffer into the shared host audio
// stream at the moment it completes — the same end-of-window convention as
// the AV Singer engine (av/singer.c), whose codec is the non-expanded face
// of the same ASCO spec: the guest stages samples while the half "plays",
// so reading at completion time picks up exactly what a real fetch would
// have clocked out.  The boot chime is pure polling (flags + the 24-bit
// position counter, no interrupts), so both must advance with time — a
// frozen engine hangs the ROM right there.
//
// Register truth: the shipping 1994-03 ROM's boot beep, AWACS sdev, and
// .AppleSoundInput driver, cross-checked against the ITT ASCO 2300 codec
// datasheet and the Power Macintosh Developer Note (1994) pp. 46-48.

#include "pdm.h"

#include "audio_in.h"
#include "audio_out.h"
#include "awacs.h" // the shared ASCO codec semantics (core/peripherals/)
#include "log.h"
#include "machine_profile.h"
#include "object.h"
#include "platform_hooks.h"
#include "scheduler.h"
#include "sound_surface.h"
#include "system.h"
#include "value.h"

#include <stdlib.h>
#include <string.h>

LOG_CLASS(amic_sound, .role = "sound");

// The engine's half-buffer regions are 8 KB fixed windows (2048 frames);
// system software always programs 1024-frame halves.
#define AWACS_MAX_FRAMES 2048u

// Output and input half-buffer offsets inside the 256 KB-aligned DMA window.
#define AWACS_OUT_HALF0 0x10000u
#define AWACS_OUT_HALF1 0x12000u
#define AWACS_IN_HALF0  0x0C000u
#define AWACS_IN_HALF1  0x0E000u

// +$11, the input control: bit 7 RUN
#define AWACS_IN_RUN 0x80u
// Codec register 0: the input mux (bits 11:9, one-hot: bit 9 CD audio,
// bit 10 the PlainTalk microphone, bit 11 GeoPort telecom audio) and the
// A/D gain nibbles (bits 7:4 left, 3:0 right)
#define AWACS_R0_MUX_MIC 0x0400u

// Codec status bytes (+$04/+$05): A/D valid with error 0; revision 2,
// manufacturer 1.
#define AWACS_STAT_VALID 0x40u
#define AWACS_STAT_ID    0x21u

// Codec sample rate for the whole engine, from the shared rate field in the
// OUTPUT control register (+$10 bits 2:1): %00 = 22 050, %01 = 29 400,
// %10 = 44 100.  Mac OS programs only %10/%00; MkLinux also programs %01.
// %11 is undefined: it plays at 22 050.
static uint32_t awacs_rate(const pdm_amic_t *a) {
    static const uint32_t rates[4] = {22050u, 29400u, 44100u, 22050u};
    return rates[(a->snd[0x10] >> 1) & 3u];
}

// Half-buffer length in frames (+$08/+$09; 0 selects the full 2048-frame
// region, and the register can't name more than the region holds).
static uint32_t awacs_frames(const pdm_amic_t *a) {
    uint32_t frames = (uint32_t)(((a->snd[0x08] & 0x07u) << 8) | a->snd[0x09]);
    if (frames == 0 || frames > AWACS_MAX_FRAMES)
        frames = AWACS_MAX_FRAMES;
    return frames;
}

static uint64_t awacs_half_ns(const pdm_amic_t *a) {
    return (uint64_t)awacs_frames(a) * 1000000000ull / awacs_rate(a);
}

// Physical RAM read through the page table (pdm_dma_host_ptr).  Samples
// are 4-byte aligned inside 8 KB-aligned regions, so a 16-bit read never
// crosses a page.
static uint16_t awacs_phys_read16(uint32_t phys) {
    const uint8_t *host = pdm_dma_host_ptr(phys, false);
    return host ? RD_BE16(host) : 0;
}

// ============================================================
// The output datapath
// ============================================================

// Render one completed half-buffer: 16-bit big-endian interleaved stereo
// from the DMA window, through the speaker path's codec controls (register
// 4 attenuation, register 1 bit 7 mute — the headphone jack is never
// connected, so the speaker is the audible output), into the host stream.
static void awacs_render_half(pdm_amic_t *a, uint32_t half) {
    if (!a->awacs->stage)
        return;
    uint32_t frames = awacs_frames(a);
    uint32_t base = pdm_dma_window_base(a) + (half ? AWACS_OUT_HALF1 : AWACS_OUT_HALF0);
    // Speaker path (the headphone jack is never connected): register 4
    // attenuation + register 1 mute, via the shared codec law.
    bool mute;
    uint32_t gl, gr;
    awacs_speaker_gains(a->codec, &gl, &gr, &mute);
    for (uint32_t i = 0; i < frames; i++) {
        int16_t l = 0, r = 0;
        if (!mute) {
            l = (int16_t)awacs_phys_read16(base + i * 4);
            r = (int16_t)awacs_phys_read16(base + i * 4 + 2);
            l = (int16_t)(((int32_t)l * (int32_t)gl) >> 16);
            r = (int16_t)(((int32_t)r * (int32_t)gr) >> 16);
        }
        a->awacs->stage[i * 2] = l;
        a->awacs->stage[i * 2 + 1] = r;
        int32_t al = l < 0 ? -l : l;
        int32_t ar = r < 0 ? -r : r;
        if (al > a->snd_peak)
            a->snd_peak = al;
        if (ar > a->snd_peak)
            a->snd_peak = ar;
    }
    uint32_t rate = awacs_rate(a);
    audio_out_ensure_rate(rate);
    audio_out_push(a->awacs->stage, (int)frames); // attenuation already applied
    a->snd_frames += frames; // sample frames, the unit machine.sound.frames is in
}

// Sound-out half-buffer completion: render the half that just finished,
// raise its flag (or the underrun flag if software never consumed the
// previous one), flip, re-arm.
static void pdm_awacs_out_event(void *source, uint64_t data) {
    (void)data;
    pdm_amic_t *a = source;
    if (!(a->snd[0x10] & 0x01u))
        return; // stopped since scheduling
    LOG(3, "sndout half %d complete (snd18=$%02X)", a->snd_out_buf, a->snd[0x18]);
    awacs_render_half(a, a->snd_out_buf);
    uint8_t flag = a->snd_out_buf == 0 ? 0x40u : 0x80u; // bit 6 <-> +$10000
    if (a->snd[0x18] & flag) {
        a->snd[0x18] |= 0x20u; // over/underrun: ERR instead of the IF
        a->snd_underruns++; // surfaced as machine.sound.overruns
    } else {
        a->snd[0x18] |= flag;
    }
    a->snd_out_buf ^= 1u;
    a->snd_half_start_ns = scheduler_time_ns(a->sched);
    pdm_amic_recompute(a);
    scheduler_new_cpu_event(a->sched, a->ev_sndout, 0, 0, awacs_half_ns(a));
}

// ============================================================
// The input datapath
// ============================================================

// Fill one completed input half-buffer: the audio-in source's samples when
// the mux selects the microphone (nothing drives the CD and telecom inputs,
// which read silence), the codec's A/D gain (register 0's nibbles, the
// ASCO ladder), then 16-bit big-endian interleaved stereo into the window.
static void awacs_fill_input(pdm_amic_t *a, uint32_t half) {
    pdm_awacs_t *w = a->awacs;
    if (!w->in_stage || !w->ain)
        return;
    uint32_t frames = awacs_frames(a);
    uint32_t rate = awacs_rate(a);
    uint16_t r0 = a->codec[0];
    uint32_t gl = audio_in_adgain_x65536[(r0 >> 4) & 15u];
    uint32_t gr = audio_in_adgain_x65536[r0 & 15u];
    audio_in_source_pull(w->ain, w->in_stage, frames, rate);
    if (!(r0 & AWACS_R0_MUX_MIC))
        memset(w->in_stage, 0, (size_t)frames * 2 * sizeof(int16_t));
    audio_in_source_tap(w->ain, w->in_stage, frames, rate, gl);
    audio_in_apply_gain(w->in_stage, frames, gl, gr);
    audio_in_source_meter(w->ain, w->in_stage, frames, rate);
    uint32_t base = pdm_dma_window_base(a) + (half ? AWACS_IN_HALF1 : AWACS_IN_HALF0);
    for (uint32_t i = 0; i < frames * 2; i++) {
        uint8_t *host = pdm_dma_host_ptr(base + i * 2, true);
        if (host) {
            memory_host_written(host, 2); // DMA bytes over cached code
            WR_BE16(host, (uint16_t)w->in_stage[i]);
        }
    }
}

// Sound-in half-buffer completion: fill the half that just finished
// recording, raise its flag (+$14 bit 6 for the +$C000 half, bit 7 for
// +$E000), flip, re-arm.
static void pdm_awacs_in_event(void *source, uint64_t data) {
    (void)data;
    pdm_amic_t *a = source;
    if (!(a->snd[0x11] & AWACS_IN_RUN))
        return; // stopped since scheduling
    LOG(3, "sndin half %d complete (snd14=$%02X)", a->snd_in_buf, a->snd[0x14]);
    awacs_fill_input(a, a->snd_in_buf);
    a->snd[0x14] |= a->snd_in_buf == 0 ? 0x40u : 0x80u;
    a->snd_in_buf ^= 1u;
    pdm_amic_recompute(a);
    scheduler_new_cpu_event(a->sched, a->ev_sndin, 0, 0, awacs_half_ns(a));
}

// The combinational sound half of the AMIC DMA-flags mirror ($50F2A00A):
// enables in bits 3:1 gate flags in bits 7:5 with a shift of 4.
uint8_t pdm_awacs_irq_summary(const pdm_amic_t *a) {
    return (uint8_t)((((a->snd[0x14] >> 4) & (a->snd[0x14] & 0x0Fu)) ? 0x01u : 0) |
                     (((a->snd[0x18] >> 4) & (a->snd[0x18] & 0x0Fu)) ? 0x02u : 0));
}

// ============================================================
// The register file ($50F14000, $20 bytes)
// ============================================================

// Live 24-bit output position (+$0C..+$0E): the current fetch pointer as a
// window offset, 64-byte granularity.  The boot beep drains by polling
// until `(value & $3FFC0) == 0`, i.e. until the engine has stopped and the
// pointer parked back at the window base — so a stopped engine reads 0 and
// a running one walks its half-buffer region in real time.
static uint32_t awacs_out_position(pdm_amic_t *a) {
    if (!(a->snd[0x10] & 0x01u))
        return 0;
    double now = scheduler_time_ns(a->sched);
    double elapsed = now - a->snd_half_start_ns;
    if (elapsed < 0.0)
        elapsed = 0.0;
    uint32_t frames = (uint32_t)(elapsed * (double)awacs_rate(a) / 1e9);
    uint32_t limit = awacs_frames(a);
    if (frames > limit)
        frames = limit;
    uint32_t pos = (a->snd_out_buf ? AWACS_OUT_HALF1 : AWACS_OUT_HALF0) + frames * 4u;
    return pos & 0xFFFFC0u;
}

uint8_t pdm_awacs_read(pdm_amic_t *a, uint32_t off) {
    if (off >= 0x20)
        return 0;
    switch (off) {
    case 0x04:
        // Codec status, bits 23:16 of the ASCO status aux field the codec
        // returns every frame: expand, A/D valid, overflow L/R, error
        // number.  The serial link runs continuously, so the field is
        // always valid and, with no malformed command, error 0.
        return AWACS_STAT_VALID;
    case 0x05:
        // Status bits 15:8: revision (7:4) and manufacturer (3:0).  The
        // original AWACS reports revision 2 (Screamer, on later machines,
        // reports 3); MacTest Pro's Sound Status test requires exactly $21.
        return AWACS_STAT_ID;
    case 0x0C:
    case 0x0D:
    case 0x0E: {
        uint32_t pos = awacs_out_position(a);
        return (uint8_t)(pos >> (8 * (0x0E - off)));
    }
    default:
        return a->snd[off];
    }
}

void pdm_awacs_write(pdm_amic_t *a, uint32_t off, uint8_t value) {
    if (off >= 0x20)
        return;
    switch (off) {
    case 0x00:
        // Codec command handshake: software loads +$01/+$02, then strobes
        // $C0; hardware clocks the 16-bit command out over the frame's aux
        // bits and clears BUSY (bit 7).  The serial link is fast at
        // emulated-time scale, so BUSY clears within the same access — the
        // ROM's WaitExpandClear spin sees it immediately (it must clear:
        // the ROM spins on it, with a timeout that costs ~170k iterations
        // per command otherwise).  A $40 write is the idle/cancel state.
        if (value & 0x80u) {
            uint32_t reg = (a->snd[0x01] >> 4) & 7u;
            uint16_t data = (uint16_t)(((a->snd[0x01] & 0x0Fu) << 8) | a->snd[0x02]);
            a->codec[reg] = data;
            LOG(4, "codec reg %u = $%03X", reg, data);
        }
        a->snd[0x00] = value & 0x7Fu; // BUSY reads back clear
        break;
    case 0x10: { // control: bit 0 = output RUN, bits 2:1 = codec rate
        bool was_running = (a->snd[0x10] & 0x01u) != 0;
        a->snd[off] = value;
        bool running = (value & 0x01u) != 0;
        if (running && !was_running) {
            a->snd_out_buf = 0; // playback starts with the +$10000 half
            a->snd_half_start_ns = scheduler_time_ns(a->sched);
            LOG(2, "sndout run: %u frames/half at %u Hz", awacs_frames(a), awacs_rate(a));
            remove_event(a->sched, a->ev_sndout);
            scheduler_new_cpu_event(a->sched, a->ev_sndout, 0, 0, awacs_half_ns(a));
        } else if (!running && was_running) {
            remove_event(a->sched, a->ev_sndout);
            // The engine raises the stopped/underrun flag when it stops
            // (StopHardware acks bit 5 AFTER clearing RUN).
            a->snd[0x18] |= 0x20u;
        }
        break;
    }
    case 0x11: { // input control: bit 7 = input RUN, bits 5:2 the subframe select
        bool was_running = (a->snd[0x11] & AWACS_IN_RUN) != 0;
        a->snd[off] = value;
        bool running = (value & AWACS_IN_RUN) != 0;
        if (running && !was_running) {
            a->snd_in_buf = 0; // recording starts with the +$C000 half
            LOG(2, "sndin run: %u frames/half at %u Hz (codec reg 0 $%03X)", awacs_frames(a), awacs_rate(a),
                a->codec[0]);
            remove_event(a->sched, a->ev_sndin);
            scheduler_new_cpu_event(a->sched, a->ev_sndin, 0, 0, awacs_half_ns(a));
        } else if (!running && was_running) {
            remove_event(a->sched, a->ev_sndin);
        }
        // The host microphone follows the guest's recording gate
        if (running != was_running)
            platform_audio_in_state(running);
        break;
    }
    case 0x14: // in/out DMA status: flag bits (high nibble) are W1C, never
    case 0x18: // read-to-clear (the handlers ack by RMW-ing the register)
        a->snd[off] = (uint8_t)((a->snd[off] & 0xF0u & ~(value & 0xF0u)) | (value & 0x0Fu));
        break;
    default:
        a->snd[off] = value;
        break;
    }
    pdm_amic_recompute(a);
}

// ============================================================
// machine.sound — the shared surface (sound_surface.h)
// ============================================================
//
// The render path calls awacs_speaker_gains() every half-buffer, applies the
// ladder itself, and pushes a fixed 7 to audio_out ("attenuation already
// applied"); the volume is reported here on the 0..7 Sound control panel
// scale, derived from the codec's attenuation index
// (sound_volume_from_atten).
//
// in_enabled is the input engine's RUN (+$11 bit 7).

// The surface's context is the sound engine's host side; its registers are
// the AMIC's (joined in the AMIC's connect).
static const pdm_amic_t *snd_amic_ctx(void *ctx) {
    return ((const pdm_awacs_t *)ctx)->amic;
}

static uint32_t pdm_snd_sample_rate(void *ctx) {
    const pdm_amic_t *a = snd_amic_ctx(ctx);
    return awacs_rate(a);
}

// The codec's left attenuation index (register 4, bits 6-9) is the guest's
// level; left and right move together under the Sound control panel.
static uint32_t pdm_snd_volume(void *ctx) {
    const pdm_amic_t *a = snd_amic_ctx(ctx);
    return sound_volume_from_atten((a->codec[4] >> 6) & 15u);
}

static bool pdm_snd_muted(void *ctx) {
    const pdm_amic_t *a = snd_amic_ctx(ctx);
    bool mute;
    uint32_t gl, gr;
    awacs_speaker_gains(a->codec, &gl, &gr, &mute);
    return mute;
}

static bool pdm_snd_out_enabled(void *ctx) {
    const pdm_amic_t *a = snd_amic_ctx(ctx);
    return (a->snd[0x10] & 0x01u) != 0;
}

static bool pdm_snd_in_enabled(void *ctx) {
    const pdm_amic_t *a = snd_amic_ctx(ctx);
    return a && (a->snd[0x11] & AWACS_IN_RUN) != 0;
}

static uint64_t pdm_snd_frames(void *ctx) {
    const pdm_amic_t *a = snd_amic_ctx(ctx);
    return a->snd_frames;
}

static int32_t pdm_snd_peak(void *ctx) {
    const pdm_amic_t *a = snd_amic_ctx(ctx);
    return a->snd_peak;
}

static uint64_t pdm_snd_overruns(void *ctx) {
    const pdm_amic_t *a = snd_amic_ctx(ctx);
    return a->snd_underruns;
}

// ============================================================
// Lifecycle
// ============================================================

void pdm_awacs_register_events(pdm_amic_t *a) {
    a->ev_sndout = scheduler_new_event_type(a->sched, a, "sndout", pdm_awacs_out_event);
    a->ev_sndin = scheduler_new_event_type(a->sched, a, "sndin", pdm_awacs_in_event);
}

// What the audio-in source asks of the codec: the engine's rate (both
// directions share it) and the input gate
static uint32_t awacs_codec_rate(void *ctx) {
    const pdm_awacs_t *w = ctx;
    return w->amic ? awacs_rate(w->amic) : 22050u;
}
static bool awacs_listening(void *ctx) {
    const pdm_awacs_t *w = ctx;
    return w->amic && (w->amic->snd[0x11] & AWACS_IN_RUN) != 0;
}

// Built by the engine (machine_build.h): the staging buffers, the sound
// node, whose surface reads the AMIC's registers, and its audio-in source.
static void *awacs_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    (void)cfg;
    pdm_awacs_t *w = calloc(1, sizeof *w);
    if (!w)
        return NULL;
    w->stage = calloc(AWACS_MAX_FRAMES, 2 * sizeof(int16_t));
    w->in_stage = calloc(AWACS_MAX_FRAMES, 2 * sizeof(int16_t));
    if (!w->stage || !w->in_stage)
        LOG(0, "Error: out of memory allocating the AWACS staging buffers; this machine has no sound");
    // The shared host stream + capture sink, stereo (re-opened at the
    // programmed rate by audio_out_ensure_rate; 44 100 is only the opening)
    audio_out_open(44100, 2);
    const sound_surface_t surface = {
        .sample_rate = pdm_snd_sample_rate,
        .volume = pdm_snd_volume,
        .muted = pdm_snd_muted,
        .out_enabled = pdm_snd_out_enabled,
        .in_enabled = pdm_snd_in_enabled,
        .frames = pdm_snd_frames,
        .peak = pdm_snd_peak,
        .overruns = pdm_snd_overruns,
        .ctx = w,
    };
    w->object = sound_object_new_as(self, &surface, "amic_sound");
    const audio_in_codec_t codec = {.rate = awacs_codec_rate, .listening = awacs_listening, .ctx = w};
    w->ain = audio_in_source_new(w->object, &codec);
    return w;
}
static void awacs_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    pdm_awacs_t *w = state;
    audio_in_source_delete(w->ain); // its nodes first, then the sound node's
    if (w->object)
        sound_object_delete(w->object); // the sound node with its surface copy and detail child
    free(w->stage);
    free(w->in_stage);
    free(w);
}
// Its block: the audio-in source's state and loaded WAV (the registers are
// the AMIC's block)
static void awacs_checkpoint(pdm_awacs_t *w, checkpoint_t *cp) {
    audio_in_source_checkpoint(w->ain, cp);
}
static void awacs_load(pdm_awacs_t *w, checkpoint_t *cp) {
    audio_in_source_load(w->ain, cp);
}
static bool awacs_life_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)params, (void)facts;
    const uint64_t sizes[] = {audio_in_source_saved_size, sizeof(uint32_t)};
    return checkpoint_check_record_sizes(cp, path, sizes, 2);
}
OBJECT_LIFE_SAVE_LOAD(awacs_life, pdm_awacs_t, awacs_checkpoint, awacs_load, .check = awacs_life_check);
// The audio input the construct makes under the sound node
static void awacs_build_made(const void *params, struct object_emit *e) {
    (void)params;
    object_emit_child(e, "audioin", &audio_in_class, NULL);
}
const object_build_ops_t pdm_awacs_build_ops = {
    .construct = awacs_build_construct, .destroy = awacs_build_destroy, .made = awacs_build_made, .life = &awacs_life};
