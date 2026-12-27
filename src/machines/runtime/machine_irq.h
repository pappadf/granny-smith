// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_irq.h
// The 68K families' interrupt-source to CPU-IPL route engine.  The board's
// router (machine.interrupt_router, cfg->irq_router) keeps its active sources
// (one bit each, its block) and the family an ordered table of routes; an
// edge on any source
// sets or clears its bit and re-derives the IPL from the highest-priority
// active one.  GLUE, MDU and MCU route through one table, the AV through its
// own, the Plus and the Lisa through theirs -- one engine.  (The IIfx asks its
// OSS, and the PowerPC families use irq_controller.h; both are outside this.)

#ifndef GS_MACHINES_RUNTIME_MACHINE_IRQ_H
#define GS_MACHINES_RUNTIME_MACHINE_IRQ_H

#include "checkpoint.h"

#include <stdbool.h>
#include <stdint.h>

struct config;

// The router's state: the interrupt sources asserted now, one bit each; the
// bits are the family's own (M68K_BOARD_IRQ_*, AV_IRQ_*, the compact's and
// the Lisa's levels).
typedef struct irq_router {
    uint32_t irq;
} irq_router_t;

// One IRQ source → CPU-IPL routing rule.  A family's routing is an ordered
// table of these, highest IPL first, ending in a {0, 0} sentinel.
typedef struct machine_irq_route {
    int source; // IRQ source bit(s) in the router's irq
    int ipl; // CPU IPL it raises
} machine_irq_route_t;

// The IPL of the highest-priority active source in `irq`: the first route
// whose source bit is set, 0 when none is.  Pure; unit-tested.
static inline int machine_irq_resolve_ipl(const machine_irq_route_t *routes, uint32_t irq) {
    for (; routes->source; routes++)
        if (irq & (uint32_t)routes->source)
            return routes->ipl;
    return 0;
}

// Set or clear `source` in the machine's router, drive the CPU IPL from
// `routes` and reschedule; returns the new IPL.
int machine_irq_update(struct config *cfg, const machine_irq_route_t *routes, int source, bool active);

// A built machine starts with no source active and the IPL at 0 (a family's
// connect); a restore then loads the checkpoint's (machine.interrupt_router's
// block, the CPU's).  A board without the router only sets the IPL.
void machine_irq_cold_reset(struct config *cfg);

// The board's interrupt router (machine.interrupt_router) as the build
// engine makes it (machine_build.h); no parameters.
struct class_desc;
extern const struct class_desc irq_router_class;

#endif // GS_MACHINES_RUNTIME_MACHINE_IRQ_H
