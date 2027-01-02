// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mdu_io.h
// The MDU+RBV family's I/O dispatch table, shared by the IIci and IIsi.  These
// two decode the canonical $50Fxxxxx island identically (VIA1 / SCC / SCSI
// {DRQ,REG,BLIND} / ASC / SWIM / VDAC / RBV, 18-bit $40000 mirror) — the IIsi
// dispatcher was a 0-substantive-diff prefix-rename of the IIci's.
//
// The decode runs on the shared board_io engine (m68k_board_io.h): this file
// just supplies the MDU window table + mirror + device set via mdu_io_bind.
// Unlike GLUE there is no VIA2 window — the RBV ($26000) replaces it — and a
// Bt450 VDAC ($24000) fronts the built-in RBV video card.

#ifndef GS_MACHINES_MDU_IO_H
#define GS_MACHINES_MDU_IO_H

#include "m68k_board.h" // m68k_core_t
#include "m68k_board_io.h" // the shared engine (board_io_t + board_io_*)
#include "m68k_board_overlay.h"
#include "mac_io_rows.h"
#include "memory.h"
#include "ram_banks.h"
#include "rbv_board.h" // rbv_board_devs_t
#include "system_internal.h"

#include <stdbool.h>
#include <stdint.h>

struct nubus_card;
struct adb;
struct asc;
struct egret;
struct floppy;
struct rbv;
struct mmu_state;

// --- The MDU's address map (MDUtable) ---

// The MDU decodes the whole $40000000-$4FFFFFFF ROM space and the 512 KB ROM
// repeats through it; ROMBase is $40800000 by convention (the reset PC is
// $4080002A), but the image is just as visible at $40000000.  A/UX 3.0.1's
// startmac reads the ROM-size long at $40000040 on any ROM version >= $67C,
// so the window has to begin there and not at ROMBase.
#define MDU_ROM_START 0x40000000UL
#define MDU_ROM_END   0x50000000UL
// The I/O island at $50F0xxxx, mirrored through the whole I/O space with a
// $3FFFF mask: the RBV ($26000) and the VDAC ($24000) decode distinctly from
// the SCSI windows, which a $1FFFF mask would fold them onto.
#define MDU_IO_BASE   0x50000000UL
#define MDU_IO_SIZE   0x10000000UL
#define MDU_IO_MIRROR MAC_IO_MIRROR
// The two RAM banks: A at $00000000, B at $04000000, each mirrored through its
// 64 MB window.
#define MDU_BANK_B_PHYS 0x04000000UL
#define MDU_BANK_WINDOW 0x04000000UL

// The MDU dispatch context is the shared engine's context; this file installs
// the MDU table + mirror + devices into it.  (The IIci/IIsi state struct names
// its field's type mdu_io_t.)
typedef board_io_t mdu_io_t;

struct m68k_board_desc;

// Cache the MDU device interfaces and install the board's window table + mirror
// + unmapped-read value.
void mdu_io_bind(mdu_io_t *io, config_t *cfg, const struct m68k_board_desc *desc, const m68k_core_t *core,
                 const rbv_board_devs_t *devs, struct nubus_card *video_card);

// The MDU family's ordered window table (sentinel-terminated).  Exposed for the
// address-map unit test and for MDU machines' board descriptors.
extern const board_io_range_t mdu_io_ranges_tbl[];
const board_io_range_t *mdu_io_ranges(void);

// The island's rows are the shared ones (mac_io_rows.h).

// The board (machine.board, class mdu_board), one struct for the IIci and
// IIsi: the MDU's own state -- the overlay and its I/O decode -- and the
// chips beside it under the machine that it decodes and drives, its peers:
// the 68k core and the devices the RBV boards share (rbv_board.h; the IIsi
// has an Egret, the IIci none), and the built-in video, slot-space's card.
// The family's construct and connect name them.
typedef struct mdu_state {
    struct nubus_card *video_card; // built-in RBV video pseudo-card

    m68k_board_overlay_t overlay; // ROM at $00000000 until the first access to the ROM window

    mdu_io_t mdu_io; // device handles for the shared MDU dispatcher

    memory_interface_t io_interface; // registered at the $50000000 I/O region
    ram_banks_t ram; // the RAM decode (ram_banks.h)

    struct object *board_object; // machine.board (mdu_board)
    config_t *cfg; // the machine the board is (its lifecycle's way back)

    m68k_core_t core;
    rbv_board_devs_t devs;
} mdu_state_t;

#endif // GS_MACHINES_MDU_IO_H
