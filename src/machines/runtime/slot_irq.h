// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// slot_irq.h
// The /SLOTIRQ aggregate of the 68030/040 boards with a VIA2 (GLUE: SE/30,
// IIcx, IIx; MCU: Quadra 700/900/950).  Each request line -- the NuBus slots'
// /NMRQ, built-in video, Ethernet -- lands on a VIA2 port-A bit (active-low),
// and the chipset ORs them into the active-low /SLOTIRQ on VIA2 CA1.
//
// The chipset keeps the OR, not the bus: a bus that cannot see every
// contributor (DAFB on PA6, SONIC on PA0, the SE/30's built-in video on PA5)
// cannot compute the edge.  /SLOTIRQ is a LEVEL: "routed through an OR gate
// ... connected to the CA1 input of VIA2" (Quadra 700 and 900 developer
// notes).  The family owns the mask; these functions keep it and the VIA2
// lines in step.

#ifndef GS_MACHINES_RUNTIME_SLOT_IRQ_H
#define GS_MACHINES_RUNTIME_SLOT_IRQ_H

#include "line.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct via;

// The VIA2 port-A bits that can carry a /SLOTIRQ source (PA0-PA6)
#define SLOT_IRQ_SOURCES 0x7Fu

// The aggregate a board keeps: which sources are asserting, and the lines
// it drives from them (active low, idle high): VIA2 PA0-PA6, and /SLOTIRQ
// on VIA2 CA1.  The mask is the board's checkpointed state; the lines follow
// it.
typedef struct slot_irq {
    uint8_t mask; // bit n set = the VIA2 PA n source is asserting
    line_t pin[7];
    line_t irq;
} slot_irq_t;

// Construction: nothing asserting, every line idle high.
void slot_irq_init(slot_irq_t *s);
// Connect the lines to VIA2's PA0-PA6 and CA1.
void slot_irq_connect(slot_irq_t *s, struct via *via2);
// One source of the aggregate changes state: update the mask, drive the
// source's port-A line (active-low) and CA1 from the OR of every source.
// A `pa_bit` outside PA0-PA6 is ignored.
void slot_irq_source(slot_irq_t *s, int pa_bit, bool active);
// After a load of the mask: the lines' levels as the mask implies, without
// telling VIA2 (its pins are in its own block).
void slot_irq_loaded(slot_irq_t *s);

// The aggregate mask the VIA2 port-A input levels imply: a source is active
// while its line is low.  The family saves its mask; the two agree at every
// load (the consistency pass's check, slot_irq_consistent).
uint8_t slot_irq_mask_from_via(const struct via *via2);

// The consistency pass's invariant (consistency.h) over a family's mask and
// VIA2's pins: register it with the address of a slot_irq_check_t.
typedef struct slot_irq_check {
    struct via **via2;
    const uint8_t *mask;
} slot_irq_check_t;
bool slot_irq_consistent(void *ctx, char *why, size_t n);

#endif // GS_MACHINES_RUNTIME_SLOT_IRQ_H
