// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// display_card_824gc_config.h
// The 8•24 GC's display configurations: the rasters its declaration ROM
// declares, one video sResource family each, with their frame buffer's place
// and row bytes.  The card model (display_card_824gc.c) scans them and the
// substitute declaration ROM (gsvrom_data.c) declares them, from this one
// table.

#ifndef NUBUS_CARDS_DISPLAY_CARD_824GC_CONFIG_H
#define NUBUS_CARDS_DISPLAY_CARD_824GC_CONFIG_H

#include <stdint.h>

// One configuration, as the genuine ROM's 32-bit `$Ax` family declares it.
typedef struct gc824_config {
    uint8_t code; // the config code: its spID's low four bits
    uint16_t width, height; // vpBounds
    uint32_t fb_offset; // the frame buffer's offset in the card's DRAM
    uint16_t row_bytes[6]; // at 1, 2, 4, 8, 16, 32 bpp (0: no such mode)
    // The active-area words the video driver loads into the CRTC (its
    // registers 3 and 9), which tell this raster from the others: the visible
    // dots less two over a clock multiplier, and the half-lines.  An encoder's
    // count takes in the black border below the picture.
    uint16_t crtc_h, crtc_v;
} gc824_config_t;

// The configuration of a config code or spID (its low four bits), or NULL.
const gc824_config_t *gc824_config(unsigned code);

// The configuration a monitor on config `code` shows with the CRTC's
// active-area words at `h` and `v`: that one, or its full-frame alternate
// (bit 3 of the code, the two encoders' only).  NULL when neither has them.
const gc824_config_t *gc824_config_for_crtc(unsigned code, uint16_t h, uint16_t v);

// A configuration's row bytes at `bpp`, 0 where it has no such mode.
uint32_t gc824_config_row_bytes(const gc824_config_t *c, int bpp);

#endif // NUBUS_CARDS_DISPLAY_CARD_824GC_CONFIG_H
