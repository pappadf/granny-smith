// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// rbv_board.h
// The device spine and the RBV glue every RBV-lineage board shares: the IIci
// and IIsi (mdu/) and the V8 family (v8/), whose decoders absorb the same RBV
// register file as their pseudo-VIA2.  After VIA1 each of them builds the
// same run of devices -- ADB, the disk images, the 5380, the sound block,
// SWIM and the ADB/power microcontroller -- and wires them the same way: the
// 5380's IRQ/DRQ and the sound interrupt into the RBV's flags, the RBV's
// combined interrupt to IPL 2, the companion's soft power-off to the
// scheduler.  This is that run, once; each family keeps only what differs
// (the RBV variant and sense strap, the depth/blank/expansion consumers).

#ifndef GS_MACHINES_MDU_RBV_BOARD_H
#define GS_MACHINES_MDU_RBV_BOARD_H

#include "checkpoint.h"
#include "rbv.h" // rbv_variant_t
#include "system_internal.h"

#include <stdbool.h>
#include <stdint.h>

struct asc;
struct cuda;
struct egret;
struct mmu_state;

// The ADB/clock/power microcontroller on VIA1's shift register.
typedef enum rbv_board_companion {
    RBV_BOARD_NO_COMPANION = 0, // the IIci: ADB transceiver and RTC bit-banged on VIA1
    RBV_BOARD_EGRET = 1, // the IIsi, LC II, Classic II, LC III
    RBV_BOARD_CUDA = 2, // the Color Classic, LC 520 family, Color Classic II
} rbv_board_companion_t;

// What differs in the shared run.
typedef struct rbv_board_spec {
    rbv_board_companion_t companion;
    uint8_t asc_version; // the sound block's version byte (0: the ASC's own)
    bool asc_fifo_only; // a sound block with no wavetable, always draining (the V8's)
} rbv_board_spec_t;

// The devices the boards share, built by the engine (machine_build.h), as
// the family's typed pointers to them.
typedef struct rbv_board_devs {
    struct adb *adb; // the transceiver's, or the companion's
    struct scsi *scsi;
    struct asc *asc;
    struct floppy *floppy;
    struct rbv *rbv; // the RBV, or the V8's pseudo-VIA2 (machine.board.rbv)
    struct egret *egret; // NULL unless the spec names one
    struct cuda *cuda;
} rbv_board_devs_t;

// Emit the shared devices, after the 68k core: ADB (the VIA1 transceiver, or
// the companion with its bus), the 5380, the sound block, the SWIM with
// `n_drives` drives, and the RBV in `variant` with `sense` strapped on its
// lines, placed under the board.
struct object_emit;
void rbv_board_children(struct object_emit *e, const rbv_board_spec_t *spec, rbv_variant_t variant, uint8_t sense,
                        int n_drives);

// The family construct's share: `d` from the machine node's children, the
// RBV moved under the board.
void rbv_board_construct(config_t *cfg, struct object *machine, rbv_board_devs_t *d);

// The family connect's share: the 5380's lines and the sound block's
// interrupt into the RBV, the RBV's combined interrupt to IPL 2, the
// companion (or the transceiver) on VIA1 and the RTC, and the companion's
// soft power-off.
void rbv_board_connect(config_t *cfg, const rbv_board_devs_t *d, via_t *via1, rtc_t *rtc);

// Soft power-off (the RBV's RvPowerOff edge, Egret's PwrDown): stop the
// scheduler so the run ends cleanly.  Context: cfg.
void rbv_board_power_off(void *context, uint32_t word);

#endif // GS_MACHINES_MDU_RBV_BOARD_H
