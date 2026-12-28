// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pm6100.c
// Power Macintosh 6100/60 ("PDM"/"Piltdown Man", 60 MHz MPC601, March
// 1994) — the first PowerPC Macintosh and this family's base model.
// Machine-ID register $A55A3010 (the "$3011" PDM ProductInfo ID is a 68k
// software promotion, never read from hardware); 30 MHz bus (2:1); one
// SIMM-pair socket whose two banks the HMC relocates via the
// SIMM_BANK_SIZE config code; single PDS slot (no NuBus without the
// adapter — BART space bus-errors, which the base model's probe expects).

#include "pdm.h"
#include "pram_defaults.h"
#include "slot_tables.h"

// 8 MB soldered plus one SIMM pair of 2 x 1 ... 2 x 32 MB; the HMC carves
// each total into its {2,8,32} MB banks (at most two).
static const uint32_t pm6100_ram_options_kb[] = {8192, 10240, 12288, 16384, 24576, 40960, 73728, 0};

// One standard 5 MB/s bus (the Curio 53C94 cell), internal + external.

static const pdm_board_desc_t pm6100_board = {
    .machine_id = 0x3010,
    .bus_hz = 30000000u, // 2:1 bus
    .bank_layout = PDM_BANKS_MOVABLE,
    .bank_count = 2,
    .wait_state_penalty = 2, // pinned by the pdm-rom-ladder L7 bus-ratio row
    .first_nubus_slot = 0xB, // slot $B decoded (the PDS adapter's window), never a connector
};

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t pm6100_roms[] = {
    {"9feb69b3-dedc602cfc3b9221", 0}, // Power Macintosh 6100/7100/8100 ROM
    {NULL,                        0},
};

const hw_profile_t machine_pm6100 = {
    .name = "Power Macintosh 6100",
    .id = "pm6100",
    .menu_family = "Power Macintosh (NuBus)",
    .menu_order = 1,

    .cpu_model = CPU_MODEL_PPC601,
    .freq = 60000000, // 60 MHz
    .mmu_kind = MMU_PPC_601,

    .address_bits = 32,
    .ram_default = 0x1000000, // 16 MB (a typical well-equipped machine)
    .ram_max = 0x4800000, // 72 MB
    .rom_size = 0x400000, // 4 MB ($9FEB69B3, shared with 7100/8100)
    .roms = pm6100_roms,

    .ram_options = pm6100_ram_options_kb,
    .floppy_slots = mac_floppy_slots_1hd,
    .floppy_path = "machine.board.amic.floppy",
    .storage = pdm_storage_scsi_cd_bay,
    .default_storage = mac_default_storage_hd0_cd3,
    .appletalk = true,
    .cdrom_drive = &scsi_cd_drive_applecd_300i_plus,

    // No NuBus without the optional PDS adapter card, which carries the
    // bridge itself — so this model declares no slots AND no BART: the
    // ROM's presence probe faults, BARTExists stays clear, and the machine
    // boots with zero slots (bart.c).
    .builtin_video = &pdm_builtin_video,
    .nubus_slots = NULL,

    .pram = &pram_defaults_pdm,
    .family = &pdm_family.ops,
    .board = &pm6100_board,
};
