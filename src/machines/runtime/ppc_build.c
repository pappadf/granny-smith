// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc_build.c
// The PowerPC families' shared construction prefix -- see ppc_build.h.

#include "ppc_build.h"

#include "cuda.h" // the shared behavioral Cuda model (core/peripherals/)

#include "adb.h"
#include "appletalk.h"
#include "iw_printer.h"
#include "log.h"
#include "machine_build.h"
#include "machine_checkpoint.h"
#include "memory.h"
#include "memory_class.h"
#include "ppc.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "system_internal.h"
#include "via.h"

LOG_USE_CATEGORY_NAME("board");

// ============================================================================
// Constants and Macros
// ============================================================================

#define PPC_SCC_PCLK_HZ 15667200u // the ESCC's PCLK on every PowerPC board

// ============================================================================
// Operations
// ============================================================================

void ppc_core_children(struct object_emit *e, const machine_build_params_t *p, uint32_t cpi, const char *place) {
    const hw_profile_t *m = p->profile;
    object_emit_child(e, "memory", &memory_class,
                      &(memory_params_t){.address_bits = m->address_bits,
                                         .ram_size = p->opts->ram_kb * 1024u,
                                         .rom_size = m->rom_size,
                                         .bus_err = MEMORY_BUS_ERR_NONE,
                                         .rom = &p->opts->rom});
    object_emit_child(e, "cpu", ppc_class_for(m->cpu_model), &(ppc_params_t){.model = m->cpu_model});
    object_emit_child(e, "scheduler", &scheduler_class, &(scheduler_params_t){.frequency = m->freq, .cpi = cpi});
    object_emit_child_at(e, place, "rtc", &rtc_class, &(rtc_params_t){.extended = true, .defaults = m->pram});
    object_emit_child_at(e, place, "serial", &scc_class, NULL);
    // VIA1: timers at the classic 783.36 kHz; no PowerPC CPU clock divides
    // integrally by that, so the construct installs the reduced rational
    // (via_set_exact_clock) and guest-measured timer rates stay exact
    object_emit_child_at(e, place, "via1", &via_class,
                         &(via_params_t){.freq_factor = via_freq_factor_for_clock(m->freq)});
    // The behavioral Cuda on VIA1, servicing the ADB in packets; the
    // Mode3Clock tick carries the guest clock
    object_emit_with_at(e, place, "cuda", &cuda_object_class, &machine_cuda_build_ops,
                        sizeof(machine_companion_params_t),
                        &(machine_companion_params_t){.cuda = true, .adb = true, .mode3_clock = true});
    machine_serial_children(e, false);
}

void ppc_core_construct(config_t *cfg, struct object *machine, const ppc_core_opts_t *o, const ppc_lowspeed_opts_t *l,
                        ppc_core_t *out) {
    // No 68k MMU owns this machine's page table: host-backed regions are
    // filled through the family's own page filler
    memory_map_set_host_fill(cfg->memory_map, o->fill_page);
    // The board's straps rewrite what a restore just loaded with the same values
    if (o->set_identity)
        ppc_set_identity(cfg->ppc, o->pvr, o->hid1);
    ppc_bind_time(cfg->ppc, cfg->scheduler, cfg->machine->freq, o->tb_hz);

    cfg->rtc = machine_built_child(cfg, machine, "rtc");
    cfg->scc = machine_built_child(cfg, machine, "serial");
    cfg->via1 = machine_built_child(cfg, machine, "via1");
    *out = (ppc_core_t){
        .via1 = cfg->via1, .scc = cfg->scc, .rtc = cfg->rtc, .cuda = machine_built_child(cfg, machine, "cuda")};
    scc_set_clocks(cfg->scc, PPC_SCC_PCLK_HZ, l->scc_rtxc_hz);
    via_set_exact_clock(cfg->via1, cfg->machine->freq);
    // VIA1 idle input levels: PB3 is Cuda TREQ (active-low, idle high);
    // CA1 and the Cuda CB1/CB2 lines idle high
    via_input(cfg->via1, 1, 3, 1);
    via_input_c(cfg->via1, 0, 0, 1);
    via_input_c(cfg->via1, 1, 0, 1);
    via_input_c(cfg->via1, 1, 1, 1);
}

void ppc_core_connect(config_t *cfg, const ppc_lowspeed_opts_t *l) {
    scc_set_irq(cfg->scc, l->scc_irq, cfg);
    via_set_handlers(cfg->via1, l->via1_output, l->via1_shift_out, l->via1_irq, cfg);
    machine_serial_connect(cfg, machine_object(), cfg->scc, false);
    cuda_connect(machine_built_child(cfg, machine_object(), "cuda"), cfg->via1, cfg->rtc);
}

void ppc_core_teardown(config_t *cfg) {
    cfg->via1 = NULL;
    cfg->scc = NULL;
    cfg->rtc = NULL;
}
