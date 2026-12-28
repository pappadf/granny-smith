// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// singer.c
// Singer codec + PSC sound frame engine — see singer.h.  The structural
// twin of the VDC field engine: a cadenced scheduler event, guest-
// programmed geometry (sndSize/pSndRate/bases), a host seam (audio out
// via audio_out.h, audio in from the shared audio-in source, audio_in.h),
// and interrupt
// lines (PSC-VIA2 bit 6 + DSP EXT1, both gated by pFrmIntEn).
//
// The engine is phase-locked to the same absolute time formula as the
// PSC's free-running sndPhase (psc.c psc_snd_phase): sample index
// s(t) = floor(t * rate / 1e9), frame index f = s / sndSize, and the
// event fires at each frame boundary — so the play position the guest
// polls and the frame interrupts it receives can never drift apart.

#include "singer.h"

#include "av.h"
#include "dsp.h"
#include "psc.h"

#include "dsp3210.h" // DSP3210_VEC_EXT1

#include "audio_in.h"
#include "audio_out.h"
#include "checkpoint.h"
#include "chip_classes.h"
#include "log.h"
#include "machine_build.h"
#include "machine_irq.h"
#include "machine_profile.h"
#include "mmu.h"
#include "object.h"
#include "platform_hooks.h"
#include "scheduler.h"
#include "sound_surface.h"
#include "system.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// The codec and its frame engine log as the PSC's sound object (psc_sound);
// the microphone source logs as its own (audio_in.c).
LOG_GATE(psc_sound, .role = "sound");

// sndComCtl fields.
#define SND_FRM_INT_EN (1u << 6)
#define SND_IN_EN      (1u << 7)
#define SND_OUT_EN     (1u << 8)

// Largest half-buffer the engine will stage per frame (the shipped driver
// always programs 240; the register is 16-bit).
#define SINGER_MAX_FRAMES AV_SND_MAX_FRAMES

struct av_singer {
    // --- plain data (checkpointed up to `cfg`) ---
    uint64_t frames; // output sample frames pushed since power-on (machine.sound.frames)
    uint32_t overruns; // category-two frame overruns raised to the host
    uint32_t missed; // consecutive gated ticks that found the previous EXT1 unserviced
    uint32_t open_rate; // rate the host stream was opened at
    uint16_t last_com; // previous sndComCtl (edge-triggered logging)

    // Last input-engine configuration logged, so a change is reported once
    // rather than every 10 ms frame.  PlainTalk recognition works through
    // this same engine, so what the Sound cdev's 8-bit recorder programs
    // DIFFERENTLY from what the recognizer programs is the whole question.
    uint32_t dbg_in_base, dbg_in_frames, dbg_in_rate, dbg_in_ctl;
    int32_t out_peak; // loudest |sample| driven to the host since power-on (machine.sound.peak)

    // --- pointers (not checkpointed) ---
    config_t *cfg;
    sched_event_t ev_frame; // its event types (scheduler handles)
    av_psc_t *psc; // the PSC whose sound registers it plays (av_singer_set_psc)
    av_dsp_t *dsp; // the DSP the frame ticks (av_singer_set_dsp)
    int16_t *stage; // staging buffer for one half-buffer (stereo)
    struct object *object; // the machine.sound node
    audio_in_source_t *ain; // the microphone source (machine...sound.audioin)
};

static void singer_frame_event(void *source, uint64_t data);

// Codec rate and half-buffer size: the PSC's accessors, which sndPhase uses
// too, so the play position and the frame interrupts share one grid.
static uint32_t singer_rate(av_singer_t *s) {
    return s->psc ? av_psc_snd_rate(s->psc) : 24000u; // before the PSC connects: power-on zero
}

static uint32_t singer_size(av_singer_t *s) {
    return s->psc ? av_psc_snd_frames(s->psc) : 240u;
}

// ============================================================
// The frame engine
// ============================================================

// A/D gain ladder (singerCtl bits 12-19): the same 1.5 dB
// steps upwards, 0 dB to +22.5 dB.  The driver's `singerCtlInit` selects
// +7.5 dB on both channels, and the speech front end's AGC drives this
// field, so an unmodelled A/D gain leaves every recorded level wrong.
static const uint32_t singer_adgain_x65536[16] = {
    65536,  77890,  92572,  110022, 130762, 155410, 184706, 219523,
    260904, 310084, 368536, 438006, 520571, 618700, 735326, 873937,
};

// Stage the guest's output half-buffer with singerCtl attenuation/mute
// applied — the capture sink then records exactly what the codec drives.
static void singer_stage_output(av_singer_t *s, uint32_t base, uint32_t nframes) {
    uint32_t ctl = av_psc_snd_read32(s->psc, 0x04); // singerCtl
    uint32_t gl = audio_atten_1p5db_x65536[(ctl >> 8) & 15]; // pLeftAtten
    uint32_t gr = audio_atten_1p5db_x65536[(ctl >> 4) & 15]; // pRightAtten
    bool mute = (ctl & (1u << 22)) != 0;
    for (uint32_t i = 0; i < nframes; i++) {
        uint32_t addr = base + i * 4;
        int16_t l = 0, r = 0;
        if (!mute) {
            // Reads may address ROM: CycloneBeep plays the chime PCM
            // straight out of the ROM image at $408C5D24.
            l = (int16_t)memory_phys_read16(addr);
            r = (int16_t)memory_phys_read16(addr + 2);
            l = (int16_t)(((int32_t)l * (int32_t)gl) >> 16);
            r = (int16_t)(((int32_t)r * (int32_t)gr) >> 16);
            int32_t al = l < 0 ? -l : l, ar = r < 0 ? -r : r;
            if (al > s->out_peak)
                s->out_peak = al;
            if (ar > s->out_peak)
                s->out_peak = ar;
        }
        s->stage[i * 2] = l;
        s->stage[i * 2 + 1] = r;
    }
}

// Fill the guest's input half-buffer from the selected audio-in source
// (silence when none — the "mic absent" presentation).
static void singer_fill_input(av_singer_t *s, uint32_t base, uint32_t nframes) {
    if (base >= 0x40000000u)
        return; // never DMA into ROM/NuBus space
    audio_in_source_pull(s->ain, s->stage, nframes, singer_rate(s));
    // The codec's A/D gain sits ahead of the converter, so it scales what
    // the DMA deposits (singerCtl bits 12-19).  Read it BEFORE the source
    // taps: they report on the pre-gain signal, and the advisory needs the
    // ladder setting to predict clipping at the converter.
    uint32_t ctl = av_psc_snd_read32(s->psc, 0x04); // singerCtl
    uint32_t agl = singer_adgain_x65536[(ctl >> 16) & 15]; // pLeftGain
    uint32_t agr = singer_adgain_x65536[(ctl >> 12) & 15]; // pRightGain
    audio_in_source_tap(s->ain, s->stage, nframes, singer_rate(s), agl);

    if (agl != 65536 || agr != 65536) {
        for (uint32_t i = 0; i < nframes; i++) {
            // A gain of at most +22.5 dB keeps the int16 product inside int32
            s->stage[i * 2] = audio_sat16((int32_t)(((int64_t)s->stage[i * 2] * agl) >> 16));
            s->stage[i * 2 + 1] = audio_sat16((int32_t)(((int64_t)s->stage[i * 2 + 1] * agr) >> 16));
        }
    }
    if (base != s->dbg_in_base || nframes != s->dbg_in_frames || singer_rate(s) != s->dbg_in_rate ||
        ctl != s->dbg_in_ctl) {
        s->dbg_in_base = base;
        s->dbg_in_frames = nframes;
        s->dbg_in_rate = singer_rate(s);
        s->dbg_in_ctl = ctl;
        LOG_CLASS_OBJ(psc_sound, s->object, 2,
                      "input engine: base $%08X %u frames @%u Hz singerCtl $%08X (adgain %.2fx) sndComCtl $%04X", base,
                      nframes, singer_rate(s), ctl, (double)agl / 65536.0, av_psc_snd_read16(s->psc, 0x00));
    }
    audio_in_source_meter(s->ain, s->stage, nframes, singer_rate(s));
    for (uint32_t i = 0; i < nframes; i++) {
        memory_phys_write16(base + i * 4, (uint16_t)s->stage[i * 2]);
        memory_phys_write16(base + i * 4 + 2, (uint16_t)s->stage[i * 2 + 1]);
    }
}

// The frame grid in CPU cycles: boundary f lies at f * size * freq / rate
// cycles from time zero (phase-locked to sndPhase).  Events are scheduled
// in whole cycles at the CEILING of a boundary, so the firing time is never
// before it and the frame index derived from it is exactly f.
static uint64_t singer_frame_at(av_singer_t *s, uint64_t cycles) {
    uint64_t per = (uint64_t)singer_size(s) * s->cfg->machine->freq;
    return cycles * singer_rate(s) / per;
}

// Arm the event for the next boundary of the current grid.
static void singer_arm_next(av_singer_t *s) {
    uint64_t now = scheduler_cpu_cycles(s->cfg->scheduler);
    uint64_t rate = singer_rate(s);
    uint64_t per = (uint64_t)singer_size(s) * s->cfg->machine->freq;
    uint64_t next = singer_frame_at(s, now) + 1;
    uint64_t target = (next * per + rate - 1) / rate; // ceiling: never early
    scheduler_new_cpu_event(s->cfg->scheduler, s->ev_frame, 0, target > now ? target - now : 1, 0);
}

void av_singer_cadence_changed(av_singer_t *s) {
    if (!has_event(s->cfg->scheduler, s->ev_frame))
        return; // not started yet: the start arms on the new grid
    remove_event(s->cfg->scheduler, s->ev_frame);
    singer_arm_next(s);
}

static void singer_frame_event(void *source, uint64_t data) {
    (void)data;
    av_singer_t *s = (av_singer_t *)source;
    uint32_t size = singer_size(s);
    uint32_t rate = singer_rate(s);
    uint16_t com = av_psc_snd_read16(s->psc, 0x00);

    // The frame index this boundary begins.
    uint64_t frame = singer_frame_at(s, scheduler_cpu_cycles(s->cfg->scheduler));
    // The half that just FINISHED playing/recording.  Hardware touches
    // samples progressively across the frame; emitting the half at the
    // END of its window reads the state the guest had staged while it
    // "played" — CycloneBeep re-points sndOutBase just after the phase
    // wraps, and a start-of-frame snapshot would replay a stale half.
    uint32_t half = (uint32_t)((frame + 1) & 1);

    if (com & SND_OUT_EN) {
        uint32_t base = av_psc_snd_read32(s->psc, 0x14) + half * size * 4; // sndOutBase
        audio_out_ensure_rate(rate);
        singer_stage_output(s, base, size);
        audio_out_push(s->stage, (int)size);
        s->frames += size; // sample frames, the unit machine.sound.frames is in
    }
    if (com & SND_IN_EN) {
        uint32_t base = av_psc_snd_read32(s->psc, 0x10) + half * size * 4; // sndInBase
        singer_fill_input(s, base, size);
    }

    if ((com ^ s->last_com) & (SND_FRM_INT_EN | SND_OUT_EN | SND_IN_EN))
        LOG_CLASS_OBJ(psc_sound, s->object, 2, "sndComCtl now $%04X at frame %llu (int %d out %d in %d)", com,
                      (unsigned long long)frame, !!(com & SND_FRM_INT_EN), !!(com & SND_OUT_EN), !!(com & SND_IN_EN));
    // Host capture lifecycle, on the GUEST's own gate — the mirror of the
    // VDC clock driving platform_video_in_state.  A browser platform attaches its
    // microphone track here, so the recording indicator is lit only while
    // the guest is genuinely recording.  This must NOT be driven from the
    // machine.audioin source setter: that merely echoes back the selection
    // the caller just made, which re-enters the frontend's own stream
    // reconciliation and races it.
    if ((com ^ s->last_com) & SND_IN_EN)
        platform_audio_in_state((com & SND_IN_EN) != 0);
    s->last_com = com;

    if (com & SND_FRM_INT_EN) {
        // Frame overruns, by the developer note's categories: a tick that
        // finds the previous EXT1 still latched is category one, the DSP's
        // own business; the SECOND such tick in a row (two interrupts
        // received, none acknowledged) is category two, which the interrupt
        // logic reports to the host: sticky $21C bit 2 + L5 bit 1, after
        // which the real-time manager resets the DSP.  (Category three, the
        // logic's own DSP reset by the sixth frame, is not modelled.)
        if (av_dsp_running(s->dsp) && av_dsp_ext1_pending(s->dsp)) {
            if (++s->missed == 2) {
                s->overruns++;
                LOG_CLASS_OBJ(psc_sound, s->object, 1, "frame overrun (frame %llu)", (unsigned long long)frame);
                av_psc_dsp_frame_overrun(s->psc);
            }
        } else {
            s->missed = 0;
        }
        // The host IFR bit and the DSP tick are the SAME gated tick.
        av_psc_via2_latch(s->psc, AV_PSC_VIA2_SNDFRM);
        av_dsp_ext1_tick(s->dsp);
    }

    // Next boundary (a cadence the guest reprograms re-arms on its own grid
    // at once: av_singer_cadence_changed).
    singer_arm_next(s);
}

// === machine.sound surface (sound_surface.h) =================================
//
// The Singer is the one engine that already modelled sound INPUT, which is why
// in_enabled and overruns were on its class and nowhere else.  They are part
// of the shared vocabulary now, so the AWACS machines present them too --
// reading false and 0 until their input path is written.
//
// Volume and mute come from singerCtl the same way singer_stage_output reads
// them: the pLeftAtten ladder index on the 0..7 slider scale, and pMute.

static uint32_t av_snd_sample_rate(void *ctx) {
    av_singer_t *s = (av_singer_t *)ctx;
    return s ? singer_rate(s) : 0;
}
static uint32_t av_snd_volume(void *ctx) {
    av_singer_t *s = (av_singer_t *)ctx;
    if (!s)
        return 0;
    uint32_t ctl = av_psc_snd_read32(s->psc, 0x04);
    return sound_volume_from_atten((ctl >> 8) & 15u); // pLeftAtten
}
static bool av_snd_muted(void *ctx) {
    av_singer_t *s = (av_singer_t *)ctx;
    if (!s)
        return true;
    return (av_psc_snd_read32(s->psc, 0x04) & (1u << 22)) != 0; // pMute
}
static bool av_snd_out_enabled(void *ctx) {
    av_singer_t *s = (av_singer_t *)ctx;
    return s && (av_psc_snd_read16(s->psc, 0x00) & SND_OUT_EN);
}
static bool av_snd_in_enabled(void *ctx) {
    av_singer_t *s = (av_singer_t *)ctx;
    return s && (av_psc_snd_read16(s->psc, 0x00) & SND_IN_EN);
}
static uint64_t av_snd_frames(void *ctx) {
    av_singer_t *s = (av_singer_t *)ctx;
    return s ? s->frames : 0;
}
static int32_t av_snd_peak(void *ctx) {
    av_singer_t *s = (av_singer_t *)ctx;
    return s ? s->out_peak : 0;
}
static uint64_t av_snd_overruns(void *ctx) {
    av_singer_t *s = (av_singer_t *)ctx;
    return s ? s->overruns : 0;
}

// ============================================================
// Lifecycle
// ============================================================

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(av_singer_t, cfg);

// What the audio-in source asks of the codec: its rate, and whether the
// guest is recording
static uint32_t singer_codec_rate(void *ctx) {
    return singer_rate(ctx);
}
static bool singer_listening(void *ctx) {
    return (((av_singer_t *)ctx)->last_com & SND_IN_EN) != 0;
}

av_singer_t *av_singer_init(struct object *node, config_t *cfg) {
    av_singer_t *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->cfg = cfg;
    s->stage = calloc(SINGER_MAX_FRAMES, 2 * sizeof(int16_t));
    if (!s->stage) {
        free(s);
        return NULL;
    }

    s->ev_frame = scheduler_new_event_type(cfg->scheduler, s, "frame", &singer_frame_event);

    // Sound input's gate is host-observed: the platform pulls it when the
    // machine is booted (`listening`); only a run-time change is pushed.

    // The shared host stream + capture sink (stereo at the codec rate).
    s->open_rate = singer_rate(s);
    audio_out_open(s->open_rate, 2);

    const sound_surface_t surface = {
        .sample_rate = av_snd_sample_rate,
        .volume = av_snd_volume,
        .muted = av_snd_muted,
        .out_enabled = av_snd_out_enabled,
        .in_enabled = av_snd_in_enabled,
        .frames = av_snd_frames,
        .peak = av_snd_peak,
        .overruns = av_snd_overruns,
        .ctx = s,
    };
    s->object = sound_object_new_as(node, &surface, "psc_sound");

    // The microphone source the input engine pulls from:
    // machine.board.psc.sound.audioin
    const audio_in_codec_t codec = {.rate = singer_codec_rate, .listening = singer_listening, .ctx = s};
    s->ain = audio_in_source_new(s->object, &codec);
    if (!s->ain) {
        av_singer_delete(s);
        return NULL;
    }

    LOG_CLASS_OBJ(psc_sound, s->object, 2, "Singer init (%u Hz)", s->open_rate);
    return s;
}

// Load a saved Singer over one as built, then re-open the host output stream
// at the saved rate (the record gate is pulled by the platform once the
// machine runs, as for the video digitizer).
void av_singer_load(av_singer_t *s, checkpoint_t *cp) {
    checkpoint_load_prefix(cp, s, av_singer_t);
    audio_in_source_load(s->ain, cp);
    s->open_rate = singer_rate(s);
    audio_out_open(s->open_rate, 2);
}

void av_singer_delete(av_singer_t *s) {
    if (!s)
        return;
    audio_in_source_delete(s->ain); // its nodes first, then the sound node's
    if (s->object) {
        // The sound node only: sound_object_delete() takes the malloc'd surface
        // copy and the attached detail child with it, which object_delete()
        // does not.
        sound_object_delete(s->object);
    }
    if (s->cfg)
        scheduler_forget_source(s->cfg->scheduler, s);
    free(s->stage);
    free(s);
}

void av_singer_checkpoint(av_singer_t *s, checkpoint_t *cp) {
    if (!s || !cp)
        return;
    checkpoint_save_prefix(cp, s, av_singer_t);
    audio_in_source_checkpoint(s->ain, cp);
}

// Built by the engine (machine_build.h): the frame engine.  Its node's class
// is the shared sound surface's, so its block is these operations' (keyed by
// its node).
static void *singer_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    return av_singer_init(self, cfg);
}
// /RESET: the PSC's sound block clears with the PSC (psc.c), so the engine's
// own edge and overrun state starts over; the frame clock keeps its phase.
static void singer_life_reset(void *self) {
    av_singer_t *s = self;
    if (s->last_com & SND_IN_EN)
        platform_audio_in_state(false); // the guest's recording gate closed
    s->last_com = 0;
    s->missed = 0;
}
// The block: the prefix, the audio-in source's state, then its WAV blob's
// length (its bytes, if any, follow and are checked by the load).
static bool singer_life_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)params, (void)facts;
    const uint64_t sizes[] = {av_singer_t_cp_prefix, audio_in_source_saved_size, sizeof(uint32_t)};
    return checkpoint_check_record_sizes(cp, path, sizes, 3);
}
OBJECT_LIFE_SAVE_LOAD(singer_life, av_singer_t, av_singer_checkpoint, av_singer_load, .check = singer_life_check,
                      .reset = singer_life_reset);
OBJECT_DESTROY_WITH(singer_build_destroy, av_singer_t, av_singer_delete)
void av_singer_set_psc(av_singer_t *s, av_psc_t *psc) {
    s->psc = psc;
}

void av_singer_set_dsp(av_singer_t *s, av_dsp_t *dsp) {
    s->dsp = dsp;
}

void av_singer_start_frames(av_singer_t *s) {
    // First boundary of the absolute formula
    if (!has_event(s->cfg->scheduler, s->ev_frame))
        singer_arm_next(s);
}

// The audio input the construct makes under the sound node
static void singer_build_made(const void *params, struct object_emit *e) {
    (void)params;
    object_emit_child(e, "audioin", &audio_in_class, NULL);
}

const object_build_ops_t av_singer_build_ops = {.construct = singer_build_construct,
                                                .destroy = singer_build_destroy,
                                                .made = singer_build_made,
                                                .life = &singer_life};
