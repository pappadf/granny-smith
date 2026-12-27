// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mac_io_rows.h
// The I/O island rows the 68030/040 boards share (board_io.h): one VIA, the
// SCC, the 5380's pseudo-DMA, register and blind-transfer windows, the
// sound block, the floppy chip, the colour DAC and the RBV register file, at
// the offsets the GLUE, MDU, V8, Sonora, MCU and MEMC islands all use, with
// the bus penalties they all charge.  A family's table is these plus its
// own rows.

#ifndef GS_MACHINES_RUNTIME_MAC_IO_ROWS_H
#define GS_MACHINES_RUNTIME_MAC_IO_ROWS_H

#include "board_io.h"

// The 256 KiB island's mirror mask (MDU, V8, Sonora, IIfx).
#define MAC_IO_MIRROR 0x0003FFFFUL

// A VIA access waits for the E clock and charges its turnaround; every
// other chip on the island charges the same short one.
#define MAC_IO_VIA_PENALTY 16
#define MAC_IO_DEV_PENALTY 2

// clang-format off
//   base     end      device            penalty             xform               rd  wr     name
// A VIA: RS3..RS0 on A12..A9, both byte lanes.
#define MAC_IO_ROW_VIA(base, device, name)                                                                             \
    {(base), (base) + 0x2000, (device), MAC_IO_VIA_PENALTY, BOARD_IO_REG, NULL, NULL, (name), .esync = 1,              \
     .reg_shift = 9, .reg_mask = 15}
#define MAC_IO_ROW_VIA1 MAC_IO_ROW_VIA(0x00000, BOARD_DEV_VIA1, "via1")
#define MAC_IO_ROW_VIA2 MAC_IO_ROW_VIA(0x02000, BOARD_DEV_VIA2, "via2")
#define MAC_IO_ROW_SCC                                                                                                 \
    {0x04000, 0x06000, BOARD_DEV_SCC, MAC_IO_DEV_PENALTY, BOARD_IO_REG, NULL, NULL, "scc", .reg_shift = 1,             \
     .reg_mask = 3}
#define MAC_IO_ROW_SCSI_DRQ                                                                                            \
    {0x06000, 0x08000, BOARD_DEV_SCSI, MAC_IO_DEV_PENALTY, BOARD_IO_DACK, NULL, NULL, "scsi_drq"}
#define MAC_IO_ROW_SCSI_REG                                                                                            \
    {0x10000, 0x12000, BOARD_DEV_SCSI, MAC_IO_DEV_PENALTY, BOARD_IO_REG, NULL, NULL, "scsi_reg", .reg_shift = 4,       \
     .reg_mask = 7}
#define MAC_IO_ROW_SCSI_BLIND                                                                                          \
    {0x12000, 0x14000, BOARD_DEV_SCSI, MAC_IO_DEV_PENALTY, BOARD_IO_DACK, NULL, NULL, "scsi_blind"}
#define MAC_IO_ROW_ASC                                                                                                 \
    {0x14000, 0x16000, BOARD_DEV_ASC, MAC_IO_DEV_PENALTY, BOARD_IO_REG, NULL, NULL, "asc", .reg_mask = 0xFFF}
// The floppy chip (SWIM, SWIM2 on Sonora), the colour DAC (Bt450 / Ariel)
// and the RBV register file.  The SWIM's own access time on these boards is
// not established; its row takes the generic device penalty.  A floppy model
// that paces reads by the CPU's register polling (the IWM's rHandshake loop)
// needs the real figure first.
#define MAC_IO_ROW_SWIM(name)                                                                                          \
    {0x16000, 0x18000, BOARD_DEV_FLOPPY, MAC_IO_DEV_PENALTY, BOARD_IO_REG, NULL, NULL, (name), .reg_shift = 9,         \
     .reg_mask = 15}
#define MAC_IO_ROW_VDAC(name)                                                                                          \
    {0x24000, 0x26000, BOARD_DEV_VDAC, MAC_IO_DEV_PENALTY, BOARD_IO_NORMAL, NULL, NULL, (name)}
#define MAC_IO_ROW_RBV(name)                                                                                           \
    {0x26000, 0x28000, BOARD_DEV_RBV, MAC_IO_DEV_PENALTY, BOARD_IO_REG, NULL, NULL, (name), .reg_mask = 0x1FFF}
// clang-format on

#endif // GS_MACHINES_RUNTIME_MAC_IO_ROWS_H
