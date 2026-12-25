// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pmg3dt.c
// Power Macintosh G3 desktop (M3979) on the Rev C "Silk" logic board
// (820-0991): a 266 MHz PowerPC 750 module with a 512 KB back-side L2, the
// ATI Rage Pro Turbo soldered on as PCI device $12, three SDRAM DIMM
// slots, three PCI slots, a Whisper personality card, one MESH SCSI bus
// and the manual-inject SuperDrive (Apple, "Power Macintosh G3 Computers"
// Developer Note, 1998).  Boots the Rev C ROM ($78F57389, Open Firmware
// 2.4); the Rev A ROM ($79D68D63, 2.0f1) runs the same board program.

#include "gossamer.h"
#include "of_nvram.h"
#include "slot_tables.h"

static const gossamer_board_desc_t pmg3dt_board = {
    // bit 15 SWIM3, bit 14 clear (burst ROM), bits 13-8 all ones (three
    // empty slots), PID 1 (the ROM's L2CR table entry $A9100000: 512 KB,
    // L2CLK /2, pipelined burst), bit 4 set (not an All-in-One), bus code
    // 6 (66.82 MHz), bit 0 set (no Bose module).
    .board_id = 0x8000u | 0x3F00u | (1u << 5) | 0x0010u | (6u << 1) | 0x0001u,
    .bus_hz = 66820000u,
    .pvr = 0x00080202u, // 750 rev 2.2, the stock part
    .hid1 = 0xA0000000u, // PLL_CFG 1010: 4x -> 267.28 MHz (the ROM's own table)
    .ati_device = 0x4750u, // Rage Pro Turbo (GP)
    .ati_revision = 0x7Cu,
    .perch_eeprom = gossamer_whisper_eeprom,
};

const hw_profile_t machine_pmg3dt = {
    .name = "Power Macintosh G3 Desktop",
    .id = "pmg3dt",
    .menu_family = "Power Macintosh G3",
    .menu_order = 1,
    .freq = 267280000, // bus x 4
    GOSSAMER_PROFILE_COMMON,
    .board = &pmg3dt_board,
};
