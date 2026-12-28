// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// davbus.c
// The DAVbus sound cell (see davbus.h): five 32-bit little-endian
// registers on $10 centres at the I/O controller's +$14000, the shared
// ASCO codec shadows (core/peripherals/awacs.c) behind the NEWECMD
// command port, and the output datapath — a DBDMA channel pulling a
// descriptor program into the shared host audio stream at the selected
// sample rate; and the input datapath, the record channel filled from the
// shared audio-in source (audio_in.h) through the codec's input mux and A/D
// gain.
// Written for Grand Central (TNT) and moved here, unchanged in behaviour,
// when Heathrow's Screamer face (the beige G3) became the second user.
//
// Pacing: the DBDMA engine transfers whatever the device port accepts,
// so the port is a FRAME-CREDIT gate — a periodic tick converts elapsed
// scheduler cycles into frames exact-rationally (frames = cycles * rate
// / freq with a running remainder, the house rule) and kicks the
// channel; the engine then drains exactly the granted frames.  The tick
// arms itself only while the guest is actually playing (first stalled
// port call) and disarms when the channel goes idle, so an idle machine
// schedules nothing.  Everything the guest observes — completion
// interrupts, resCount, ring progress — advances in emulated time at
// the codec rate, which is what the ROM's completion-polled beep and
// interrupt-driven chime both time themselves against.
//
// Register truth: the Grand Central register map from the OS driver
// corpus for these machines (Linux sound/ppc awacs, NetBSD awacs.c,
// which agree exactly), the shipping ROM's own use during boot (Open
// Firmware plays its beep through channel 8 — the first exerciser of
// this datapath), and the ITT ASCO 2300 codec datasheet via the shared
// core.  The byte-swap register (+$40) applies to SAMPLE data only.
// Screamer's deltas (Apple awacs_OWhw.h, AppleScreamerAudio.cpp): the
// status word's revision 3 / manufacturer 1 (Crystal), codec registers
// 5-7, and the register-7 read-back into status bits 15:4.

#include "davbus.h"

#include "audio_in.h"
#include "audio_out.h"
#include "dbdma.h"
#include "log.h"
#include "object.h"
#include "platform_hooks.h"
#include "scheduler.h"
#include "sound_surface.h"
#include "value.h"

#include <stdlib.h>
#include <string.h>

LOG_CLASS(davbus, .role = "sound");

// Register offsets inside the +$14000 block ($10 centres).
#define AWACS_SOUND_CTRL 0x00u
#define AWACS_CODEC_CTRL 0x10u
#define AWACS_CODEC_STAT 0x20u
#define AWACS_CLIP_COUNT 0x30u
#define AWACS_BYTE_SWAP  0x40u

// Codec-control fields.
#define AWACS_NEWECMD 0x01000000u // lock: hardware busy clocking the command

// The eight sound-control rate codes (bits 10:8), 44.1 kHz family.
// Sound control: CNTLERR (bit 11) and PORTCHG (bit 12), write-1-to-clear
#define AWACS_SC_STATUS_W1C 0x1800u

static const uint32_t awacs_rates[8] = {44100, 29400, 22050, 17640, 14700, 11025, 8820, 7350};

// Pacing grant quantum: the tick fires roughly every this many frames.
#define AWACS_GRANT_FRAMES 256u

// Credit cap: bounds the burst after a long descriptor-side stall
// (~100 ms of audio), so a WAITing program can't bank unlimited credit.
#define AWACS_CREDIT_CAP(rate) ((rate) / 10u)

static uint32_t awacs_rate(davbus_t *w) {
    return awacs_rates[(w->sound_ctrl >> 8) & 7u];
}

// ============================================================
// The output datapath: DBDMA channel-8 device port
// ============================================================

// The gains and mute of what reaches the listener: the codec's live output
// (awacs_output_gains), then the family's stage after it, if any.
static void davbus_gains(const davbus_host_t *h, uint32_t *gl, uint32_t *gr, bool *mute) {
    awacs_output_gains(h->regs->codec, gl, gr, mute);
    if (h->post_gains)
        h->post_gains(h->post_ctx, gl, gr, mute);
}

// Render whole frames from the port byte stream into the host stream:
// 16-bit interleaved stereo, big-endian unless the byte-swap register
// says little, through the codec's and the family's output gains.
static void awacs_render(davbus_host_t *h, const uint8_t *bytes, uint32_t nframes) {
    davbus_t *w = h->regs;
    if (!h->stage)
        return; // no staging buffer: stay silent rather than write through NULL
    bool le = (w->byte_swap & 1u) != 0;
    bool mute;
    uint32_t gl, gr;
    davbus_gains(h, &gl, &gr, &mute);
    for (uint32_t i = 0; i < nframes; i++) {
        const uint8_t *f = bytes + i * 4;
        int16_t l = 0, r = 0;
        if (!mute) {
            l = (int16_t)(le ? RD_LE16(f) : RD_BE16(f));
            r = (int16_t)(le ? RD_LE16(f + 2) : RD_BE16(f + 2));
            l = audio_sat16((int32_t)(((int64_t)l * (int64_t)gl) >> 16));
            r = audio_sat16((int32_t)(((int64_t)r * (int64_t)gr) >> 16));
        }
        h->stage[i * 2] = l;
        h->stage[i * 2 + 1] = r;
    }
    audio_out_ensure_rate(awacs_rate(w));
    audio_meter_push(&h->meter, h->stage, (int)nframes, 2); // attenuation already applied
}

static void awacs_tick_event(void *source, uint64_t data);

// Arm the pacing tick for one grant quantum at the current rate.
static void awacs_arm(davbus_host_t *h) {
    davbus_t *w = h->regs;
    if (w->tick_armed)
        return;
    // Starting from idle: credit runs from now, not from the last tick (the
    // first tick of a playback would otherwise see the whole idle period
    // and hand out the 100 ms cap at once)
    if (w->credit == 0 && w->in_credit == 0) {
        w->tick_cycles = scheduler_cpu_cycles(h->sched);
        w->tick_frac = 0;
    }
    w->tick_armed = 1;
    uint64_t ns = (uint64_t)AWACS_GRANT_FRAMES * 1000000000ull / awacs_rate(w);
    scheduler_new_cpu_event(h->sched, h->ev_tick, 0, 0, ns);
}

// The channel-8 port: accept up to the granted frame credit.  A short
// acceptance stalls the engine; the tick re-grants and kicks.
static int awacs_port_out(void *ctx, const uint8_t *buf, int len) {
    davbus_host_t *h = (davbus_host_t *)ctx;
    davbus_t *w = h->regs;
    int taken = 0;
    // Finish a partial frame carried across port calls first.
    while (w->partial_len != 0 && taken < len && w->credit != 0) {
        w->partial[w->partial_len++] = buf[taken++];
        if (w->partial_len == 4) {
            awacs_render(h, w->partial, 1);
            w->partial_len = 0;
            w->credit--;
        }
    }
    // Whole frames within the credit.
    uint32_t frames = (uint32_t)(len - taken) / 4u;
    if (frames > w->credit)
        frames = w->credit;
    if (frames != 0) {
        awacs_render(h, buf + taken, frames);
        w->credit -= frames;
        taken += (int)(frames * 4u);
    }
    // Trailing sub-frame bytes: stage them (they cost the next credit).
    if (w->credit != 0) {
        while (taken < len && w->partial_len < 4)
            w->partial[w->partial_len++] = buf[taken++];
    }
    if (taken < len)
        awacs_arm(h); // stalled on credit: the tick resumes the engine
    return taken;
}

// The pacing tick: convert elapsed cycles into frame credit (exact
// rational, running remainder), kick the channel, re-arm while playing.
static void awacs_tick_event(void *source, uint64_t data) {
    (void)data;
    davbus_host_t *h = (davbus_host_t *)source;
    davbus_t *w = h->regs;
    w->tick_armed = 0;
    uint64_t now = scheduler_cpu_cycles(h->sched);
    uint32_t rate = awacs_rate(w);
    uint64_t num = (now - w->tick_cycles) * rate + w->tick_frac;
    uint64_t freq = h->cpu_hz;
    w->credit += (uint32_t)(num / freq);
    w->tick_frac = num % freq;
    w->tick_cycles = now;
    uint32_t cap = AWACS_CREDIT_CAP(rate);
    uint32_t granted = (uint32_t)(num / freq);
    if (w->credit > cap)
        w->credit = cap;
    dbdma_kick(h->dbdma, h->out_chan);
    bool out_live = dbdma_active(h->dbdma, h->out_chan);
    bool in_live = false;
    if (h->input) {
        w->in_credit += granted;
        if (w->in_credit > cap)
            w->in_credit = cap;
        dbdma_kick(h->dbdma, h->in_chan);
        in_live = dbdma_active(h->dbdma, h->in_chan);
        if (!in_live)
            w->in_credit = 0;
        // The host microphone follows the guest's record channel
        if (in_live != h->in_live) {
            h->in_live = in_live;
            platform_audio_in_state(in_live);
        }
    }
    // Keep ticking while a program runs; an idle channel forfeits its
    // remaining credit (playback restarts from a clean gate).
    if (!out_live)
        w->credit = 0;
    if (out_live || in_live)
        awacs_arm(h);
}

// The input channel's device port: the record path, delivering the audio-in
// source's frames at the frame rate under the same credit gate as output --
// the microphone when the codec's mux (register 0 bits 11:9) selects it,
// silence on the inputs nothing drives (CD, line), through the A/D gain
// (register 0's nibbles: bits 7:4 left, 3:0 right), 16-bit stereo in the
// cell's byte order.  The guest's input program completes its descriptors in emulated
// time — which is what its stop protocol depends on: the beige G3 sound
// driver halts recording by setting the channel's S0 bit and waiting for
// the program's own conditional branch to reach STOP, which happens only
// when a descriptor completes.
// Input frames per pull (the staging chunk)
#define DAVBUS_IN_CHUNK 1024u
// Codec register 0's microphone select (the mux is one-hot in bits 11:9)
#define AWACS_R0_MUX_MIC 0x0400u

// `n` bytes of the record stream into `buf`: whole frames from the source, a
// sub-frame tail as silence.
static void davbus_fill_input(davbus_host_t *h, uint8_t *buf, int n) {
    davbus_t *w = h->regs;
    uint32_t frames = (uint32_t)n / 4u;
    memset(buf + frames * 4u, 0, (size_t)n - frames * 4u);
    if (!h->ain || !h->in_stage) {
        memset(buf, 0, (size_t)frames * 4u);
        return;
    }
    uint32_t rate = awacs_rate(w);
    uint16_t r0 = w->codec[0];
    uint32_t gl = audio_in_adgain_x65536[(r0 >> 4) & 15u];
    uint32_t gr = audio_in_adgain_x65536[r0 & 15u];
    bool le = (w->byte_swap & 1u) != 0;
    for (uint32_t done = 0; done < frames;) {
        uint32_t k = frames - done < DAVBUS_IN_CHUNK ? frames - done : DAVBUS_IN_CHUNK;
        audio_in_source_pull(h->ain, h->in_stage, k, rate);
        if (!(r0 & AWACS_R0_MUX_MIC))
            memset(h->in_stage, 0, (size_t)k * 2 * sizeof(int16_t));
        audio_in_source_tap(h->ain, h->in_stage, k, rate, gl);
        audio_in_apply_gain(h->in_stage, k, gl, gr);
        audio_in_source_meter(h->ain, h->in_stage, k, rate);
        uint8_t *p = buf + done * 4u;
        for (uint32_t i = 0; i < k * 2; i++) {
            uint16_t v = (uint16_t)h->in_stage[i];
            p[i * 2] = (uint8_t)(le ? v : v >> 8);
            p[i * 2 + 1] = (uint8_t)(le ? v >> 8 : v);
        }
        done += k;
    }
}

static int awacs_port_in(void *ctx, uint8_t *buf, int len) {
    davbus_host_t *h = (davbus_host_t *)ctx;
    davbus_t *w = h->regs;
    uint32_t frames = (uint32_t)len / 4u;
    if (frames > w->in_credit)
        frames = w->in_credit;
    int n = (int)(frames * 4u);
    if (n == 0 && len > 0 && len < 4 && w->in_credit) {
        n = len; // a descriptor's sub-frame tail costs one frame
        w->in_credit--;
    } else {
        w->in_credit -= frames;
    }
    davbus_fill_input(h, buf, n);
    if (n < len)
        awacs_arm(h); // stalled on credit: the tick resumes the channel
    return n;
}

// ============================================================
// The register file (+$14000, LE domain)
// ============================================================

uint32_t davbus_read32(davbus_host_t *h, uint32_t offset) {
    davbus_t *w = h->regs;
    switch (offset & 0xFF0u) {
    case AWACS_SOUND_CTRL:
        return w->sound_ctrl;
    case AWACS_CODEC_CTRL:
        // The serial command link is fast at emulated-time scale: the
        // NEWECMD lock reads back clear (the guest polls it before every
        // command and spins forever otherwise).
        return w->codec_ctrl & ~AWACS_NEWECMD;
    case AWACS_CODEC_STAT:
        if (h->screamer) {
            // Valid data (bit 22), revision 3 = Screamer, manufacturer 1 =
            // Crystal, nothing plugged into the sense jacks (Apple
            // AwacsSndHWStatus: kAWACsValidData | revision << 12 |
            // kAWACsManfCrystal).  With read-back enabled (codec register 7
            // bit 0) bits 15:4 carry the selected register instead
            // (AppleScreamerAudio Screamer_readCodecControlReg).
            if (w->codec[7] & 1u) {
                uint32_t reg = (w->codec[7] >> 1) & 7u;
                return 0x00400000u | ((uint32_t)(w->codec[reg] & 0xFFFu) << 4);
            }
            return 0x00403100u;
        }
        // Valid data, no pending inputs, revision 2 = AWACS (Apple
        // kAWACsAwacsRevision; Linux AWACS_AWACS).  Mac OS 9's GC AWACs
        // sound-hardware plug-in declines any other revision, and the
        // sound-input driver's failure path then frees its globals and
        // keeps using them, corrupting the system heap.
        return 0x00402000u;
    case AWACS_CLIP_COUNT:
        return 0;
    case AWACS_BYTE_SWAP:
        return w->byte_swap;
    default:
        LOG_OBJ(h->snd_object, 1, "read of unwired sound register +$%03X", offset);
        return 0;
    }
}

void davbus_write32(davbus_host_t *h, uint32_t offset, uint32_t value) {
    davbus_t *w = h->regs;
    switch (offset & 0xFF0u) {
    case AWACS_SOUND_CTRL:
        LOG_OBJ(h->snd_object, 2, "sound control = $%08X (rate %u Hz)", value, awacs_rates[(value >> 8) & 7u]);
        // CNTLERR (bit 11) and PORTCHG (bit 12) are status bits a 1 clears;
        // nothing raises them here, so they are never stored
        w->sound_ctrl = value & ~AWACS_SC_STATUS_W1C;
        break;
    case AWACS_CODEC_CTRL: {
        // An expanded-mode command: EMODESEL (bits 23:22) selects the codec
        // on the sub-frame, then a 10-bit address and 12-bit data, clocked
        // to the codec immediately (NEWECMD never reads back set).  The one
        // codec modelled sits on sub-frame 0.
        w->codec_ctrl = value;
        uint32_t subframe = (value >> 22) & 3u;
        uint32_t reg = (value >> 12) & 0x3FFu;
        uint16_t data = (uint16_t)(value & 0xFFFu);
        if (subframe != 0) {
            LOG_OBJ(h->snd_object, 2, "codec command for sub-frame %u (no codec there) ignored", subframe);
        } else if (reg < AWACS_CODEC_REGS) {
            w->codec[reg] = data;
            LOG_OBJ(h->snd_object, 2, "codec reg %u = $%03X", reg, data);
        } else {
            LOG_OBJ(h->snd_object, 1, "codec command to out-of-range address $%03X ignored", reg);
        }
        break;
    }
    case AWACS_BYTE_SWAP:
        w->byte_swap = value;
        break;
    case AWACS_CODEC_STAT:
    case AWACS_CLIP_COUNT:
        LOG_OBJ(h->snd_object, 1, "write to read-only sound register +$%03X = $%08X", offset, value);
        break;
    default:
        LOG_OBJ(h->snd_object, 1, "write of unwired sound register +$%03X = $%08X", offset, value);
        break;
    }
}

// ============================================================
// machine.sound — the shared surface (sound_surface.h)
// ============================================================
//
// As on the PDM: the render path already applies the codec's ladder (and the
// family's stage after it) before pushing a hardcoded 7 to audio_out, so
// volume and mute existed here and had nowhere to be read from.  Both are
// now reported: the volume as the live output's left attenuation code (C,
// or A when C is muted), the mute as what the render path applies.
//
// in_enabled reports the record channel running.

static davbus_t *snd_awacs_ctx(void *ctx) {
    davbus_host_t *h = (davbus_host_t *)ctx;
    return h ? h->regs : NULL;
}

static uint32_t davbus_snd_sample_rate(void *ctx) {
    davbus_t *w = snd_awacs_ctx(ctx);
    return w ? awacs_rate(w) : 0;
}

static uint32_t davbus_snd_volume(void *ctx) {
    davbus_t *w = snd_awacs_ctx(ctx);
    return w ? sound_volume_from_atten(awacs_output_atten(w->codec)) : 0;
}

static bool davbus_snd_muted(void *ctx) {
    davbus_host_t *h = (davbus_host_t *)ctx;
    if (!h || !h->regs)
        return true;
    bool mute;
    uint32_t gl, gr;
    davbus_gains(h, &gl, &gr, &mute);
    return mute;
}

static bool davbus_snd_out_enabled(void *ctx) {
    davbus_host_t *h = (davbus_host_t *)ctx;
    return h && h->dbdma && dbdma_active(h->dbdma, h->out_chan);
}

static uint32_t davbus_codec_rate(void *ctx) {
    return awacs_rate(((davbus_host_t *)ctx)->regs);
}

static bool davbus_snd_in_enabled(void *ctx) {
    davbus_host_t *h = (davbus_host_t *)ctx;
    return h && h->input && h->dbdma && dbdma_active(h->dbdma, h->in_chan);
}

static uint64_t davbus_snd_frames(void *ctx) {
    davbus_host_t *h = (davbus_host_t *)ctx;
    return h ? h->meter.frames : 0;
}

static int32_t davbus_snd_peak(void *ctx) {
    davbus_host_t *h = (davbus_host_t *)ctx;
    return h ? h->meter.peak : 0;
}

// The DBDMA path has no underrun detection yet: the engine renders whatever
// the channel's program points at, and a starved program simply stops rather
// than raising a flag.  The PDM's AMIC does detect it (an unconsumed half sets
// the ERR bit), so this reads 0 where that one reads a real count -- another
// gap the uniform surface makes visible instead of hiding.
static uint64_t davbus_snd_overruns(void *ctx) {
    (void)ctx;
    return 0;
}

// ============================================================
// Lifecycle
// ============================================================

void davbus_register_events(davbus_host_t *h) {
    h->ev_tick = scheduler_new_event_type(h->sched, h, "tick", awacs_tick_event);
}

void davbus_reset(davbus_host_t *h) {
    davbus_t *w = h->regs;
    // Power-on register state; pacing restarts from a clean gate.  The
    // armed flag mirrors the scheduler's pending event, which machine
    // reset does not cancel — a stale tick on a reset machine grants to
    // an idle channel and disarms itself.
    w->sound_ctrl = 0;
    w->codec_ctrl = 0;
    w->byte_swap = 0;
    memset(w->codec, 0, sizeof(w->codec));
    w->credit = 0;
    w->in_credit = 0;
    w->partial_len = 0;
    w->tick_frac = 0;
    w->tick_cycles = scheduler_cpu_cycles(h->sched);
}

void davbus_connect(davbus_host_t *h) {
    // The output channel's device port (replaces nothing: attached at build).
    dbdma_port_t port = {.out = awacs_port_out, .ctx = h};
    *dbdma_chan_port(h->dbdma, h->out_chan) = port;
    if (h->input) {
        dbdma_port_t in = {.in = awacs_port_in, .ctx = h};
        *dbdma_chan_port(h->dbdma, h->in_chan) = in;
    }
}

void davbus_init(davbus_host_t *h) {
    h->stage = calloc(AWACS_CREDIT_CAP(44100) + 1, 2 * sizeof(int16_t));
    if (!h->stage)
        LOG(0, "Error: out of memory allocating the AWACS staging buffer; this machine plays no sound");

    // The shared host stream, at the codec's reset rate (rate code 0).  A
    // capture with no samples yet takes whatever rate the guest then
    // programs (audio_out_set_rate), so a boot-long capture is not split by
    // the first rate switch.
    audio_out_open(awacs_rates[0], 2);

    const sound_surface_t surface = {
        .sample_rate = davbus_snd_sample_rate,
        .volume = davbus_snd_volume,
        .muted = davbus_snd_muted,
        .out_enabled = davbus_snd_out_enabled,
        .in_enabled = davbus_snd_in_enabled,
        .frames = davbus_snd_frames,
        .peak = davbus_snd_peak,
        .overruns = davbus_snd_overruns,
        .ctx = h,
    };
    h->snd_object = sound_object_new_as(h->node, &surface, "davbus");
    if (h->input) {
        // The microphone source under the sound node
        const audio_in_codec_t codec = {.rate = davbus_codec_rate, .listening = davbus_snd_in_enabled, .ctx = h};
        h->in_stage = calloc(DAVBUS_IN_CHUNK, 2 * sizeof(int16_t));
        h->ain = audio_in_source_new(h->snd_object, &codec);
        if (!h->in_stage || !h->ain)
            LOG(0, "Error: out of memory building the sound input; this machine records silence");
    }
}

void davbus_teardown(davbus_host_t *h) {
    audio_in_source_delete(h->ain); // its nodes first, then the sound node's
    h->ain = NULL;
    free(h->in_stage);
    h->in_stage = NULL;
    if (h->snd_object) {
        // sound_object_delete(), not a hand-rolled detach-and-delete: the node
        // owns a malloc'd sound_surface_t copy AND an attached detail child,
        // and plain object_delete() frees neither -- it is not recursive.
        // Same three lines asc.c grew and leaked on (fdeaed5); this file had
        // them too.
        sound_object_delete(h->snd_object);
        h->snd_object = NULL;
    }
    free(h->stage);
    h->stage = NULL;
}
