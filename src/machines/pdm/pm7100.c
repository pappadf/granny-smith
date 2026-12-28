// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pm7100.c
// Power Macintosh 7100/66 ("Carl Sagan", 66 MHz MPC601, March 1994) — the
// mid-range PDM.  Machine-ID register $A55A3012; 33 MHz bus (2:1); four
// SIMM banks at the fixed window addresses (never relocated); three NuBus
// slots ($B/$C/$D) behind BART, plus the PDS video slot $E (no PDS card is
// modeled, so that window reads as an empty slot).

#include "pdm.h"
#include "slot_tables.h"

#include "nubus.h"
#include "pram_defaults.h"

// 8 MB soldered + two SIMM pairs, carved into fixed-window banks of
// {2,8,32} MB: every total the pairs make, up to 136 MB.
static const uint32_t pm7100_ram_options_kb[] = {8192,  10240, 12288, 14336, 16384, 18432,  20480,  24576,
                                                 26624, 28672, 32768, 40960, 43008, 45056,  49152,  57344,
                                                 73728, 75776, 77824, 81920, 90112, 106496, 139264, 0};

// One standard 5 MB/s bus (the Curio 53C94 cell), internal + external.

// Curio's bus: the hard disk bay, a second hard disk bay, the CD-ROM bay.
static const storage_bay_decl_t pm7100_bays[] = {
    {.unit = 0, .label = "Internal hard disk bay"},
    {.unit = 1, .label = "Second hard disk bay"},
    {.unit = 3, .label = "CD-ROM bay"},
    {0},
};

static const storage_bus_decl_t pm7100_storage[] = {
    MAC_SCSI_BUS("machine.board.amic.scsi[0].bus", "SCSI", pm7100_bays, true),
    {0},
};

static const pdm_board_desc_t pm7100_board = {
    .machine_id = 0x3012,
    .bus_hz = 33000000u, // 2:1 bus
    .bank_layout = PDM_BANKS_FIXED,
    .bank_count = 4,
    .wait_state_penalty = 2, // pinned by the pdm-rom-ladder L7 bus-ratio row
    .first_nubus_slot = 0xB, // connectors $B-$D behind BART; $E is the PDS pseudo-slot
};

// The ROMs the model boots: content id, rank (profile_rom_t).  The later
// "Boot PDM 601 1.1" ROM is named here only, until it is known which other
// models shipped it.
static const profile_rom_t pm7100_roms[] = {
    {"9b7a3aad-ed510ac937721e25", 0}, // Power Macintosh 7100 ROM (newer, Boot PDM 601 1.1)
    {"9feb69b3-dedc602cfc3b9221", 1}, // Power Macintosh 6100/7100/8100 ROM
    {NULL,                        0},
};

const hw_profile_t machine_pm7100 = {
    .name = "Power Macintosh 7100",
    .id = "pm7100",
    .menu_family = "Power Macintosh (NuBus)",
    .menu_order = 2,

    .cpu_model = CPU_MODEL_PPC601,
    .freq = 66000000, // 66 MHz
    .mmu_kind = MMU_PPC_601,

    .address_bits = 32,
    .ram_default = 0x1800000, // 24 MB (a typical well-equipped machine)
    .ram_max = 0x8800000, // 136 MB
    .rom_size = 0x400000, // 4 MB ($9FEB69B3)
    .roms = pm7100_roms,

    .ram_options = pm7100_ram_options_kb,
    .floppy_slots = mac_floppy_slots_1hd,
    .floppy_path = "machine.board.amic.floppy",
    .storage = pm7100_storage,
    .default_storage = mac_default_storage_hd0_cd3,
    .appletalk = true,
    .cdrom_drive = &scsi_cd_drive_applecd_300i_plus,

    .builtin_video = &pdm_builtin_video,
    .nubus_slots = pdm_nubus_slots_bcd,

    .pram = &pram_defaults_pdm,
    .family = &pdm_family.ops,
    .board = &pm7100_board,
};
