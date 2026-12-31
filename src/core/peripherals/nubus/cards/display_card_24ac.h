// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// display_card_24ac.h
// "Apple Macintosh Display Card 24AC" — a 24-bit colour NuBus display card
// (part 630-0908) with a hardware QuickDraw fill/raster accelerator.  Uses
// the genuine Apple declaration ROM and cdev.  See
// docs/internals/core/peripherals/nubus/cards/display_card_24ac.md.
//
// The model splits into two halves:
//   * Display — a plain framebuffer + CLUT + VBL display card driven by
//     the genuine declaration ROM's System 7 video driver.  Boots a
//     colour desktop with no accelerator at all.
//   * Engine — the acceleration engine (registers $D00402 / $D40402 /
//     $D40403 + the operand aperture and the +0x400000 active-bank
//     alias) that the cdev drives.  Reverse-engineered (see the doc
//     above); modelled here as a synchronous software-equivalent whose
//     output must match the driver's own CPU fallback.
//
// Register / bit names follow the doc's register map.

#ifndef NUBUS_CARDS_DISPLAY_CARD_24AC_H
#define NUBUS_CARDS_DISPLAY_CARD_24AC_H

#include "card.h"
#include <stdbool.h>
#include <stdint.h>

// === Slot-space layout ======================================================
//
// All offsets are relative to the card's slot base (0xFs000000).  We model
// the *large-VRAM* card variant (4 MB passive bank, operand aperture near
// its top at 0x3FE000) so 24-bit colour at the advertised modes fits.
// STATUS[3]/CONFIG[0] select the geometry; which bit distinguishes the
// variant is still an open question.

// Passive framebuffer VRAM at offset 0 (4 MB — covers 832×624 at 32 bpp).
#define DISPLAY_CARD_24AC_VRAM_SIZE 0x00400000u // 4 MB

// CPU-visible (host-mapped) extent of the passive bank.  It covers the
// largest raster the card scans out -- 1152x870 at 32 bpp, $3D2C00 bytes --
// rounded up to a page, and stops below the operand aperture ($3F8000 or
// $3FE000, see below), whose page has to stay on the device path.  The bytes
// above it (DISPLAY_CARD_24AC_VRAM_VISIBLE .. the engine alias) are served
// by the operand region's passive fall-through, so the whole 4 MB bank stays
// addressable.
#define DISPLAY_CARD_24AC_VRAM_VISIBLE 0x003D3000u // host-mapped passive bank

// The lowest offset the engine takes an aperture command at.  The aperture
// always lies above the scanned raster; this floor keeps the engine's work in
// lower VRAM a fill or copy whatever the mode.
#define DISPLAY_CARD_24AC_APERTURE_FLOOR 0x00380000u

// The engine's transforming alias of the passive bank, 4 MB higher.  A
// write to (passiveAddr + this) is interpreted by the engine per the
// latched CONTROL mode (fill / copy / ROP).
#define DISPLAY_CARD_24AC_ENGINE_ALIAS_OFFSET 0x00400000u

// Operand aperture: a latched 32-bit operand (pattern longword / fill
// colour) loaded by writing the passive offset and latched by the `4`-twice
// write to its +0x400000 commit alias.
//
// Its ADDRESS is not fixed and must not be hardcoded.  The cdev picks a
// per-slot base at init, and the choice is configuration-dependent: measured
// with the same card and the same cdev, a IIcx uses $3FE000 and a Power
// Macintosh 8100 uses $3F8000 (the hardware spec also documents $0FE000 for
// a small-VRAM card).  The model therefore recognises the commit by where it
// is and its shape -- command code `4` through the alias, above the scanned
// raster -- and latches the operand from the VRAM the driver just wrote it
// into, which works at any base.

// Engine registers, high in slot space (from the vrom RE).  All
// display registers are byte-wide; STATUS/CONFIG sit on lane 2 and
// VIDCTL/CONTROL on lane 3 (adjacent bytes of one longword).
//   STATUS  read  : byte at 0xD00402 — [2:0] depth/mode (cdev), [3] card
//                   class, [4] VBL/sync busy poll (vrom video driver)
//   VIDCTL  rw    : byte at 0xD00403 — vrom video control latch (see below)
//   CONFIG  read  : byte at 0xD40402 — [0] geometry variant (engine)
//   CONTROL write : byte at 0xD40403 — latch op mode for active-bank writes
#define DISPLAY_CARD_24AC_STATUS_OFFSET  0x00D00402u // STATUS read (byte)
#define DISPLAY_CARD_24AC_VIDCTL_OFFSET  0x00D00403u // VIDCTL read/write (byte)
#define DISPLAY_CARD_24AC_CONFIG_OFFSET  0x00D40402u // CONFIG read (byte, engine)
#define DISPLAY_CARD_24AC_CONTROL_OFFSET 0x00D40403u // CONTROL write (byte, engine)

// STATUS (0xD00402) bit the vrom video driver polls for the CLUT-safe /
// VBL-sync window; we toggle it so the poll loop always sees both edges.
#define DISPLAY_CARD_24AC_STATUS_BUSY 0x10u // bit 4

// VIDCTL (0xD00403) bits the vrom video driver drives.
#define DISPLAY_CARD_24AC_VIDCTL_VBL_MASK 0x80u // bit 7 — 1 = slot VBL IRQ masked/off
#define DISPLAY_CARD_24AC_VIDCTL_COMMIT   0x20u // bit 5 — config-commit / load strobe
#define DISPLAY_CARD_24AC_VIDCTL_DIRECT   0x08u // bit 3 — direct/"magic" mode enable
// Bits 2-0 are different things written and read.  Written, they carry the depth
// code (4-7, or 0 for the direct modes).  Read, they must be 2 for PrimaryInit
// to use the card: on any other value it takes the "$47" monitor, skips the
// board self-test and leaves the driver unable to open (vrom chip 0x176, 0x3A2,
// 0x1AC6).  The driver never writes 2 and keeps its own copy of what it wrote,
// so the 2 comes from the card, not from the latch, and a second PrimaryInit
// with no /RESET in between (MODE32 restarts the Slot Manager that way) finds
// it as the first did.
#define DISPLAY_CARD_24AC_VIDCTL_ID_MASK 0x07u
#define DISPLAY_CARD_24AC_VIDCTL_ID      0x02u

// CLUT / RAMDAC byte registers (vrom RE).  Two index/data windows feed the
// same 256-entry palette: an init/clear pair and a runtime pair.  Each
// entry is three sequential data-byte writes in R, G, B order; an index
// write resets the R/G/B sub-counter.
#define DISPLAY_CARD_24AC_RAMDAC_CMD 0x00C80006u // RAMDAC command (#$E3 init) — accept-log
#define DISPLAY_CARD_24AC_CLUT0_DATA 0x00C8000Au // init/clear CLUT data
#define DISPLAY_CARD_24AC_CLUT0_ADDR 0x00C8000Eu // init/clear CLUT index
#define DISPLAY_CARD_24AC_CLUT_CTL   0x00C80016u // CLUT end-of-load strobe — accept-log
#define DISPLAY_CARD_24AC_CLUT_DATA  0x00C8001Au // runtime CLUT data
#define DISPLAY_CARD_24AC_CLUT_ADDR  0x00C8001Eu // runtime CLUT index

// MODE / DEPTH / SENSE byte registers (vrom RE).  MODE bits 7-5 carry the
// pixel-depth code; DEPTH low nibble a parallel depth field; SENSE_CLK is
// the combined monitor-sense read + serial PLL-program line.
#define DISPLAY_CARD_24AC_MODE_REG  0x00D80001u // bits7-5 depth, bits4-0 timing (= CRTC[9])
#define DISPLAY_CARD_24AC_DEPTH_REG 0x00D80005u // low nibble = depth/clock field
#define DISPLAY_CARD_24AC_SENSE_CLK 0x00D8000Du // sense read (bits7-5, inverted) + PLL bit-bang
#define DISPLAY_CARD_24AC_CRTC_LO   0x00D80015u // CRTC[8] (lowest timing-file address)
#define DISPLAY_CARD_24AC_CRTC_HI   0x00D80035u // CRTC[0] (highest); whole file is write-only
#define DISPLAY_CARD_24AC_CRTC_REGS 9 // CRTC[0..8], a byte every 4

// The CRTC file, by index, each count less one.  Decoded from what the vrom
// writes for its rasters: 640x480 is $4F $07 $07 $0B, $1DF, $02 $02 $26, whose
// totals are the 864 pixels and 525 lines of the 13" raster.
enum {
    CRTC_H_ACTIVE, // 8-pixel characters
    CRTC_H_FRONT, // front porch, characters
    CRTC_H_SYNC, // sync, characters
    CRTC_H_BACK, // back porch, characters
    CRTC_V_ACTIVE_LO, // lines, low byte
    CRTC_V_ACTIVE_HI, // lines, high byte
    CRTC_V_FRONT, // front porch, lines
    CRTC_V_SYNC, // sync, lines
    CRTC_V_BACK, // back porch, lines
};

// Slot-space pages we register device callbacks over (4 KB each).
#define DISPLAY_CARD_24AC_CLUT_PAGE 0x00C80000u // CLUT / RAMDAC block
#define DISPLAY_CARD_24AC_D00_PAGE  0x00D00000u // STATUS + VIDCTL
#define DISPLAY_CARD_24AC_D40_PAGE  0x00D40000u // CONFIG + CONTROL (engine)
#define DISPLAY_CARD_24AC_D80_PAGE  0x00D80000u // MODE / DEPTH / SENSE / CRTC

// CONTROL (mode) byte values the cdev video driver emits.  Every code but
// $7F is a pattern fill; the expanded-pattern fills (QCOD bXMAIN8 / rXMASK8 /
// slXMASK8) write the pattern row's length in longs minus one: $01, $03, $07
// for an 8-, 16- or 32-byte row (8, 16, 32 bpp).  SetUpStretch writes $03
// ahead of an 8-byte pattern.
#define DISPLAY_CARD_24AC_MODE_FILL    0x01u // pattern / solid fill, 8 bpp row
#define DISPLAY_CARD_24AC_MODE_STRETCH 0x03u // a fill: 16 bpp row; SetUpStretch's code
#define DISPLAY_CARD_24AC_MODE_COPY    0x7Fu // fast block copy ("all planes")

// Operand-commit command written through the aperture's +0x400000 alias.
#define DISPLAY_CARD_24AC_COMMIT_CMD 0x00000004u
// Pattern row latch: written through the alias at a staged row, it means
// "these N staged bytes are one row of the 8x8 pattern", N = this value at
// 8 bpp and twice or four times it at 16 or 32 bpp (8 pixels a row).  One
// precedes the fills of each scanline when QuickDraw is drawing with a real
// pattern rather than a solid colour (measured on the live cdev).
#define DISPLAY_CARD_24AC_PATTERN_ROW_BYTES 0x00000008u

// === Declaration ROM ========================================================
// display-card-24ac-d8daab87.vrom: 32 KB chip, byteLanes = $78 (lane 3 only) → 128 KB
// of bus space at slot_base + 0xFE0000 (identical layout to the 8•24).
#define DISPLAY_CARD_24AC_DECLROM_BUS_SIZE   0x020000u // 128 KB bus-space footprint (chip × 4)
#define DISPLAY_CARD_24AC_DECLROM_BUS_OFFSET 0xFE0000u // slot top minus 128 KB

// Per-card kind descriptor — registered in nubus.c's s_card_registry.  It
// runs Apple's declaration ROM when one is offered, else the emulator's
// substitute (docs/internals/core/peripherals/nubus_generic_vrom.md).
extern const nubus_card_kind_t display_card_24ac_kind;

#endif // NUBUS_CARDS_DISPLAY_CARD_24AC_H
