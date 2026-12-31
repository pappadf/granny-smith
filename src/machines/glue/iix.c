// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iix.c
// Macintosh IIx machine implementation, and the 68020 Macintosh II it was
// derived from: the Macintosh II (IWM, the 800K ROMs) and the Macintosh II
// FDHD (the SWIM and the universal ROM, the IIx's).  Sister of iicx.c --
// shares the GLUE-driven I/O map, dual-VIA / Universal-ROM family, and the
// page table / ROM overlay helpers via iicx_internal.h.  See
// docs/reference/machines/glue/iix.md (and iicx.md, which covers the IIx
// differences) and docs/reference/machines/glue/macii.md.
//
// Diff vs iicx.c at a glance:
//   * Slot table: six NuBus slots ($9..$E) — slot $9 is VIDEO with
//     mdc_8_24 default, the rest are EMPTY in v1.
//   * Machine-ID bits: PA6 = 0, PB3 = 0 (vs IIcx PA6 = 1, PB3 = 1).
//   * No sound-jack-detect.  Soft power-off on VIA2 PB2, as on the IIcx.
//   * Otherwise identical: same VIA1 callbacks, same I/O dispatcher,
//     same memory layout, same VBL trigger.
//
// The Macintosh II is the same board with a 68020 and, in its PMMU socket,
// Apple's AMU (amu.h) or an MC68851: its deltas are the CPU and MMU kind,
// the floppy controller, VIA2 PB3 (vFC3, the AMU's mode line -- an output,
// not a strap) and the display card it shipped with.

#include "amu.h"
#include "glue.h"
#include "machine.h"
#include "slot_tables.h"
#include "system_internal.h"

#include "asc.h"
#include "iicx_internal.h"
#include "nubus.h"
#include "pram_defaults.h"
#include "via.h"

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================
// VIA callbacks
// ============================================================
//
// VIA1 callbacks come from iicx_internal.h.  VIA2 has nothing to observe
// (no soft-power-off, no sound-jack-detect), so it takes the family's
// ignored-output callbacks.

// (VBL is the default GLUE NuBus VBL of the GLUE family (glue_vbl); no IIx override.)

// ============================================================
// Slot table
// ============================================================

// Six NuBus slots, $9..$E; the first takes the board's display card.
#define GLUE_SIX_SLOTS(video_card_)                                                                                    \
    {                                                                                                                  \
        {.slot = 0x9,                                                                                                  \
         .kind = NUBUS_SLOT_SOCKET,                                                                                    \
         .default_card = (video_card_),                                                                                \
         .label = "NuBus slot 1",                                                                                      \
         .fill_order = 1},                                                                                             \
        {.slot = 0xA, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot 2", .fill_order = 2},                            \
        {.slot = 0xB, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot 3", .fill_order = 3},                            \
        {.slot = 0xC, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot 4", .fill_order = 4},                            \
        {.slot = 0xD, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot 5", .fill_order = 5},                            \
        {.slot = 0xE, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot 6", .fill_order = 6},                            \
        {0},                                                                                                           \
}

static const nubus_slot_decl_t iix_slots[] = GLUE_SIX_SLOTS("mdc_8_24");

// The Macintosh II shipped with the Macintosh II Video Card (1987), which its
// 800K ROMs drive; the Display Card 8•24 is a 1989 card those ROMs predate.
static const nubus_slot_decl_t macii_slots[] = GLUE_SIX_SLOTS("mac_ii_video_card");

// ============================================================
// Init / Teardown
// ============================================================

// IIx board: GLUE family, six NuBus slots, VIA2 PB2 soft power.  Its
// machine-ID straps, VIA1 PA6 = 0 and VIA2 PB3 = 0, are both tied low
// because both differ from the VIA's idle-high power-on state; the slot-IRQ
// PA lines and the CA1/CA2/CB2 control lines are that state already.
static const glue_board_t iix_board = {
    .desc = &iicx_iix_board_desc, // shared with the IIcx (iicx.c)
    .via1_pa = iicx_via1_pa,
    .via1_pb = iicx_via1_pb,
    .via2_pb = glue_via2_pb_power,
    .straps = {.via1_strap_low = {0x40, 0}, .via2_strap_low = {0, 0x08}},
    .memory_layout_tail = iicx_memory_layout_tail,
};

// ============================================================
// Macintosh II
// ============================================================

// VIA2 outputs on the Macintosh II: PB3 is vFC3, the AMU's mode line.  "When
// vFC3 is set to 0, the AMU performs a 24-bit to 32-bit address translation"
// (Guide to the Macintosh Family Hardware, 2nd ed., Table 4-15).  While the
// pin is an input (power-on, and always with an MC68851 fitted, which drives
// it during its table searches) the line is pulled high: 32-bit mode.
// PB2 is v2PowerOff, as on the IIx.
static void macii_via2_pb(void *context, uint8_t output, uint8_t changed) {
    (void)changed;
    glue_state_t *st = context;
    glue_via2_soft_power(st, output);
    if (st->amu) // no AMU with an 851 fitted
        amu_set_line(st->amu, (output & 0x08) != 0); // the pin's level: undriven reads high
}

// The Macintosh II's share of the memory layout is the IIx's, the cards'
// alias windows included (their regions, which machine.nubus decodes).  The Macintosh II
// runs untranslated in 32-bit mode -- its AMU passes addresses through, and
// the ROM turns an MC68851 off for 32-bit mode -- and Mac OS uses them:
// QuickDraw turns a 24-bit $9xxxxx frame-buffer pointer into $F99xxxxx in
// 32-bit mode, which a card that decodes 20 address bits answers.

// Machine-ID straps: VIA1 PA6 = 0, as on the IIx ("tied low in the Macintosh
// II and the Macintosh IIx", Guide Table 4-5).  PB3 is not a strap here: it
// reads the vFC3 line's pull-up, high, which is the idle level.
#define MACII_STRAPS                                                                                                   \
    {                                                                                                                  \
        .via1_strap_low = { 0x40, 0 }                                                                                  \
    }

// The Macintosh II board: the IIx's (it is the board the IIx was made from),
// with the AMU's mode line on VIA2 and an IWM.
static const glue_board_t macii_board = {
    .desc = &iicx_iix_board_desc,
    .via1_pa = iicx_via1_pa,
    .via1_pb = iicx_via1_pb,
    .via2_pb = macii_via2_pb,
    .straps = MACII_STRAPS,
    .memory_layout_tail = iicx_memory_layout_tail,
    .iwm = true,
};

// The Macintosh II FDHD: the FDHD upgrade's SWIM and universal ROM on the
// same board.
static const glue_board_t maciifdhd_board = {
    .desc = &iicx_iix_board_desc,
    .via1_pa = iicx_via1_pa,
    .via1_pb = iicx_via1_pb,
    .via2_pb = macii_via2_pb,
    .straps = MACII_STRAPS,
    .memory_layout_tail = iicx_memory_layout_tail,
};

// ============================================================
// Machine descriptors
// ============================================================

// The fields the IIx and the Macintosh IIs share: one board, one clock, the
// same SIMM banks, storage and parameter RAM.
#define GLUE_II_PROFILE_COMMON                                                                                         \
    .freq = 15667200, .address_bits = 32, .ram_default = GLUE_RAM_DEFAULT, .ram_max = GLUE_RAM_MAX,                    \
    .rom_size = 0x040000, /* 256 KB */                                                                                 \
        .storage = mac_storage_scsi_hd_bay, .default_storage = mac_default_storage_hd0_cd3, .appletalk = true,         \
    .cdrom_drive = &scsi_cd_drive_applecd_sc_plus, .pram = &pram_defaults_mac_ii,                                      \
    .family = &glue_family /* the GLUE family */

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t iix_roms[] = {
    {"97221136", 2}, // Universal IIx/IIcx/SE/30 ROM
    {NULL,       0},
};

const hw_profile_t machine_iix = {
    .name = "Macintosh IIx",
    .id = "iix",
    .roms = iix_roms,
    .menu_family = "Macintosh II",
    .menu_order = 3,

    .cpu_model = 68030,
    .mmu_kind = MMU_68030_PMMU,
    GLUE_II_PROFILE_COMMON,
    .ram_options = iicx_iix_ram_options_kb,

    .floppy_slots = mac_floppy_slots_2int,
    // No built-in video, as on the IIcx: the screen is the NuBus card in
    // slot $9.  The default is the Display Card 8•24 (1989), a later card
    // than the IIx (1988) but one it takes; the card kind requires its
    // declaration ROM.

    .nubus_slots = iix_slots,
    .board = &iix_board,
};

// The Macintosh II's memory sizes: its two 800K ROMs stop in the memory test
// with 16 MB or more (4 MB SIMMs in bank A), which only the universal ROM of
// the FDHD upgrade starts with.
static const uint32_t macii_ram_options_kb[] = {1024, 2048, 4096, 5120, 8192, 0};

// Two internal 800K drives (the second optional), on the IWM.
static const floppy_slot_t macii_floppy_slots[] = MAC_FLOPPY_PAIR(FLOPPY_800K, "Second internal floppy drive", true);

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t macii_roms[] = {
    {"9779d2c4", 0}, // MacII (800k v2) ROM
    {"97851db6", 0}, // MacII (800k v1) ROM
    {NULL,       0},
};

// The Macintosh II (1987): MC68020 and MC68881 (modelled as the 68882), the
// AMU in the PMMU socket.  Its ROMs are the 256 KB 800K ROMs, v1 and v2.
const hw_profile_t machine_macii = {
    .name = "Macintosh II",
    .id = "macii",
    .roms = macii_roms,
    .menu_family = "Macintosh II",
    .menu_order = 1,

    .cpu_model = 68020,
    .mmu_kind = MMU_NONE, // the AMU is board logic (amu.h), not an MMU the CPU sees
    GLUE_II_PROFILE_COMMON,
    .ram_options = macii_ram_options_kb,

    .floppy_slots = macii_floppy_slots,
    .nubus_slots = macii_slots,
    .board = &macii_board,
};

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t macii_pmmu_roms[] = {
    {"9779d2c4", 1}, // MacII (800k v2) ROM
    {"97851db6", 1}, // MacII (800k v1) ROM
    {NULL,       0},
};

// The Macintosh II with the optional MC68851 PMMU in place of the AMU: the
// configuration A/UX and System 7's virtual memory need.  The ROM finds the
// 851 and programs it for the 24-bit map itself.
const hw_profile_t machine_macii_pmmu = {
    .name = "Macintosh II (68851 PMMU)",
    .id = "macii_pmmu",
    .roms = macii_pmmu_roms,
    .menu_family = "Macintosh II",
    .menu_order = 2,

    .cpu_model = 68020,
    .mmu_kind = MMU_68851,
    GLUE_II_PROFILE_COMMON,
    .ram_options = macii_ram_options_kb,

    .floppy_slots = macii_floppy_slots,
    .nubus_slots = macii_slots,
    .board = &macii_board,
};

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t maciifdhd_roms[] = {
    {"97221136", 3}, // Universal IIx/IIcx/SE/30 ROM
    {NULL,       0},
};

// The Macintosh II FDHD: a Macintosh II with the FDHD upgrade -- the SWIM,
// SuperDrives and the universal ROM (the IIx's).
const hw_profile_t machine_maciifdhd = {
    .name = "Macintosh II FDHD",
    .id = "maciifdhd",
    .roms = maciifdhd_roms,
    .menu_family = "Macintosh II",
    .menu_order = 4,

    .cpu_model = 68020,
    .mmu_kind = MMU_NONE, // the AMU (amu.h)
    GLUE_II_PROFILE_COMMON,
    .ram_options = iicx_iix_ram_options_kb,

    .floppy_slots = mac_floppy_slots_2int,
    .nubus_slots = macii_slots,
    .board = &maciifdhd_board,
};
