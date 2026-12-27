// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// display.c
// The checkpoint block of a display descriptor's head (display.h), shared by
// every producer that saves one, so the fixed-width form is written once.

#include "display.h"

#include "checkpoint.h"
#include "memory.h"

void display_head_save(checkpoint_t *cp, const display_t *d) {
    // Fixed widths, not a raw struct prefix: the prefix carried a bare
    // pixel_format_t, whose size is implementation-defined (see display.h).
    display_head_t head = display_head_of(d);
    system_write_checkpoint_data(cp, &head, sizeof head, "display.head");
}

void display_head_restore(checkpoint_t *cp, display_t *d) {
    display_head_t head;
    system_read_checkpoint_data(cp, &head, sizeof head, "display.head");
    display_head_apply(d, &head);
}

void display_cursor_overlay(uint8_t *dst, uint32_t stride, uint32_t width, uint32_t height, uint32_t bpp, uint32_t px,
                            uint32_t py, uint32_t ox, uint32_t oy, uint32_t size, display_cursor_row_fn decode,
                            const void *ctx, const uint32_t clr[2]) {
    uint8_t codes[64];
    if (size > 64)
        size = 64;
    for (uint32_t row = oy; row < size; row++) {
        uint32_t y = py + (row - oy);
        if (y >= height)
            break;
        decode(ctx, row, codes); // the chip's encoding, one row at a time
        for (uint32_t col = ox; col < size; col++) {
            uint32_t x = px + (col - ox);
            if (x >= width)
                break;
            uint8_t v = codes[col];
            if (v == DISPLAY_CURSOR_TRANSPARENT)
                continue;
            uint8_t *at = dst + (size_t)y * stride + (size_t)x * bpp;
            for (uint32_t i = 0; i < bpp; i++) {
                uint32_t shift = 8u * (bpp - 1u - i); // big-endian pixel bytes
                at[i] = (v == DISPLAY_CURSOR_INVERT) ? (uint8_t)~at[i] : (uint8_t)(clr[v] >> shift);
            }
        }
    }
}

bool display_beam(uint64_t elapsed, uint64_t period, uint32_t vactive, uint32_t vtotal, uint32_t *line) {
    if (!vactive)
        vactive = 1;
    if (vtotal <= vactive)
        vtotal = vactive + (vactive + 15u) / 16u;
    if (!period)
        period = 1;
    // The frame starts with the blank: lines vactive..vtotal-1, then 0..
    uint32_t blank = vtotal - vactive;
    uint64_t at = (elapsed % period) * vtotal / period; // lines since the blank began
    uint32_t l = at < blank ? vactive + (uint32_t)at : (uint32_t)(at - blank);
    if (line)
        *line = l;
    return at < blank;
}

// ============================================================================
// Frame tracking: guest stores into a shown frame (display.h, dirty flags)
// ============================================================================
// display_frame_shown write-watches every host page of the frame it just
// took (memory.h: the code-page marks, held by MEM_CODE_FB).  The first
// guest store into a watched page reaches fb_page_written, which marks the
// page's rows dirty on every display showing it and drops the watch: the
// page's later stores in the frame run on the fast path.  A display is
// remembered with the memory map's generation it was armed in, so a
// display of a machine that is gone (a new map) is never touched.

#define TRACKED_MAX 8
static struct {
    display_t *d;
    uint32_t gen;
} s_tracked[TRACKED_MAX];

static void fb_page_written(const uint8_t *host, uint32_t len) {
    (void)len;
    uint32_t page;
    int r = memory_code_region_of(host, &page);
    if (r < 0)
        return;
    const uint8_t *pg = g_mem_code_regions[r].base + ((uintptr_t)page << MEM_PAGE_SHIFT);
    memory_code_page_unmark_owner(pg, MEM_CODE_FB);
    for (int i = 0; i < TRACKED_MAX; i++) {
        display_t *d = s_tracked[i].d;
        if (!d || s_tracked[i].gen != g_mem_map_generation || !d->bits || !d->stride)
            continue;
        const uint8_t *lo = d->bits, *hi = d->bits + (size_t)d->stride * d->height;
        if (pg >= hi || pg + MEM_PAGE_SIZE <= lo)
            continue;
        uint32_t y0 = pg <= lo ? 0 : (uint32_t)((size_t)(pg - lo) / d->stride);
        uint32_t y1 = (uint32_t)(((size_t)(pg + MEM_PAGE_SIZE - lo) + d->stride - 1) / d->stride);
        display_mark_rows(d, y0, y1 < d->height ? y1 : d->height);
    }
}

// Remember `d` for fb_page_written; false when the table is full.
static bool track_note(display_t *d) {
    int free_slot = -1;
    for (int i = 0; i < TRACKED_MAX; i++) {
        if (s_tracked[i].gen != g_mem_map_generation)
            s_tracked[i].d = NULL; // a display of an earlier map
        if (s_tracked[i].d == d)
            return true;
        if (!s_tracked[i].d && free_slot < 0)
            free_slot = i;
    }
    if (free_slot < 0)
        return false;
    s_tracked[free_slot].d = d;
    s_tracked[free_slot].gen = g_mem_map_generation;
    return true;
}

// Watch the frame's host pages.  False when the frame is CPU-mapped but
// cannot be watched (then the frame counts as changed every time).
static bool track_arm(display_t *d) {
    if (!d->bits || !d->stride || !d->height)
        return true;
    uint32_t page;
    if (d->cpu_mem && memory_code_region_of(d->cpu_mem, &page) < 0 &&
        memory_code_region_register(d->cpu_mem, d->cpu_mem_size) < 0)
        return false;
    int r = memory_code_region_of(d->bits, &page);
    if (r < 0)
        return true; // a buffer of the producer's own: it reports every change
    if (!track_note(d))
        return false;
    g_mem_fb_written_hook = fb_page_written;
    const mem_code_region_t *g = &g_mem_code_regions[r];
    uintptr_t end = (uintptr_t)(d->bits - g->base) + (size_t)d->stride * d->height;
    if (end > g->size)
        end = g->size;
    uint32_t last = (uint32_t)((end - 1) >> MEM_PAGE_SHIFT);
    for (uint32_t p = page; p <= last; p++)
        if (!(g->marks[p] & MEM_CODE_FB))
            memory_code_page_mark_owner(g->base + ((uintptr_t)p << MEM_PAGE_SHIFT), MEM_CODE_FB);
    return true;
}

void display_frame_shown(display_t *d) {
    d->fb_dirty = false;
    d->dirty_y0 = d->dirty_y1 = 0;
    d->shape_dirty = false;
    d->clut_dirty = false;
    d->response_dirty = false;
    if (!track_arm(d))
        display_mark_dirty(d);
}
