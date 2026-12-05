// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// rbv_board.c
// The RBV-lineage device spine and glue -- see rbv_board.h.

#include "rbv_board.h"

#include "m68k_board.h" // m68k_board_via2_irq
#include "machine_checkpoint.h"
#include "machine_teardown.h"

#include "adb.h"
#include "asc.h"
#include "cuda.h"
#include "egret.h"
#include "floppy.h"
#include "log.h"
#include "mmu.h"
#include "scheduler.h"
#include "scsi.h"
#include "via.h"

LOG_USE_CATEGORY_NAME("board");

MACHINE_PART_SAVE_EXTERN(rbv, rbv_checkpoint, rbv_t)
MACHINE_PART_LOAD_EXTERN(rbv, rbv_load, rbv_t)

// The 5380's IRQ/DRQ, routed through the RBV flags (RvSCSIRQ / RvSCSIDRQ)
// rather than a VIA2.  Context: the slot the RBV is built into.
static void rbv_board_scsi_irq(void *context, bool level) {
    rbv_t *rbv = *(rbv_t **)context;
    if (rbv) // the 5380 is built before the RBV
        rbv_set_scsi_irq(rbv, level);
}
static void rbv_board_scsi_drq(void *context, bool level) {
    rbv_t *rbv = *(rbv_t **)context;
    if (rbv)
        rbv_set_scsi_drq(rbv, level);
}

// The sound block's interrupt -> the RBV sound flag (RvSndIRQ, RvIFR bit 4).
// The RBV emulates the VIA2-CB1 dispatch slot the shared OS interrupt code
// expects (jASCInt = Via2DT+4*ifCB1); the V8 mirrors the bit layout.
static void rbv_board_asc_irq(void *context, bool active) {
    rbv_set_snd_irq((rbv_t *)context, active);
}

void rbv_board_power_off(void *context) {
    config_t *cfg = (config_t *)context;
    LOG(1, "%s soft power-off", cfg->machine->name);
    if (cfg->scheduler)
        scheduler_stop(cfg->scheduler);
}

int rbv_board_build_devices(config_t *cfg, checkpoint_t *cp, const rbv_board_spec_t *spec,
                            const rbv_board_slots_t *slots) {
    // With no companion the ADB transceiver is VIA1's shift register; Egret
    // and Cuda drive ADB themselves (adb_iop_transact), so no VIA.
    cfg->adb = adb_init(spec->companion == RBV_BOARD_NO_COMPANION ? cfg->via1 : NULL, cfg->scheduler);
    machine_part_adb(cfg, cp, spec->companion == RBV_BOARD_NO_COMPANION);

    machine_part_images(cfg, cp);

    cfg->scsi = machine_scsi_bus_init(cfg, "scsi");
    scsi_5380_attach(cfg->scsi); // the NCR 5380 (the V8 boards': the Combo's 53C80)
    machine_part_object(cfg, cp, scsi_object(cfg->scsi));
    // Through the RBV, not a VIA2
    line_connect(ncr5380_irq_line(cfg->scsi), rbv_board_scsi_irq, slots->rbv, NULL);
    line_connect(ncr5380_drq_line(cfg->scsi), rbv_board_scsi_drq, slots->rbv, NULL);

    struct asc *asc = *slots->asc = asc_init(cfg->scheduler);
    if (!asc)
        return -1;
    machine_part_obj(cfg, cp, "machine.sound", part_save_asc, part_load_asc, asc);
    if (spec->asc_version)
        asc_set_version(asc, spec->asc_version);
    if (spec->asc_fifo_only)
        asc_set_fifo_only(asc); // no wavetable, always draining
    asc_set_mix(asc, ASC_MIX_CH_A); // the internal speaker takes the left channel

    cfg->floppy = floppy_init(FLOPPY_TYPE_SWIM, cfg->scheduler, machine_floppy_count(cfg), config_images(cfg));
    machine_part_object(cfg, cp, floppy_object(cfg->floppy));

    // The companion owns ADB / RTC / PRAM / the 1-second tick / soft
    // power-off over VIA1's shift register; built after via1/rtc/adb exist.
    if (spec->companion == RBV_BOARD_CUDA) {
        *slots->cuda = cuda_init(cfg->via1, cfg->rtc, cfg->adb, cfg->scheduler, /*mode3_clock=*/false);
        if (!*slots->cuda) {
            LOG(0, "Error: out of memory constructing the Cuda");
            return -1;
        }
        machine_part_companion(cfg, cp, cuda_attach_object(*slots->cuda, machine_object()));
    } else if (spec->companion == RBV_BOARD_EGRET) {
        *slots->egret = egret_init(cfg->via1, cfg->rtc, cfg->adb, cfg->scheduler);
        if (!*slots->egret) {
            LOG(0, "Error: out of memory constructing the Egret");
            return -1;
        }
        machine_part_companion(cfg, cp, egret_attach_object(*slots->egret, machine_object()));
        egret_set_power_off_callback(*slots->egret, rbv_board_power_off, cfg);
    }
    return 0;
}

int rbv_board_build_rbv(config_t *cfg, checkpoint_t *cp, rbv_variant_t variant, uint8_t sense,
                        const rbv_board_slots_t *slots) {
    rbv_t *rbv = *slots->rbv = rbv_init(variant, sense);
    if (!rbv) {
        LOG(0, "Error: out of memory constructing the RBV");
        return -1;
    }
    // A board chip: machine.board.rbv where the board has its node (it was
    // machine.rbv, which resolves until the path migration)
    struct object *node = rbv_object(rbv);
    node_t board = object_resolve(machine_object(), "board");
    if (node && board.obj && !board.member) {
        object_detach(node);
        object_attach(board.obj, node);
        object_forward(machine_object(), "rbv", node);
    }
    machine_part_object(cfg, cp, node);
    rbv_set_irq_callback(rbv, m68k_board_via2_irq, cfg); // the combined interrupt -> IPL 2, VIA2's level
    asc_set_irq_handler(*slots->asc, rbv_board_asc_irq, rbv); // sound IRQ -> RvIFR bit 4
    return 0;
}

void rbv_board_teardown(config_t *cfg, const rbv_board_slots_t *slots, struct mmu_state **mmu) {
    if (slots) {
        // The companion goes before the adb it was handed.
        if (slots->egret && *slots->egret) {
            egret_delete(*slots->egret);
            *slots->egret = NULL;
        }
        if (slots->cuda && *slots->cuda) {
            cuda_delete(*slots->cuda);
            *slots->cuda = NULL;
        }
        if (slots->rbv && *slots->rbv) {
            rbv_delete(*slots->rbv);
            *slots->rbv = NULL;
        }
        if (mmu && *mmu) {
            mmu_delete(*mmu);
            *mmu = NULL;
        }
        if (slots->asc && *slots->asc) {
            asc_delete(*slots->asc);
            *slots->asc = NULL;
        }
    }
    // The config_t-owned devices, in the family-shared canonical order.
    machine_teardown_config_devices(cfg);
}
