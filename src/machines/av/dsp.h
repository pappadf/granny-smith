// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// dsp.h
// The AV family's DSP3210 instance: binds the generic core
// (src/core/cpu/dsp3210/) to the board — guest-physical bus hooks, the
// PSC dspOverRun reset latch, burst execution on the scheduler
// (heterogeneous multi-CPU design: the 68040 owns time, the DSP rides it
// in quantum bursts), the BIO0→PSC-L5 doorbell, and the `machine.dsp`
// object node.  Contract: docs/internals/machines/av/dsp.md.

#ifndef GS_MACHINES_AV_DSP_H
#define GS_MACHINES_AV_DSP_H

#include "checkpoint.h"
#include "system_internal.h"

#include <stdbool.h>
#include <stdint.h>

struct av_dsp;
typedef struct av_dsp av_dsp_t;

// === Lifecycle ==============================================================

av_dsp_t *av_dsp_init(config_t *cfg);
// Load a saved DSP over one as built (av_dsp_checkpoint's block).
void av_dsp_load(av_dsp_t *d, checkpoint_t *cp);

// The DSP3210 as the build engine makes it (machine_build.h): machine.dsp.
struct class_desc;
extern const struct class_desc av_dsp_class;
void av_dsp_delete(av_dsp_t *dsp);
void av_dsp_checkpoint(av_dsp_t *dsp, checkpoint_t *cp);

// === Board wiring ===========================================================

// dspOverRun ($21C) write from the PSC: bit 0 pdspReset (1 = hold), bit 1
// pdspResetEn, bit 2 pdspFrameOvr.  A bit-0 clear write releases the DSP
// (the power-on release finds the latch already 0 — hardware reset held
// the chip until then) and starts execution from external physical 0
// (StartProcessorRoutine's 7-word bootstrap); a bit-0 set write re-holds.
void av_dsp_overrun_write(av_dsp_t *dsp, uint8_t bits, uint8_t written);

// The PSC whose level 5 its BIO0 doorbell latches: the board's connect sets
// it (a peer of one known class, Connections).
struct av_psc;
void av_dsp_connect(av_dsp_t *dsp, struct av_psc *psc);

// The receiver of the PSC's dspOverRun pulse (av_psc_dsp; ctx = the av_dsp_t).
void av_dsp_overrun_hook(void *ctx, uint32_t word);

// Assert an external interrupt request (DSP3210_VEC_EXT0/EXT1) without a
// pin pulse; waking a parked core re-arms its burst promptly.
void av_dsp_irq(av_dsp_t *dsp, int vector);

// The Singer frame tick: a short active-low EXT1 (IR1N) pin pulse, once
// per sound frame while `pFrmIntEn` is set.  Latches the interrupt request
// and drives the live PS.IR1 pin mirror the kernel's calibration gadget
// and overrun polls spin on.
void av_dsp_ext1_tick(av_dsp_t *dsp);

// True when the frame engine should count a frame as unserviced: the
// previous EXT1 request is still latched with EXT1 unmasked (the kernel
// asked for frame interrupts and never woke for it).
bool av_dsp_ext1_pending(av_dsp_t *dsp);

// True once the RTM has started the DSP and it has not been re-held.
bool av_dsp_running(av_dsp_t *dsp);

// Its node in the machine's tree.
struct object;
struct object *av_dsp_object(av_dsp_t *self);

#endif // GS_MACHINES_AV_DSP_H
