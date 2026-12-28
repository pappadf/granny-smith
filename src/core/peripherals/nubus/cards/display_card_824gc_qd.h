// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// display_card_824gc_qd.h
// The GC QuickDraw engine's own seams, shared by its three files: the
// interpreter and its rasterizers (display_card_824gc_qd.c), the func-$15
// blit engine (display_card_824gc_blit.c) and the text machinery
// (display_card_824gc_text.c).  The pixel cores every one of them draws
// through are here, inline, once; the card shell sees none of it
// (display_card_824gc_priv.h is its interface to the engine).

#ifndef DISPLAY_CARD_824GC_QD_H
#define DISPLAY_CARD_824GC_QD_H

#include "display_card_824gc_priv.h"

#include "memory.h"

#include <stdbool.h>
#include <stdint.h>

// --- defined in display_card_824gc_qd.c --------------------------------------
void gc_px_arith(display_card_824gc_priv_t *p, uint8_t *b, uint32_t srcpix);
uint32_t gc_resolve_rgb(display_card_824gc_priv_t *p, uint16_t r, uint16_t g, uint16_t b);
void gc_cursor_shield(display_card_824gc_priv_t *p, int t, int l, int b, int r);
void gc_clip_reset(display_card_824gc_priv_t *p);
void gc_mask_and_region(uint8_t *mask, const uint8_t *rgn, uint32_t maxlen, int ox, int oy);
// --- defined in display_card_824gc_blit.c ------------------------------------
uint32_t gc_host_addr(const display_card_824gc_priv_t *p, uint32_t ptr);
uint8_t gc_src_read8(display_card_824gc_priv_t *p, uint32_t base, uint32_t off);
int gc_bmp_pixel(display_card_824gc_priv_t *p, uint32_t base, int y, int x, int rowbytes);
// --- defined in display_card_824gc_text.c ------------------------------------
gc824_cache_ent_t *gc_cache_find(gc824_cache_ent_t *tab, int n, uint32_t key);
void gc_draw_text(display_card_824gc_priv_t *p, uint32_t off);

// === The pixel cores ==========================================================

// The screen pixel at (x, y), raw: its bit at 1 bpp, its index at 8, the
// big-endian word or long at 16 and 32 (the bits outside the colour too).
static inline uint32_t gc_get(const display_card_824gc_priv_t *p, int x, int y) {
    const uint8_t *row = p->display.bits + (size_t)y * p->display.stride;
    switch (p->display.format) {
    case PIXEL_32BPP_XRGB:
        return LOAD_BE32(row + (size_t)x * 4);
    case PIXEL_16BPP_555:
        return LOAD_BE16(row + (size_t)x * 2);
    case PIXEL_8BPP:
        return row[x];
    default:
        return (row[x >> 3] >> (7 - (x & 7))) & 1u;
    }
}
static inline void gc_put(display_card_824gc_priv_t *p, int x, int y, uint32_t v) {
    uint8_t *row = (uint8_t *)p->display.bits + (size_t)y * p->display.stride;
    switch (p->display.format) {
    case PIXEL_32BPP_XRGB:
        STORE_BE32(row + (size_t)x * 4, v);
        return;
    case PIXEL_16BPP_555:
        STORE_BE16(row + (size_t)x * 2, (uint16_t)v);
        return;
    case PIXEL_8BPP:
        row[x] = (uint8_t)v;
        return;
    default:
        if (v & 1u)
            row[x >> 3] |= (uint8_t)(0x80u >> (x & 7));
        else
            row[x >> 3] &= (uint8_t) ~(0x80u >> (x & 7));
        return;
    }
}
// The bits of a screen pixel that carry its colour: the index at 1 and 8 bpp,
// 15 bits at 16, 24 at 32 (the x-bit and the alpha byte excluded).
static inline uint32_t gc_colour_mask(const display_card_824gc_priv_t *p) {
    switch (p->display.format) {
    case PIXEL_32BPP_XRGB:
        return 0x00FFFFFFu;
    case PIXEL_16BPP_555:
        return 0x7FFFu;
    case PIXEL_8BPP:
        return 0xFFu;
    default:
        return 1u;
    }
}
// The byte address of a byte-or-wider screen pixel (the arithmetic and hilite
// modes read and write through it).
static inline uint8_t *gc_pix(display_card_824gc_priv_t *p, int x, int y) {
    unsigned bytes = p->display.format == PIXEL_32BPP_XRGB ? 4u : p->display.format == PIXEL_16BPP_555 ? 2u : 1u;
    return (uint8_t *)p->display.bits + (size_t)y * p->display.stride + (size_t)x * bytes;
}

// The classic boolean transfer modes (mode & 3: Copy, Or, Xor, Bic) on a
// source PIXEL VALUE `v` (a colour pattern; gc_bool_src for a blit source): the
// destination's new raw value, which the caller masks to the colour bits.
static inline uint32_t gc_bool_val(unsigned mode, uint32_t d, uint32_t v) {
    switch (mode & 3u) {
    case 1:
        return d | v; // Or
    case 2:
        return d ^ v; // Xor
    case 3:
        return d & ~v; // Bic
    default:
        return v; // Copy
    }
}
// The same modes on a same-depth blit SOURCE pixel.  A black source pixel draws
// and a white one leaves the destination alone (Inside Macintosh: Imaging With
// QuickDraw, table 4-1).  An index's ink is its bits: black is all ones.  A
// direct pixel's black is zero, so Or, Xor and Bic work on the complements.
static inline uint32_t gc_bool_src(const display_card_824gc_priv_t *p, unsigned mode, uint32_t d, uint32_t v) {
    bool direct = p->display.format == PIXEL_16BPP_555 || p->display.format == PIXEL_32BPP_XRGB;
    if (direct && (mode & 3u) != 0)
        return ~gc_bool_val(mode, ~d, ~v);
    return gc_bool_val(mode, d, v);
}
// The same modes on one source INK bit `s`, colorized (the invert already
// applied): Copy paints fg on ink and bg elsewhere, Or paints fg where the
// source has ink, Bic paints bg there, and Xor flips the colour bits under
// the ink (never colorized: at 8 bpp dst ^= $FF, the B/W-mask expansion).
static inline void gc_bool_ink(display_card_824gc_priv_t *p, int x, int y, unsigned mode, int s, uint32_t fg,
                               uint32_t bg) {
    uint32_t m = gc_colour_mask(p);
    switch (mode & 3u) {
    case 1:
        if (s)
            gc_put(p, x, y, fg & m); // Or: fg where ink
        return;
    case 2:
        if (s)
            gc_put(p, x, y, gc_get(p, x, y) ^ m); // Xor: flip the colour bits where ink
        return;
    case 3:
        if (s)
            gc_put(p, x, y, bg & m); // Bic: bg where ink
        return;
    default:
        gc_put(p, x, y, (s ? fg : bg) & m); // Copy: fg on ink, bg elsewhere
        return;
    }
}

// Apply one source/pattern INK bit `s` (0/1, pre-invert) at (x,y) under the
// current mode + clip, at the screen depth (1, 8, 16 or 32 bpp).  The classic boolean cores, colorized: the invert bit
// (modes 4-7 / 12-15) flips the source first, then Copy paints fg on ink and bg elsewhere, Or paints fg where the
// source has ink, Bic paints bg where the source has ink, and Xor flips the ink pixels' index bits (never colorized —
// at 8 bpp that is dst ^= $FF, the B/W-mask expansion).  fg/bg are the pixel values from opFg/BkColor's pixValue.  The
// arithmetic modes ($20+, hilite included) go through gc_px_arith and the hilite swap below.
static inline void gc_px(display_card_824gc_priv_t *p, int x, int y, int s) {
    // Bounded by the live raster and by the clip mask, which is one bit per
    // pixel of the largest raster the card's monitors have
    // (GC824_CLIP_STRIDE*8 x GC824_CLIP_ROWS).
    if (x < 0 || x >= (int)p->display.width || x >= GC824_CLIP_STRIDE * 8 || y < 0 || y >= (int)p->display.height ||
        y >= GC824_CLIP_ROWS)
        return;
    // Clip to the drawable mask (clipRgn ∩ visRgn ∩ device) — region-accurate,
    // so a fill clipped to the desktop region does not paint over icons/windows.
    if (!(p->qd.clip.mask[y * GC824_CLIP_STRIDE + (x >> 3)] & (0x80u >> (x & 7))))
        return;
    if (p->qd.draw.mode & 0x20) { // arithmetic family (incl. hilite $32/$3A)
        if (p->display.format == PIXEL_1BPP_MSB) {
            // 1-bit dst: arithmetic remaps through arithMode[]; every variant
            // lands on an xor/or/bic/copy of the B/W source — the pre-overhaul
            // desktop was pixel-exact treating them via the low bits, so keep
            // that (hilite $32 -> variant 2 -> srcXor = bit1).
        } else if ((p->qd.draw.mode & 0x17) == 0x12) { // hilite $32/$3A
            // Where the source has ink (pattern pixel ≠ bk): swap bk↔hilite
            // in the destination; every other dst pixel is untouched.
            if (s && p->qd.draw.fg != p->qd.draw.bg) {
                uint32_t m = gc_colour_mask(p);
                uint32_t d = gc_get(p, x, y) & m;
                if (d == (p->qd.draw.bg & m))
                    gc_put(p, x, y, p->qd.draw.hilite & m);
                else if (d == (p->qd.draw.hilite & m))
                    gc_put(p, x, y, p->qd.draw.bg & m);
            }
            return;
        } else { // arithmetic $20-$27 / $28-$2F
            gc_px_arith(p, gc_pix(p, x, y), s ? p->qd.draw.fg : p->qd.draw.bg); // the colorized pattern pixel
            return;
        }
    } else if ((p->qd.draw.mode & 0x04) != 0) {
        s ^= 1; // notSrc/notPat: invert the source before colorizing
    }
    gc_bool_ink(p, x, y, p->qd.draw.mode, s, p->qd.draw.fg, p->qd.draw.bg);
}
// True if clip-mask bits [x0, x1) in one row are all set (the blit region fully
// covers this span, so no per-pixel clip test is needed).
static inline bool gc_clip_row_full(const uint8_t *mrow, int x0, int x1) {
    int x = x0;
    while (x < x1) {
        if ((x & 7) == 0 && x + 8 <= x1) {
            if (mrow[x >> 3] != 0xFF)
                return false;
            x += 8;
        } else {
            if (!(mrow[x >> 3] & (0x80u >> (x & 7))))
                return false;
            x++;
        }
    }
    return true;
}

#endif // DISPLAY_CARD_824GC_QD_H
