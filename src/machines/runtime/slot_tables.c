// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// slot_tables.c
// See slot_tables.h for why these live in one place.

#include "slot_tables.h"
#include "scsi.h"

const floppy_slot_t mac_floppy_slots_ext[] = {
    {.label = "Internal floppy drive", .kind = FLOPPY_HD},
    {.label = "External floppy drive", .kind = FLOPPY_HD, .optional = true, .default_none = true},
    {0},
};

const floppy_slot_t mac_floppy_slots_2int[] = {
    {.label = "Internal floppy drive", .kind = FLOPPY_HD},
    {.label = "Second internal floppy drive", .kind = FLOPPY_HD, .optional = true, .default_none = true},
    {0},
};

const floppy_slot_t mac_floppy_slots_1hd[] = {
    {.label = "Internal floppy drive", .kind = FLOPPY_HD},
    {0},
};

const storage_bay_decl_t mac_bays_hd0[] = {
    {.unit = 0, .label = "Internal hard disk bay"},
    {0},
};

const storage_bay_decl_t mac_bays_hd0_cd3[] = {
    {.unit = 0, .label = "Internal hard disk bay"},
    {.unit = 3, .label = "CD-ROM bay"},
    {0},
};

const storage_bus_decl_t mac_storage_scsi_hd_bay[] = {
    MAC_SCSI_BUS("scsi", "machine.scsi.bus", "SCSI", MEDIA_BUS_SCSI, mac_bays_hd0, true),
    {0},
};

const storage_bus_decl_t mac_storage_scsi_cd_bay[] = {
    MAC_SCSI_BUS("scsi", "machine.scsi.bus", "SCSI", MEDIA_BUS_SCSI, mac_bays_hd0_cd3, true),
    {0},
};

const storage_bus_decl_t mac_storage_scsi0_hd_bay[] = {
    MAC_SCSI_BUS("scsi", "machine.scsi[0].bus", "SCSI", MEDIA_BUS_SCSI, mac_bays_hd0, true),
    {0},
};

const storage_bus_decl_t pdm_storage_scsi_cd_bay[] = {
    MAC_SCSI_BUS("scsi", "machine.board.amic.scsi[0].bus", "SCSI", MEDIA_BUS_SCSI, mac_bays_hd0_cd3, true),
    {0},
};

const storage_device_decl_t mac_default_storage_hd0_cd3[] = {
    {.bus = "scsi", .unit = 0, .type = STORAGE_DEV_HD},
    {.bus = "scsi", .unit = 3, .type = STORAGE_DEV_CD},
    {0},
};

const uint32_t mac_ram_options_4mb_72pin_kb[] = {4096, 5120, 6144, 8192, 12288, 20480, 36864, 0};
