// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// q660av.c
// Macintosh Centris/Quadra 660AV ("Tempest", 25 MHz 68040, July 1993) — the
// pizza-box sibling of the Quadra 840AV (renamed "Quadra 660AV" late in
// life).  Same 2 MB $5BF10FD1 ROM and chipset; the deltas are pure data
// (the q950.c pattern):
//   * 25 MHz full 68040 (not LC)
//   * YMCA strap nibble $B (Tempest25), BoxFlag 54, Gestalt 60
//   * MUNI optional and absent by default — MUNI_Control bus-errors so the
//     ROM's TestForMUNI clears MUNIExists

#include "av.h"

#include "machine.h"
#include "nubus.h"
#include "pram_defaults.h"
#include "slot_tables.h"

#include <stdint.h>

// 4 MB on the logic board plus two 72-pin SIMM slots of 4, 8, 16 or 32 MB
// (developer note p. 13): every total those make, 4 MB to 68 MB.  Totals
// such as 32 MB are not among them -- 28 MB more than the soldered bank
// needs a 12 MB bank, which YMCA cannot decode (av_ram_banks).
static const uint32_t q660av_ram_options_kb[] = {4096,  8192,  12288, 16384, 20480, 24576, 28672,
                                                 36864, 40960, 45056, 53248, 69632, 0};

static const av_board_desc_t q660av_board_desc = {
    .common = AV_BOARD_COMMON,
    .strap_nibble = 0xB, // Tempest25 straps %1011
    .muni_present = false, // no NuBus adapter: MUNI_Control bus-errors
    .ram_onboard = 0x400000, // 4 MB soldered, YMCA bank 0
    .simm_slots = 2, // banks 2/3 and 4/5
    .simm_first_bank = 2,
    .uncached_read_cycles = 4, // single read at 25 MHz
    .vram_size = 0x100000, // 1 MB: the most the board takes
};

static const av_board_t q660av_board = {
    .desc = &q660av_board_desc,
};

// The DSP3210 aux core (55.5 MHz).
static const struct aux_cpu_slot q660av_aux_cpus[] = {
    {"dsp", "dsp3210", 55500000u},
    {NULL,  NULL,      0        },
};

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t q660av_roms[] = {
    {"5bf10fd1", 1}, // Quadra 840AV/660AV ROM
    {NULL,       0},
};

const hw_profile_t machine_q660av = {
    .name = "Macintosh Centris 660AV / Quadra 660AV",
    .id = "q660av",
    .menu_family = "Quadra and Centris",
    .menu_order = 8,

    .cpu_model = 68040,
    .freq = 25000000, // 25 MHz
    .mmu_kind = MMU_68040,

    .address_bits = 32,
    .ram_default = 0x1000000, // 16 MB
    .ram_max = 0x4400000, // 68 MB: 4 MB soldered + two 32 MB SIMMs
    .rom_size = 0x200000, // 2 MB ($5BF10FD1, shared with the 840AV)
    .roms = q660av_roms,

    .ram_options = q660av_ram_options_kb,
    .floppy_slots = mac_floppy_slots_1hd, // the internal SuperDrive behind New Age
    .storage = mac_storage_scsi_cd_bay,
    .default_storage = mac_default_storage_hd0_cd3,
    .appletalk = true,
    .builtin_video = &av_builtin_video_q660av,
    .cdrom_drive = &scsi_cd_drive_applecd_300i,
    .has_video_in = true, // on-board DMSD/VDC digitizer
    .has_audio_in = true, // Singer codec microphone input (singer.md)
    .aux_cpus = q660av_aux_cpus, // the DSP3210 (machine.dsp)

    .nubus_slots = NULL,

    .pram = &pram_defaults_av,
    .family = &av_family,
    .board = &q660av_board,
};
