// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pm9500.c
// Power Macintosh 9500 ("Tsunami") — the six-slot tower.  Two Bandits,
// MESH + 53C94 SCSI, twelve DIMM slots to 1.5 GB (Apple, "Power Macintosh
// 9500 Computer" Developer Note, 1995).  Strapped as the board Technote 1062
// documents: a 150 MHz 604 card on a 50 MHz processor bus at 3:1, whose
// Open Firmware publishes AAPL,cpu-id 3900A69D (tnt.h TNT_*_TN1062).
//
// The real 9500 has NO onboard video — it "requires a display card in a
// PCI slot" (ibid.), and a real machine's Open Firmware device tree has no
// /chaos node at all, only a dangling `vci0` devalias the shipping ROM is
// perfectly happy with (Apple Technote 1062).
//
// So slot 7's Control/Chaos entry is a BUILTIN_FALLBACK: it stands in only
// while no socket supplies a display card, purely so a cardless boot has
// somewhere to draw.  Seat an Apple Accelerated PCI Graphics Card in a
// socket and the fake retires, which is what the hardware looks like.
// Removing Chaos from the machine altogether is the remaining step and is
// deliberately separate — it changes what probe-pci walks on a
// boot-critical path.

#include "of_nvram.h"
#include "slot_tables.h"
#include "tnt.h"

// The internal fast-SCSI (MESH) bus carries the boot disks; the
// 53C94 carries the CD-ROM drive and the external chain (gc.scsi[0]).
// The six-slot PCI topology, slot 7's Control stand-in included, is
// tnt_pci_slots_9500 (tnt.c), which the 9600 shares.

static const tnt_board_desc_t pm9500_board = {
    TNT_MAC_BOARD_COMMON,
    // BoxID bits 15-11 = 11101 (the 9500 is flagged by Hammerhead +$20 bit
    // 30, tested first), MESH, the idle-high straps (tnt.h).
    .boxid = TNT_BOXID_9500_TN1062,
    .hh_r20 = TNT_HH_R20_9500_TN1062, // bit 30 SET, bit 31 CLEAR: the 9500 class; bit 28 the +$80 option
    .hh_r30 = TNT_HH_R30_9500_TN1062, // timing row 3: the 50 MHz bus
    .bus_hz = 50000000u, // 3:1 bus (150 MHz 604 card)
    .bandit_count = 2,
    .l2_kb = 512u, // the 512 KB L2 cache (9500 Developer Note)
};

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t pm9500_roms[] = {
    {"9630c68b-4db4a42fea3b53b3", 2}, // Power Macintosh 7500/8500/9500 ROM (v2)
    {"96cd923d-c241cd82bf90797a", 2}, // Power Macintosh 7500/8500/9500 ROM (v1)
    {NULL,                        0},
};

const hw_profile_t machine_pm9500 = {
    .name = "Power Macintosh 9500",
    .id = "pm9500",
    .roms = pm9500_roms,
    .menu_family = "Power Macintosh (PCI)",
    .menu_order = 1,

    TNT_MAC_PROFILE_COMMON, // the ROM: $96CD923D / $9630C68B
    TNT_CPU_604,
    .freq = 150000000, // 150 MHz

    .ram_default = 0x4000000, // 64 MB (a typical well-equipped machine)
    .ram_max =
        0x20000000, // 512 MB: the largest total offered (TNT_RAM_TOTALS_KB); the board takes more, past the carve

    // Twelve DIMM slots, interleaved in pairs; 1.5 GB architectural max.
    // Offered: the totals Hammerhead's four-pair carve maps today (DIMMs of
    // at most 64 MB), the 8500's list; the six-pair and larger totals wait
    // on the carve.
    .ram_options = tnt_ram_options_kb,
    .storage = tnt_storage_8500,
    .default_storage = tnt_default_storage, // the CD-ROM drive on the 53C94: see pm7500.c
    .cdrom_drive = &scsi_cd_drive_applecd_600i,

    .pci_slots = tnt_pci_slots_9500,
    .pci_bus_places = tnt_pci_bus_places,

    .board = &pm9500_board,
};
