// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// amu.c
// The Macintosh II's Address Management Unit -- see amu.h.
//
// "The AMU ignores the top 8 bits of the address from the main processor
// and translates bits LA24 through LA20 into bits A31 through A20" in 24-bit
// mode; in 32-bit mode it "performs no address translation" (Guide to the
// Macintosh Family Hardware, 2nd ed., ch. 3, "Address Management Unit").
// Both halves are fixed functions of the mode line, so the model is the CPU's
// address decode, not a translation unit: 24-bit mode narrows the decode to
// 24 bits (memory_map_set_cpu_decode) and points the window's pages at what
// the AMU sends them to; 32-bit mode puts the window's own pages back.  Each
// switch touches the window's 2,048 pages, the same order of work as the ROM
// overlay -- the 1 MB granularity the AMU translates at is what keeps it small.

#include "amu.h"

#include "m68k_board.h"
#include "page_fill.h"

#include "log.h"

#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("board");

// The 24-bit map, per 1 MB (Guide, ch. 3, Table 3-8): RAM at $000000-$7FFFFF,
// ROM at $8x xxxx, NuBus slot s at $sx xxxx -> $Fs0x xxxx, and I/O at
// $Fx xxxx.  ROM and I/O keep LA23-LA20 in A23-A20 ($408x xxxx, $50Fx xxxx):
// the addresses the ROM itself runs at, and the translation the universal
// ROM programs into a 68030's MMU for the same map.  Table 3-8 prints the
// bases of those windows ($4000 0000, $5000 0000), which the ROM's and the
// I/O island's mirroring make the same bytes.
uint32_t amu_translate24(uint32_t addr) {
    uint32_t a24 = addr & 0x00FFFFFFu; // LA31-LA24 are ignored
    uint32_t nib = a24 >> 20; // LA23-LA20
    if (nib < 0x8)
        return a24; // RAM
    if (nib == 0x8)
        return 0x40000000u | a24; // ROM
    if (nib == 0xF)
        return 0x50000000u | a24; // I/O
    return 0xF0000000u | (nib << 24) | (a24 & 0x000FFFFFu); // the slot's first megabyte
}

glue_amu_t *amu_new(config_t *cfg, const m68k_board_desc_t *desc) {
    glue_amu_t *amu = calloc(1, sizeof(*amu));
    if (!amu)
        return NULL;
    amu->cfg = cfg;
    amu->bus_err32 = (memory_bus_err_window_t){.lo = desc->bus_err_lo, .hi = desc->bus_err_hi};
    amu->line_high = true; // power-on: the VIA pin is an input, pulled high
    return amu;
}

void amu_delete(glue_amu_t *amu) {
    free(amu);
}

// Install the 24-bit map: save the window's 32-bit entries, alias each page
// onto the page the AMU translates it to, and narrow the CPU's decode.  The
// bus-error window becomes the six slot windows: an empty slot times out
// there as its slot space does in 32-bit mode.
static void enter_mode24(glue_amu_t *amu) {
    uint32_t first = AMU_WINDOW_BASE >> MEM_PAGE_SHIFT;
    for (uint32_t i = 0; i < AMU_WINDOW_PAGES; i++)
        amu->saved[i] = *memory_phys_page(first + i);
    for (uint32_t i = 0; i < AMU_WINDOW_PAGES; i++) {
        uint32_t page = first + i;
        uint32_t phys_page = amu_translate24(page << MEM_PAGE_SHIFT) >> MEM_PAGE_SHIFT;
        page_entry_t e = *memory_phys_page(phys_page); // a copy: the target is never in the window
        page_copy_68k(page, &e, phys_page);
    }
    memory_bus_err_window_t slots = {.lo = 0x00900000u, .hi = 0x00EFFFFFu};
    memory_map_set_cpu_decode(amu->cfg->memory_map, 0x00FFFFFFu, slots);
    amu->mode24 = true;
}

// Back to 32-bit mode: the full decode, and the window's own pages.
static void leave_mode24(glue_amu_t *amu) {
    uint32_t first = AMU_WINDOW_BASE >> MEM_PAGE_SHIFT;
    for (uint32_t i = 0; i < AMU_WINDOW_PAGES; i++)
        page_copy_68k(first + i, &amu->saved[i], first + i);
    memory_map_set_cpu_decode(amu->cfg->memory_map, 0xFFFFFFFFu, amu->bus_err32);
    amu->mode24 = false;
}

// Make the installed map the one the line asks for.
static void apply(glue_amu_t *amu) {
    if (!amu->armed || amu->mode24 == !amu->line_high)
        return;
    LOG(2, "AMU: %s mode", amu->line_high ? "32-bit" : "24-bit");
    if (amu->line_high)
        leave_mode24(amu);
    else
        enter_mode24(amu);
}

void amu_arm(glue_amu_t *amu) {
    if (!amu)
        return;
    amu->armed = true;
    apply(amu);
}

void amu_set_line(glue_amu_t *amu, bool high) {
    if (!amu || amu->line_high == high)
        return;
    amu->line_high = high;
    apply(amu);
}
