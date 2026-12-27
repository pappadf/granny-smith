// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// singer.h
// The Singer codec + PSC sound frame engine — the AV family's sound
// datapath.  Contract: docs/internals/machines/av/singer.md.
//
// The engine runs a scheduler event at the programmed frame cadence
// (`sndSize` sample frames at the `pSndRate` codec rate, phase-locked to
// the same time formula as the PSC's `sndPhase` free-runner).  Per frame,
// when enabled: copy the guest's `sndOutBase` half-buffer to the host
// audio stream (attenuation per `singerCtl`), fill the `sndInBase` half
// from the audio-in source, raise PSC-VIA2 IFR bit 6 (`PSCSNDFRM`) and
// pulse DSP EXT1 — both gated by `pFrmIntEn` — and detect frame overruns
// (`pdspFrameOvr` + L5 bit 1) when the previous tick went unserviced.

#ifndef GS_MACHINES_AV_SINGER_H
#define GS_MACHINES_AV_SINGER_H

#include "checkpoint.h"
#include "system_internal.h"

#include <stdbool.h>
#include <stdint.h>

struct av_singer;
typedef struct av_singer av_singer_t;

// singerStat presentation: BI1/BI3 set —
// the DSP driver's 3-way input-source decode reads "source 1", the
// microphone presentation — BI4 set for the shipped output-port choice,
// and pValidData so recorded A/D data reads as valid.  Board straps, not
// chip state; both AV boards present the same value.
#define AV_SINGER_STAT 0x0040000Du

// === Lifecycle ==============================================================

struct object; // `node`: the one the build engine made, or NULL (object_claim)
av_singer_t *av_singer_init(struct object *node, config_t *cfg);

// The Singer frame engine as the build engine makes it (machine_build.h): the
// PSC's child `sound`, a node of sound_class_named("psc_sound"), with the
// audio input under it.
struct object_build_ops;
extern const struct object_build_ops av_singer_build_ops;

// Connect the frame engine to the PSC whose sound registers it plays (the
// PSC's connect: it is the PSC's child).
struct av_psc;
void av_singer_set_psc(av_singer_t *s, struct av_psc *psc);

// The DSP the frame ticks (EXT1) and whose overrun it watches: the board's
// connect sets it.
struct av_dsp;
void av_singer_set_dsp(av_singer_t *s, struct av_dsp *dsp);

// Power-on (its PSC's): the frame clock runs, unless it already does (it
// re-arms itself, so a power cycle keeps its phase; a load brings it back
// with the event queue).
void av_singer_start_frames(av_singer_t *s);
// The guest changed the cadence (rate or sndSize): the pending frame event
// was on the old grid, so re-arm it for the next boundary of the new one.
void av_singer_cadence_changed(av_singer_t *s);
// Load a saved Singer over one as built (av_singer_checkpoint's block).
void av_singer_load(av_singer_t *s, checkpoint_t *cp);
void av_singer_delete(av_singer_t *s);
void av_singer_checkpoint(av_singer_t *s, checkpoint_t *cp);

#endif // GS_MACHINES_AV_SINGER_H
