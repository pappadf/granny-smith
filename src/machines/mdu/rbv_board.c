// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// rbv_board.c
// The RBV-lineage device spine and glue -- see rbv_board.h.

#include "rbv_board.h"

#include "m68k_board.h" // m68k_board_via2_irq
#include "machine_build.h"
#include "machine_checkpoint.h"

#include "adb.h"
#include "asc.h"
#include "cuda.h"
#include "egret.h"
#include "floppy.h"
#include "log.h"
#include "mmu.h"
#include "scheduler.h"
#include "scsi.h"
#include "sound_surface.h"
#include "via.h"

LOG_USE_CATEGORY_NAME("board");

// The 5380's IRQ/DRQ, routed through the RBV flags (RvSCSIRQ / RvSCSIDRQ)
// rather than a VIA2.  Context: the RBV.
static void rbv_board_scsi_irq(void *context, bool level) {
    rbv_set_scsi_irq((rbv_t *)context, level);
}
static void rbv_board_scsi_drq(void *context, bool level) {
    rbv_set_scsi_drq((rbv_t *)context, level);
}

// The sound block's interrupt -> the RBV sound flag (RvSndIRQ, RvIFR bit 4).
// The RBV emulates the VIA2-CB1 dispatch slot the shared OS interrupt code
// expects (jASCInt = Via2DT+4*ifCB1); the V8 mirrors the bit layout.
static void rbv_board_asc_irq(void *context, bool active) {
    rbv_set_snd_irq((rbv_t *)context, active);
}

void rbv_board_power_off(void *context, uint32_t word) {
    (void)word;
    config_t *cfg = (config_t *)context;
    LOG(1, "%s soft power-off", cfg->machine->name);
    if (cfg->scheduler)
        scheduler_stop(cfg->scheduler);
}

void rbv_board_children(struct object_emit *e, const rbv_board_spec_t *spec, rbv_variant_t variant, uint8_t sense,
                        int n_drives) {
    // With no companion the ADB transceiver is VIA1's shift register; Egret
    // and Cuda service ADB themselves (adb_iop_transact), and own its bus.
    if (spec->companion == RBV_BOARD_NO_COMPANION)
        object_emit_with(e, "adb_transceiver", &adb_transceiver_class, &machine_adb_build_ops, 0, NULL);
    else if (spec->companion == RBV_BOARD_EGRET)
        object_emit_with(e, "egret", &egret_object_class, &machine_egret_build_ops, sizeof(machine_companion_params_t),
                         &(machine_companion_params_t){.adb = true});
    else
        object_emit_with(e, "cuda", &cuda_object_class, &machine_cuda_build_ops, sizeof(machine_companion_params_t),
                         &(machine_companion_params_t){.cuda = true, .adb = true});
    // The NCR 5380 (the V8 boards': the Combo's 53C80)
    object_emit_with(e, "scsi", &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                     &(machine_scsi_params_t){.ncr5380 = true});
    // The internal speaker takes the left channel
    object_emit_with(
        e, "sound", sound_class_named("asc"), &machine_asc_build_ops, sizeof(asc_params_t),
        &(asc_params_t){.mix = ASC_MIX_CH_A, .version = spec->asc_version, .fifo_only = spec->asc_fifo_only});
    object_emit_child(e, "floppy", floppy_class_for(FLOPPY_TYPE_SWIM),
                      &(floppy_params_t){.type = FLOPPY_TYPE_SWIM, .n_drives = n_drives});
    // A board chip: machine.board.rbv
    object_emit_child_at(e, "board", "rbv", &rbv_class, &(rbv_params_t){.variant = variant, .sense = sense});
}

void rbv_board_construct(config_t *cfg, struct object *machine, rbv_board_devs_t *d) {
    d->egret = machine_built_child(cfg, machine, "egret");
    d->cuda = machine_built_child(cfg, machine, "cuda");
    d->adb = d->egret  ? egret_adb(d->egret)
             : d->cuda ? cuda_adb(d->cuda)
                       : machine_built_child(cfg, machine, "adb_transceiver");
    d->scsi = machine_built_child(cfg, machine, "scsi");
    d->asc = machine_built_child(cfg, machine, "sound");
    d->floppy = machine_built_child(cfg, machine, "floppy");
    d->rbv = machine_built_child(cfg, machine, "rbv");
    struct object *board = machine_built_node(cfg, machine, "board");
    if (d->rbv && board)
        machine_node_move(rbv_object(d->rbv), board, NULL);
}

void rbv_board_connect(config_t *cfg, const rbv_board_devs_t *d, via_t *via1, rtc_t *rtc) {
    // Through the RBV, not a VIA2
    line_connect(ncr5380_irq_line(d->scsi), rbv_board_scsi_irq, d->rbv, NULL);
    line_connect(ncr5380_drq_line(d->scsi), rbv_board_scsi_drq, d->rbv, NULL);
    line_connect(rbv_irq(d->rbv), m68k_board_via2_irq, cfg, NULL); // the combined interrupt -> IPL 2, VIA2's level
    line_connect(asc_irq(d->asc), rbv_board_asc_irq, d->rbv, NULL); // sound IRQ -> RvIFR bit 4
    // The companion owns ADB / RTC / PRAM / the 1-second tick / soft power-off
    // over VIA1's shift register; with none, the ADB transceiver is on VIA1
    // and the board bit-bangs the RTC there (the IIci)
    if (d->egret) {
        machine_connect_egret_via1(d->egret, via1, rtc);
        pulse_connect(egret_power_off(d->egret), rbv_board_power_off, cfg);
    } else if (d->cuda)
        machine_connect_cuda_via1(d->cuda, via1, rtc);
    else {
        machine_connect_adb_via1(d->adb, via1);
        machine_connect_rtc_via1(rtc, via1);
    }
}
