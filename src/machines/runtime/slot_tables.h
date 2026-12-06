// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// slot_tables.h
// The floppy and storage declarations that more than one machine declares
// identically.
//
// These were 27 byte-identical `static const` copies across 15 files, which is
// not merely repetition: a new machine got its tables by hand-copying them from
// a neighbour, and two known bugs -- the TNT declared no floppy table at all,
// and the ANS's table contradicted its own comment -- are that copy going
// wrong.  Referencing a table cannot go wrong the same way.
//
// A shared table must be TRUE on every machine that uses it: a label that is
// right on one machine and wrong on another (the IIx's second drive is not
// "External") means the second machine needs its own table.  A machine whose
// hardware genuinely differs keeps its own: the Plus (no internal bay), the
// AV, PDM and TNT families (CD-ROM bays), the Network Servers (backplanes).

#ifndef GS_MACHINES_RUNTIME_SLOT_TABLES_H
#define GS_MACHINES_RUNTIME_SLOT_TABLES_H

#include "machine_profile.h"
#include "scsi.h"

// Internal + External floppy drive, both SuperDrive; the external port ships
// without a drive.  The IIcx, IIci and IIsi.
extern const floppy_slot_t mac_floppy_slots_ext[];

// Internal + Second internal floppy drive, both SuperDrive; the second bay
// ships empty.  The IIx and IIfx, which have two internal bays and no
// external port.
extern const floppy_slot_t mac_floppy_slots_2int[];

// Internal floppy drive only, SuperDrive.  Machines with no external floppy
// port: the Quadras, the PDM, TNT and G3 Power Macs, the Network Servers.
extern const floppy_slot_t mac_floppy_slots_1hd[];

// A narrow SCSI bus with the one bay every 68k Mac desktop names, the
// internal hard disk bay at ID 0, and an external connector: the SE/30, the
// Macintosh II family and the Quadra 700.
extern const storage_bus_decl_t mac_storage_scsi_hd_bay[];

// The same with a CD-ROM bay at ID 3: the AV Quadras and the Power Macintosh
// 6100 (whose CD-ROM drive sits in the front 5.25" bay).
extern const storage_bus_decl_t mac_storage_scsi_cd_bay[];

// mac_storage_scsi_hd_bay where the board's decode map has two SCSI positions
// (machine.scsi[0], the Quadra 700), and mac_storage_scsi_cd_bay on a PDM
// board, whose SCSI is a cell of the AMIC.  The bus is the same; its path is
// not.
extern const storage_bus_decl_t mac_storage_scsi0_hd_bay[];
extern const storage_bus_decl_t pdm_storage_scsi_cd_bay[];

// The default devices of such a machine: a hard disk at ID 0 and an external
// CD-ROM drive at ID 3.
extern const storage_device_decl_t mac_default_storage_hd0_cd3[];

// The bay names Apple's documentation gives, shared by several tables.
extern const storage_bay_decl_t mac_bays_hd0[];
extern const storage_bay_decl_t mac_bays_hd0_cd3[];

// RAM options of a board with 4 MB soldered and one 72-pin SIMM socket taking
// 1, 2, 4, 8, 16 or 32 MB: 4 to 36 MB.  The Sonora boards (LC III, LC 520
// family, Color Classic II) and the MEMCjr's LC 475 family.
extern const uint32_t mac_ram_options_4mb_72pin_kb[];

// A profile's CD-ROM drive (hw_profile_t.cdrom_drive) is one of Apple's drive
// models, scsi_cd_drive_applecd_* in scsi.h: the drive the machine shipped
// with, or the AppleCD SC Plus for a machine that shipped with none.

// A narrow SCSI bus declaration: units 0-6, the Macintosh at 7, hard disks and
// CD-ROM drives, able to hold the startup device.
#define MAC_SCSI_UNITS    0x7Fu
#define MAC_SCSI_RESERVED 0x80u
#define MAC_SCSI_BUS(id_, path_, label_, media_bus_, bays_, external_)                                                 \
    MAC_SCSI_BUS_STARTUP(id_, path_, label_, media_bus_, bays_, external_, true)

// The same, saying whether the bus can hold the startup device: false on a
// machine whose ROM keeps no startup-device record (the Plus).
#define MAC_SCSI_BUS_STARTUP(id_, path_, label_, media_bus_, bays_, external_, startup_ok_)                            \
    {.id = (id_),                                                                                                      \
     .path = (path_),                                                                                                  \
     .label = (label_),                                                                                                \
     .kind = STORAGE_KIND_SCSI,                                                                                        \
     .media_bus = (media_bus_),                                                                                        \
     .units = MAC_SCSI_UNITS,                                                                                          \
     .reserved = MAC_SCSI_RESERVED,                                                                                    \
     .external_connector = (external_),                                                                                \
     .bays = (bays_),                                                                                                  \
     .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD,                                                                       \
     .startup_ok = (startup_ok_)}

// A two-position floppy table: the internal drive and a second, optional
// one of the same kind -- `second_label_` names it ("External floppy drive",
// "Second internal floppy drive"); `default_none_` ships that position empty.
#define MAC_FLOPPY_PAIR(kind_, second_label_, default_none_)                                                           \
    {                                                                                                                  \
        {.label = "Internal floppy drive", .kind = (kind_)},                                                           \
        {.label = (second_label_), .kind = (kind_), .optional = true, .default_none = (default_none_)},                \
        {0},                                                                                                           \
}

#endif // GS_MACHINES_RUNTIME_SLOT_TABLES_H
