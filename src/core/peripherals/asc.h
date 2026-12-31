// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// asc.h
// Public interface for Apple Sound Chip (ASC) emulation: the discrete ASC, the
// integrated chipsets' FIFO-only block, and the Enhanced ASC (EASC, 343S1036)
// of the Quadra 700/900/950.

#ifndef ASC_H
#define ASC_H

// === Includes ===

#include "checkpoint.h"
#include "common.h"
#include "line.h"
#include "reg_port.h"
#include "scheduler.h"

#include <stdint.h>

// === Forward Declarations ===

struct asc;

// === Type Definitions ===

// Opaque handle for the ASC peripheral state
typedef struct asc asc_t;

// Board-level fold of the ASC's stereo output to the (mono) internal
// speaker: IIx/IIcx wire the speaker to the left channel; the SE/30 board
// sums both channels. (Headphone-jack stereo switching is deliberately not
// modeled.)
typedef enum asc_mix {
    ASC_MIX_CH_A = 0, // speaker = left channel (IIx, IIcx)
    ASC_MIX_SUM = 1, // speaker = left + right analog mix, averaged (SE/30)
} asc_mix_t;

// === Lifecycle (Constructor / Destructor / Checkpoint) ===

struct object; // `node`: the one the build engine made, or NULL (object_claim)
// Creates and initialises an ASC instance (the board maps its register port)
asc_t *asc_init(struct object *node, scheduler_t *scheduler);
// Load a saved asc over one as built.
void asc_load(asc_t *asc, checkpoint_t *checkpoint);

// Frees all resources associated with an ASC instance
void asc_delete(asc_t *asc);
// For a dry run (object_build_ops_t.made): the register view, `asc`, that
// asc_init makes under the sound node -- the source of the chip's events.
struct object_emit;
void asc_made(struct object_emit *e);

// Power On Clear: the chip state asc_init constructs, keeping the wiring and
// the board's speaker mix.  A power cycle's half (POC* is the chip's power-on
// clear input; nothing we hold puts it on the /RESET net).
void asc_power_on(asc_t *asc);

// Saves ASC state to a checkpoint
void asc_checkpoint(asc_t *restrict asc, checkpoint_t *checkpoint);

// === Wiring ===

// The interrupt output, active high (true = asserted): a computed line whose
// receiver hears each change, and a reset's drop.  The GLUE machines connect
// it to VIA2 CB1 (active low: via_ctl_in_low); RBV machines to RvIFR bit 4;
// OSS machines to their per-source mask model.  The chip model itself stays
// chipset-agnostic.
line_t *asc_irq(asc_t *asc);

// Selects the board's speaker mix (see asc_mix_t). Not checkpointed —
// machines call this unconditionally right after asc_init.
void asc_set_mix(asc_t *asc, asc_mix_t mix);

// The sound block as the build engine makes it (machine_build.h): `sound`,
// a node of the shared `asc` sound class, with these parameters -- the
// board's speaker fold, and the variant a board carries (0: the ASC's own
// version byte; fifo_only: no wavetable, always draining, the V8's; mono:
// that block with FIFO A alone, as all but the LC 520's kin; easc:
// the Enhanced ASC, which sets its own version byte).
typedef struct asc_params {
    asc_mix_t mix;
    uint8_t version;
    bool fifo_only;
    bool mono;
    bool easc;
} asc_params_t;

// Sets the chip's read-only VERSION byte ($800): $00 for the discrete ASC,
// another value for an ASC block integrated into a decoder (the V8 family's
// sound is "a subset of the Apple Sound Chip" and identifies as one).  Call
// right after asc_init; a power-on clear keeps it.
void asc_set_version(asc_t *asc, uint8_t version);

// Makes this a FIFO-only sound block: no wavetable synthesis and no "off"
// mode, the FIFOs draining at the sample rate from power-on (the V8 family's
// "subset of the Apple Sound Chip", which "does not support wavetable mode";
// the Color Classic's ROM plays its boot sound without ever writing the mode
// register).  A `mono` block plays FIFO A alone, and its interrupt follows that
// FIFO's level only.  Call right after asc_init.
void asc_set_fifo_only(asc_t *asc, bool mono);

// Makes this the Enhanced ASC (343S1036): VERSION $B0, no wavetable mode, a
// fixed 44.1 kHz output with per-channel sample-rate conversion, CD-XA
// decompression and left/right scale factors, level-sensitive maskable
// "less than half full" interrupts, read-only FIFO status, and a record mode
// on channel A.  Call right after asc_init.
void asc_set_easc(asc_t *asc);

// === Operations ===

// The chip's registers in its own terms: `reg` is the offset in its 4 KB
// space (the sample RAM below $800, the register file above).  The board
// decodes the window and calls the port.
extern const reg_port8_t asc_reg_port;

#endif // ASC_H
