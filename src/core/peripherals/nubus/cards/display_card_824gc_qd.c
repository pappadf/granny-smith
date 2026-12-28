// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// display_card_824gc_qd.c
// "GC QuickDraw" — the 8•24 GC's drawing engine, reimplemented in C (HLE).
// This is the half of the card model that ran ON the Am29000 on real
// hardware: the DrawMultiObject opcode interpreter, the pixel cores (boolean
// / arithmetic / hilite transfer modes at 1/8/16/32 bpp), patterns and the
// type-5 PixPat cache, the ROM-exact conic (ovals/arcs/round-rects) and
// polygon rasterizers, region clip masks, the func-$15 blit engine, and the
// font/text machinery (func $30 + ops $67/$06).  The blit engine and the
// text machinery are display_card_824gc_blit.c and _text.c; the pixel cores
// the three files share are display_card_824gc_qd.h.  The card shell
// (display_card_824gc.c) services the NuBus/CB transport and calls in via
// the gc824_* entry points in display_card_824gc_priv.h.
//
// Coordinate/state conventions, the accept envelopes, and the per-primitive
// algorithm provenance (which ROM QuickDraw sources each rasterizer is a
// port of) are documented inline.

#include "display_card_824gc_qd.h"

#include "checkpoint.h"
#include "log.h"
#include "memory.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_SHARED(mdc);

// === DrawMultiObject interpreter + rasterizers ==============================
// The GCQD marshaller stages drawing as a queue of opcode records and submits
// it via func $26/$38.  When func $2D (SetPort) is accepted the card
// interprets the stream over the port's device; primitives rasterize into the
// framebuffer the display surfaces, at every depth func $2D accepts (1, 8, 16
// and 32 bpp).  The per-primitive algorithms (line, rect, rrect, region)
// follow ROM QuickDraw's.

// Arithmetic transfer modes $20-$27 (and their pattern twins $28-$2F) at the
// indexed and direct depths.  The source pixel is the colorized pattern pixel
// (8×8 patterns DO take fg/bk under arithmetic modes); component math runs on
// 16-bit components (8 bpp: CLUT entries replicated 8→16; 32 bpp: native bytes
// replicated); the result lands via the card-side Color2Index (8 bpp) or packs
// directly (32 bpp).  pin EQU weight: one opColor RGB serves blend weight and
// add/sub pin.
static inline uint16_t gc_c5to16(uint32_t v5) { // replicate 5 bits to 16
    v5 &= 0x1F;
    return (uint16_t)((v5 << 11) | (v5 << 6) | (v5 << 1) | (v5 >> 4));
}
void gc_px_arith(display_card_824gc_priv_t *p, uint8_t *b, uint32_t srcpix) {
    int is32 = p->display.format == PIXEL_32BPP_XRGB;
    int is16 = p->display.format == PIXEL_16BPP_555;
    uint32_t dstpix = is32 ? LOAD_BE32(b) & 0x00FFFFFFu : is16 ? (LOAD_BE16(b) & 0x7FFFu) : *b;
    int variant = p->qd.draw.mode & 7;
    if (variant == 4) { // transparent: full-pixel compare against transColor
        // (= the port background pixel), skip or plain copy — no math.
        if (srcpix == p->qd.draw.bg)
            return;
        if (is32)
            STORE_BE32(b, srcpix & 0x00FFFFFFu);
        else if (is16)
            STORE_BE16(b, (uint16_t)(srcpix & 0x7FFFu));
        else
            *b = (uint8_t)srcpix;
        return;
    }
    uint16_t cs[3], cd[3], cr[3];
    if (is32) {
        for (int c = 0; c < 3; c++) {
            uint32_t sh = 16 - 8 * c;
            cs[c] = (uint16_t)(((srcpix >> sh) & 0xFF) * 0x101u);
            cd[c] = (uint16_t)(((dstpix >> sh) & 0xFF) * 0x101u);
        }
    } else if (is16) {
        for (int c = 0; c < 3; c++) {
            uint32_t sh = 10 - 5 * c;
            cs[c] = gc_c5to16(srcpix >> sh);
            cd[c] = gc_c5to16(dstpix >> sh);
        }
    } else {
        const rgba8_t *sc = &p->clut[srcpix & 0xFF], *dc = &p->clut[dstpix & 0xFF];
        cs[0] = (uint16_t)(sc->r * 0x101u);
        cs[1] = (uint16_t)(sc->g * 0x101u);
        cs[2] = (uint16_t)(sc->b * 0x101u);
        cd[0] = (uint16_t)(dc->r * 0x101u);
        cd[1] = (uint16_t)(dc->g * 0x101u);
        cd[2] = (uint16_t)(dc->b * 0x101u);
    }
    for (int c = 0; c < 3; c++) {
        uint32_t pin = p->qd.draw.op_rgb[c];
        uint32_t v;
        switch (variant) {
        case 0: { // blend: C' = (Cs·w + Cd·(65536−w)) >> 16, w=0 → 1
            uint32_t w = pin ? pin : 1;
            v = ((uint32_t)cs[c] * w + (uint32_t)cd[c] * (65536u - w)) >> 16;
            break;
        }
        case 1: // addPin: carry or > pin ⇒ pin
            v = (uint32_t)cs[c] + cd[c];
            if (v > 0xFFFFu || v > pin)
                v = pin;
            break;
        case 2: // addOver: wraps
            v = ((uint32_t)cs[c] + cd[c]) & 0xFFFFu;
            break;
        case 3: // subPin: borrow or < pin ⇒ pin
            v = (cd[c] >= cs[c]) ? (uint32_t)cd[c] - cs[c] : pin;
            if (v < pin)
                v = pin;
            break;
        case 5: // adMax
            v = cs[c] > cd[c] ? cs[c] : cd[c];
            break;
        case 6: // subOver: wraps
            v = ((uint32_t)cd[c] - cs[c]) & 0xFFFFu;
            break;
        default: // 7 adMin
            v = cs[c] < cd[c] ? cs[c] : cd[c];
            break;
        }
        cr[c] = (uint16_t)v;
    }
    if (is32) // alpha byte: add/sub/blend write 0; max/min keep dst (ours is 0)
        STORE_BE32(b, ((uint32_t)(cr[0] >> 8) << 16) | ((uint32_t)(cr[1] >> 8) << 8) | (cr[2] >> 8));
    else if (is16)
        STORE_BE16(b, (uint16_t)(((uint32_t)(cr[0] >> 11) << 10) | ((uint32_t)(cr[1] >> 11) << 5) | (cr[2] >> 11)));
    else
        *b = (uint8_t)gc_resolve_rgb(p, cr[0], cr[1], cr[2]);
}

// === The pixel cores ===========================================================
//
// One accessor pair and one set of boolean transfer cores, shared by the
// rasterizers (gc_px, gc_px_val) and the blitter (gc824_stretchbits): each
// differs only in how it obtains its source.

// The source INK bit at (x,y): the active pattern slot's bit.  (op $73 selects
// the slot; op $71 sets a slot's bytes; gc_px colorizes with fg/bg.)  The
// pattern grid is anchored to the PORT's coordinate space (dstPix.bounds origin
// + patAlign) — patterns scroll with SetOrigin'd content (the Control Panel's
// cdev list flips the ltGray phase without this).
static inline int gc_src(display_card_824gc_priv_t *p, int x, int y) {
    const uint8_t *pat = p->qd.draw.pat[p->qd.draw.pat_slot & 3];
    unsigned lx = (unsigned)(x - p->qd.port.org_x - p->qd.draw.align_x),
             ly = (unsigned)(y - p->qd.port.org_y - p->qd.draw.align_y);
    return (pat[ly & 7] >> (7 - (lx & 7))) & 1;
}
// Write a full PIXEL VALUE `v` at (x,y) under the current mode + clip — the
// RGBPat/PixPat path: patType != 0 patterns are never colorized, so the classic
// boolean cores run non-colorized with the pattern pixel as S.
static void gc_px_val(display_card_824gc_priv_t *p, int x, int y, uint32_t v) {
    // Bounded by the live raster and by the clip mask, which is one bit per
    // pixel of the largest raster the card's monitors have
    // (GC824_CLIP_STRIDE*8 x GC824_CLIP_ROWS).
    if (x < 0 || x >= (int)p->display.width || x >= GC824_CLIP_STRIDE * 8 || y < 0 || y >= (int)p->display.height ||
        y >= GC824_CLIP_ROWS)
        return;
    if (!(p->qd.clip.mask[y * GC824_CLIP_STRIDE + (x >> 3)] & (0x80u >> (x & 7))))
        return;
    if (p->qd.draw.mode & 0x20) {
        LOG_OBJ(p->card->object, 1,
                "8*24 GC QD: arithmetic/hilite mode $%02x with a colour pattern not modelled — pixel skipped",
                p->qd.draw.mode);
        return;
    }
    gc_put(p, x, y, gc_bool_val(p->qd.draw.mode, gc_get(p, x, y), v) & gc_colour_mask(p));
}
// The span fast path: a copy-mode classic pattern (srcCopy/patCopy and their
// not- forms) over a run the clip mask fully covers, at a byte-or-wider
// depth -- the rectangle and pattern fills that dominate the opcode stream.
// Every pixel is fg where the pattern row has ink and bg elsewhere, so the
// row is eight pixel values repeated: the same bytes gc_px writes one pixel
// at a time, decided once per span.  Returns false when the span does not
// qualify (gc_span then takes the general path).
static bool gc_span_fast(display_card_824gc_priv_t *p, int y, int l, int r) {
    pixel_format_t fmt = p->display.format;
    if ((p->qd.draw.mode & 0x23) != 0 || !p->display.bits || y >= (int)p->display.height)
        return false;
    if (fmt != PIXEL_8BPP && fmt != PIXEL_16BPP_555 && fmt != PIXEL_32BPP_XRGB)
        return false;
    if (r > (int)p->display.width)
        r = (int)p->display.width;
    if (l >= r)
        return true; // nothing to draw (gc_px would refuse every pixel)
    if (!gc_clip_row_full(&p->qd.clip.mask[y * GC824_CLIP_STRIDE], l, r))
        return false;
    const uint8_t *pat = p->qd.draw.pat[p->qd.draw.pat_slot & 3];
    uint8_t row = pat[(unsigned)(y - p->qd.port.org_y - p->qd.draw.align_y) & 7];
    if (p->qd.draw.mode & 0x04)
        row = (uint8_t)~row; // notSrc/notPat
    // The value of a pixel whose x has (x & 7) == k.
    uint32_t v[8];
    for (int k = 0; k < 8; k++) {
        unsigned lx = (unsigned)(k - p->qd.port.org_x - p->qd.draw.align_x) & 7;
        v[k] = ((row >> (7 - lx)) & 1) ? p->qd.draw.fg : p->qd.draw.bg;
    }
    uint8_t *d = (uint8_t *)p->display.bits + (size_t)y * p->display.stride;
    if (fmt == PIXEL_8BPP) {
        if (row == 0x00 || row == 0xFF) {
            memset(d + l, (uint8_t)v[0], (size_t)(r - l));
        } else {
            for (int x = l; x < r; x++)
                d[x] = (uint8_t)v[x & 7];
        }
    } else if (fmt == PIXEL_16BPP_555) {
        for (int x = l; x < r; x++)
            STORE_BE16(d + (size_t)x * 2, (uint16_t)(v[x & 7] & 0x7FFFu));
    } else {
        for (int x = l; x < r; x++)
            STORE_BE32(d + (size_t)x * 4, v[x & 7] & 0x00FFFFFFu);
    }
    display_mark_dirty(&p->display);
    return true;
}

static void gc_span(display_card_824gc_priv_t *p, int y, int l, int r) {
    // Clamp to the clip mask, which bounds every pixel write anyway: the
    // pattern phase is computed from absolute x, so this changes no pixel, but
    // a guest span of 64K columns now costs a screen row.
    if (y < 0 || y >= GC824_CLIP_ROWS)
        return;
    if (l < 0)
        l = 0;
    if (r > GC824_CLIP_STRIDE * 8)
        r = GC824_CLIP_STRIDE * 8;
    if (p->qd.draw.pat_kind[p->qd.draw.pat_slot & 3] == 3) {
        // Cached PixPat tile: port-anchored, power-of-two wrap (QD requires
        // PixPat bounds to be powers of two).  patType != 0 patterns are never
        // colorized — value cores, like the RGB dither.
        const gc824_pixpat_t *pp = &p->qd.pixpats.ent[p->qd.draw.pat_pp[p->qd.draw.pat_slot & 3]];
        const uint32_t *row = pp->pix + ((unsigned)(y - p->qd.port.org_y - p->qd.draw.align_y) & (pp->h - 1u)) * pp->w;
        for (int x = l; x < r; x++)
            gc_px_val(p, x, y, row[(unsigned)(x - p->qd.port.org_x - p->qd.draw.align_x) & (pp->w - 1u)]);
        return;
    }
    if (p->qd.draw.pat_kind[p->qd.draw.pat_slot & 3] == 2) {
        // RGB 2x2 dither: even rows use cells 0/1, odd rows 2/3, in the
        // PORT's coordinate space (same anchor rule as classic patterns).
        const uint32_t *cell = p->qd.draw.pat_cell[p->qd.draw.pat_slot & 3];
        unsigned ly = (unsigned)(y - p->qd.port.org_y - p->qd.draw.align_y);
        for (int x = l; x < r; x++) {
            unsigned lx = (unsigned)(x - p->qd.port.org_x - p->qd.draw.align_x);
            gc_px_val(p, x, y, cell[((ly & 1) << 1) | (lx & 1)]);
        }
        return;
    }
    if (gc_span_fast(p, y, l, r))
        return;
    for (int x = l; x < r; x++)
        gc_px(p, x, y, gc_src(p, x, y));
}
// Resolve a 48-bit QuickDraw RGB to a device pixel at the screen depth — the
// card-side Color2Index.  1 bpp: luminance threshold (dark → black = 1).
// 8 bpp: nearest CLUT entry; exact for black/white and the standard palette.
// Caveat: p->clut holds the DAC (gamma-corrected) values the ACDC was
// programmed with, so a mid-colour can land one index off the ROM's ITab
// answer — revisit with a logical-CLUT capture if a colour scene ever shows
// it in the differential oracle.
uint32_t gc_resolve_rgb(display_card_824gc_priv_t *p, uint16_t r, uint16_t g, uint16_t b) {
    if (p->display.format == PIXEL_32BPP_XRGB) // direct: 00RRGGBB, no CLUT
        return ((uint32_t)(r >> 8) << 16) | ((uint32_t)(g >> 8) << 8) | (b >> 8);
    if (p->display.format == PIXEL_16BPP_555) // direct: 0RRRRRGGGGGBBBBB
        return ((uint32_t)(r >> 11) << 10) | ((uint32_t)(g >> 11) << 5) | (b >> 11);
    if (p->display.format != PIXEL_8BPP) {
        uint32_t lum = (uint32_t)r + g + b;
        return (lum < 0x18000u) ? 1u : 0u;
    }
    int best = 0;
    uint32_t bestd = 0xFFFFFFFFu;
    for (int i = 0; i < 256; i++) {
        int dr = (int)(r >> 8) - p->clut[i].r;
        int dg = (int)(g >> 8) - p->clut[i].g;
        int db = (int)(b >> 8) - p->clut[i].b;
        uint32_t d = (uint32_t)(dr * dr + dg * dg + db * db);
        if (d < bestd) {
            bestd = d;
            best = i;
        }
    }
    return (uint32_t)best;
}
// Cursor shield.  The real card brackets every screen-touching op with
// erase-cursor / redraw-cursor (text_2e7e0/text_2ead0): it bus-master-reads the
// live CrsrRect/CrsrVis through the host addresses the driver deposited at
// CB+$5F8/$5FC, erases the on-screen sprite by restoring the ROM's saved
// under-cursor bits, and reports through two flags the host cursor stubs and
// GACursorTask consume — CB+$5F0 "card hid the cursor" (host clears CrsrVis)
// and CB+$5F4 "cursor changed" (host sets CrsrNew, making the ROM redraw with a
// FRESH under-cursor save).  Both halves matter: without the flags the ROM
// later restores its STALE under-cursor bits over whatever the card drew (a
// 32×6 px desktop-pattern bleed in the menu bar at the boot cursor position),
// and without the erase the part of the sprite the op does not repaint stays
// baked into the framebuffer (a watch-cursor fragment).
// A sprite row is 16 pixels, 16 longs at 32 bpp, and one more long when a
// shallower depth's row starts inside a longword.
#define GC_CURSOR_MAX_LONGS 17
void gc_cursor_shield(display_card_824gc_priv_t *p, int t, int l, int b, int r) {
    uint32_t rect_addr = dram_be32(p, GC824_DRAM_CB + GC824_CB_CRSRRECTP);
    uint32_t vis_addr = dram_be32(p, GC824_DRAM_CB + GC824_CB_CRSRVISP);
    if (!rect_addr || !vis_addr) {
        // The driver seeds these at the end of Open (sub_101A) with the
        // physical addresses of the fixed low-memory cursor globals — but the
        // cursor block at CB+$5F0..$603 lies inside the Boot ACEF's InitMap BSS
        // section ($7400..$77FF), so a post-Open firmware reload zero-fills it
        // (our bring-up provokes one).  The seeded values are architecturally
        // fixed, so recover them — but only once GCQD's cursor patches are
        // armed (L1 anchor at CrsrAddr $0888 carries the magic $075BCD15 at
        // +$20), i.e. the cursor contract is actually live.
        uint32_t l1 = memory_debug_read_uint32(0x0888) & 0x00FFFFFFu;
        if (!l1 || memory_debug_read_uint32(l1 + 0x20) != 0x075BCD15u)
            return; // cursor protocol not armed
        rect_addr = 0x083C; // CrsrRect
        vis_addr = 0x08CC; // CrsrVis
    }
    if (dram_be32(p, GC824_DRAM_CB + GC824_CB_CRSRHID))
        return; // already hidden by us and not yet re-shown (card gate)
    if (!memory_debug_read_uint8(vis_addr))
        return; // cursor not on screen — nothing to shield
    int ct = (int16_t)memory_debug_read_uint16(rect_addr);
    int cl = (int16_t)memory_debug_read_uint16(rect_addr + 2);
    int cb = (int16_t)memory_debug_read_uint16(rect_addr + 4);
    int cr = (int16_t)memory_debug_read_uint16(rect_addr + 6);
    if (b <= ct || t >= cb || r <= cl || l >= cr)
        return; // op doesn't overlap the sprite
    // Erase the sprite the way the card's text_2e7e0 does: restore the ROM's
    // own saved under-cursor bits.  The CrsrPtr save record holds a DBF-style
    // blit descriptor of the LAST save — +$3E.w rows−1, +$42.w rowLongs−1,
    // +$44.l dest stride advance per row, +$48.l the screen address saved at,
    // and **(rec+$12) = the CCSAVE under-bits buffer.  Restoring the whole
    // cell (not just the op's overlap) is essential: a flags-only hide leaves
    // the un-repainted part of the sprite baked into the framebuffer.
    uint32_t rec = dram_be32(p, GC824_DRAM_CB + 0x1E4); // host addr of the save record
    if (!rec) {
        uint32_t pp = memory_debug_read_uint32(0x0D62) & 0x00FFFFFFu; // CrsrPtr
        if (pp)
            rec = memory_debug_read_uint32(pp);
    }
    rec &= 0x00FFFFFFu; // strip master-pointer flag bits
    if (rec) {
        int rows = (int)(int16_t)memory_debug_read_uint16(rec + 0x3E) + 1;
        int rowlongs = (int)(int16_t)memory_debug_read_uint16(rec + 0x42) + 1;
        uint32_t stride = memory_debug_read_uint32(rec + 0x44);
        uint32_t dest = memory_debug_read_uint32(rec + 0x48);
        uint32_t bufp = memory_debug_read_uint32(rec + 0x12) & 0x00FFFFFFu;
        uint32_t buf = bufp ? (memory_debug_read_uint32(bufp) & 0x00FFFFFFu) : 0;
        uint32_t doff = (dest & 0x0FFFFFFFu) - GC824_DRAM_OFFSET; // ScrnBase is super-slot
        uint32_t pitch = 4u * (uint32_t)rowlongs + stride;
        if (buf && rows > 0 && rows <= 64 && rowlongs > 0 && rowlongs <= GC_CURSOR_MAX_LONGS &&
            (dest & 0xF0000000u) == (p->super_base & 0xF0000000u) && doff >= p->fb_offset &&
            doff + (uint32_t)(rows - 1) * pitch + 4u * (uint32_t)rowlongs <= GC824_DRAM_SIZE) {
            for (int i = 0; i < rows; i++)
                for (int j = 0; j < 4 * rowlongs; j++)
                    p->dram[doff + (uint32_t)i * pitch + (uint32_t)j] =
                        memory_debug_read_uint8(buf + (uint32_t)(i * 4 * rowlongs + j));
            display_mark_dirty(&p->display);
        }
    }
    dram_set_be32(p, GC824_DRAM_CB + GC824_CB_CRSRHID, 1);
    dram_set_be32(p, GC824_DRAM_CB + GC824_CB_CRSRNEW, 1);
}
static void gc_fill_rect(display_card_824gc_priv_t *p, int t, int l, int b, int r) {
    gc_cursor_shield(p, t, l, b, r);
    // Rows off the clip mask draw nothing (gc_px/gc_px_val reject them); skip
    // them here so a guest rect of +-32K rows costs screen rows, not 64K.
    if (t < 0)
        t = 0;
    if (b > GC824_CLIP_ROWS)
        b = GC824_CLIP_ROWS;
    for (int y = t; y < b; y++)
        gc_span(p, y, l, r);
}
// Frame ring inset by pen (QuickDraw FrmRect): degenerate → solid fill.
static void gc_frame_rect(display_card_824gc_priv_t *p, int t, int l, int b, int r) {
    int pw = p->qd.draw.pen_w ? p->qd.draw.pen_w : 1, ph = p->qd.draw.pen_h ? p->qd.draw.pen_h : 1;
    if (l + pw >= r - pw || t + ph >= b - ph) {
        gc_fill_rect(p, t, l, b, r);
        return;
    }
    gc_fill_rect(p, t, l, t + ph, r); // top bar
    gc_fill_rect(p, b - ph, l, b, r); // bottom bar
    gc_fill_rect(p, t + ph, l, b - ph, l + pw); // left bar
    gc_fill_rect(p, t + ph, r - pw, b - ph, r); // right bar
}
// Rounded-rect row inset (ROM DrawArc conic).  For a corner oval of ovW×ovH,
// row dy (0-based within the oval's vertical extent) starts ovW/2 minus the
// widest dx whose pixel CENTRE lies inside the ellipse — QuickDraw's
// InitOval/BumpOval march evaluates the conic at half-pixel offsets, which in
// integer form is (2dx+1−W)²·H² + (2dy+1−H)²·W² ≤ W²·H².  Verified pixel-exact
// against the ROM-rendered menu-bar corners (ov 16 fill + ov 22 frame ring).
static int gc_rrect_inset(int ovW, int ovH, int dy) {
    int64_t W = ovW, H = ovH;
    int64_t ny = 2 * dy + 1 - H;
    int64_t lim = W * W * H * H - ny * ny * W * W;
    if (lim < 0)
        return ovW / 2; // row entirely outside the oval
    for (int dx = 0; dx < ovW / 2; dx++) {
        int64_t nx = 2 * dx + 1 - W;
        if (nx * nx * H * H <= lim)
            return dx; // first pixel centre inside the ellipse
    }
    return ovW / 2;
}
// The row inset for a rounded rect (t..b) at row y: nonzero only in the top and
// bottom corner bands (each ovH/2 rows deep).  Radii are pinned to the rect
// dimensions exactly as DrawArc's InitOval does (negative → 0).
static int gc_rrect_row_inset(int t, int b, int ovW, int ovH, int y) {
    if (ovW <= 0 || ovH <= 0)
        return 0;
    if (y - t < (ovH + 1) / 2)
        return gc_rrect_inset(ovW, ovH, y - t);
    if ((b - 1 - y) < (ovH + 1) / 2)
        return gc_rrect_inset(ovW, ovH, ovH - 1 - (b - 1 - y));
    return 0;
}
// opRRect ($04): fill / frame with true rounded corners.  The wire record
// carries ovWd/ovHt (16-byte record); the frame's inner rrect is the rect inset
// by the pen with radii shrunk by 2·pen, an empty inner degenerating to a solid
// fill — exactly ROM DrawArc's frame path.
static void gc_fill_rrect(display_card_824gc_priv_t *p, int t, int l, int b, int r, int ovW, int ovH) {
    gc_cursor_shield(p, t, l, b, r);
    if (ovW > r - l)
        ovW = r - l;
    if (ovH > b - t)
        ovH = b - t;
    for (int y = t; y < b; y++) {
        int in = gc_rrect_row_inset(t, b, ovW, ovH, y);
        gc_span(p, y, l + in, r - in);
    }
}
static void gc_frame_rrect(display_card_824gc_priv_t *p, int t, int l, int b, int r, int ovW, int ovH) {
    gc_cursor_shield(p, t, l, b, r);
    int pw = p->qd.draw.pen_w ? p->qd.draw.pen_w : 1, ph = p->qd.draw.pen_h ? p->qd.draw.pen_h : 1;
    int it = t + ph, il = l + pw, ib = b - ph, ir = r - pw;
    if (il >= ir || it >= ib) {
        gc_fill_rrect(p, t, l, b, r, ovW, ovH);
        return;
    }
    if (ovW > r - l)
        ovW = r - l;
    if (ovH > b - t)
        ovH = b - t;
    int iovW = ovW - 2 * pw, iovH = ovH - 2 * ph;
    if (iovW < 0)
        iovW = 0;
    if (iovH < 0)
        iovH = 0;
    if (iovW > ir - il)
        iovW = ir - il;
    if (iovH > ib - it)
        iovH = ib - it;
    for (int y = t; y < b; y++) {
        int oin = gc_rrect_row_inset(t, b, ovW, ovH, y);
        int ol = l + oin, or_ = r - oin;
        if (y < it || y >= ib) {
            gc_span(p, y, ol, or_); // above/below the inner rect: full outer row
            continue;
        }
        int iin = gc_rrect_row_inset(it, ib, iovW, iovH, y);
        int lo = il + iin, ri = ir - iin;
        gc_span(p, y, ol, lo); // left arm of the ring
        gc_span(p, y, ri, or_); // right arm
    }
}
// === Ovals & arcs (opOval $03 / opArc $02) — ROM DrawArc port =================
// QuickDraw has a single curve engine (DrawArc): ovals and arcs are rrects
// whose corner-oval radii are the RECT DIMENSIONS, so every row's span bounds
// come from the same conic gc_rrect_inset evaluates.  Arcs add the wedge
// machinery: each
// of start/stop angle becomes a line through the rect centre whose horizontal
// coordinate at the rect top is LINE = midH·64K − slope·(height div 2), bumped
// by slope every row; slope = FixMul(SlopeFromAngle(angle), FixRatio(w,h)).
// FLAG = angle<180 ? angle−90 : 270−angle marks the vertical half the edge is
// active in (negative = active), negated as the scan crosses the middle.  The
// wedge edges only CLIP each row's spans (frame strokes just the curve band;
// paint fills the wedge to the centre) — they are never stroked themselves.

// SlopeFromAngle: Fixed −65536·tan(angle), angle mod 180.
// Table-driven exactly like the ROM so the wedge edges land on the ROM's
// pixels: fraction words for 0°..90° (45°+ get an integer part: +1 for
// 45..63, the byte table for 64..90; 90° yields the ±$7FFFFFFF/$80000001
// "infinity" sentinel, whose value is never consumed — a 90°/270° edge has
// FLAG 0 and is never active).
static const uint16_t gc_slope_frac[91] = {
    0x0000, 0x0478, 0x08F1, 0x0D6B, 0x11E7, 0x1666, 0x1AE8, 0x1F6F, 0x23FA, 0x288C, 0x2D24, 0x31C3, 0x366A,
    0x3B1A, 0x3FD4, 0x4498, 0x4968, 0x4E44, 0x532E, 0x5826, 0x5D2D, 0x6245, 0x676E, 0x6CAA, 0x71FB, 0x7760,
    0x7CDC, 0x8270, 0x881E, 0x8DE7, 0x93CD, 0x99D2, 0x9FF7, 0xA640, 0xACAD, 0xB341, 0xB9FF, 0xC0E9, 0xC802,
    0xCF4E, 0xD6CF, 0xDE8A, 0xE681, 0xEEB9, 0xF737, 0x0000, 0x0919, 0x1287, 0x1C51, 0x267F, 0x3117, 0x3C22,
    0x47AA, 0x53B9, 0x605B, 0x6D9B, 0x7B89, 0x8A35, 0x99AF, 0xAA0E, 0xBB68, 0xCDD6, 0xE177, 0xF66E, 0x0CE1,
    0x24FE, 0x3EFC, 0x5B19, 0x799F, 0x9AE7, 0xBF5B, 0xE77A, 0x13E3, 0x4556, 0x7CC7, 0xBB68, 0x02C2, 0x54DB,
    0xB462, 0x2501, 0xABD9, 0x5051, 0x1D88, 0x24F3, 0x83AD, 0x6E17, 0x4CF5, 0x14BD, 0xA2D7, 0x4A30, 0xFFFF,
};
static const uint8_t gc_slope_int[28] = {
    // integer part of tan(a) for a = 63..90 (the ROM's byte table)
    0x01, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x03, 0x03, 0x03, 0x03, 0x04,
    0x04, 0x04, 0x05, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0B, 0x0E, 0x13, 0x1C, 0x39, 0xFF,
};
static int32_t gc_slope_from_angle(int angle) {
    int a = angle % 180;
    if (a < 0)
        a += 180;
    int neg = 1; // 0..90 → negative result (the ROM's $8000 flag)
    if (a > 90) {
        neg = 0;
        a = 180 - a;
    }
    if (a == 90)
        return neg ? (int32_t)0x80000001 : INT32_MAX; // "infinity" sentinel
    uint32_t mag = gc_slope_frac[a];
    if (a >= 64)
        mag |= (uint32_t)gc_slope_int[a - 63] << 16;
    else if (a >= 45)
        mag |= 0x10000u;
    return neg ? -(int32_t)mag : (int32_t)mag;
}
// FixMul: middle 32 bits of the 64-bit product, rounded with the 33rd bit
// (as QuickDraw's FixMul rounds).  Overflow wraps (the only overflowing input is the
// 90° sentinel, whose product is never consumed).
static int32_t gc_fix_mul(int32_t a, int32_t b) {
    return (int32_t)(uint32_t)(((int64_t)a * b + 0x8000) >> 16);
}
// FixRatio: (n<<16)/d, DIVS semantics — truncation toward zero, div-by-zero
// pins to ±$7FFFFFFF by sign of the numerator.
static int32_t gc_fix_ratio(int n, int d) {
    if (d == 0)
        return n >= 0 ? INT32_MAX : INT32_MIN;
    return (int32_t)(((int64_t)n << 16) / d);
}

// The DrawArc body: fill/frame the arc of the oval inscribed in (t,l,b,r) from
// `start` spanning `arc` degrees (oval = 0/360).  Follows the ROM's
// DOARC/HARC/SARC/SOVAL/HOVAL row cases; span bounds and LINE
// comparisons use the 16-bit-wrapped high word exactly like the ROM's .W
// arithmetic.  Rows outside the clip are masked per-pixel by gc_px (the ROM
// pre-clips via MINRECT — same pixels).
static void gc_draw_arc(display_card_824gc_priv_t *p, int t, int l, int b, int r, int start, int arc, int frame) {
    if (r <= l || b <= t)
        return; // empty dst rect
    // Angle normalization: quit on 0, flip negative arcs.
    if (arc == 0)
        return;
    if (arc < 0) {
        start += arc;
        arc = -arc;
    }
    int arcflag = arc < 360;
    int32_t line1 = 0, line2 = 0, slope1 = 0, slope2 = 0;
    int flag1 = 0, flag2 = 0, skip = 0;
    if (arcflag) {
        start %= 360;
        if (start < 0)
            start += 360; // DIVS remainder fixup
        int stop = start + arc;
        if (stop >= 360)
            stop -= 360; // single subtract suffices: start+arc < 720
        int w = r - l, h = b - t;
        int32_t ratio = gc_fix_ratio(w, h); // aspect: 45° points at the corner
        slope1 = gc_fix_mul(gc_slope_from_angle(start), ratio);
        slope2 = gc_fix_mul(gc_slope_from_angle(stop), ratio);
        int midh = (l + r) >> 1, hd2 = h >> 1;
        line1 = (int32_t)((uint32_t)midh << 16) - (int32_t)(uint32_t)((int64_t)slope1 * hd2);
        line2 = (int32_t)((uint32_t)midh << 16) - (int32_t)(uint32_t)((int64_t)slope2 * hd2);
        flag1 = (start < 180) ? start - 90 : 270 - start;
        flag2 = (stop < 180) ? stop - 90 : 270 - stop;
        if (arc > 180)
            skip = 0;
        else if (arc == 180)
            skip = (start == 90); // bottom-half wedge: skip the top half
        else
            skip = (flag1 >= 0 && flag2 >= 0);
    }
    int midv = (t + b) >> 1;
    int ovW = r - l, ovH = b - t; // radii = rect dims
    // Inner oval (frame): rect inset by the pen, radii shrunk by 2·pen; an
    // empty inner rect degenerates to a solid fill.
    int pw = p->qd.draw.pen_w ? p->qd.draw.pen_w : 1, ph = p->qd.draw.pen_h ? p->qd.draw.pen_h : 1;
    int it = t + ph, il = l + pw, ib = b - ph, ir = r - pw;
    int hollow = frame && il < ir && it < ib;
    int iovW = 0, iovH = 0;
    if (hollow) {
        iovW = ovW - 2 * pw;
        iovH = ovH - 2 * ph;
        if (iovW < 0)
            iovW = 0;
        if (iovH < 0)
            iovH = 0;
        if (iovW > ir - il)
            iovW = ir - il;
        if (iovH > ib - it)
            iovH = ib - it;
    }
    gc_cursor_shield(p, t, l, b, r);
    for (int y = t; y < b; y++) {
        // Mid-crossing: negate the flags, recompute
        // SKIPFLAG (arc==180 keys on start==270 here — the top-half wedge is
        // finished), quit if it trips, then swap the line/slope/flag pairs.
        if (arcflag && y == midv) {
            flag1 = -flag1;
            flag2 = -flag2;
            skip = 0;
            if (arc == 180) {
                if (start == 270)
                    break;
            } else if (arc < 180) {
                if (flag1 >= 0 && flag2 >= 0)
                    break;
            }
            int tf = flag1;
            flag1 = flag2;
            flag2 = tf;
            int32_t tv = line1;
            line1 = line2;
            line2 = tv;
            tv = slope1;
            slope1 = slope2;
            slope2 = tv;
        }
        if (!skip) {
            int in = gc_rrect_row_inset(t, b, ovW, ovH, y);
            int oOvL = l + in, oOvR = r - in; // the row's outer oval bounds
            int l1i = (int16_t)((uint32_t)line1 >> 16); // .W compares, as ROM
            int l2i = (int16_t)((uint32_t)line2 >> 16);
            int oL = oOvL, oR = oOvR;
            if (arcflag) { // DOARC: clip to the active wedge edges
                if (flag1 < 0 && oL < l1i)
                    oL = l1i;
                if (flag2 < 0 && oR > l2i)
                    oR = l2i;
            }
            int inner_row = hollow && y >= it && y < ib;
            int iOvL = 0, iOvR = 0;
            if (inner_row) {
                int iin = gc_rrect_row_inset(it, ib, iovW, iovH, y);
                iOvL = il + iin;
                iOvR = ir - iin;
            }
            if (!arcflag) {
                if (inner_row) { // HOVAL: ring row, two slabs
                    gc_span(p, y, oOvL, iOvL);
                    gc_span(p, y, iOvR, oOvR);
                } else { // SOVAL
                    gc_span(p, y, oOvL, oOvR);
                }
            } else if (!inner_row) { // SARC
                if (oL < oR)
                    gc_span(p, y, oL, oR);
                else if (flag1 < 0 && flag2 < 0 && arc > 180) {
                    // wedge wraps the vertical midline: two slabs
                    gc_span(p, y, oOvL, oR);
                    gc_span(p, y, oL, oOvR);
                }
            } else { // HARC: ring row clipped by the wedge edges
                int iL = iOvL, iR = iOvR;
                if (flag2 < 0 && iL > l2i)
                    iL = l2i;
                if (flag1 < 0 && iR < l1i)
                    iR = l1i;
                if (oL < oR) {
                    gc_span(p, y, oL, iL);
                    gc_span(p, y, iR, oR);
                } else if (flag1 < 0 && flag2 < 0 && arc > 180) {
                    // wraparound, with the ROM's third-slab coalescing
                    if (oR == iL)
                        gc_span(p, y, oL, iOvL);
                    else if (oL == iR)
                        gc_span(p, y, iOvR, oR);
                    gc_span(p, y, oOvL, iL);
                    gc_span(p, y, iR, oOvR);
                }
            }
        }
        line1 += slope1; // bumped EVERY row, drawn or not (even NODRAW rows)
        line2 += slope2;
    }
}

// opLine ($01): pen-sized line from the pen loc to `pt`; pen := pt.  The pen
// hangs below and to the right of every point of the path, both ends included.
// An axis-aligned line is one pen-thick bar; a general Bresenham covers the rest.
static void gc_line_to(display_card_824gc_priv_t *p, int x1, int y1) {
    int x0 = p->qd.draw.pen_x, y0 = p->qd.draw.pen_y;
    int pw = p->qd.draw.pen_w ? p->qd.draw.pen_w : 1, ph = p->qd.draw.pen_h ? p->qd.draw.pen_h : 1;
    int dx = x1 - x0, dy = y1 - y0;
    int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    if (adx == 0 || ady == 0) {
        gc_fill_rect(p, dy >= 0 ? y0 : y1, dx >= 0 ? x0 : x1, (dy >= 0 ? y1 : y0) + ph, (dx >= 0 ? x1 : x0) + pw);
    } else if (adx >= ady) {
        int lo = dx >= 0 ? x0 : x1, hi = dx >= 0 ? x1 : x0, yy = dx >= 0 ? y0 : y1;
        int sy = (dx >= 0) == (dy > 0) ? 1 : -1;
        int err = adx / 2;
        for (int x = lo; x <= hi; x++) {
            gc_fill_rect(p, yy, x, yy + ph, x + pw);
            err += ady;
            if (err >= adx) {
                err -= adx;
                yy += sy;
            }
        }
    } else {
        int lo = dy >= 0 ? y0 : y1, hi = dy >= 0 ? y1 : y0, xx = dy >= 0 ? x0 : x1;
        int sx = (dy >= 0) == (dx > 0) ? 1 : -1;
        int err = ady / 2;
        for (int y = lo; y <= hi; y++) {
            gc_fill_rect(p, y, xx, y + ph, xx + pw);
            err += adx;
            if (err >= ady) {
                err -= ady;
                xx += sx;
            }
        }
    }
    p->qd.draw.pen_x = x1;
    p->qd.draw.pen_y = y1;
}
// === QuickDraw region walk ===================================================
// The classic band/inversion list after a region's 10-byte header: {y,
// x-pairs, 0x7FFF} per band, ended by a 0x7FFF y.  Each x toggles its column
// in the sorted inversion set; between one band's y and the next, the set's
// pairs are the region's spans.  One walk serves both region users -- the
// opRgn fill (bytes in card DRAM) and the clip-mask AND (bytes in a host
// buffer) -- so a bounds fix lands in both: every read is bounded by the
// record (`dend`), never by the 0x7FFF that a damaged record may not carry.

// Reads the big-endian word at byte offset `off` of a region source.
typedef uint16_t (*gc_rgn_read_fn)(const void *src, uint32_t off);

// Acts on one band: rows [y0, y1) (y0 >= 0, y1 <= GC824_CLIP_ROWS), whose
// spans are the `n` sorted inversion points taken in pairs.
typedef void (*gc_rgn_band_fn)(void *ctx, int y0, int y1, const int *inv, int n);

// Walks the band data at [d, dend) of a region whose bbox bottom is `bot`
// (already offset), offsetting every point by (ox, oy).
static void gc_rgn_walk(gc_rgn_read_fn rd, const void *src, uint32_t d, uint32_t dend, int ox, int oy, int bot,
                        gc_rgn_band_fn band, void *ctx) {
    int inv[128], ninv = 0, guard = 0;
    int y0raw = (int16_t)rd(src, d);
    int y = (y0raw == 0x7FFF) ? 0x7FFF : y0raw + oy;
    while (y != 0x7FFF && d + 2 <= dend && guard++ < 2000) {
        d += 2;
        for (;;) {
            // Bounded by the record: past `dend` (and past the DRAM, where
            // dram_be16 reads 0) the 0x7FFF that ends a band never comes, and
            // an unbounded loop ran until `d` wrapped.
            if (d + 2 > dend)
                return;
            int x = (int16_t)rd(src, d);
            d += 2;
            if (x == 0x7FFF)
                break;
            x += ox;
            // XOR-toggle x into the sorted inversion set.
            int i = 0;
            while (i < ninv && inv[i] < x)
                i++;
            if (i < ninv && inv[i] == x) {
                for (int k = i; k + 1 < ninv; k++)
                    inv[k] = inv[k + 1];
                ninv--;
            } else if (ninv < 128) {
                for (int k = ninv; k > i; k--)
                    inv[k] = inv[k - 1];
                inv[i] = x;
                ninv++;
            }
        }
        if (d + 2 > dend)
            return;
        int nyraw = (int16_t)rd(src, d);
        int ny = (nyraw == 0x7FFF) ? 0x7FFF : nyraw + oy;
        int band_bot = (ny == 0x7FFF) ? bot : ny;
        if (band_bot > GC824_CLIP_ROWS)
            band_bot = GC824_CLIP_ROWS;
        band(ctx, y < 0 ? 0 : y, band_bot, inv, ninv);
        y = ny;
    }
}

// A region word in card DRAM (gc_rgn_read_fn).
static uint16_t gc_rgn_read_dram(const void *src, uint32_t off) {
    return dram_be16((display_card_824gc_priv_t *)src, off);
}

// A region word in a host buffer (gc_rgn_read_fn).
static uint16_t gc_rgn_read_buf(const void *src, uint32_t off) {
    return LOAD_BE16((const uint8_t *)src + off);
}

// opRgn's band action: paint each span (gc_rgn_band_fn).
static void gc_fill_rgn_band(void *ctx, int y0, int y1, const int *inv, int n) {
    display_card_824gc_priv_t *p = ctx;
    for (int yy = y0; yy < y1; yy++)
        for (int s = 0; s + 1 < n; s += 2)
            gc_span(p, yy, inv[s], inv[s + 1]);
}

// opRgn ($08): fill a QuickDraw region.  Rectangular regions (rgnSize 0x0A) are
// their bbox; complex regions are the classic band/inversion list {y, x-pairs,
// 0x7FFF, …, 0x7FFF}.
static void gc_fill_rgn(display_card_824gc_priv_t *p, uint32_t off, int ox, int oy) {
    uint16_t size = (uint16_t)(dram_be32(p, off) >> 16);
    int top = (int16_t)(dram_be32(p, off) & 0xFFFF) + oy;
    int left = (int16_t)(dram_be32(p, off + 4) >> 16) + ox;
    int bot = (int16_t)(dram_be32(p, off + 4) & 0xFFFF) + oy;
    int right = (int16_t)(dram_be32(p, off + 8) >> 16) + ox;
    if (size <= 0x0A) {
        gc_fill_rect(p, top, left, bot, right);
        return;
    }
    gc_cursor_shield(p, top, left, bot, right);
    // Band data follows the 10-byte header
    gc_rgn_walk(gc_rgn_read_dram, p, off + 10, off + size, ox, oy, bot, gc_fill_rgn_band, p);
}

// === Polygons (opPoly $07) — ROM DrawPoly/PaintVector port ====================
// Fill = QuickDraw's vector polygon scan converter (no regions): one
// {upperPoint, dy, dx} vector per NON-horizontal edge, auto-closed if the
// poly is open, sorted by (y,x); then an X-sorted active-edge-list walk per
// row with hard-wired even-odd toggling.  Edges enter with PutLine's bias, so
// the fill matches the older polygon code pixel for pixel:
//   XValue = (x<<16) + $8000 + slope/2,  slope = FixRatio(dx,dy)
//   + slope  if 0 <= slope < 1.0
//   + 1.0    if slope < -1.0
// Slab bounds are the .W high words; a slab draws only when right > left; an
// edge leaves the list when LastY (= upperY + |dy|) <= currentY; after each
// row's use XValue += slope with a backward re-sort on crossing.

typedef struct {
    int16_t y, x; // upper endpoint
    int16_t dy, dx; // directed deltas (old → new), dy ≠ 0
} gc_pvec_t;

static int gc_pvec_cmp(const void *a, const void *b) {
    // SortVectors: ascending by the packed {y,x} long (y major, x minor).
    const gc_pvec_t *va = a, *vb = b;
    int32_t ka = ((int32_t)va->y << 16) | (uint16_t)va->x;
    int32_t kb = ((int32_t)vb->y << 16) | (uint16_t)vb->x;
    return (ka > kb) - (ka < kb);
}

#define GC_POLY_MAXPTS 1024 // > any poly record the 4 KB queue can carry

static void gc_fill_poly(display_card_824gc_priv_t *p, uint32_t off, int npts, int ox, int oy) {
    // `off` = DRAM offset of the Polygon record: size.w, bbox Rect, points.
    int bbT = (int16_t)dram_be16(p, off + 2) + oy, bbB = (int16_t)dram_be16(p, off + 6) + oy;
    int bbL = (int16_t)dram_be16(p, off + 4) + ox, bbR = (int16_t)dram_be16(p, off + 8) + ox;
    if (npts > GC_POLY_MAXPTS)
        return; // can't happen off the wire; guard the stack
    gc_pvec_t v[GC_POLY_MAXPTS + 1];
    int nv = 0;
    int16_t py = (int16_t)((int16_t)dram_be16(p, off + 10) + oy), px = (int16_t)((int16_t)dram_be16(p, off + 12) + ox);
    int16_t fy = py, fx = px;
    for (int i = 1; i <= npts; i++) {
        int16_t ny, nx;
        if (i < npts) {
            ny = (int16_t)((int16_t)dram_be16(p, off + 10 + 4 * i) + oy);
            nx = (int16_t)((int16_t)dram_be16(p, off + 12 + 4 * i) + ox);
        } else { // auto-close (skipped when already closed)
            if (py == fy && px == fx)
                break;
            ny = fy;
            nx = fx;
        }
        int dy = ny - py, dx = nx - px;
        if (dy != 0) { // horizontal edges dropped; store the upper endpoint
            v[nv].y = dy > 0 ? py : ny;
            v[nv].x = dy > 0 ? px : nx;
            v[nv].dy = (int16_t)dy;
            v[nv].dx = (int16_t)dx;
            nv++;
        }
        py = ny;
        px = nx;
    }
    if (nv == 0)
        return;
    qsort(v, (size_t)nv, sizeof(v[0]), gc_pvec_cmp);
    gc_cursor_shield(p, bbT, bbL, bbB, bbR);
    // Active edge list: doubly linked by index, ascending 32-bit XValue.
    int32_t xv[GC_POLY_MAXPTS + 1], xs[GC_POLY_MAXPTS + 1];
    int lasty[GC_POLY_MAXPTS + 1], nxt[GC_POLY_MAXPTS + 1], prv[GC_POLY_MAXPTS + 1];
    int head = -1, iv = 0;
    int y = v[0].y;
    while (y < bbB) {
        // Enter the edges starting on this row, insertion-sorted by XValue.
        for (; iv < nv && v[iv].y == y; iv++) {
            int32_t slope = gc_fix_ratio(v[iv].dx, v[iv].dy);
            int32_t x = (int32_t)(((uint32_t)(uint16_t)v[iv].x << 16) | 0x8000u) + (slope >> 1);
            if (slope >= 0 && slope < 0x10000)
                x += slope;
            else if (slope < -0x10000)
                x += 0x10000;
            xv[iv] = x;
            xs[iv] = slope;
            lasty[iv] = y + (v[iv].dy < 0 ? -v[iv].dy : v[iv].dy);
            int q = head, pr = -1;
            while (q != -1 && xv[q] <= x) {
                pr = q;
                q = nxt[q];
            }
            prv[iv] = pr;
            nxt[iv] = q;
            if (pr == -1)
                head = iv;
            else
                nxt[pr] = iv;
            if (q != -1)
                prv[q] = iv;
        }
        // Walk the list: even-odd toggle, slab, bump + backward re-sort.
        int parity = 0, sx = 0;
        for (int e = head, nx_ = -1; e != -1; e = nx_) {
            nx_ = nxt[e]; // captured, as the ROM's A4 (re-sorts don't disturb it)
            if (lasty[e] <= y) { // expire the edge
                if (prv[e] != -1)
                    nxt[prv[e]] = nxt[e];
                else
                    head = nxt[e];
                if (nxt[e] != -1)
                    prv[nxt[e]] = prv[e];
                continue;
            }
            int xi = (int16_t)((uint32_t)xv[e] >> 16); // .W high word, as ROM
            if ((parity ^= 1) != 0)
                sx = xi; // slab opens
            else if (xi > sx)
                gc_span(p, y, sx, xi); // slab closes: [sx, xi)
            xv[e] += xs[e]; // bump to the next row
            if (prv[e] != -1 && xv[e] < xv[prv[e]]) { // crossing: re-sort backward
                int q = prv[e];
                nxt[q] = nxt[e];
                if (nxt[e] != -1)
                    prv[nxt[e]] = q;
                while (prv[q] != -1 && xv[prv[q]] > xv[e])
                    q = prv[q];
                prv[e] = prv[q];
                nxt[e] = q;
                if (prv[q] == -1)
                    head = e;
                else
                    nxt[prv[q]] = e;
                prv[q] = e;
            }
        }
        y++;
        if (head == -1) { // list drained: hop to the next vector's start row
            if (iv >= nv)
                break;
            if (v[iv].y > y)
                y = v[iv].y;
        }
    }
}

// === Clip mask (region-accurate) ============================================
// The clip mask (qd.clip.mask) is 1 bit/pixel over the clip geometry
// (GC824_CLIP_STRIDE x GC824_CLIP_ROWS): 1 = drawable.  Reset to
// all-drawable at a cycle start, then AND'd by opClipRgn/opVisRgn so a fill
// clipped to the desktop region leaves icons/windows untouched (a rect is
// intersected with the device rect, then the cached clip/vis region masks).
void gc_clip_reset(display_card_824gc_priv_t *p) {
    memset(p->qd.clip.mask, 0xFF, (size_t)GC824_CLIP_STRIDE * GC824_CLIP_ROWS);
}
// AND a QuickDraw region (raw bytes: rgnSize.w, bbox Rect, band data) into a
// 1-bpp mask (stride GC824_CLIP_STRIDE, GC824_CLIP_ROWS rows): clear every
// pixel OUTSIDE the region.  Serves both the queue's opClipRgn/opVisRgn (region
// bytes in card DRAM) and func $15's rgnA/B/C (bytes fetched from guest RAM).
static void gc_mask_and_region_row(uint8_t *mask, int y, int x0, int x1) {
    if (x0 < 0)
        x0 = 0;
    if (x1 > GC824_CLIP_STRIDE * 8)
        x1 = GC824_CLIP_STRIDE * 8;
    uint8_t *row = &mask[(size_t)y * GC824_CLIP_STRIDE];
    for (int x = x0; x < x1; x++)
        row[x >> 3] &= (uint8_t) ~(0x80u >> (x & 7));
}
// The clip mask's band action: clear the gaps between the spans, so only the
// region stays drawable (gc_rgn_band_fn).
static void gc_mask_rgn_band(void *ctx, int y0, int y1, const int *inv, int n) {
    uint8_t *mask = ctx;
    for (int yy = y0; yy < y1; yy++) {
        int prev = 0; // clear the gap [prev, inv[s]) then jump past the span
        for (int s = 0; s + 1 < n; s += 2) {
            gc_mask_and_region_row(mask, yy, prev, inv[s]);
            prev = inv[s + 1];
        }
        gc_mask_and_region_row(mask, yy, prev, GC824_CLIP_STRIDE * 8);
    }
}
void gc_mask_and_region(uint8_t *mask, const uint8_t *rgn, uint32_t maxlen, int ox, int oy) {
    if (maxlen < 10)
        return;
    uint16_t size = LOAD_BE16(rgn);
    int top = (int16_t)LOAD_BE16(rgn + 2) + oy;
    int left = (int16_t)LOAD_BE16(rgn + 4) + ox;
    int bot = (int16_t)LOAD_BE16(rgn + 6) + oy;
    int right = (int16_t)LOAD_BE16(rgn + 8) + ox;
    if (top < 0)
        top = 0;
    if (bot > GC824_CLIP_ROWS)
        bot = GC824_CLIP_ROWS;
    // Everything outside the bounding box is outside the region.
    for (int y = 0; y < top && y < GC824_CLIP_ROWS; y++)
        memset(&mask[(size_t)y * GC824_CLIP_STRIDE], 0, GC824_CLIP_STRIDE);
    for (int y = (bot < 0 ? 0 : bot); y < GC824_CLIP_ROWS; y++)
        memset(&mask[(size_t)y * GC824_CLIP_STRIDE], 0, GC824_CLIP_STRIDE);
    if (size <= 0x0A) { // rectangular region: clear the columns outside [left,right)
        for (int y = top; y < bot; y++) {
            gc_mask_and_region_row(mask, y, 0, left);
            gc_mask_and_region_row(mask, y, right, GC824_CLIP_STRIDE * 8);
        }
        return;
    }
    // Complex region: band/inversion list — clear the gaps between spans.
    gc_rgn_walk(gc_rgn_read_buf, rgn, 10, size < maxlen ? size : maxlen, ox, oy, bot, gc_mask_rgn_band, mask);
}
// Rebuild the effective drawable mask = clipRgn ∩ visRgn (each region is the
// CURRENT one — the ops replace, not accumulate).
static void gc_clip_rebuild(gc824_clip_t *c) {
    memset(c->mask, 0xFF, (size_t)GC824_CLIP_STRIDE * GC824_CLIP_ROWS);
    if (c->cliprgn_len)
        gc_mask_and_region(c->mask, c->cliprgn, c->cliprgn_len, c->rgn_ox, c->rgn_oy);
    if (c->visrgn_len)
        gc_mask_and_region(c->mask, c->visrgn, c->visrgn_len, c->rgn_ox, c->rgn_oy);
}
// Capture an opClipRgn/opVisRgn record (region bytes at DRAM `off`) as the
// port's CURRENT clip or vis, then rebuild the mask.
static void gc_clip_set_region(display_card_824gc_priv_t *p, int is_vis, uint32_t off, int ox, int oy) {
    if (off + 10 > GC824_DRAM_SIZE)
        return;
    uint16_t size = RD_BE16(&p->dram[off]);
    uint8_t *dst = is_vis ? p->qd.clip.visrgn : p->qd.clip.cliprgn;
    uint32_t *len = is_vis ? &p->qd.clip.visrgn_len : &p->qd.clip.cliprgn_len;
    if (size >= 10 && size <= GC824_RGN_MAX && off + size <= GC824_DRAM_SIZE) {
        memcpy(dst, p->dram + off, size);
        *len = size;
    } else {
        *len = 0; // unparseable — fail open (the safety net favours drawing)
    }
    p->qd.clip.rgn_ox = (int16_t)ox;
    p->qd.clip.rgn_oy = (int16_t)oy;
    gc_clip_rebuild(&p->qd.clip);
}

// Compute the byte advance for an opcode record at DRAM offset `off`.
static uint32_t gc_op_adv(display_card_824gc_priv_t *p, uint32_t off, uint16_t op) {
    uint16_t w2 = (uint16_t)(dram_be32(p, off) & 0xFFFF); // halfword at +2
    uint16_t w4 = (uint16_t)(dram_be32(p, off + 4) >> 16); // halfword at +4
    switch (op) {
    case 0x69:
    case 0x73:
    case 0x6F:
        return 4;
    case 0x01:
    case 0x68:
    case 0x6E:
    case 0x72:
    case 0x75:
        return 8;
    case 0x03:
    case 0x05:
    case 0x64:
    case 0x6B:
    case 0x71:
    case 0x74:
        return 0xC;
    case 0x02:
    case 0x04:
    case 0x66:
    case 0x6D:
    case 0x70:
        return 0x10;
    case 0x67:
        return 0x20;
    case 0x06:
        return ((uint32_t)w2 + 0x13) & ~3u; // byteLen.w at +2
    case 0x07:
    case 0x08:
        return ((uint32_t)w4 + 7) & ~3u; // poly/rgn size.w at +4
    case 0x09:
        // opBits (inline blit): dataLen.L at +0x20.  Dead in Sys 7 (emitter
        // removed) and never emitted by Sys 6 either (func $22 is dead code) —
        // but give it an advance so a stream carrying it doesn't abort the
        // interpreter.
        return (dram_be32(p, off + 0x20) + 0x27) & ~3u;
    case 0x6A:
    case 0x6C:
        return ((uint32_t)w2 + 5) & ~3u; // rgnSize.w at +2
    default:
        return 0;
    }
}

// Interpret a DrawMultiObject opcode stream at gcp address `base` for `count`
// bytes.  The gcp window maps `base` → DRAM_CB + (base - gcp_base).
void gc824_interp(display_card_824gc_priv_t *p, uint32_t base, uint32_t count) {
    if (base < p->gcp_base || count == 0)
        return;
    uint32_t off = GC824_DRAM_CB + (base - p->gcp_base);
    // `count` is a guest-published longword (CB+$1C0, or the func $26/$38
    // byteCount).  The stream lives in the queue block GCQD carves from the
    // CB free area, so never walk past that block's end: unbounded, one
    // DRAM store could queue hundreds of millions of opcode interpretations.
    const uint32_t qend = GC824_CB_FREE_END_LOCAL - GC824_DRAM_OFFSET;
    if (off >= qend)
        return;
    uint32_t end = count < qend - off ? off + count : qend;
    // The accepted port's local -> global origin (func $2D staged bounds):
    // every queued coordinate is port-LOCAL and must be shifted.  KNOWN
    // LIMIT: GCQD's SetOrigin stub ($23AC) flushes the queue (func $26) but
    // never re-stages the port record, so a mid-session origin change (the
    // cdev list LDEF) leaves these stale until the next $2D — live-re-reading
    // the guest port at drain time was tried and reads unstable structures.
    int ox = p->qd.port.org_x, oy = p->qd.port.org_y;
    while (off + 2 <= end) {
        uint16_t op = (uint16_t)(dram_be32(p, off) >> 16);
        uint32_t adv = gc_op_adv(p, off, op);
        if (adv == 0) {
            LOG_OBJ(p->card->object, 1, "8*24 GC QD: DrawMultiObject: unknown opCode $%02x @dram $%05x", op, off);
            break;
        }
        switch (op) {
        case 0x6F:
            break; // buffer header — skip
        case 0x69:
            p->qd.draw.mode = (uint16_t)(dram_be32(p, off) & 0xFFFF);
            break; // opMode
        case 0x68: // opPenLoc: {pnLocHFrac.w at +2, Point at +4 = {v.w, h.w}}
            p->qd.draw.pen_hfrac = dram_be16(p, off + 2);
            p->qd.draw.pen_y = (int16_t)((int16_t)(dram_be32(p, off + 4) >> 16) + oy);
            p->qd.draw.pen_x = (int16_t)((int16_t)(dram_be32(p, off + 4) & 0xFFFF) + ox);
            break;
        case 0x67: { // opSwapFont: font-info 26 B at +2, width-table key at +$1C
            if (off + 0x20 > GC824_DRAM_SIZE)
                break;
            memcpy(p->qd.text.font_info, p->dram + off + 2, sizeof(p->qd.text.font_info));
            uint32_t wtkey = dram_be32(p, off + 0x1C);
            gc824_cache_ent_t *wt = gc_cache_find(p->qd.text.wtabs, 4, wtkey);
            p->qd.text.cur_wt = wt ? wt->data : NULL;
            // The strike key lives in the width table's trailer (+$410); the
            // font handle at rec+4 is the fallback lookup (card 0xE448).
            gc824_cache_ent_t *stk = wt ? gc_cache_find(p->qd.text.fonts, 8, LOAD_BE32(wt->data + 0x410)) : NULL;
            if (!stk)
                stk = gc_cache_find(p->qd.text.fonts, 8, dram_be32(p, off + 4));
            p->qd.text.cur_strike = stk ? stk->data : NULL;
            p->qd.text.cur_strike_size = stk ? stk->size : 0;
            if (!wt || !stk)
                LOG_OBJ(p->card->object, 0, "8*24 GC QD: opSwapFont: cache miss (wt key $%08x) — text will drop",
                        wtkey);
            if (dram_be32(p, off + 0x14) != dram_be32(p, off + 0x18))
                LOG_OBJ(p->card->object, 1,
                        "8*24 GC QD: opSwapFont: scaled text (numer != denom) not modelled — drawn unscaled");
            break;
        }
        case 0x06: // opText
            gc_draw_text(p, off);
            break;
        case 0x6E: // opPenSize: Point at +4 = {v.w, h.w}
            p->qd.draw.pen_h = (int16_t)(dram_be32(p, off + 4) >> 16);
            p->qd.draw.pen_w = (int16_t)(dram_be32(p, off + 4) & 0xFFFF);
            break;
        case 0x71: { // opPattern: {which.w slot, 8-byte Pattern} — set slot bytes
            // Sets the named slot's bytes ONLY; the active slot is chosen solely
            // by opWhichPat ($73).  (Setting the active slot here would let a
            // later bkPat load steal the slot an earlier opWhichPat selected —
            // e.g. the desktop's gray fillPat, painting the desktop black.)
            int slot = (int)(dram_be32(p, off) & 0xFFFF) & 3;
            for (int i = 0; i < 8; i++)
                p->qd.draw.pat[slot][i] = (uint8_t)(dram_be32(p, off + 4 + (i & ~3)) >> (24 - 8 * (i & 3)));
            p->qd.draw.pat_kind[slot] = 0;
            break;
        }
        case 0x74: { // opRGBPat: {which.w at +4, RGB at +6} — MakeRGBPat's
            // 2x2 ordered dither (QuickDraw's PatDither): each component is
            // quantized to 13 levels (>= 8 bpp; 5 below) and cell pixel k
            // takes column k of the dither table, then the card's
            // Color2Index resolves each cell to a device pixel.
            static const uint16_t d13[13][4] = {
                {0x0000, 0x0000, 0x0000, 0x0000},
                {0x5555, 0x0000, 0x0000, 0x0000},
                {0x5555, 0x0000, 0x0000, 0x5555},
                {0x5555, 0x5555, 0x0000, 0x5555},
                {0x5555, 0x5555, 0x5555, 0x5555},
                {0xAAAA, 0x5555, 0x5555, 0x5555},
                {0xAAAA, 0x5555, 0x5555, 0xAAAA},
                {0xAAAA, 0xAAAA, 0x5555, 0xAAAA},
                {0xAAAA, 0xAAAA, 0xAAAA, 0xAAAA},
                {0xFFFF, 0xAAAA, 0xAAAA, 0xAAAA},
                {0xFFFF, 0xAAAA, 0xAAAA, 0xFFFF},
                {0xFFFF, 0xFFFF, 0xAAAA, 0xFFFF},
                {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF},
            };
            static const uint16_t d5[5][4] = {
                {0x0000, 0x0000, 0x0000, 0x0000},
                {0xFFFF, 0x0000, 0x0000, 0x0000},
                {0xFFFF, 0x0000, 0x0000, 0xFFFF},
                {0xFFFF, 0xFFFF, 0x0000, 0xFFFF},
                {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF},
            };
            int slot = (int)dram_be16(p, off + 4) & 3;
            int deep = p->display.format == PIXEL_8BPP || p->display.format == PIXEL_32BPP_XRGB;
            uint32_t div = deep ? 0x13B13B13u : 0x33333333u;
            uint32_t lr = (uint32_t)(((uint64_t)dram_be16(p, off + 6) << 16) / div);
            uint32_t lg = (uint32_t)(((uint64_t)dram_be16(p, off + 8) << 16) / div);
            uint32_t lb = (uint32_t)(((uint64_t)dram_be16(p, off + 10) << 16) / div);
            for (int k = 0; k < 4; k++) {
                uint16_t r = deep ? d13[lr > 12 ? 12 : lr][k] : d5[lr > 4 ? 4 : lr][k];
                uint16_t g = deep ? d13[lg > 12 ? 12 : lg][k] : d5[lg > 4 ? 4 : lg][k];
                uint16_t b = deep ? d13[lb > 12 ? 12 : lb][k] : d5[lb > 4 ? 4 : lb][k];
                p->qd.draw.pat_cell[slot][k] = gc_resolve_rgb(p, r, g, b);
            }
            p->qd.draw.pat_kind[slot] = 2;
            break;
        }
        case 0x73: // opWhichPat: select the active pattern slot (1/2/3)
            p->qd.draw.pat_slot = (uint8_t)(dram_be32(p, off) & 0xFFFF) & 3;
            break;
        case 0x64:
        case 0x66: // opFgColor(Idx): {RGB at +2, pixValue.L at +8}.  Resolve
            // the pixel from the RGB — NOT from pixValue: for old-style
            // GrafPorts the host ships port->fgColor verbatim, which is a
            // CLASSIC COLOUR CONSTANT (33 = blackColor…), not a pixel (the
            // Finder desktop port does exactly this; old ports map classic
            // planar constants).  The RGB words are always the truth.
            p->qd.draw.fg = gc_resolve_rgb(p, dram_be16(p, off + 2), dram_be16(p, off + 4), dram_be16(p, off + 6));
            break;
        case 0x6B:
        case 0x6D: // opBkColor(Idx)
            p->qd.draw.bg = gc_resolve_rgb(p, dram_be16(p, off + 2), dram_be16(p, off + 4), dram_be16(p, off + 6));
            break;
        case 0x6A:
        case 0x6C: { // opClipRgn / opVisRgn: intersect the region into the mask
            gc_clip_set_region(p, op == 0x6C, off + 2, ox, oy); // region follows the opcode word
            break;
        }
        case 0x01: { // opLine
            int y = (int16_t)(dram_be32(p, off + 4) >> 16) + oy;
            int x = (int16_t)(dram_be32(p, off + 4) & 0xFFFF) + ox;
            gc_line_to(p, x, y);
            p->qd.draw_count++;
            break;
        }
        case 0x05: { // opRect
            uint16_t frame = (uint16_t)(dram_be32(p, off) & 0xFFFF);
            int t = (int16_t)(dram_be32(p, off + 4) >> 16) + oy;
            int l = (int16_t)(dram_be32(p, off + 4) & 0xFFFF) + ox;
            int b = (int16_t)(dram_be32(p, off + 8) >> 16) + oy;
            int r = (int16_t)(dram_be32(p, off + 8) & 0xFFFF) + ox;
            if (frame)
                gc_frame_rect(p, t, l, b, r);
            else
                gc_fill_rect(p, t, l, b, r);
            p->qd.draw_count++;
            break;
        }
        case 0x04: { // opRRect: {frameFlag.w, Rect, ovWd.w, ovHt.w}
            uint16_t frame = (uint16_t)(dram_be32(p, off) & 0xFFFF);
            int t = (int16_t)(dram_be32(p, off + 4) >> 16) + oy;
            int l = (int16_t)(dram_be32(p, off + 4) & 0xFFFF) + ox;
            int b = (int16_t)(dram_be32(p, off + 8) >> 16) + oy;
            int r = (int16_t)(dram_be32(p, off + 8) & 0xFFFF) + ox;
            int ovW = (int16_t)(dram_be32(p, off + 12) >> 16);
            int ovH = (int16_t)(dram_be32(p, off + 12) & 0xFFFF);
            if (ovW < 0)
                ovW = 0; // DrawArc pins negative radii to 0
            if (ovH < 0)
                ovH = 0;
            if (frame)
                gc_frame_rrect(p, t, l, b, r, ovW, ovH);
            else
                gc_fill_rrect(p, t, l, b, r, ovW, ovH);
            p->qd.draw_count++;
            break;
        }
        case 0x03: { // opOval: {frameFlag.w, Rect} — DrawArc with radii = rect dims
            uint16_t frame = (uint16_t)(dram_be32(p, off) & 0xFFFF);
            int t = (int16_t)(dram_be32(p, off + 4) >> 16) + oy;
            int l = (int16_t)(dram_be32(p, off + 4) & 0xFFFF) + ox;
            int b = (int16_t)(dram_be32(p, off + 8) >> 16) + oy;
            int r = (int16_t)(dram_be32(p, off + 8) & 0xFFFF) + ox;
            gc_draw_arc(p, t, l, b, r, 0, 360, frame);
            p->qd.draw_count++;
            break;
        }
        case 0x02: { // opArc: {frameFlag.w, Rect, startAngle.w, arcAngle.w}
            uint16_t frame = (uint16_t)(dram_be32(p, off) & 0xFFFF);
            int t = (int16_t)(dram_be32(p, off + 4) >> 16) + oy;
            int l = (int16_t)(dram_be32(p, off + 4) & 0xFFFF) + ox;
            int b = (int16_t)(dram_be32(p, off + 8) >> 16) + oy;
            int r = (int16_t)(dram_be32(p, off + 8) & 0xFFFF) + ox;
            int start = (int16_t)(dram_be32(p, off + 12) >> 16);
            int arc = (int16_t)(dram_be32(p, off + 12) & 0xFFFF);
            gc_draw_arc(p, t, l, b, r, start, arc, frame);
            p->qd.draw_count++;
            break;
        }
        case 0x07: { // opPoly: {frameFlag.w} + the Polygon verbatim at +4
            uint16_t frame = (uint16_t)(dram_be32(p, off) & 0xFFFF);
            int polySize = dram_be16(p, off + 4);
            int npts = (polySize - 10) / 4;
            if (npts <= 0)
                break; // pen untouched (== ROM / card 0xC688)
            // Sys 6 card: pen := points[0] UNCONDITIONALLY (0xC694) — even for
            // fills (the divergence Sys 7 fixes).
            p->qd.draw.pen_y = (int16_t)((int16_t)dram_be16(p, off + 0x0E) + oy);
            p->qd.draw.pen_x = (int16_t)((int16_t)dram_be16(p, off + 0x10) + ox);
            if (frame) {
                // FrPoly: one pen line per edge, pen := last vertex — the same
                // line engine as op $01; no auto-close.
                for (int i = 1; i < npts; i++)
                    gc_line_to(p, (int16_t)dram_be16(p, off + 0x10 + 4 * i) + ox,
                               (int16_t)dram_be16(p, off + 0x0E + 4 * i) + oy);
            } else {
                gc_fill_poly(p, off + 4, npts, ox, oy);
            }
            p->qd.draw_count++;
            break;
        }
        case 0x08: // opRgn
            gc_fill_rgn(p, off + 4, ox, oy);
            p->qd.draw_count++;
            break;
        case 0x72: { // opPixPat: {which.w at +2, PixPat host Handle.L at +4} —
            // select a tile pre-downloaded via func $0C.  The host only emits
            // this after a verified download, so a miss here means the entry
            // was evicted or the depth changed under it — fall back to the
            // classic slot bits and say so loudly.
            int slot = (int)(dram_be32(p, off) & 0xFFFF) & 3;
            uint32_t key = dram_be32(p, off + 4);
            int hit = -1;
            for (int i = 0; i < 4; i++)
                if (p->qd.pixpats.ent[i].key == key && p->qd.pixpats.ent[i].fmt == (uint8_t)p->display.format)
                    hit = i;
            if (hit >= 0) {
                p->qd.draw.pat_pp[slot] = (uint8_t)hit;
                p->qd.draw.pat_kind[slot] = 3;
            } else {
                // The real card aborts the WHOLE DrawMultiObject stream here
                // ("can't find PixPat in cache" → epilogue), so the batch's
                // remaining records are dropped, not drawn with wrong fills.
                LOG_OBJ(p->card->object, 0, "8*24 GC QD: op $72: PixPat $%08x not in the type-5 cache — batch aborted",
                        key);
                p->qd.draw.pat_kind[slot] = 0;
                return;
            }
            break;
        }
        case 0x70: // opSpecialColors: rgbOpColor at +4, rgbHiliteColor at +$A
            p->qd.draw.op_rgb[0] = dram_be16(p, off + 4);
            p->qd.draw.op_rgb[1] = dram_be16(p, off + 6);
            p->qd.draw.op_rgb[2] = dram_be16(p, off + 8);
            p->qd.draw.hilite =
                gc_resolve_rgb(p, dram_be16(p, off + 0xA), dram_be16(p, off + 0xC), dram_be16(p, off + 0xE));
            break;
        case 0x75: // opQDGlobal — SetPatAlign.  The card handler ($BA28) reads
            // the Point.L at +4 and stores it verbatim to the patAlign global
            // (UNDEF+$E0, feeding text_16d44's phase); it NEVER inspects the
            // word at +2.  So apply it UNCONDITIONALLY — the word at +2 is a
            // host-side global index the card ignores (1 for a phased bar like
            // the Trash window's {7,3}, 12 for the Control Panel's {0,1}; an
            // earlier `which==1` gate silently dropped every other window's
            // patAlign, so a title bar whose non-zero v-phase was carried under
            // a different index landed its racing stripes one row off around
            // the close box).  patAlign shifts the anchor of every pattern
            // kind (classic 8×8, RGB dither, PixPat); an accepted port
            // brings its own starting value.
            p->qd.draw.align_y = (int16_t)(dram_be32(p, off + 4) >> 16);
            p->qd.draw.align_x = (int16_t)(dram_be32(p, off + 4) & 0xFFFF);
            break;
        default:
            break; // $09 opBits (dead) skipped
        }
        off += adv;
    }
    display_mark_dirty(&p->display);
}

// === The engine's life ======================================================

int gc824_qd_init(gc824_qd_t *q) {
    *q = (gc824_qd_t){0};
    q->clip.mask = calloc(1, (size_t)GC824_CLIP_STRIDE * GC824_CLIP_ROWS);
    q->clip.cliprgn = calloc(1, GC824_RGN_MAX);
    q->clip.visrgn = calloc(1, GC824_RGN_MAX);
    q->blitmask = calloc(1, (size_t)GC824_CLIP_STRIDE * GC824_CLIP_ROWS);
    if (!q->clip.mask || !q->clip.cliprgn || !q->clip.visrgn || !q->blitmask) {
        gc824_qd_free(q);
        return -ENOMEM;
    }
    return 0;
}

void gc824_qd_free(gc824_qd_t *q) {
    free(q->clip.mask);
    free(q->clip.cliprgn);
    free(q->clip.visrgn);
    free(q->blitmask);
    for (int i = 0; i < 8; i++)
        free(q->text.fonts[i].data);
    for (int i = 0; i < 4; i++)
        free(q->text.wtabs[i].data);
    for (int i = 0; i < 4; i++)
        free(q->pixpats.ent[i].pix);
    q->clip.mask = q->clip.cliprgn = q->clip.visrgn = q->blitmask = NULL;
}

// === The engine's checkpoint ================================================
// After the card's own records: the interpreter's plain state, the clip and
// vis REGIONS (guest state: ops $6A/$6C replace them; the mask derives from
// them and is rebuilt on restore), and the host-keyed caches as
// {key, bytes}.  The current font and width table point into the caches, so
// they travel as the index of the entry they point at.

// What cache_index returns when no cache entry holds the bytes.
#define GC_CACHE_NONE (-1)

// The index of the cache entry whose bytes `ptr` points at, or -1.
static int8_t cache_index(const gc824_cache_ent_t *ents, int n, const uint8_t *ptr) {
    for (int i = 0; ptr && i < n; i++)
        if (ents[i].key && ents[i].data == ptr)
            return (int8_t)i;
    return GC_CACHE_NONE;
}

// The caches hold copies of data the guest keeps in the card's DRAM, so no
// entry is larger than it; the cap bounds what the file may ask us to
// allocate.
static void ckpt_save_ent(checkpoint_t *cp, const gc824_cache_ent_t *e) {
    system_write_checkpoint_data(cp, &e->key, sizeof e->key);
    checkpoint_write_blob(cp, e->data, e->key ? e->size : 0, NULL);
}
static void ckpt_restore_ent(checkpoint_t *cp, gc824_cache_ent_t *e) {
    free(e->data);
    system_read_checkpoint_data(cp, &e->key, sizeof e->key);
    e->size = 0;
    e->data = checkpoint_read_blob(cp, GC824_DRAM_SIZE, &e->size, "8*24 GC cache bytes");
    if (!e->data)
        e->key = 0;
}

// A pattern-cache entry: its key, tile geometry and format, and the tile's
// w*h pixels while it is keyed.
static void ckpt_save_pixpat(checkpoint_t *cp, const gc824_pixpat_t *pp) {
    system_write_checkpoint_data(cp, &pp->key, sizeof pp->key);
    system_write_checkpoint_data(cp, &pp->w, sizeof pp->w);
    system_write_checkpoint_data(cp, &pp->h, sizeof pp->h);
    system_write_checkpoint_data(cp, &pp->fmt, sizeof pp->fmt);
    checkpoint_write_blob(cp, pp->pix, pp->key ? (uint32_t)pp->w * pp->h * 4u : 0u, NULL);
}
static void ckpt_restore_pixpat(checkpoint_t *cp, gc824_pixpat_t *pp) {
    free(pp->pix);
    system_read_checkpoint_data(cp, &pp->key, sizeof pp->key);
    system_read_checkpoint_data(cp, &pp->w, sizeof pp->w);
    system_read_checkpoint_data(cp, &pp->h, sizeof pp->h);
    system_read_checkpoint_data(cp, &pp->fmt, sizeof pp->fmt);
    uint32_t bytes = 0;
    pp->pix = (uint32_t *)checkpoint_read_blob(cp, GC824_DRAM_SIZE, &bytes, "8*24 GC pattern tile");
    if (!pp->pix || bytes != (uint32_t)pp->w * pp->h * 4u) {
        free(pp->pix);
        *pp = (gc824_pixpat_t){0};
    }
}

#define GC824_ENT_CP(OP, cp, e)                              GC824_ENT_CP_##OP((cp), (e))
#define GC824_ENT_CP_system_write_checkpoint_data(cp, e)     ckpt_save_ent((cp), (e))
#define GC824_ENT_CP_system_read_checkpoint_data(cp, e)      ckpt_restore_ent((cp), (e))
#define GC824_PIXPAT_CP(OP, cp, pp)                          GC824_PIXPAT_CP_##OP((cp), (pp))
#define GC824_PIXPAT_CP_system_write_checkpoint_data(cp, pp) ckpt_save_pixpat((cp), (pp))
#define GC824_PIXPAT_CP_system_read_checkpoint_data(cp, pp)  ckpt_restore_pixpat((cp), (pp))

// One list for save and restore; `wt` and `strike` are the cache indices of
// the current width table and strike.
#define GC824_QD_CP_FIELDS(OP, cp, q, wt, strike)                                                                      \
    CP_FIELD(OP, cp, (q)->draw);                                                                                       \
    CP_FIELD(OP, cp, (q)->port);                                                                                       \
    CP_FIELD(OP, cp, (q)->clip.cliprgn_len);                                                                           \
    CP_FIELD(OP, cp, (q)->clip.visrgn_len);                                                                            \
    CP_FIELD(OP, cp, (q)->clip.rgn_ox);                                                                                \
    CP_FIELD(OP, cp, (q)->clip.rgn_oy);                                                                                \
    OP((cp), (q)->clip.cliprgn, GC824_RGN_MAX);                                                                        \
    OP((cp), (q)->clip.visrgn, GC824_RGN_MAX);                                                                         \
    CP_ARRAY(OP, cp, (q)->text.font_info);                                                                             \
    CP_FIELD(OP, cp, (q)->text.font_rr);                                                                               \
    CP_FIELD(OP, cp, (q)->text.wtab_rr);                                                                               \
    for (int i_ = 0; i_ < 8; i_++)                                                                                     \
        GC824_ENT_CP(OP, cp, &(q)->text.fonts[i_]);                                                                    \
    for (int i_ = 0; i_ < 4; i_++)                                                                                     \
        GC824_ENT_CP(OP, cp, &(q)->text.wtabs[i_]);                                                                    \
    CP_FIELD(OP, cp, wt);                                                                                              \
    CP_FIELD(OP, cp, strike);                                                                                          \
    CP_FIELD(OP, cp, (q)->pixpats.rr);                                                                                 \
    for (int i_ = 0; i_ < 4; i_++)                                                                                     \
        GC824_PIXPAT_CP(OP, cp, &(q)->pixpats.ent[i_]);                                                                \
    CP_FIELD(OP, cp, (q)->draw_count)

void gc824_qd_save(gc824_qd_t *q, checkpoint_t *cp) {
    int8_t wt = cache_index(q->text.wtabs, 4, q->text.cur_wt);
    int8_t strike = cache_index(q->text.fonts, 8, q->text.cur_strike);
    GC824_QD_CP_FIELDS(system_write_checkpoint_data, cp, q, wt, strike);
}

void gc824_qd_restore(gc824_qd_t *q, checkpoint_t *cp) {
    int8_t wt = GC_CACHE_NONE, strike = GC_CACHE_NONE;
    GC824_QD_CP_FIELDS(system_read_checkpoint_data, cp, q, wt, strike);
    // The current font and width table: back into the restored caches.
    q->text.cur_wt = wt >= 0 && wt < 4 && q->text.wtabs[wt].key ? q->text.wtabs[wt].data : NULL;
    q->text.cur_strike = strike >= 0 && strike < 8 && q->text.fonts[strike].key ? q->text.fonts[strike].data : NULL;
    q->text.cur_strike_size = q->text.cur_strike ? q->text.fonts[strike].size : 0;
    gc_clip_rebuild(&q->clip); // the mask derives from the restored regions
}
