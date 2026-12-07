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
// address decode, not a translation unit: the AMU's level-2 claim of the
// window $800000-$FFFFFF resolves each page in 24-bit mode to what the page
// it translates to decodes, and its cpu_decode narrows the CPU's decode to 24
// bits; in 32-bit mode the claim passes the window through.  A switch marks
// the window's 2,048 pages unresolved (memory_decode_changed).

#include "amu.h"

#include "m68k_board.h"
#include "nubus.h"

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

glue_amu_t *amu_new(config_t *cfg) {
    glue_amu_t *amu = calloc(1, sizeof(*amu));
    if (!amu)
        return NULL;
    amu->cfg = cfg;
    amu->line_high = true; // power-on: the VIA pin is an input, pulled high
    return amu;
}

void amu_delete(glue_amu_t *amu) {
    free(amu);
}

// The AMU's claim of the window: in 24-bit mode each page decodes what the
// page the AMU translates it to decodes (the target is never in the window);
// in 32-bit mode the window passes through, but for the Mode-24 slot window
// the board has in either mode (nubus_decode_mode24), which the slots' decode
// answers.
static void amu_resolve(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    glue_amu_t *amu = owner;
    if (!amu->mode24) {
        nubus_decode_mode24_resolve(amu->slots, page, rd, wr);
        return;
    }
    uint32_t target = amu_translate24(page << MEM_PAGE_SHIFT) >> MEM_PAGE_SHIFT;
    const page_entry_t *e = memory_phys_page(target);
    *rd = *wr = (decode_side_t){.kind = DECODE_EMPTY};
    if (!e)
        return;
    if (e->dev) { // the device offset at `page` is the one at `target`
        *rd = *wr = (decode_side_t){.kind = DECODE_DEVICE,
                                    .dev = e->dev,
                                    .dev_context = e->dev_context,
                                    .base_addr = e->base_addr - ((target - page) << MEM_PAGE_SHIFT)};
        return;
    }
    if (e->host_rd)
        *rd = (decode_side_t){.kind = DECODE_HOST, .host = e->host_rd};
    if (e->host_wr)
        *wr = (decode_side_t){.kind = DECODE_HOST, .host = e->host_wr};
}

// The CPU's decode: in 24-bit mode the top eight address bits are ignored,
// and the bus-error window becomes the six slot windows (an empty slot times
// out there as its slot space does in 32-bit mode); in 32-bit mode the
// board's.
static void amu_cpu_decode(void *owner, uint32_t *addr_mask, memory_bus_err_window_t *win) {
    glue_amu_t *amu = owner;
    if (!amu->mode24)
        return;
    *addr_mask = 0x00FFFFFFu;
    *win = (memory_bus_err_window_t){.lo = 0x00900000u, .hi = 0x00EFFFFFu};
}

void amu_claim(glue_amu_t *amu, struct nubus_decode *slots, uint32_t ram_top) {
    if (!amu)
        return;
    amu->slots = slots;
    nubus_decode_mode24(slots, ram_top);
    memory_claim(amu->cfg->memory_map, &(decode_claim_t){.owner = amu,
                                                         .base = AMU_WINDOW_BASE,
                                                         .size = AMU_WINDOW_PAGES << MEM_PAGE_SHIFT,
                                                         .level = 2,
                                                         .resolve = amu_resolve,
                                                         .cpu_decode = amu_cpu_decode,
                                                         .name = "AMU"});
}

// Make the installed map the one the line asks for.
static void apply(glue_amu_t *amu) {
    if (!amu->armed || amu->mode24 == !amu->line_high)
        return;
    LOG(2, "AMU: %s mode", amu->line_high ? "32-bit" : "24-bit");
    amu->mode24 = !amu->line_high;
    memory_decode_changed(amu->cfg->memory_map, AMU_WINDOW_BASE, AMU_WINDOW_PAGES << MEM_PAGE_SHIFT);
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
