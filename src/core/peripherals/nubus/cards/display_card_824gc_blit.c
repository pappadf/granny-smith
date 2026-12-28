// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// display_card_824gc_blit.c
// The 8•24 GC engine's func $15 blit (StretchBits): a source PixMap or BitMap,
// from host RAM or the card's own memory, through the region clip and the
// transfer mode onto the screen.  Its pixel cores are display_card_824gc_qd.h's.

#include "display_card_824gc_qd.h"

#include "log.h"
#include "memory.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_SHARED(mdc);

// A pointer a request carries, as the address to read it at: a pointer into
// this card's super slot ($s0000000, whichever slot the card is in) is a
// full 32-bit address; anything else is a host master pointer whose top byte
// carries Memory Manager flags, so only its low 24 bits address host RAM.
uint32_t gc_host_addr(const display_card_824gc_priv_t *p, uint32_t ptr) {
    return ((ptr ^ p->super_base) & 0xF0000000u) == 0 ? ptr : (ptr & 0x00FFFFFFu);
}

// Read one byte of blit source at `base + off`.  `base` is a QuickDraw
// baseAddr: a super-slot CARD address (the screen FB or card DRAM — read the
// card's own memory directly: a memory_debug_read of $9xxxxxxx resolves
// through the guest's CURRENT addressing mode, and at RPC time that is
// usually 24-bit, where it would silently read host RAM at addr&0xFFFFFF —
// noise; this is exactly what screen→screen ScrollRect copies hit) or a host
// master pointer whose top byte carries HandleMgr lock/purge flags (strip to
// the low 24 bits, then read host RAM).
uint8_t gc_src_read8(display_card_824gc_priv_t *p, uint32_t base, uint32_t off) {
    uint32_t cl = base - p->super_base;
    if (cl < 0x10000000u) { // card-local: serve from the card's memory
        cl = (cl - GC824_DRAM_OFFSET) + off;
        return (cl < GC824_DRAM_SIZE) ? p->dram[cl] : 0xFF;
    }
    return memory_debug_read_uint8((base & 0x00FFFFFFu) + off);
}

// Read one 1-bpp pixel (MSB-first) at (x,y) from a guest bitmap.
int gc_bmp_pixel(display_card_824gc_priv_t *p, uint32_t base, int y, int x, int rowbytes) {
    uint8_t b = gc_src_read8(p, base, (uint32_t)y * (uint32_t)rowbytes + (uint32_t)(x >> 3));
    return (b >> (7 - (x & 7))) & 1;
}

// Fetch a guest QuickDraw region (deref'd handle in host RAM) into `buf`.
// Returns the byte count, or 0 on a reject (implausible size).
static uint32_t gc_fetch_guest_rgn(uint32_t addr, uint16_t size, uint8_t *buf) {
    addr &= 0x00FFFFFFu; // strip master-pointer flag bits (24-bit mode)
    if (!addr || size < 10 || size > GC824_RGN_MAX)
        return 0;
    memory_debug_read_block(addr, buf, size);
    return size;
}

// func $15 StretchBits (CopyBits) — the blit.  Accept envelope (v1 + 1-bit
// masks): the classic boolean modes 0-7 (colorized at 1 bpp from the request's
// fg/bk indices; the classic boolean cores), no stretch, 1-bpp, destination =
// the screen framebuffer; everything else declines to the ROM path (result 0).
// Request block at CB+$58; the blit is clipped to rgnA ∩ rgnB ∩ rgnC — the
// request block's own deref'd region pointers (mask/clip/vis, +0xC0/C4/C8,
// sizes +0x104/6/8), which is what the card's blit lane (text_28c14) consumes —
// NOT the queue-port clip mask.  Returns 1 if drawn, 0 to decline.
// Resolve a request PixMap's pixel-image base through its pmVersion tag
// (+$E in the copied record at `pm`).  Returns 0 to decline.
static uint32_t gc_offscreen_base(display_card_824gc_priv_t *p, uint32_t pm, uint32_t base) {
    if (!(dram_be16(p, pm + 4) & 0x8000))
        return base; // plain BitMap — baseAddr is a pointer
    uint16_t pmver = dram_be16(p, pm + 0xE);
    switch (pmver) {
    case 0:
    case 1: // screen / locked offscreen: baseAddr is a real pointer
        return base;
    case 2: { // unlocked offscreen: baseAddr is the pixel-image HANDLE
        uint32_t h = gc_host_addr(p, base);
        uint32_t master = memory_debug_read_uint32(h);
        return master ? master : 0; // purged/empty handle → decline
    }
    default: // 4 = transient $4842 swizzle (or unknown) → ROM path
        LOG_OBJ(p->card->object, 3, "8*24 GC QD: blit: pmVersion %u source declined", pmver);
        return 0;
    }
}

// An 8→8 blit is accelerated as a RAW INDEX COPY, which is only valid when
// the ROM path would skip colour translation: CopyBits compares the source
// and destination ColorTables' ctSeed and, on mismatch, remaps every pixel
// through the destination's inverse table (the card firmware did the same
// with its CTab/ITable caches — funcs $1A/$1B).  Accept the raw copy iff the
// tables are the same handle, share a ctSeed, or carry identical RGB entries
// (identity remap); anything else declines to ROM QuickDraw.
// ColorTable: ctSeed.l, ctFlags.w, ctSize.w, then {value,r,g,b}.w entries.
// The value fields are not compared: pixel-image tables are positional
// (value == index) and device CLUT value words may carry flags.
static bool gc_ctab_match(uint32_t src_h, uint32_t dst_h) {
    if (src_h == dst_h)
        return true; // same table (covers screen->screen scrolls)
    if (!src_h || !dst_h)
        return false;
    uint32_t s = memory_debug_read_uint32(src_h & 0x00FFFFFFu) & 0x00FFFFFFu;
    uint32_t d = memory_debug_read_uint32(dst_h & 0x00FFFFFFu) & 0x00FFFFFFu;
    if (!s || !d)
        return false; // purged/empty handle -> ROM path decides
    if (memory_debug_read_uint32(s) == memory_debug_read_uint32(d))
        return true; // ctSeed match — the ROM path would not translate
    uint16_t ssz = memory_debug_read_uint16(s + 6);
    if (ssz != memory_debug_read_uint16(d + 6) || ssz > 255)
        return false;
    for (uint32_t i = 0; i <= ssz; i++) {
        for (uint32_t k = 2; k < 8; k += 2)
            if (memory_debug_read_uint16(s + 8 + 8 * i + k) != memory_debug_read_uint16(d + 8 + 8 * i + k))
                return false;
    }
    return true; // different seeds, identical entries — remap is the identity
}

int gc824_stretchbits(display_card_824gc_priv_t *p) {
    uint32_t rb = GC824_DRAM_CB + 0x58;
    uint16_t mode = dram_be16(p, rb + 0x00);
    uint32_t dstBase = dram_be32(p, rb + 0x02);
    int dstBnT = (int16_t)dram_be16(p, rb + 0x08), dstBnL = (int16_t)dram_be16(p, rb + 0x0A);
    uint32_t srcBase = dram_be32(p, rb + 0x36);
    int srcRB = dram_be16(p, rb + 0x3A) & 0x3FFF;
    int srcBnT = (int16_t)dram_be16(p, rb + 0x3C), srcBnL = (int16_t)dram_be16(p, rb + 0x3E);
    uint32_t maskBase = dram_be32(p, rb + 0x6A);
    int maskRB = dram_be16(p, rb + 0x6E) & 0x3FFF;
    int maskBnT = (int16_t)dram_be16(p, rb + 0x70), maskBnL = (int16_t)dram_be16(p, rb + 0x72);
    int dRt = (int16_t)dram_be16(p, rb + 0xA8), dRl = (int16_t)dram_be16(p, rb + 0xAA);
    int dRb = (int16_t)dram_be16(p, rb + 0xAC), dRr = (int16_t)dram_be16(p, rb + 0xAE);
    int sRt = (int16_t)dram_be16(p, rb + 0xB0), sRl = (int16_t)dram_be16(p, rb + 0xB2);
    int mRt = (int16_t)dram_be16(p, rb + 0xB8), mRl = (int16_t)dram_be16(p, rb + 0xBA);

    // Accept only: boolean modes, destination is the screen FB, 1:1 (no stretch).
    uint32_t screen = p->super_base | (GC824_DRAM_OFFSET + p->fb_offset);
    if (mode > 7 || dstBase != screen) {
        LOG_OBJ(p->card->object, 3, "8*24 GC QD: blit declined: mode $%x dst $%08x (screen $%08x)", mode, dstBase,
                screen);
        return 0; // arithmetic/hilite (incl. pending-hilite 50) → ROM
    }
    // ...and only a raster the clip mask covers (the mask is sized for the
    // card's largest monitor, so this declines only a VidComm geometry no
    // monitor has).  Declining rather than clamping: 0 means "I did not draw
    // it", and the caller then runs QuickDraw's own ROM blit.
    if (p->display.height > GC824_CLIP_ROWS || p->display.width > GC824_CLIP_STRIDE * 8u) {
        LOG_OBJ(p->card->object, 3, "8*24 GC QD: blit declined: %ux%u exceeds the %ux%u clip mask", p->display.width,
                p->display.height, GC824_CLIP_STRIDE * 8u, GC824_CLIP_ROWS);
        return 0;
    }
    if ((dRb - dRt) != (int16_t)dram_be16(p, rb + 0xB4) - sRt ||
        (dRr - dRl) != (int16_t)dram_be16(p, rb + 0xB6) - sRl) {
        LOG_OBJ(p->card->object, 3, "8*24 GC QD: blit declined: stretched %dx%d -> %dx%d",
                (int16_t)dram_be16(p, rb + 0xB4) - sRt, (int16_t)dram_be16(p, rb + 0xB6) - sRl, dRb - dRt, dRr - dRl);
        return 0; // stretched → decline
    }
    // Depths: the raw rowBytes word's bit 15 marks a PixMap (pixelSize at
    // +0x20 in the copied map) vs a plain BitMap (1 bpp).
    int depth = (p->display.format == PIXEL_8BPP)         ? 8
                : (p->display.format == PIXEL_16BPP_555)  ? 16
                : (p->display.format == PIXEL_32BPP_XRGB) ? 32
                                                          : 1;
    int dstPS = (dram_be16(p, rb + 0x06) & 0x8000) ? dram_be16(p, rb + 0x02 + 0x20) : 1;
    int srcPS = (dram_be16(p, rb + 0x3A) & 0x8000) ? dram_be16(p, rb + 0x36 + 0x20) : 1;
    if (dstPS != depth || (depth == 1 && srcPS != 1) || (depth == 8 && srcPS != 8 && srcPS != 1) ||
        (depth == 16 && srcPS != 16 && srcPS != 1) || (depth == 32 && srcPS != 32 && srcPS != 1)) {
        // dst must match the screen depth; sources may be same-depth or
        // 1-bit-expanded — cross-depth blits route to the ROM path.
        LOG_OBJ(p->card->object, 3, "8*24 GC QD: blit declined: depth %d dstPS %d srcPS %d", depth, dstPS, srcPS);
        return 0;
    }
    // Offscreen (GWorld) sources: pmVersion tags the baseAddr form the GCQD
    // marshaller shipped — 1 = locked (baseAddr is a real pointer), 2 =
    // unlocked (baseAddr IS the pixel-image Handle: dereference the master
    // pointer), 4 = the transient $4842-swizzle state (mid-ROM-fallback; never
    // in a live request — decline).  The real card copies the image into its
    // type-6 cache and blits from the copy; the HLE reads the live host pixels
    // instead — coherent by construction, because queued draws only ever target
    // the SCREEN here, so the host copy is always the authority (which is also
    // why func $0D correctly returns 0 and $19/$33 stay no-ops).
    srcBase = gc_offscreen_base(p, rb + 0x36, srcBase);
    if (!srcBase)
        return 0;
    if (maskBase) {
        maskBase = gc_offscreen_base(p, rb + 0x6A, maskBase);
        if (!maskBase)
            return 0;
    }
    if (maskBase && (dram_be16(p, rb + 0x6E) & 0x8000) && dram_be16(p, rb + 0x6A + 0x20) != 1) {
        LOG_OBJ(p->card->object, 3, "8*24 GC QD: blit declined: deep mask (%u bpp)", dram_be16(p, rb + 0x6A + 0x20));
        return 0; // only 1-bit masks (deep CopyDeepMask blends -> ROM)
    }
    if (depth == 8 && srcPS == 8 && !gc_ctab_match(dram_be32(p, rb + 0x60), dram_be32(p, rb + 0x2C))) {
        // Indexed same-depth source with a DIFFERENT colour table: the ROM
        // path remaps every pixel through the inverse table, so the raw index
        // copy is wrong (e.g. Marathon's HUD, blitted from a GWorld carrying
        // the picture's own palette).
        LOG_OBJ(p->card->object, 3, "8*24 GC QD: blit declined: src ctab $%08x != dst ctab $%08x (needs ITab remap)",
                dram_be32(p, rb + 0x60), dram_be32(p, rb + 0x2C));
        return 0;
    }
    if (depth == 8 || depth == 16 || depth == 32) {
        // v1 colorize envelope at 8 bpp: only the B/W port (fg black, bk white
        // — the colorize-NOP case).  Anything colorized routes through
        // MakeScaleTbl in RGB space on the ROM path.
        if (dram_be16(p, rb + 0xE8) != 0 || dram_be16(p, rb + 0xEA) != 0 || dram_be16(p, rb + 0xEC) != 0 ||
            dram_be16(p, rb + 0xEE) != 0xFFFF || dram_be16(p, rb + 0xF0) != 0xFFFF ||
            dram_be16(p, rb + 0xF2) != 0xFFFF) {
            LOG_OBJ(p->card->object, 3, "8*24 GC QD: blit declined: colorized fg %04x/%04x/%04x bk %04x/%04x/%04x",
                    dram_be16(p, rb + 0xE8), dram_be16(p, rb + 0xEA), dram_be16(p, rb + 0xEC), dram_be16(p, rb + 0xEE),
                    dram_be16(p, rb + 0xF0), dram_be16(p, rb + 0xF2));
            return 0;
        }
    }

    // Blit clip = ∩ of the request's regions (0 = absent).  A region we can't
    // fetch faithfully declines the whole blit — the ROM path is the safety net.
    memset(p->qd.blitmask, 0xFF, (size_t)GC824_CLIP_STRIDE * GC824_CLIP_ROWS);
    for (int i = 0; i < 3; i++) {
        uint32_t rgn = dram_be32(p, rb + 0xC0 + 4u * (uint32_t)i);
        uint16_t rsz = dram_be16(p, rb + 0x104 + 2u * (uint32_t)i);
        if (!rgn)
            continue;
        uint8_t buf[GC824_RGN_MAX];
        if (!gc_fetch_guest_rgn(rgn, rsz, buf)) {
            LOG_OBJ(p->card->object, 3, "8*24 GC QD: blit declined: region %d @$%08x size %u unfetchable", i, rgn, rsz);
            return 0;
        }
        // The regions are PORT-LOCAL like every other coordinate in the
        // request; the dst PixMap bounds give the local->global shift.
        gc_mask_and_region(p->qd.blitmask, buf, rsz, -dstBnL, -dstBnT);
    }

    // fg/bk PIXEL values resolved from the request's RGBs (+0xE8/+0xEE) — the
    // index fields (+0xE0/+0xE4) hold classic colour CONSTANTS for old-style
    // ports (33 = blackColor…), so the RGB is the only reliable source.
    int fg = (int)gc_resolve_rgb(p, dram_be16(p, rb + 0xE8), dram_be16(p, rb + 0xEA), dram_be16(p, rb + 0xEC));
    int bk = (int)gc_resolve_rgb(p, dram_be16(p, rb + 0xEE), dram_be16(p, rb + 0xF0), dram_be16(p, rb + 0xF2));
    int inv = (mode >> 2) & 1; // notSrc*: invert the source before colorizing
    gc_cursor_shield(p, dRt - dstBnT, dRl - dstBnL, dRb - dstBnT, dRr - dstBnL);
    // Overlapping screen->screen copies (ScrollRect) must run away from the
    // overlap: copy bottom-up when moving content down, right-to-left when
    // moving it right — otherwise source rows are clobbered before they are
    // read.
    bool down = srcBase == dstBase && dRt > sRt + (dstBnT - srcBnT);
    bool right = srcBase == dstBase && dRl > sRl + (dstBnL - srcBnL);

    // Fast path: a plain same-depth 8-bpp copy (srcCopy, no mask) — the common
    // CopyBits shape — moves whole rows with a bulk copy instead of the
    // per-pixel core below.  Only taken when every covered row lies fully inside
    // the clip region (so no per-pixel clip test is needed) and the source span
    // is resolvable; anything else falls through to the general path.
    if (mode == 0 && depth == 8 && srcPS == 8 && !maskBase) {
        int W = (int)p->display.width, H = (int)p->display.height;
        int dxs = dRl > dstBnL ? dRl : dstBnL; // clamp dst span to the framebuffer
        int dxe = dRr < dstBnL + W ? dRr : dstBnL + W;
        int x0 = dxs - dstBnL, ncols = dxe - dxs;
        uint32_t scl = srcBase - p->super_base; // card-local source? (see gc_src_read8)
        bool card_src = scl < 0x10000000u;
        uint32_t card_off = card_src ? scl - GC824_DRAM_OFFSET : 0;
        uint32_t host_base = card_src ? 0 : (srcBase & 0x00FFFFFFu);
        if (ncols > 0) {
            bool eligible = true;
            for (int i = 0; i < dRb - dRt && eligible; i++) {
                int dy = dRt + i, y = dy - dstBnT;
                if (y < 0 || y >= H)
                    continue;
                if (!gc_clip_row_full(&p->qd.blitmask[y * GC824_CLIP_STRIDE], x0, x0 + ncols))
                    eligible = false;
                else if (card_src) {
                    int sy = sRt + (dy - dRt) - srcBnT;
                    long base = (long)card_off + (long)sy * srcRB + (sRl + (dxs - dRl) - srcBnL);
                    if (sy < 0 || base < 0 || base + ncols > (long)GC824_DRAM_SIZE)
                        eligible = false; // out-of-DRAM span → let the general path clamp per pixel
                }
            }
            if (eligible) {
                for (int i = 0; i < dRb - dRt; i++) {
                    int dy = down ? dRb - 1 - i : dRt + i, y = dy - dstBnT;
                    if (y < 0 || y >= H)
                        continue;
                    uint8_t *drow = (uint8_t *)p->display.bits + (size_t)y * p->display.stride + x0;
                    int sy = sRt + (dy - dRt) - srcBnT, sx0 = sRl + (dxs - dRl) - srcBnL;
                    if (card_src)
                        memmove(drow, p->dram + card_off + (size_t)sy * srcRB + sx0, (size_t)ncols);
                    else
                        memory_debug_read_block(host_base + (uint32_t)sy * (uint32_t)srcRB + (uint32_t)sx0, drow,
                                                (uint32_t)ncols);
                }
                p->qd.draw_count++;
                display_mark_dirty(&p->display);
                return 1;
            }
        }
    }

    for (int i = 0; i < dRb - dRt; i++) {
        int dy = down ? dRb - 1 - i : dRt + i;
        int y = dy - dstBnT;
        if (y < 0 || y >= (int)p->display.height)
            continue;
        int sy = sRt + (dy - dRt) - srcBnT;
        int my = mRt + (dy - dRt) - maskBnT;
        for (int j = 0; j < dRr - dRl; j++) {
            int dx = right ? dRr - 1 - j : dRl + j;
            int x = dx - dstBnL;
            if (x < 0 || x >= (int)p->display.width)
                continue;
            if (!(p->qd.blitmask[y * GC824_CLIP_STRIDE + (x >> 3)] & (0x80u >> (x & 7))))
                continue; // outside rgnA∩rgnB∩rgnC
            int sx = sRl + (dx - dRl) - srcBnL;
            if (maskBase && !gc_bmp_pixel(p, maskBase, my, mRl + (dx - dRl) - maskBnL, maskRB))
                continue; // outside the CopyMask 1-bit mask → leave the dst
            if (depth == 1) {
                // 1-bit dst: the source's ink bit, colorized fg/bk.
                gc_bool_ink(p, x, y, mode, gc_bmp_pixel(p, srcBase, sy, sx, srcRB) ^ inv, fg != 0, bk != 0);
                continue;
            }
            // 8/16/32-bpp dst: a same-depth source is index or colour math on
            // the pixel values (classic boolean cores, colorize-NOP
            // guaranteed by the envelope); a 1-bit source expands 1 → fg
            // pixel, 0 → bk pixel first.
            uint32_t sv;
            if (srcPS == depth) {
                unsigned bytes = (unsigned)depth / 8u;
                uint32_t off = (uint32_t)sy * (uint32_t)srcRB + (uint32_t)sx * bytes;
                sv = 0;
                for (unsigned k = 0; k < bytes; k++)
                    sv = (sv << 8) | gc_src_read8(p, srcBase, off + k);
                if (inv)
                    sv = ~sv;
            } else {
                int b1 = gc_bmp_pixel(p, srcBase, sy, sx, srcRB) ^ inv;
                sv = (uint32_t)(b1 ? fg : bk);
            }
            gc_put(p, x, y, gc_bool_val(mode, gc_get(p, x, y), sv) & gc_colour_mask(p));
        }
    }
    p->qd.draw_count++;
    display_mark_dirty(&p->display);
    return 1;
}
