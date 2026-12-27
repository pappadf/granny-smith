// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc_build.c
// The PowerPC families' shared construction prefix -- see ppc_build.h.

#include "ppc_build.h"

#include "cuda.h" // the shared behavioral Cuda model (core/peripherals/)

#include "adb.h"
#include "appletalk.h"
#include "chip_classes.h"
#include "config_seed.h"
#include "iw_printer.h"
#include "log.h"
#include "machine_build.h"
#include "machine_irq.h"
#include "memory.h"
#include "memory_class.h"
#include "ppc.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "system_internal.h"
#include "via.h"

// ============================================================================
// Constants and Macros
// ============================================================================

#define PPC_SCC_PCLK_HZ 15667200u // the ESCC's PCLK on every PowerPC board

// ============================================================================
// Operations
// ============================================================================

void ppc_core_children(struct object_emit *e, const machine_build_params_t *p, const ppc_core_opts_t *o,
                       const ppc_lowspeed_opts_t *l, const char *place) {
    const hw_profile_t *m = p->profile;
    object_emit_child(e, "memory", &memory_class,
                      &(memory_params_t){.address_bits = m->address_bits,
                                         .ram_size = p->ram_kb * 1024u,
                                         .rom_size = m->rom_size,
                                         .bus_err = MEMORY_BUS_ERR_NONE,
                                         .rom = &p->rom});
    // The scheduler before the CPU: the core attaches itself to it and
    // registers its decrementer's event type in its construct
    object_emit_child(e, "scheduler", &scheduler_class, &(scheduler_params_t){.frequency = m->freq, .cpi = o->cpi});
    object_emit_child(
        e, "cpu", ppc_class_for(m->cpu_model),
        &(ppc_params_t){
            .model = m->cpu_model, .set_identity = o->set_identity, .pvr = o->pvr, .hid1 = o->hid1, .tb_hz = o->tb_hz});
    // The RTC, with the configuration's parameter-memory records over its
    // factory content where Mac OS keeps its PRAM there (config_seed.h)
    rtc_params_t rtc = {
        .extended = true, .defaults = m->pram, .seeded = o->seed_pram, .seconds = machine_desc_clock(p->desc)};
    if (o->seed_pram)
        mac_pram_seed(m, p->desc, p->slots, &rtc.seed);
    object_emit_child_at(e, place, "rtc", &rtc_class, &rtc);
    object_emit_child_at(e, place, "serial", &scc_class,
                         &(scc_params_t){.pclk_hz = PPC_SCC_PCLK_HZ, .rtxc_hz = l->scc_rtxc_hz});
    // VIA1: timers at the classic 783.36 kHz; no PowerPC CPU clock divides
    // integrally by that, so it counts by the reduced rational of this clock
    // (via_params_t.exact_clock_hz) and guest-measured timer rates stay exact.  Its
    // inputs idle high, as a 6522's do on the board's pull-ups: PB3 Cuda TREQ
    // (active-low), CA1 and the Cuda CB1/CB2 lines.
    object_emit_child_at(e, place, "via1", &via_class,
                         &(via_params_t){.freq_factor = via_freq_factor_for_clock(m->freq), .exact_clock_hz = m->freq});
    // The behavioral Cuda on VIA1, servicing the ADB in packets; the
    // Mode3Clock tick carries the guest clock
    object_emit_with_at(
        e, place, "cuda", &cuda_object_class, &machine_cuda_build_ops, sizeof(machine_companion_params_t),
        &(machine_companion_params_t){.cuda = true, .adb = true, .mode3_clock = true, .fw240 = o->cuda_fw240});
    machine_serial_children(e);
}

void ppc_core_cells(config_t *cfg, struct object *machine, ppc_core_t *out) {
    *out = (ppc_core_t){.via1 = machine_built_child(cfg, machine, "via1"),
                        .scc = machine_built_child(cfg, machine, "serial"),
                        .rtc = machine_built_child(cfg, machine, "rtc"),
                        .cuda = machine_built_child(cfg, machine, "cuda")};
}

void ppc_core_connect(config_t *cfg, const ppc_core_t *core, const ppc_lowspeed_opts_t *l, void *irq_rx) {
    line_connect(scc_irq(core->scc), l->scc_irq, irq_rx, NULL);
    line_connect(via_irq(core->via1), l->via1_irq, irq_rx, NULL);
    machine_serial_connect(cfg, machine_object(), core->scc, false);
    machine_connect_cuda_via1(core->cuda, core->via1, core->rtc);
    // Every PowerPC model here has soft power: Cuda's PwrDown switches it off
    pulse_connect(cuda_power_off(core->cuda), system_power_off_pulse, NULL);
}
