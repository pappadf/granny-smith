// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// display_card_824gc_text.c
// The 8•24 GC engine's text: func $30 FontDownload caches the host's width
// tables and font strikes; op $67 selects one and op $06 draws a string from
// it through the pixel cores (display_card_824gc_qd.h).

#include "display_card_824gc_qd.h"

#include "log.h"
#include "memory.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_SHARED(mdc);

// === Text (func $30 FontDownload + ops $67/$06) =============================
// The host measures (StdTxMeas) and downloads font data; the card only draws.
// Func $30 args (packing byte-verified from the host's sub_4A44 emitter,
// gc24 -4048 $4D80-$4E5C): arg0 = group mask, then in order —
//   bit 0:        {WidthTabHandle, ptr}        type-10 width table (0x434 B;
//                 the host stamps its checksum into wt+$432 first)
//   bit 1/bit 3:  {strikeH, ptr, size} / {strikeH, ptr}   type-8 strike,
//                 RAM (sized copy) / ROM-resident (size computed from FontRec)
//   bit 2/bit 4:  {fontH, ptr[, size]}         second type-8 entry, same rules
// Any failing sub-op → result 0 (the host rolls the checksum back and draws
// text unaccelerated — the safety net).
// op $67 opSwapFont selects: width table by key rec+$1C; strike by the handle
// the width table carries at +$410 (fallback: the font handle at rec+4).
// op $06 opText renders: per-char advances from the width table's Fixed
// entries (spaces = long A, stored into wt+$80), glyphs from the classic
// FontRec strike (bitImage / locTable / owTable, $FFFF = missing).

#define GC824_WTAB_SIZE  0x434u // Font Manager width table incl. trailer
#define GC824_STRIKE_MAX 0x40000u // sanity cap on a strike copy

gc824_cache_ent_t *gc_cache_find(gc824_cache_ent_t *tab, int n, uint32_t key) {
    for (int i = 0; i < n; i++)
        if (key && tab[i].key == key)
            return &tab[i];
    return NULL;
}
// Copy `size` guest bytes at host pointer `ptr` (24-bit master-pointer rules,
// as gc_bmp_pixel) into a fresh cache entry for `key`, replacing round-robin.
static gc824_cache_ent_t *gc_cache_put(const display_card_824gc_priv_t *p, gc824_cache_ent_t *tab, int n, int *rr,
                                       uint32_t key, uint32_t ptr, uint32_t size) {
    if (!key || !size || size > GC824_STRIKE_MAX)
        return NULL;
    gc824_cache_ent_t *e = gc_cache_find(tab, n, key);
    if (!e) {
        e = &tab[*rr];
        *rr = (*rr + 1) % n;
    }
    uint8_t *buf = malloc(size);
    if (!buf)
        return NULL;
    memory_debug_read_block(gc_host_addr(p, ptr), buf, size);
    free(e->data);
    e->key = key;
    e->data = buf;
    e->size = size;
    return e;
}
void gc824_font_caches_flush(display_card_824gc_priv_t *p) {
    for (size_t i = 0; i < sizeof(p->qd.text.fonts) / sizeof(p->qd.text.fonts[0]); i++) {
        free(p->qd.text.fonts[i].data);
        p->qd.text.fonts[i] = (gc824_cache_ent_t){0};
    }
    for (size_t i = 0; i < sizeof(p->qd.text.wtabs) / sizeof(p->qd.text.wtabs[0]); i++) {
        free(p->qd.text.wtabs[i].data);
        p->qd.text.wtabs[i] = (gc824_cache_ent_t){0};
    }
    p->qd.text.cur_wt = NULL;
    p->qd.text.cur_strike = NULL;
    p->qd.text.cur_strike_size = 0;
}
// Func $0C CachePixPat: expand a patType-1 PixPat into a device-pixel tile
// (the card's PATCONVERT).  Args (6 longs in the args area): {PixPat host
// Handle (key), patType, host ptr to the patMap PixMap record, host ptr to
// the pattern image bits, host ptr to its ColorTable or 0, ctSize or 0}.
// The host copies nothing but this block — the card fetches the records
// through the passed host pointers.  Result 0 = decline: the host then
// declines the WHOLE draw to the ROM original (sub_1530 -> -1), so any
// unsupported shape falls back safely.
int gc824_cache_pixpat(display_card_824gc_priv_t *p) {
    uint32_t a = GC824_DRAM_CB + GC824_CB_ARGSAREA;
    uint32_t key = dram_be32(p, a);
    uint32_t ptype = dram_be32(p, a + 4);
    uint32_t pmap = gc_host_addr(p, dram_be32(p, a + 8));
    uint32_t pdata = gc_host_addr(p, dram_be32(p, a + 12));
    uint32_t ctab = dram_be32(p, a + 16) ? gc_host_addr(p, dram_be32(p, a + 16)) : 0;
    int ctsize = (int)dram_be32(p, a + 20);
    if (!key || ptype != 1 || !pmap || !pdata) {
        LOG_OBJ(p->card->object, 1, "8*24 GC QD: func $0C: bad args (key $%08x type %u) — declined", key, ptype);
        return 0;
    }
    uint32_t rowbytes = memory_debug_read_uint16(pmap + 4) & 0x3FFFu;
    int t = (int16_t)memory_debug_read_uint16(pmap + 6), l = (int16_t)memory_debug_read_uint16(pmap + 8);
    int b = (int16_t)memory_debug_read_uint16(pmap + 10), r = (int16_t)memory_debug_read_uint16(pmap + 12);
    int depth = (int16_t)memory_debug_read_uint16(pmap + 0x20);
    int w = r - l, h = b - t;
    // Envelope: power-of-two tile up to 64x64, indexed source depths with a
    // ColorTable, or 32-bpp direct.  (16 bpp has no rasterizer anywhere in
    // the model yet; PixPat bounds outside QD's power-of-two contract or a
    // missing CLUT would tile wrongly — decline them all to the ROM path.)
    if (w <= 0 || h <= 0 || w > 64 || h > 64 || (w & (w - 1)) || (h & (h - 1)) ||
        !((depth == 1 || depth == 2 || depth == 4 || depth == 8) ? ctab != 0 : depth == 32)) {
        LOG_OBJ(p->card->object, 1, "8*24 GC QD: func $0C: PixPat %dx%d depth %d outside envelope — declined", w, h,
                depth);
        return 0;
    }
    uint32_t *pix = malloc((size_t)w * h * sizeof(uint32_t));
    if (!pix)
        return 0;
    // The ColorTable's entries (at most 256 of them), fetched once rather
    // than searched through guest memory for every pixel.
    static uint8_t ctbuf[256 * 8];
    int ctn = 0;
    if (ctab && ctsize >= 0) {
        ctn = ctsize < 256 ? ctsize + 1 : 256;
        memory_debug_read_block(ctab + 8, ctbuf, (uint32_t)ctn * 8u);
    }
    for (int yy = 0; yy < h; yy++) {
        uint32_t rowa = pdata + (uint32_t)yy * rowbytes;
        for (int xx = 0; xx < w; xx++) {
            uint16_t cr, cg, cb;
            if (depth == 32) {
                uint32_t v = memory_debug_read_uint32(rowa + (uint32_t)xx * 4);
                cr = (uint16_t)(((v >> 16) & 0xFF) * 0x101u);
                cg = (uint16_t)(((v >> 8) & 0xFF) * 0x101u);
                cb = (uint16_t)((v & 0xFF) * 0x101u);
            } else {
                uint32_t idx;
                if (depth == 8) {
                    idx = memory_debug_read_uint8(rowa + (uint32_t)xx);
                } else {
                    uint8_t byte = memory_debug_read_uint8(rowa + (uint32_t)(xx * depth) / 8u);
                    int sh = 8 - depth - ((xx * depth) & 7);
                    idx = (byte >> sh) & ((1u << depth) - 1u);
                }
                // ColorTable entry: {value.w, r.w, g.w, b.w} at CT+8+i*8.
                // Match on the value field (pixpat CTabs are usually the
                // identity but QD does not require it); fall back to the
                // index position clamped to ctSize.
                int found = -1;
                for (int i = 0; i < ctn; i++)
                    if ((LOAD_BE16(ctbuf + (size_t)i * 8) & ((1u << depth) - 1u)) == idx) {
                        found = i;
                        break;
                    }
                if (found >= 0) {
                    cr = LOAD_BE16(ctbuf + (size_t)found * 8 + 2);
                    cg = LOAD_BE16(ctbuf + (size_t)found * 8 + 4);
                    cb = LOAD_BE16(ctbuf + (size_t)found * 8 + 6);
                } else {
                    uint32_t ent = ctab + 8 + (uint32_t)(idx > (uint32_t)ctsize ? (uint32_t)ctsize : idx) * 8;
                    cr = memory_debug_read_uint16(ent + 2);
                    cg = memory_debug_read_uint16(ent + 4);
                    cb = memory_debug_read_uint16(ent + 6);
                }
            }
            pix[yy * w + xx] = gc_resolve_rgb(p, cr, cg, cb);
        }
    }
    gc824_pixpat_t *e = NULL;
    for (int i = 0; i < 4; i++)
        if (p->qd.pixpats.ent[i].key == key)
            e = &p->qd.pixpats.ent[i];
    if (!e) {
        e = &p->qd.pixpats.ent[p->qd.pixpats.rr];
        p->qd.pixpats.rr = (p->qd.pixpats.rr + 1) % 4;
    }
    free(e->pix);
    *e =
        (gc824_pixpat_t){.key = key, .w = (uint16_t)w, .h = (uint16_t)h, .fmt = (uint8_t)p->display.format, .pix = pix};
    LOG_OBJ(p->card->object, 3, "8*24 GC QD: func $0C: cached PixPat $%08x %dx%d depth %d", key, w, h, depth);
    return 1;
}
void gc824_pixpats_flush(display_card_824gc_priv_t *p, uint32_t key) {
    for (int i = 0; i < 4; i++)
        if (p->qd.pixpats.ent[i].key && (key == 0 || p->qd.pixpats.ent[i].key == key)) {
            free(p->qd.pixpats.ent[i].pix);
            p->qd.pixpats.ent[i] = (gc824_pixpat_t){0};
        }
    for (int sl = 0; sl < 4; sl++)
        if (p->qd.draw.pat_kind[sl] == 3 && !p->qd.pixpats.ent[p->qd.draw.pat_pp[sl]].key)
            p->qd.draw.pat_kind[sl] = 0;
}

// The dense FontRec size for a ROM-resident (size-less) strike: header $1A,
// owTable at $10 + owTLoc*2, plus lastChar-firstChar+3 trailing word entries.
static uint32_t gc_fontrec_size(const display_card_824gc_priv_t *p, uint32_t ptr) {
    uint32_t a = gc_host_addr(p, ptr);
    int first = (int16_t)memory_debug_read_uint16(a + 2);
    int last = (int16_t)memory_debug_read_uint16(a + 4);
    uint32_t owtloc = memory_debug_read_uint16(a + 16);
    if (last < first)
        return 0;
    return 0x10u + owtloc * 2u + (uint32_t)(last - first + 3) * 2u;
}
// Func $30 FontDownload: parse the group mask + packed args (see above).
int gc824_font_download(display_card_824gc_priv_t *p) {
    uint32_t a = GC824_DRAM_CB + GC824_CB_ARGSAREA;
    uint32_t mask = dram_be32(p, a);
    a += 4;
    if (mask & 1) { // width table (type 10)
        uint32_t h = dram_be32(p, a), ptr = dram_be32(p, a + 4);
        a += 8;
        if (!gc_cache_put(p, p->qd.text.wtabs, 4, &p->qd.text.wtab_rr, h, ptr, GC824_WTAB_SIZE))
            return 0;
    }
    for (int g = 0; g < 2; g++) { // strike group, then font group (type 8)
        uint32_t ram_bit = g == 0 ? 0x2u : 0x4u, rom_bit = g == 0 ? 0x8u : 0x10u;
        if (mask & ram_bit) {
            uint32_t h = dram_be32(p, a), ptr = dram_be32(p, a + 4), size = dram_be32(p, a + 8);
            a += 12;
            if (!gc_cache_put(p, p->qd.text.fonts, 8, &p->qd.text.font_rr, h, ptr, size))
                return 0;
        } else if (mask & rom_bit) {
            uint32_t h = dram_be32(p, a), ptr = dram_be32(p, a + 4);
            a += 8;
            if (!gc_cache_put(p, p->qd.text.fonts, 8, &p->qd.text.font_rr, h, ptr, gc_fontrec_size(p, ptr)))
                return 0;
        }
    }
    LOG_OBJ(p->card->object, 3, "8*24 GC QD: func $30 FontDownload mask $%02x cached", mask);
    return 1;
}

// op $06 opText: render a measured run with the current font (card 0xE660 /
// renderer text_115c8 — a DrText port).  `off` = DRAM offset of the record.
void gc_draw_text(display_card_824gc_priv_t *p, uint32_t off) {
    int len = (int16_t)dram_be16(p, off + 2);
    uint32_t spaceW = dram_be32(p, off + 4); // long A: space-glyph Fixed width
    uint32_t rawAdv = dram_be32(p, off + 8); // long B: raw advance; 0 = no-op
    int32_t scaledAdv = (int32_t)dram_be32(p, off + 0xC);
    int32_t acc = ((int32_t)p->qd.draw.pen_x << 16) + (int32_t)p->qd.draw.pen_hfrac;
    int32_t accEnd = acc + scaledAdv;
    const uint8_t *st = p->qd.text.cur_strike;
    if (len > 0 && rawAdv != 0 && st && p->qd.text.cur_wt && off + 0x10 + (uint32_t)len <= GC824_DRAM_SIZE) {
        // The card stores the run's space width into the cached width table's
        // char-$20 slot, so per-space advance follows the host (0xE690).
        STORE_BE32(p->qd.text.cur_wt + 0x80, spaceW);
        int first = (int16_t)LOAD_BE16(st + 2), last = (int16_t)LOAD_BE16(st + 4);
        int widMax = (int16_t)LOAD_BE16(st + 6);
        int kern = (int16_t)LOAD_BE16(st + 8);
        int height = (int16_t)LOAD_BE16(st + 14);
        uint32_t owtloc = LOAD_BE16(st + 16);
        int ascent = (int16_t)LOAD_BE16(st + 18);
        uint32_t rowbytes = (uint32_t)LOAD_BE16(st + 24) * 2u;
        const uint8_t *bits = st + 26;
        const uint8_t *loct = st + 26 + (size_t)rowbytes * (size_t)height;
        const uint8_t *owt = st + 16 + (size_t)owtloc * 2;
        int nglyph = last - first + 1; // owTable/locTable index of the missing glyph
        // Bounds: bitImage + both tables (incl. the missing glyph's end column)
        // must lie inside the cached strike bytes.
        bool sane = first >= 0 && last >= first && height > 0 && rowbytes > 0 &&
                    26 + rowbytes * (size_t)height + (size_t)(nglyph + 2) * 2 <= p->qd.text.cur_strike_size &&
                    16 + (size_t)owtloc * 2 + (size_t)(nglyph + 1) * 2 <= p->qd.text.cur_strike_size;
        if (!sane) {
            LOG_OBJ(
                p->card->object, 0,
                "8*24 GC QD: opText: cached strike fails sanity (first %d last %d h %d rb %u size %u) — run dropped",
                first, last, height, rowbytes, p->qd.text.cur_strike_size);
        } else {
            if (p->qd.text.font_info[6] || p->qd.text.font_info[7])
                LOG_OBJ(p->card->object, 1,
                        "8*24 GC QD: opText: on-card style synthesis (bold/italic) not modelled — drawn plain");
            int top = p->qd.draw.pen_y - ascent;
            gc_cursor_shield(p, top, (acc >> 16) + kern - widMax, top + height, (accEnd >> 16) + kern + 2 * widMax);
            if ((p->qd.draw.mode & 0x27) == 0) {
                // Copy-class text: the ROM renders the run into a buffer and
                // blits the measured box, so [pen, pen+advance) ×
                // [pen−ascent, +fRectHeight) is painted BACKGROUND before the
                // ink lands — erasing what was there (the General cdev's
                // ticking clock repaints its seconds digits this way).
                for (int row = 0; row < height; row++)
                    for (int ex = acc >> 16; ex < (accEnd >> 16); ex++)
                        gc_px(p, ex, top + row, 0);
            }
            for (int i = 0; i < len; i++) {
                uint8_t c = p->dram[off + 0x10 + (uint32_t)i];
                int idx = (c >= first && c <= last) ? c - first : nglyph;
                uint16_t ow = LOAD_BE16(owt + (size_t)idx * 2);
                if (ow == 0xFFFF && idx != nglyph) {
                    idx = nglyph;
                    ow = LOAD_BE16(owt + (size_t)idx * 2);
                }
                if (ow != 0xFFFF) {
                    int goff = ow >> 8; // left-side bearing (with kernMax)
                    int c0 = LOAD_BE16(loct + (size_t)idx * 2);
                    int c1 = LOAD_BE16(loct + (size_t)idx * 2 + 2);
                    int left = (acc >> 16) + kern + goff;
                    if (c1 > c0 && (uint32_t)c1 <= rowbytes * 8u) {
                        for (int row = 0; row < height; row++) {
                            const uint8_t *rb = bits + (size_t)row * rowbytes;
                            for (int col = c0; col < c1; col++)
                                if (rb[col >> 3] & (0x80u >> (col & 7)))
                                    gc_px(p, left + (col - c0), top + row, 1);
                        }
                    }
                }
                acc += (int32_t)LOAD_BE32(p->qd.text.cur_wt + (size_t)c * 4);
            }
            p->qd.draw_count++;
        }
    } else if (len > 0 && rawAdv != 0) {
        LOG_OBJ(p->card->object, 0, "8*24 GC QD: opText with no cached font — run dropped");
    }
    // Mirror the host's eager pen advance in the card pen (0xE830-0xE848).
    p->qd.draw.pen_x = (int16_t)(accEnd >> 16);
    p->qd.draw.pen_hfrac = (uint16_t)(accEnd & 0xFFFF);
}

// Reset the interpreter's per-cycle state to QuickDraw defaults at the start of
// a drawing cycle (a fresh queue buffer / a new accepted port).  State opcodes
// in the stream then set the live values; clip only ever narrows from full.
void gc824_reset_draw_state(display_card_824gc_priv_t *p) {
    p->qd.draw.align_x = 0;
    p->qd.draw.align_y = 0;
    gc_clip_reset(p); // all-drawable; opClipRgn/opVisRgn replace into it
    p->qd.clip.cliprgn_len = 0;
    p->qd.clip.visrgn_len = 0;
    // Default port colours as PIXEL VALUES for the screen depth: black fg,
    // white bg (1 bpp: 1/0; 8 bpp standard CLUT: $FF/$00; 16 bpp direct:
    // $0000/$7FFF; 32 bpp direct: $000000/$FFFFFF).
    p->qd.draw.fg = (p->display.format == PIXEL_8BPP)         ? 0xFFu
                    : (p->display.format == PIXEL_32BPP_XRGB) ? 0u
                    : (p->display.format == PIXEL_16BPP_555)  ? 0u
                                                              : 1u;
    p->qd.draw.bg = (p->display.format == PIXEL_32BPP_XRGB)  ? 0x00FFFFFFu
                    : (p->display.format == PIXEL_16BPP_555) ? 0x7FFFu
                                                             : 0u;
    // Default hilite = the architectural low-mem HiliteRGB ($0DA0, 3 words) —
    // what an old-style port uses when no op $70 arrives.
    p->qd.draw.hilite = gc_resolve_rgb(p, memory_debug_read_uint16(0x0DA0), memory_debug_read_uint16(0x0DA2),
                                       memory_debug_read_uint16(0x0DA4));
    // Old-port arithmetic defaults: blend weight = 50% gray $7FFF (addPin pins
    // to white, subPin to black — mode-specific fallbacks in gc_px_arith when
    // the weight is the default).
    p->qd.draw.op_rgb[0] = p->qd.draw.op_rgb[1] = p->qd.draw.op_rgb[2] = 0x7FFF;
    p->qd.draw.pen_hfrac = 0x8000; // pnLocHFrac default (a half pixel)
    p->qd.draw.pat_slot = 1;
    memset(p->qd.draw.pat, 0, sizeof(p->qd.draw.pat));
    memset(p->qd.draw.pat_kind, 0, sizeof(p->qd.draw.pat_kind));
}
