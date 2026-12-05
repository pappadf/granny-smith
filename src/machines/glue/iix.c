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
//   * No soft-power-off (PB2 is a free pin); no sound-jack-detect.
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

// (VBL is the default GLUE NuBus VBL in glue_substrate; no IIx override.)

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

// Machine-ID straps: VIA1 PA6 = 0 and VIA2 PB3 = 0 identify the IIx.  Both are
// driven because both differ from the VIA's idle-high power-on state; the
// slot-IRQ PA lines and the CA1/CA2/CB2 control lines this used to park are
// that state already.
static void iix_setup_id(config_t *cfg) {
    via_input(glue(cfg)->core.via1, 0, 6, 0); // VIA1 PA6
    via_input(glue(cfg)->core.via2, 1, 3, 0); // PB3
}

// IIx board: GLUE family, six NuBus slots, no soft-power / sound-jack.
static const glue_board_t iix_board = {
    .desc = &iicx_iix_board_desc, // shared with the IIcx (iicx.c)
    .via1_output = iicx_via1_output,
    .via1_shift_out = NULL, // ADB reads SR itself (BUG-004, glue.h)
    .via2_output = glue_via_output_ignored,
    .via2_shift_out = glue_via_shift_out_ignored,
    .setup_id = iix_setup_id,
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
static void macii_via2_output(void *context, uint8_t port, uint8_t output) {
    config_t *cfg = (config_t *)context;
    glue_state_t *st = glue_st(cfg);
    if (port != 1 || !st || !st->amu || !glue(cfg)->core.via2)
        return; // no AMU (an 851 fitted), or not built yet
    bool driven = (via_port_direction(glue(cfg)->core.via2, 1) & 0x08) != 0;
    amu_set_line(st->amu, !driven || (output & 0x08) != 0);
}

// The Macintosh II's share of the memory layout: the IIx's, plus the cards'
// alias windows (memory_map_host_region_alias).  A 68030 board reaches those
// through its MMU's table walk, which always runs there; the Macintosh II
// runs untranslated in 32-bit mode -- its AMU passes addresses through, and
// the ROM turns an MC68851 off for 32-bit mode -- so the page table is the
// whole decode and needs their entries.  Mac OS uses them: QuickDraw turns a
// 24-bit $9xxxxx frame-buffer pointer into $F99xxxxx in 32-bit mode, which a
// card that decodes 20 address bits answers.  A page a device window claims
// keeps it, as under a walk.
static void macii_memory_layout_tail(config_t *cfg) {
    iicx_memory_layout_tail(cfg);
    mmu_state_t *mmu = glue_st(cfg)->mmu;
    for (int i = 0; i < mmu->host_region_count; i++) {
        const mmu_host_region_t *r = &mmu->host_regions[i];
        if (!r->alias)
            continue;
        uint32_t start = r->phys_base >> MEM_PAGE_SHIFT;
        for (uint32_t p = 0; p < (r->size >> MEM_PAGE_SHIFT) && start + p < g_page_count; p++)
            if (!memory_phys_page(start + p)->dev)
                page_set_68k_lazy(start + p, r->host + (p << MEM_PAGE_SHIFT), r->writable);
    }
}

// Machine-ID straps: VIA1 PA6 = 0, as on the IIx ("tied low in the Macintosh
// II and the Macintosh IIx", Guide Table 4-5).  PB3 is not a strap here: it
// reads the vFC3 line's pull-up, high, which is the idle level.
static void macii_setup_id(config_t *cfg) {
    via_input(glue(cfg)->core.via1, 0, 6, 0); // VIA1 PA6
}

// The Macintosh II board: the IIx's (it is the board the IIx was made from),
// with the AMU's mode line on VIA2 and an IWM.
static const glue_board_t macii_board = {
    .desc = &iicx_iix_board_desc,
    .via1_output = iicx_via1_output,
    .via1_shift_out = NULL, // ADB reads SR itself (BUG-004, glue.h)
    .via2_output = macii_via2_output,
    .via2_shift_out = glue_via_shift_out_ignored,
    .setup_id = macii_setup_id,
    .memory_layout_tail = macii_memory_layout_tail,
    .iwm = true,
};

// The Macintosh II FDHD: the FDHD upgrade's SWIM and universal ROM on the
// same board.
static const glue_board_t maciifdhd_board = {
    .desc = &iicx_iix_board_desc,
    .via1_output = iicx_via1_output,
    .via1_shift_out = NULL, // ADB reads SR itself (BUG-004, glue.h)
    .via2_output = macii_via2_output,
    .via2_shift_out = glue_via_shift_out_ignored,
    .setup_id = macii_setup_id,
    .memory_layout_tail = macii_memory_layout_tail,
};

// ============================================================
// Machine descriptors
// ============================================================

// The fields the IIx and the Macintosh IIs share: one board, one clock, the
// same SIMM banks, storage and parameter RAM.
#define GLUE_II_PROFILE_COMMON                                                                                         \
    .freq = 15667200, .address_bits = 32, .ram_default = GLUE_RAM_DEFAULT, .ram_max = GLUE_RAM_MAX,                    \
    .rom_size = 0x040000, /* 256 KB */                                                                                 \
        .ram_options = iicx_iix_ram_options_kb, /* shared, 5120 included (iicx.c) */                                   \
        .storage = mac_storage_scsi_hd_bay, .default_storage = mac_default_storage_hd0_cd3, .appletalk = true,         \
    .cdrom_drive = &scsi_cd_drive_applecd_sc_plus, .pram = &pram_defaults_mac_ii,                                      \
    .substrate = &glue_substrate /* shared GLUE-family substrate */

const hw_profile_t machine_iix = {
    .name = "Macintosh IIx",
    .id = "iix",

    .cpu_model = 68030,
    .mmu_kind = MMU_68030_PMMU,
    GLUE_II_PROFILE_COMMON,

    .floppy_slots = mac_floppy_slots_2int,
    // No built-in video, as on the IIcx: the screen is the NuBus card in
    // slot $9.  The default is the Display Card 8•24 (1989), a later card
    // than the IIx (1988) but one it takes; the card kind requires its
    // declaration ROM.

    .nubus_slots = iix_slots,
    .board = &iix_board,
};

// Two internal 800K drives (the second optional), on the IWM.
static const floppy_slot_t macii_floppy_slots[] = MAC_FLOPPY_PAIR(FLOPPY_800K, "Second internal floppy drive", true);

// The Macintosh II (1987): MC68020 and MC68881 (modelled as the 68882), the
// AMU in the PMMU socket.  Its ROMs are the 256 KB 800K ROMs, v1 and v2.
const hw_profile_t machine_macii = {
    .name = "Macintosh II",
    .id = "macii",

    .cpu_model = 68020,
    .mmu_kind = MMU_NONE, // the AMU is board logic (amu.h), not an MMU the CPU sees
    GLUE_II_PROFILE_COMMON,

    .floppy_slots = macii_floppy_slots,
    .nubus_slots = macii_slots,
    .board = &macii_board,
};

// The Macintosh II with the optional MC68851 PMMU in place of the AMU: the
// configuration A/UX and System 7's virtual memory need.  The ROM finds the
// 851 and programs it for the 24-bit map itself.
const hw_profile_t machine_macii_pmmu = {
    .name = "Macintosh II (68851 PMMU)",
    .id = "macii_pmmu",

    .cpu_model = 68020,
    .mmu_kind = MMU_68851,
    GLUE_II_PROFILE_COMMON,

    .floppy_slots = macii_floppy_slots,
    .nubus_slots = macii_slots,
    .board = &macii_board,
};

// The Macintosh II FDHD: a Macintosh II with the FDHD upgrade -- the SWIM,
// SuperDrives and the universal ROM (the IIx's).
const hw_profile_t machine_maciifdhd = {
    .name = "Macintosh II FDHD",
    .id = "maciifdhd",

    .cpu_model = 68020,
    .mmu_kind = MMU_NONE, // the AMU (amu.h)
    GLUE_II_PROFILE_COMMON,

    .floppy_slots = mac_floppy_slots_2int,
    .nubus_slots = macii_slots,
    .board = &maciifdhd_board,
};
