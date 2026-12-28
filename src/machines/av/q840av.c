// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// q840av.c
// Macintosh Quadra 840AV ("Cyclone", 40 MHz 68040, July 1993) — the desktop
// flagship of the AV family and its first leaf.
// YMCA strap nibble $F, BoxFlag 72, Gestalt 78; MUNI present with three
// NuBus '90 slots C/D/E.  Shares the 2 MB $5BF10FD1 ROM with the Centris 660AV;
// the strap nibble is the only identity input the ROM reads.

#include "av.h"

#include "machine.h"
#include "nubus.h"
#include "pram_defaults.h"
#include "slot_tables.h"

#include <stdint.h>

// NuBus topology: MUNI's three NuBus '90 sockets, C, D and E (the PSC's
// SInt bits 3-5).  The built-in CIVIC video is pseudo-slot 9, decoded by the
// board, not a card on this bus.
static const nubus_slot_decl_t q840av_nubus_slots[] = {
    {.slot = 0xC, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot C", .fill_order = 1},
    {.slot = 0xD, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot D", .fill_order = 2},
    {.slot = 0xE, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot E", .fill_order = 3},
    {0},
};

// Four 72-pin SIMM slots of 4, 8, 16 or 32 MB, no RAM on the logic board:
// the shipping 8/16 MB configurations plus larger populations up to
// 128 MB (four 32 MB SIMMs, all eight YMCA banks).
static const uint32_t q840av_ram_options_kb[] = {8192, 16384, 32768, 65536, 131072, 0};

static const av_board_desc_t q840av_board_desc = {
    .common = AV_BOARD_COMMON,
    .strap_nibble = 0xF, // Cyclone40 straps %1111
    .muni_present = true,
    .ram_onboard = 0, // all RAM on SIMMs
    .simm_slots = 4, // slot k = banks 2k/2k+1
    .simm_first_bank = 0,
    .uncached_read_cycles = 6, // single read, 60 ns DRAM at 40 MHz
    .vram_size = 0x200000, // 2 MB
};

static const av_board_t q840av_board = {
    .desc = &q840av_board_desc,
};

// The DSP3210 aux core (66.6667 MHz).
static const struct aux_cpu_slot q840av_aux_cpus[] = {
    {"dsp", "dsp3210", 66666667u},
    {NULL,  NULL,      0        },
};

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t q840av_roms[] = {
    {"5bf10fd1", 0}, // Quadra 840AV/660AV ROM
    {NULL,       0},
};

const hw_profile_t machine_q840av = {
    .name = "Macintosh Quadra 840AV",
    .id = "q840av",
    .menu_family = "Quadra and Centris",
    .menu_order = 7,

    .cpu_model = 68040,
    .freq = 40000000, // 40 MHz
    .mmu_kind = MMU_68040,

    .address_bits = 32,
    .ram_default = 0x1000000, // 16 MB (typical shipping configuration)
    .ram_max = 0x8000000, // 128 MB (8 banks x 16 MB)
    .rom_size = 0x200000, // 2 MB ($5BF10FD1, shared with the 660AV)
    .roms = q840av_roms,

    .ram_options = q840av_ram_options_kb,
    .floppy_slots = mac_floppy_slots_1hd, // the internal SuperDrive behind New Age
    .storage = mac_storage_scsi_cd_bay,
    .default_storage = mac_default_storage_hd0_cd3,
    .appletalk = true,
    .builtin_video = &av_builtin_video_q840av,
    .cdrom_drive = &scsi_cd_drive_applecd_300i,
    .has_video_in = true, // on-board DMSD/VDC digitizer
    .has_audio_in = true, // Singer codec microphone input (singer.md)
    .aux_cpus = q840av_aux_cpus, // the DSP3210 (machine.dsp)

    .nubus_slots = q840av_nubus_slots,

    .pram = &pram_defaults_av,
    .family = &av_family,
    .board = &q840av_board,
};
