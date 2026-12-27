// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_irq.c
// The board's interrupt router: its class (machine.interrupt_router) and
// the 68K families' route engine.  See the header.

#include "machine_irq.h"

#include "checkpoint.h"
#include "cpu.h"
#include "object.h"
#include "scheduler.h"
#include "system_internal.h"

#include <stdlib.h>

int machine_irq_update(config_t *cfg, const machine_irq_route_t *routes, int source, bool active) {
    irq_router_t *r = cfg->irq_router;
    if (active)
        r->irq |= (uint32_t)source;
    else
        r->irq &= ~(uint32_t)source;
    // Highest-priority active source wins (table ordered high→low IPL)
    int ipl = machine_irq_resolve_ipl(routes, r->irq);
    cpu_set_ipl(cfg->cpu, ipl);
    cpu_reschedule(cfg->scheduler);
    return ipl;
}

void machine_irq_cold_reset(config_t *cfg) {
    if (cfg->irq_router)
        cfg->irq_router->irq = 0;
    cpu_set_ipl(cfg->cpu, 0);
}

// === The router's object ======================================================

static void part_save_irq(void *obj, checkpoint_t *cp) {
    const irq_router_t *r = obj;
    system_write_checkpoint_data(cp, &r->irq, sizeof(r->irq));
}

// The machine's interrupt state, loaded over the state as built.
static void part_load_irq(void *obj, checkpoint_t *cp) {
    irq_router_t *r = obj;
    system_read_checkpoint_data(cp, &r->irq, sizeof(r->irq));
}

static const object_life_t irq_router_life = {.save = part_save_irq, .load = part_load_irq};

// `pending` — the raw interrupt-source bitmap the router folds into the
// CPU's level.  The bit meanings are per family (M68K_BOARD_IRQ_* and the
// family equivalents), which is why this is a bitmap and not an enum.
static DEF_GETTER(irq_router_attr_pending) {
    const irq_router_t *r = object_data(self);
    value_t v = val_uint(4, r ? (uint64_t)r->irq : 0);
    v.flags |= VFLAG_HEX;
    return v;
}

static const member_t irq_router_members[] = {
    {.kind = MK_ATTR,
     .name = "pending",
     .doc = "Interrupt sources asserted now, one bit per source (bit meanings are per family)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX | VFLAG_VOLATILE, .get = irq_router_attr_pending}},
};

// Built by the engine (machine_build.h): the board's router, its state its
// own; the board's interrupt sources reach it through cfg->irq_router.  The
// engine deletes the node.
static void *irq_router_build_construct(struct object *self, const void *params, struct config *cfg) {
    (void)self;
    (void)params;
    irq_router_t *r = calloc(1, sizeof(*r));
    if (r)
        cfg->irq_router = r;
    return r;
}
static void irq_router_build_destroy(void *state, struct config *cfg) {
    if (cfg->irq_router == state)
        cfg->irq_router = NULL;
    free(state);
}
static const object_build_ops_t irq_router_build = {.construct = irq_router_build_construct,
                                                    .destroy = irq_router_build_destroy};

const class_desc_t irq_router_class = {
    .build = &irq_router_build,
    .name = "irq_router",
    .role = "interrupt_router",
    .doc = "The board's interrupt router: each source's level, folded into the CPU's priority level",
    .members = irq_router_members,
    .n_members = sizeof(irq_router_members) / sizeof(irq_router_members[0]),
    .life = &irq_router_life,
};
