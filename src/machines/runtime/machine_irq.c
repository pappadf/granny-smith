// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_irq.c
// The 68K families' interrupt route engine.  See the header.

#include "machine_irq.h"

#include "cpu.h"
#include "scheduler.h"
#include "system_internal.h"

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
