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
}

void ppc_core_construct(config_t *cfg, struct object *machine, const ppc_core_opts_t *o, const ppc_lowspeed_opts_t *l) {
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
    scc_set_clocks(cfg->scc, PPC_SCC_PCLK_HZ, l->scc_rtxc_hz);
    via_set_exact_clock(cfg->via1, cfg->machine->freq);
    // VIA1 idle input levels: PB3 is Cuda TREQ (active-low, idle high);
    // CA1 and the Cuda CB1/CB2 lines idle high
    via_input(cfg->via1, 1, 3, 1);
    via_input_c(cfg->via1, 0, 0, 1);
    via_input_c(cfg->via1, 1, 0, 1);
    via_input_c(cfg->via1, 1, 1, 1);
    // The AppleTalk connection rides the SCC's LocalTalk channel; built
    // before the board's devices, which may bind to it (an Ethernet
    // controller's EtherTalk)
    checkpoint_t *cp = machine_build_checkpoint();
    cfg->atalk = atalk_conn_new(appletalk_network(), cfg->scheduler, cfg->scc);
    machine_part_object(cfg, cp, atalk_conn_attach_object(cfg->atalk, machine_object()));
    machine_part_imagewriter(cfg, cp, false);
}

void ppc_core_connect(config_t *cfg, const ppc_lowspeed_opts_t *l) {
    scc_set_irq(cfg->scc, l->scc_irq, cfg);
    via_set_handlers(cfg->via1, l->via1_output, l->via1_shift_out, l->via1_irq, cfg);
}

void ppc_core_teardown(config_t *cfg) {
    iw_printer_delete(cfg->imagewriter);
    cfg->imagewriter = NULL;
    iw_printer_delete(cfg->atalk_imagewriter);
    cfg->atalk_imagewriter = NULL;
    atalk_conn_delete(cfg->atalk);
    cfg->atalk = NULL;
    cfg->via1 = NULL;
    cfg->scc = NULL;
    cfg->rtc = NULL;
}

struct cuda *ppc_build_cuda(config_t *cfg, checkpoint_t *cp) {
    // ADB device state, serviced through Cuda packets
    cfg->adb = adb_init(NULL, cfg->scheduler); // registered with the Cuda, below

    // The Mode3Clock tick is on: the guest clock lives behind Cuda RdTime/PRAM
    cuda_t *cuda = cuda_init(cfg->via1, cfg->rtc, cfg->adb, cfg->scheduler, /*mode3_clock=*/true);
    if (!cuda) {
        LOG(0, "Error: out of memory constructing the Cuda");
        return NULL;
    }
    machine_part_companion(cfg, cp, cuda_attach_object(cuda, machine_object()));
    return cuda;
}
