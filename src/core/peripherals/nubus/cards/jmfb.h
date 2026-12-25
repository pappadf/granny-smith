// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// jmfb.h
// Apple Macintosh Display Card 8•24 (Rev B, ROM `341-0868`).  Driver class
// `Display_Video_Apple_MDC` (`catDisplay / typeVideo / DrSwApple /
// DrHwMDC`).
//
// The JMFB chip's register map and model are shared with the 8•24 GC
// (jmfb_family.h); this header carries what is this card's own: where the
// blocks sit in its slot space, its VRAM and declaration ROM, and the
// Endeavor PLL block it models.

#ifndef NUBUS_CARDS_JMFB_H
#define NUBUS_CARDS_JMFB_H

#include "card.h"
#include <stdbool.h>

// The four 256-byte register blocks (JMFB / Stopwatch / CLUT / Endeavor)
// start here in standard slot space.
#define JMFB_BLOCK_OFFSET 0x200000u
// mdc-8-24-revb-d1629664.vrom is a 32 KB chip with byteLanes = $78 (lane 3 only,
// per "Designing Cards and Drivers for the Macintosh Family" 3rd ed.,
// Table 8-2).  In bus-space layout the chip's bytes appear sparsely:
// each chip byte at lane 3 of a longword, with lanes 0-2 inactive.  So
// the 32 KB chip occupies 128 KB of slot space -- JMFB_DECLROM_BUS_SIZE --
// and JMFB_DECLROM_BUS_OFFSET places it at the top of the slot.
#define JMFB_DECLROM_BUS_SIZE   0x020000u // 128 KB bus-space footprint (chip × 4 for byteLanes=$78)
#define JMFB_DECLROM_BUS_OFFSET 0xFE0000u // slot top minus 128 KB
#define JMFB_VRAM_SIZE          0x200000u // 2 MB (defMinorLengthB)

// Endeavor PLL block (block 3): offsets within the block.  Like every JMFB
// register, each is a 16-bit register in the low half of a long slot.
#define EndeavorM         0x00u // PLL M divider
#define EndeavorN         0x04u // PLL N divider
#define EndeavorExtClkSel 0x08u // External clock select
#define EndeavorReserved  0x0Cu // reserved
#define EndeavorID        0x0000u // Endeavor identifier (read after reset)

// The card kind — registered in nubus.c's g_card_registry.  It runs Apple's
// declaration ROM when one is offered, else the emulator's substitute (the
// GS vROM, docs/internals/core/peripherals/nubus_generic_vrom.md).
extern const nubus_card_kind_t mdc_8_24_kind;

#endif // NUBUS_CARDS_JMFB_H
