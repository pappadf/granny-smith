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

const hw_profile_t machine_pmg3mt = {
    .name = "Power Macintosh G3 Minitower",
    .id = "pmg3mt",
    .menu_family = "Power Macintosh G3",
    .menu_order = 2,
    .freq = 300690000, // bus x 4.5
    GOSSAMER_PROFILE_COMMON,
    .board = &pmg3mt_board,
};
