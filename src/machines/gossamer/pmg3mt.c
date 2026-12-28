// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pmg3mt.c
// Power Macintosh G3 mini tower (M4405), and the Macintosh Server G3 that
// ships in the same enclosure: the desktop's logic board and ROM, here
// with the 300 MHz PowerPC 750 module and its 1 MB back-side L2.  The
// enclosure changes nothing the board register or the ROM can see
// (Apple, "Power Macintosh G3 Computers" Developer Note, 1998; "Macintosh
// Server G3" Developer Note, 1998).

#include "gossamer.h"
#include "of_nvram.h"
#include "slot_tables.h"

static const gossamer_board_desc_t pmg3mt_board = {
    // As the desktop, with PID 2: the ROM's L2CR entry $B9100000 (1 MB).
    .board_id = 0x8000u | 0x3F00u | (2u << 5) | 0x0010u | (6u << 1) | 0x0001u,
    .bus_hz = 66820000u,
    .pvr = 0x00080202u,
    .hid1 = 0x70000000u, // PLL_CFG 0111: 4.5x -> 300.69 MHz
    .ati_device = 0x4750u,
    .ati_revision = 0x7Cu,
    .perch_eeprom = gossamer_whisper_eeprom,
};

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t pmg3mt_roms[] = {
    {"78f57389-7b8375af2e19914d", 1}, // Power Macintosh G3 ROM (Rev C, 077D.45F2, Open Firmware 2.4)
    {"79d68d63-32d284c61fd4f342", 1}, // Power Macintosh G3 ROM (Rev A, 077D.40F2, Open Firmware 2.0f1)
    {NULL,                        0},
};

const hw_profile_t machine_pmg3mt = {
    .name = "Power Macintosh G3 Minitower",
    .id = "pmg3mt",
    .roms = pmg3mt_roms,
    .menu_family = "Power Macintosh G3",
    .menu_order = 2,
    .freq = 300690000, // bus x 4.5
    GOSSAMER_PROFILE_COMMON,
    .board = &pmg3mt_board,
};
