// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pm8100.c
// Power Macintosh 8100/80 ("Cold Fusion", 80 MHz MPC601, March 1994) — the
// PDM flagship.  Machine-ID register $A55A3013; 40 MHz bus (2:1); eight
// fixed-window SIMM banks; three NuBus slots ($B/$C/$D) behind BART + the
// PDS video slot $E (no PDS card is modeled: that window reads empty); a
// second, discrete 53CF96 on the fast internal SCSI bus, which carries the
// internal hard disk, while the Curio bus carries the CD-ROM drive and the
// external connector.

#include "pdm.h"
#include "slot_tables.h"

#include "nubus.h"
#include "pram_defaults.h"

// 8 MB soldered + four SIMM pairs, carved into fixed-window banks of
// {2,8,32} MB: every total the pairs make, up to 264 MB.  Shared with the
// Workgroup Server 9150 (pdm.h).
const uint32_t pm8100_ram_options_kb[] = {
    8192,   10240,  12288,  14336,  16384,  18432,  20480,  22528,  24576,  26624,  28672,  30720,  32768,  34816,
    36864,  38912,  40960,  43008,  45056,  47104,  49152,  51200,  53248,  55296,  57344,  59392,  61440,  63488,
    65536,  67584,  69632,  73728,  75776,  77824,  79872,  81920,  83968,  86016,  88064,  90112,  92160,  94208,
    96256,  98304,  100352, 102400, 106496, 108544, 110592, 112640, 114688, 116736, 118784, 122880, 124928, 126976,
    131072, 139264, 141312, 143360, 145408, 147456, 149504, 151552, 155648, 157696, 159744, 163840, 172032, 174080,
    176128, 180224, 188416, 204800, 206848, 208896, 212992, 221184, 237568, 270336, 0};

// The two SCSI buses (shared with the Workgroup Server 9150, pdm.h): the
// fast internal bus behind the discrete 53CF96 (SCSI Manager bus 0) with
// the internal hard disk bay, and the Curio's 53C94 bus (bus 1) with the
// CD-ROM bay and the external connector -- each its own SCSI ID space.
// The 8100 developer note gives the fast bus its own internal header; the
// ROM's 8100 decoder table names the 53CF96 at $50F11000 the first
// (internal) controller and the Curio's at $50F10000 the second
// (external), which is the SCSI Manager's bus order.
static const storage_bay_decl_t pm8100_bays_fast[] = {
    {.unit = 0, .label = "Internal hard disk bay"},
    {0},
};
static const storage_bay_decl_t pm8100_bays_curio[] = {
    {.unit = 3, .label = "CD-ROM bay"},
    {0},
};
const storage_bus_decl_t pm8100_storage[] = {
    MAC_SCSI_BUS("machine.board.amic.scsi[1].bus", "Internal fast SCSI", pm8100_bays_fast, false),
    MAC_SCSI_BUS("machine.board.amic.scsi[0].bus", "SCSI", pm8100_bays_curio, true),
    {0},
};
// A hard disk in the internal bay, the factory CD-ROM drive at ID 3 on the
// Curio bus.
const storage_device_decl_t pm8100_default_storage[] = {
    {.bus = 0, .unit = 0, .type = STORAGE_DEV_HD},
    {.bus = 1, .unit = 3, .type = STORAGE_DEV_CD},
    {0},
};

static const pdm_board_desc_t pm8100_board = {
    PDM_8100_BOARD_COMMON, // 2:1 bus; the discrete 53CF96
    .machine_id = 0x3013,
    .wait_state_penalty = 2, // pinned by the pdm-rom-ladder L7 bus-ratio row
    .first_nubus_slot = 0xB, // connectors $B-$D behind BART; $E is the PDS pseudo-slot
};

// The ROMs the model boots: content id, rank (profile_rom_t).
static const profile_rom_t pm8100_roms[] = {
    {"9feb69b3-dedc602cfc3b9221", 2}, // Power Macintosh 6100/7100/8100 ROM
    {NULL,                        0},
};

const hw_profile_t machine_pm8100 = {
    .name = "Power Macintosh 8100",
    .id = "pm8100",
    .roms = pm8100_roms,
    .menu_family = "Power Macintosh (NuBus)",
    .menu_order = 3,

    PDM_8100_PROFILE_COMMON, // the ROM: $9FEB69B3
    .freq = 80000000, // 80 MHz
    .nubus_slots = pdm_nubus_slots_bcd,
    .board = &pm8100_board,
};
