// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// amu.h
// The Macintosh II's Address Management Unit (AMU, also called the HMMU):
// the Apple IC in the 68020's PMMU socket that gives the GLUE 32-bit
// addresses when the Mac OS runs in 24-bit mode.  It is board logic, not a
// CPU unit -- the 68020 finds no coprocessor at ID 0 -- so it is modelled
// as a claim of the 24-bit window and the CPU's decode, both functions of its
// mode line (VIA2 PB3, vFC3).
// See docs/reference/machines/glue/macii.md.

#ifndef GS_MACHINES_GLUE_AMU_H
#define GS_MACHINES_GLUE_AMU_H

#include "memory.h"
#include "system_internal.h"

#include <stdbool.h>
#include <stdint.h>

// The part of the 24-bit space the AMU moves: $800000-$FFFFFF (ROM, the six
// slot windows and I/O).  $000000-$7FFFFF is RAM at the same addresses in
// both modes.
#define AMU_WINDOW_BASE  0x00800000u
#define AMU_WINDOW_PAGES ((0x01000000u - AMU_WINDOW_BASE) >> MEM_PAGE_SHIFT)

struct nubus_decode;

typedef struct glue_amu {
    config_t *cfg;
    struct nubus_decode *slots; // the slots' decode: the Mode-24 slot window in 32-bit mode
    bool armed; // the memory layout is in place: the line takes effect
    bool line_high; // vFC3's level: high is 32-bit mode
    bool mode24; // the 24-bit map is decoded
} glue_amu_t;

// The physical address the AMU gives a 24-bit address (its low 24 bits).
uint32_t amu_translate24(uint32_t addr);

// Build the AMU.  It starts in 32-bit mode and does nothing until amu_arm.
glue_amu_t *amu_new(config_t *cfg);

// Claim the window (the board's memory layout): the AMU's decode of it, with
// the Mode-24 slot window above `ram_top` that the slots' decode answers in
// 32-bit mode.
void amu_claim(glue_amu_t *amu, struct nubus_decode *slots, uint32_t ram_top);
void amu_delete(glue_amu_t *amu);

// The memory layout is complete: from now on the mode line remaps.  Applies
// the line's current level.
void amu_arm(glue_amu_t *amu);

// vFC3 changed level (high: 32-bit mode, addresses pass through; low:
// 24-bit mode).  No-op while the level is unchanged.
void amu_set_line(glue_amu_t *amu, bool high);

#endif // GS_MACHINES_GLUE_AMU_H
