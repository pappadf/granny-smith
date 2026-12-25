// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// voodoo2_raster.c
// The Voodoo2's software rasteriser — the normative backend behind the
// seam in voodoo2_raster.h — and the backends that decide WHERE it
// runs (inline, or on a worker thread).
//
// This translation unit deliberately does not include the card's
// definition: everything the pipeline reads arrives in a
// v2_draw_state_t snapshot, everything it writes lives in the
// v2_target_t it owns.  A function here that wanted a live register
// could not get one — which is the rule "the worker must never read
// live card state" enforced by the linker rather than by discipline.
//
// Register truth: 3dfx, *Voodoo2 Graphics Specification* rev 1.16 —
// cited "[V2 p.N]"; the fill convention is the Glide guide's (pixel
// centres, top-left; see the walker below and voodoo2.md).  The
// per-pixel semantics here are exactly the milestone-3c walker's; every
// rung of the walker-optimization ladder (voodoo2.md) is bit-exact
// against it by construction, and the goldens are the oracle.

#include "voodoo2_raster.h"
#include "raster_float.h"
#include "voodoo2_gpu.h"
#include "voodoo2_raster_priv.h"

#include "display.h"
#include "log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The thread backend builds everywhere the core builds: native pthreads,
// and Emscripten's pthreads-on-Web-Workers.  The wasm link deliberately
// preallocates NO worker pool: a pool (-sPTHREAD_POOL_SIZE) made the
// browser's startup ready gate flaky in CI whether or not main() waited
// for it, while on-demand creation is the path the build always used
// for its own proxied main thread — the creator here is a pthread, the
// browser's main thread spawns the Worker asynchronously, and the first
// fence simply waits on the queue until it is running.  A build can leave
// it out entirely with -DGS_RASTER_THREAD_BACKEND=0 (EXTRA_CFLAGS): no
// pthread code is compiled, raster=thread falls back to the walker
// with a log line, and the default backend becomes the walker.  The
// ring, the worker and the knob are the shared raster queue's
// (raster_queue.h).
#include "raster_queue.h"

LOG_USE_CLASS(voodoo2);

// V2_FB_MASK and the always_inline leaf helpers (the precedent is the
// PPC decoder's +34% from the same attribute: -O2 across a TU this size
// otherwise leaves call boundaries in the hottest loop of the emulator)
// live in voodoo2_raster_priv.h, shared with the WebGPU translator.

// One pixel's state entering the back half of the pipeline.
typedef struct v2_pix {
    int32_t x, y; // screen pixel (top-left origin)
    uint32_t r, g, b, a; // clamped/wrapped 8-bit iterated colour
    uint32_t z16; // clamped 16-bit Z
    int64_t z_raw, w_raw; // unclamped iterators (float depth, fog)
    uint32_t w8; // clamped W byte for the ACU/fog
    uint32_t tex_argb; // TMU0 chain output (0 when texture disabled)
    uint32_t dst_buf; // the colour buffer the pixel is stored to (0 front, 1 back)
} v2_pix_t;

// ============================================================
// The pixel-provenance watch and the walker cross-check
// ============================================================
// Both are the card's own, in its target (tgt->watch[], tgt->xcheck):
// the watch's pixels come and go through <bridge>.slot[N].card.watch
// (voodoo2.c), the cross-check is pci_option xcheck=on, read at create.
//
// NEITHER COSTS THE NORMAL WALK ANYTHING.  Every walker function that
// carries an instrument is written once over a constant `dbg` and
// compiled twice: the _plain copy (dbg false: the instrument code is not
// there) and the _dbg copy.  The backend picks the instrumented executor
// only while an instrument is on (V2_BACKEND_SW_DEBUG, the worker's
// v2_worker_exec_dbg), so with both off the walker runs no watch or
// cross-check test at all -- per pixel, per span or per command.
//
// The watch (trace instrument): every colour-buffer store to a watched
// pixel is logged, and the pixel pipe arms tgt->watch_now for it so the
// texel fetches that shade it can identify themselves.  It needs the
// synchronous walker (the instrument logs from inside the executor):
// a thread backend refuses to start while it is armed.
//
// The cross-check: the soak run for the dataflow rungs of the
// walker-optimization ladder (TMU skip, incremental; voodoo2.md) —
// every shortcut is recomputed the long way and a mismatch aborts.
// Release builds keep the code, so the soak runs the exact binary that
// ships, on whichever walker backend the boot picks.

// The cross-check's failure: loud, with both values, then abort — a
// soak run that disagrees is a finding, not a warning.
static void v2_xcheck_fail(const char *what, uint64_t fast, uint64_t slow) {
    LOG(0, "xcheck: %s differs — shortcut %llX, reference %llX", what, (unsigned long long)fast,
        (unsigned long long)slow);
    abort();
}

bool v2_raster_watch_armed(const v2_target_t *tgt) {
    return tgt->n_watch > 0;
}

// The watch entry for pixel (x, y), or NULL (the instrumented walker only).
static v2_watch_px_t *v2_watch_find(v2_target_t *tgt, int32_t x, int32_t y) {
    for (int i = 0; i < tgt->n_watch; i++)
        if (tgt->watch[i].x == x && tgt->watch[i].y == y)
            return &tgt->watch[i];
    return NULL;
}

// A colour-buffer store to a watched pixel: count it and log it with the
// state that shaded it — the tool that traces one wrong pixel back to its
// texture.
static void __attribute__((cold, noinline)) v2_watch_store(const v2_draw_state_t *st, v2_target_t *tgt, uint32_t buffer,
                                                           int32_t x, int32_t y, uint16_t px) {
    v2_watch_px_t *w = buffer <= 1u ? v2_watch_find(tgt, x, y) : NULL;
    if (!w)
        return;
    w->hits++;
    LOG(V2_LOG_WATCH, "watch #%d (%d,%d) buf %u px %04X fbzcp=%08X fbz=%08X alpha=%08X t0mode=%08X t0base=%08X", w->id,
        x, y, buffer, px, st->fcp, st->fbz, st->amode, st->tmu[0].mode, st->tmu[0].texbase);
}

// ============================================================
// Framebuffer addressing
// ============================================================

// v2_fb_addr: voodoo2_raster_priv.h.

// 16-bit raw framebuffer access at a physical (buffer, x, y).
V2_INLINE uint16_t v2_fb_load(const v2_draw_state_t *st, const v2_target_t *tgt, uint32_t buffer, int32_t x,
                              int32_t y) {
    uint32_t at = v2_fb_addr(st, buffer, (uint32_t)x, (uint32_t)y);
    return (uint16_t)(tgt->fb[at] | ((uint16_t)tgt->fb[(at + 1u) & V2_FB_MASK] << 8));
}

V2_INLINE void v2_fb_store(const v2_draw_state_t *st, v2_target_t *tgt, uint32_t buffer, int32_t x, int32_t y,
                           uint16_t px, const bool dbg) {
    if (dbg) // the watch sees every store (the _dbg walker only)
        v2_watch_store(st, tgt, buffer, x, y, px);
    uint32_t at = v2_fb_addr(st, buffer, (uint32_t)x, (uint32_t)y);
    tgt->fb[at] = (uint8_t)px;
    tgt->fb[(at + 1u) & V2_FB_MASK] = (uint8_t)(px >> 8);
}

// ============================================================
// Texture memory
// ============================================================

// v2_texel_addr: voodoo2_raster_priv.h.

// A texture-aperture write [V2 p.119].  The PCI address is a FIELD
// ENCODING, not a byte address: {TREX[22:21], LOD[20:17], T[16:9],
// S[8:2], 0[1:0]} — two 16-bit or four 8-bit texels per 32-bit write,
// with S right-aligned to bit 2 and T to bit 9 for smaller maps.
//
// `dis` holds byte-lane disables (bit n = lane n, 1 = not written) for a
// packet-5 partial word; they travel with their bytes through the swizzle
// and the word swap.
static void v2_tex_write(const v2_draw_state_t *st, v2_target_t *tgt, uint32_t off, uint32_t le_value, uint32_t dis) {
    int tmu = (off >> 21) & 3u;
    if (tmu >= V2_RASTER_TMUS)
        tmu &= 1; // only two Bruces are populated; the third select aliases
    const v2_tmu_state_t *tm = &st->tmu[tmu];
    // tLOD[25]/[26]: the texture path's own swizzle and word swap, in
    // that order (swizzle first — V2 p.83).
    if (tm->tlod & (1u << 25)) {
        le_value = __builtin_bswap32(le_value);
        dis = ((dis & 1u) << 3) | ((dis & 2u) << 1) | ((dis & 4u) >> 1) | ((dis & 8u) >> 3);
    }
    if (tm->tlod & (1u << 26)) {
        le_value = (le_value >> 16) | (le_value << 16);
        dis = ((dis & 3u) << 2) | ((dis >> 2) & 3u);
    }
    uint32_t lod = (off >> 17) & 0xFu;
    if (lod >= V2_RASTER_LODS)
        lod = V2_RASTER_LODS - 1u; // the address field can name levels past the chain
    uint32_t t = (off >> 9) & 0xFFu;
    uint8_t *ram = tgt->tex[tmu];
    uint32_t mask = tm->mask;
    uint32_t w = tm->lod_w[lod];
    if (!tm->is8) {
        // Two 16-bit texels: S[0] from the halves, S[7:1] from bits 8:2.
        uint32_t s0 = ((off >> 2) & 0x7Fu) << 1;
        for (uint32_t half = 0; half < 2u; half++) {
            uint32_t s = s0 + half;
            if (s >= w)
                continue; // narrow maps inhibit the upper texels
            uint32_t at = v2_texel_addr(tm, (int)lod, s, t) & mask;
            uint16_t px = (uint16_t)(le_value >> (16u * half));
            if (!(dis & (1u << (2u * half))))
                ram[at] = (uint8_t)px;
            if (!(dis & (2u << (2u * half))))
                ram[(at + 1u) & mask] = (uint8_t)(px >> 8);
        }
    } else if (tm->mode & (1u << 31)) {
        // seq_8_downld (textureMode[31]): four sequential 8-bit texels
        // per word packed CONTIGUOUSLY — S[8:2] decodes from address
        // bits 8:2, unlike the legacy even-address mode below where
        // each word occupies an 8-byte slot (S from bits 8:3).  The
        // vendor's download code switches its address shift between
        // the two modes (sh=2 vs sh=3) [Glide-src gtexdl.c].  Decoding
        // seq-8 with the legacy shift makes every second word of a row
        // overwrite the previous one: half of each 8-bit texture stale
        // — Quake's LIGHTMAP atlases (I8, uploaded seq-8 by the Mac
        // driver) came out shredded, surfaces went near-black under
        // their broken lightmaps, while all 16-bit textures stayed
        // fine.
        uint32_t s0 = ((off >> 2) & 0x7Fu) << 2;
        for (uint32_t i = 0; i < 4u; i++) {
            uint32_t s = s0 + i;
            if (s >= w || (dis & (1u << i)))
                continue;
            ram[v2_texel_addr(tm, (int)lod, s, t) & mask] = (uint8_t)(le_value >> (8u * i));
        }
    } else {
        // Even-address 8-bit download: four texels, S[1:0] from the
        // byte lanes and S[7:2] from bits 8:3 (s[1] forced 0 in the
        // encoding — V2 p.119).
        uint32_t s0 = ((off >> 3) & 0x3Fu) << 2;
        for (uint32_t i = 0; i < 4u; i++) {
            uint32_t s = s0 + i;
            if (s >= w || (dis & (1u << i)))
                continue;
            ram[v2_texel_addr(tm, (int)lod, s, t) & mask] = (uint8_t)(le_value >> (8u * i));
        }
    }
}

// --- NCC / palette decode ---------------------------------------------------

// Decompress one 8-bit YIQ (4-2-2) texel through the selected NCC table
// [V2 §5.92]: Y indexes the 16-entry Y ramp, I and Q index four 9-bit
// signed RGB deltas each; sum and clamp.
static uint32_t v2_ncc_decode(const v2_target_t *tgt, int tmu, int table, uint8_t texel) {
    const uint32_t *n = tgt->ncc[tmu][table];
    uint32_t y = (texel >> 4) & 0xFu;
    uint32_t i = (texel >> 2) & 0x3u;
    uint32_t q = texel & 0x3u;
    int32_t yv = (int32_t)((n[y >> 2] >> (8u * (y & 3u))) & 0xFFu);
    // I/Q entries: {r[8:0], g[8:0], b[8:0]} in 26:0, 9-bit signed each.
    int32_t ir = (int32_t)((n[4 + i] >> 18) & 0x1FFu) << 23 >> 23;
    int32_t ig = (int32_t)((n[4 + i] >> 9) & 0x1FFu) << 23 >> 23;
    int32_t ib = (int32_t)(n[4 + i] & 0x1FFu) << 23 >> 23;
    int32_t qr = (int32_t)((n[8 + q] >> 18) & 0x1FFu) << 23 >> 23;
    int32_t qg = (int32_t)((n[8 + q] >> 9) & 0x1FFu) << 23 >> 23;
    int32_t qb = (int32_t)(n[8 + q] & 0x1FFu) << 23 >> 23;
    int32_t r = yv + ir + qr, g = yv + ig + qg, b = yv + ib + qb;
    r = r < 0 ? 0 : (r > 255 ? 255 : r);
    g = g < 0 ? 0 : (g > 255 ? 255 : g);
    b = b < 0 ? 0 : (b > 255 ? 255 : b);
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

// Expand one raw texel to 32-bit ARGB per the tformat table (V2 p.81).
// Format 10's green expansion is printed there as {g[5:0], r[5:4]} —
// resolved as the obvious typo for {g[5:0], g[5:4]}.
uint32_t v2_texel_expand(const v2_tmu_state_t *tm, const v2_target_t *tgt, int tmu, uint32_t raw) {
    uint32_t fmt = tm->fmt;
    int table = tm->ncc_table;
    uint32_t a, r, g, b, p;
    switch (fmt) {
    case 0: // 8-bit RGB 3-3-2
        r = (raw >> 5) & 7u;
        g = (raw >> 2) & 7u;
        b = raw & 3u;
        return 0xFF000000u | (((r << 5) | (r << 2) | (r >> 1)) << 16) | (((g << 5) | (g << 2) | (g >> 1)) << 8) |
               (b << 6) | (b << 4) | (b << 2) | b;
    case 1: // 8-bit YIQ
        return 0xFF000000u | v2_ncc_decode(tgt, tmu, table, (uint8_t)raw);
    case 2: // 8-bit alpha
        return (raw << 24) | (raw << 16) | (raw << 8) | raw;
    case 3: // 8-bit intensity
        return 0xFF000000u | (raw << 16) | (raw << 8) | raw;
    case 4: // 8-bit alpha-intensity 4-4
        a = (raw >> 4) & 0xFu;
        g = raw & 0xFu;
        a = (a << 4) | a;
        g = (g << 4) | g;
        return (a << 24) | (g << 16) | (g << 8) | g;
    case 5: // 8-bit palette to RGB
        return 0xFF000000u | (tgt->palette[tmu][raw & 0xFFu] & 0xFFFFFFu);
    case 6: { // 8-bit palette to RGBA (the P6 bit-slicing of V2 p.81)
        p = tgt->palette[tmu][raw & 0xFFu];
        uint32_t pr = (p >> 16) & 0xFFu, pg = (p >> 8) & 0xFFu, pb = p & 0xFFu;
        a = ((pr >> 2) << 2) | (pr >> 6);
        r = ((pr & 3u) << 6) | ((pg >> 4) << 2) | (pr & 3u);
        g = ((pg & 0xFu) << 4) | ((pb >> 6) << 2) | ((pg >> 2) & 3u);
        b = ((pb & 0x3Fu) << 2) | ((pb >> 4) & 3u);
        return (a << 24) | (r << 16) | (g << 8) | b;
    }
    case 8: // 16-bit ARGB 8-3-3-2
        a = (raw >> 8) & 0xFFu;
        r = (raw >> 5) & 7u;
        g = (raw >> 2) & 7u;
        b = raw & 3u;
        return (a << 24) | (((r << 5) | (r << 2) | (r >> 1)) << 16) | (((g << 5) | (g << 2) | (g >> 1)) << 8) |
               (b << 6) | (b << 4) | (b << 2) | b;
    case 9: // 16-bit AYIQ
        return ((raw >> 8) << 24) | v2_ncc_decode(tgt, tmu, table, (uint8_t)raw);
    case 10: // 16-bit RGB 5-6-5
        r = (raw >> 11) & 0x1Fu;
        g = (raw >> 5) & 0x3Fu;
        b = raw & 0x1Fu;
        return 0xFF000000u | ((uint32_t)display_expand5(r) << 16) | ((uint32_t)display_expand6(g) << 8) |
               display_expand5(b);
    case 11: // 16-bit ARGB 1-5-5-5
        a = (raw >> 15) ? 0xFFu : 0u;
        r = (raw >> 10) & 0x1Fu;
        g = (raw >> 5) & 0x1Fu;
        b = raw & 0x1Fu;
        return (a << 24) | ((uint32_t)display_expand5(r) << 16) | ((uint32_t)display_expand5(g) << 8) |
               display_expand5(b);
    case 12: // 16-bit ARGB 4-4-4-4
        a = (raw >> 12) & 0xFu;
        r = (raw >> 8) & 0xFu;
        g = (raw >> 4) & 0xFu;
        b = raw & 0xFu;
        return (((a << 4) | a) << 24) | (((r << 4) | r) << 16) | (((g << 4) | g) << 8) | (b << 4) | b;
    case 13: // 16-bit alpha-intensity 8-8
        a = (raw >> 8) & 0xFFu;
        g = raw & 0xFFu;
        return (a << 24) | (g << 16) | (g << 8) | g;
    case 14: // 16-bit alpha-palette 8-8
        return (((raw >> 8) & 0xFFu) << 24) | (tgt->palette[tmu][raw & 0xFFu] & 0xFFFFFFu);
    default: // 7, 15: reserved — deterministically opaque black
        return 0xFF000000u;
    }
}

// v2_tex_coord, v2_texel_raw: voodoo2_raster_priv.h.

// The expansion cache for the 8-bit formats: 256 entries built by the
// normative v2_texel_expand whenever the (format, NCC select, palette/
// NCC generation) key changes — exact by construction, and the palette
// and YIQ decodes leave the per-texel path.
const uint32_t *v2_expand_lut(const v2_tmu_state_t *tm, v2_target_t *tgt, int tmu) {
    uint32_t key = 1u | ((uint32_t)tm->fmt << 1) | ((uint32_t)tm->ncc_table << 5) | (tgt->pal_gen[tmu] << 8);
    if (tgt->lut_key[tmu] != key) {
        for (uint32_t raw = 0; raw < 256u; raw++)
            tgt->lut[tmu][raw] = v2_texel_expand(tm, tgt, tmu, raw);
        tgt->lut_key[tmu] = key;
    }
    return tgt->lut[tmu];
}

// Exact powers of two: s * s_pow2neg[lod] == ldexp(s, -lod) bit for bit
// (scaling by a power of two is exact in IEEE double; the texel
// coordinates never approach the subnormal range).
static const double s_pow2neg[V2_RASTER_LODS] = {1.0,      1.0 / 2,  1.0 / 4,   1.0 / 8,   1.0 / 16,
                                                 1.0 / 32, 1.0 / 64, 1.0 / 128, 1.0 / 256, 1.0 / 512};

// Sample one TMU at texel-space (s,t) — point or bilinear per the
// filter bits and whether the LOD clamped to lodmin.  The bilinear
// footprint clamps/wraps each coordinate once and fetches the 2x2
// block through the expansion cache for 8-bit formats.
V2_INLINE uint32_t v2_tmu_sample_t(const v2_tmu_state_t *tm, v2_target_t *tgt, int tmu, double s, double t, int lod,
                                   bool magnify, const bool dbg) {
    bool bilinear = magnify ? tm->bilin_mag : tm->bilin_min;
    s *= s_pow2neg[lod];
    t *= s_pow2neg[lod];
    uint32_t w = tm->lod_w[lod], h = tm->lod_h[lod];
    const uint32_t *lut = tm->is8 ? v2_expand_lut(tm, tgt, tmu) : NULL;
    if (!bilinear) {
        int32_t si = (int32_t)raster_f2i64(floor(s)), ti = (int32_t)raster_f2i64(floor(t));
        uint32_t sa = v2_tex_coord(si, w, tm->clamp_s), ta = v2_tex_coord(ti, h, tm->clamp_t);
        uint32_t raw = v2_texel_raw(tm, tgt, tmu, lod, sa, ta);
        uint32_t argb = lut ? lut[raw] : v2_texel_expand(tm, tgt, tmu, raw);
        if (dbg && tgt->watch_now)
            LOG(V2_LOG_WATCH, "watch texel tmu%d lod%d (s,t)=(%d,%d) addr %06X lodbase %06X raw %04X argb %08X", tmu,
                lod, (int)sa, (int)ta, v2_texel_addr(tm, lod, sa, ta), tm->lod_base[lod], raw, argb);
        return argb;
    }
    // Bilinear: the four closest texels blended by the fractions of the
    // sample point relative to texel centres.
    // One floor per axis in 24.8: floor((s - 0.5) * 256) carries the
    // texel index in its high bits and the truncated 8-bit fraction in
    // its low byte — the same values as floor() plus (fs - s0) * 256,
    // since scaling by a power of two is exact.
    int64_t s8 = raster_f2i64(floor((s - 0.5) * 256.0)), t8 = raster_f2i64(floor((t - 0.5) * 256.0));
    int32_t s0 = (int32_t)(s8 >> 8), t0 = (int32_t)(t8 >> 8);
    uint32_t frac_s = (uint32_t)s8 & 0xFFu;
    uint32_t frac_t = (uint32_t)t8 & 0xFFu;
    uint32_t sa = v2_tex_coord(s0, w, tm->clamp_s), sb = v2_tex_coord(s0 + 1, w, tm->clamp_s);
    uint32_t ta = v2_tex_coord(t0, h, tm->clamp_t), tb = v2_tex_coord(t0 + 1, h, tm->clamp_t);
    uint32_t r00 = v2_texel_raw(tm, tgt, tmu, lod, sa, ta), r10 = v2_texel_raw(tm, tgt, tmu, lod, sb, ta);
    uint32_t r01 = v2_texel_raw(tm, tgt, tmu, lod, sa, tb), r11 = v2_texel_raw(tm, tgt, tmu, lod, sb, tb);
    uint32_t c00, c10, c01, c11;
    if (lut) {
        c00 = lut[r00];
        c10 = lut[r10];
        c01 = lut[r01];
        c11 = lut[r11];
    } else {
        c00 = v2_texel_expand(tm, tgt, tmu, r00);
        c10 = v2_texel_expand(tm, tgt, tmu, r10);
        c01 = v2_texel_expand(tm, tgt, tmu, r01);
        c11 = v2_texel_expand(tm, tgt, tmu, r11);
    }
    if (dbg && tgt->watch_now) {
        LOG(V2_LOG_WATCH, "watch texel tmu%d lod%d (s,t)=(%d,%d) addr %06X lodbase %06X raw %04X argb %08X", tmu, lod,
            (int)sa, (int)ta, v2_texel_addr(tm, lod, sa, ta), tm->lod_base[lod], r00, c00);
        LOG(V2_LOG_WATCH, "watch texel tmu%d lod%d (s,t)=(%d,%d) addr %06X lodbase %06X raw %04X argb %08X", tmu, lod,
            (int)sb, (int)ta, v2_texel_addr(tm, lod, sb, ta), tm->lod_base[lod], r10, c10);
        LOG(V2_LOG_WATCH, "watch texel tmu%d lod%d (s,t)=(%d,%d) addr %06X lodbase %06X raw %04X argb %08X", tmu, lod,
            (int)sa, (int)tb, v2_texel_addr(tm, lod, sa, tb), tm->lod_base[lod], r01, c01);
        LOG(V2_LOG_WATCH, "watch texel tmu%d lod%d (s,t)=(%d,%d) addr %06X lodbase %06X raw %04X argb %08X", tmu, lod,
            (int)sb, (int)tb, v2_texel_addr(tm, lod, sb, tb), tm->lod_base[lod], r11, c11);
    }
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        uint32_t a = (c00 >> sh) & 0xFFu, bch = (c10 >> sh) & 0xFFu;
        uint32_t c = (c01 >> sh) & 0xFFu, d = (c11 >> sh) & 0xFFu;
        uint32_t top = (a * (256u - frac_s) + bch * frac_s) >> 8;
        uint32_t bot = (c * (256u - frac_s) + d * frac_s) >> 8;
        out |= (((top * (256u - frac_t) + bot * frac_t) >> 8) & 0xFFu) << sh;
    }
    return out;
}
// The two copies (see "The pixel-provenance watch" above).
static uint32_t v2_tmu_sample_plain(const v2_tmu_state_t *tm, v2_target_t *tgt, int tmu, double s, double t, int lod,
                                    bool magnify) {
    return v2_tmu_sample_t(tm, tgt, tmu, s, t, lod, magnify, false);
}
static uint32_t v2_tmu_sample_dbg(const v2_tmu_state_t *tm, v2_target_t *tgt, int tmu, double s, double t, int lod,
                                  bool magnify) {
    return v2_tmu_sample_t(tm, tgt, tmu, s, t, lod, magnify, true);
}

// ============================================================
// The pixel pipeline — the fixed order of V2 p.15
// ============================================================
// texture (TMU1 -> TMU0) -> chroma -> colour/alpha combine -> fog ->
// alpha test -> depth test -> alpha blend -> dither -> write masks.
// All combine units share one 9x9 multiply shape (V2 pp.37-39, p.82):
// truncate, no rounding, clamp 0-$FF.

// The shared combine-unit shape: ((other - sub) * factor) >> 8 + add,
// clamped, optionally inverted.  factor = reverse ? m+1 : 256-m — the
// diagrams' XOR-with-NOT-reverse plus one.
V2_INLINE uint32_t v2_combine(uint32_t other, uint32_t local, uint32_t m, uint32_t ctl_bits, uint32_t add_val) {
    bool zero_other = ctl_bits & 1u;
    bool sub_local = ctl_bits & 2u;
    bool reverse = ctl_bits & 4u;
    bool invert = ctl_bits & 8u;
    int32_t acc = (int32_t)(zero_other ? 0u : other) - (int32_t)(sub_local ? local : 0u);
    uint32_t f = (reverse ? m : (m ^ 0xFFu)) + 1u;
    int32_t o = ((acc * (int32_t)f) >> 8) + (int32_t)add_val;
    o = o < 0 ? 0 : (o > 255 ? 255 : o);
    return invert ? ((uint32_t)o ^ 0xFFu) : (uint32_t)o;
}

// Ordered-dither matrices (fbzMode[8]/[11]): the classic Bayer orders.
// The 4x4 one is attested — the fog unit's dither matrix on V2 p.42,
// bit3 = y0^x0, bit2 = y0, bit1 = y1^x1, bit0 = y1, is exactly this
// table.  The colour threshold rule below is CHOSEN (documented in
// voodoo2.md's divergence list): threshold on the truncated remainder,
// monotonic and mean-preserving.
static const uint8_t v2_dither4[4][4] = {
    {0,  8,  2,  10},
    {12, 4,  14, 6 },
    {3,  11, 1,  9 },
    {15, 7,  13, 5 }
};
static const uint8_t v2_dither2[2][2] = {
    {0, 2},
    {3, 1}
};

// The dither rule tabulated: s_dith5[d][v] = (v*31 + 15*d) / 255 and
// s_dith6[d][v] = (v*63 + 13*d) / 255 for every threshold d (0..15) and
// channel value v — built once from the SAME expressions, so the table
// is exact by construction and the two integer divisions leave the
// per-pixel path.
static uint8_t s_dith5[16][256];
static uint8_t s_dith6[16][256];

static void v2_dither_tables_init(void) {
    static bool ready;
    if (ready)
        return;
    for (uint32_t d = 0; d < 16u; d++) {
        for (uint32_t v = 0; v < 256u; v++) {
            s_dith5[d][v] = (uint8_t)((v * 31u + 15u * d) / 255u);
            s_dith6[d][v] = (uint8_t)((v * 63u + 13u * d) / 255u);
        }
    }
    ready = true;
}

V2_INLINE uint16_t v2_pack565(const v2_draw_state_t *st, int32_t x, int32_t y, uint32_t r, uint32_t g, uint32_t b) {
    uint32_t r5, g6, b5;
    if (st->fbz & 0x100u) { // dithering enabled
        // Linear-rescale ordered dither (the threshold rule is CHOSEN —
        // voodoo2.md's divergence list; the 4x4 matrix is V2 p.42's).
        // The rule must keep the SUM over one 4x4 tile strictly
        // increasing in the input value with no plateau at either end:
        // Glide calibrates its un-dither tables by rendering each of
        // the 256 values and requiring the 4x4 pixel sums to be UNIQUE
        // (initSumTables' "non-unique r_sum" check), so a dither that
        // saturates early fails the real driver's own self-test.
        // The threshold multipliers (15 for the 5-bit channels, 13 for
        // the 6-bit green) are the values for which the whole property
        // set holds over all 256 inputs — verified exhaustively: unique
        // strictly-increasing tile sums, 0 maps to all-0, 255 to
        // all-max.
        uint32_t d = (st->fbz & 0x800u) ? v2_dither2[y & 1][x & 1] * 4u : v2_dither4[y & 3][x & 3];
        r5 = s_dith5[d][r & 0xFFu];
        g6 = s_dith6[d][g & 0xFFu];
        b5 = s_dith5[d][b & 0xFFu];
    } else {
        r5 = r >> 3;
        g6 = g >> 2;
        b5 = b >> 3;
    }
    return (uint16_t)((r5 << 11) | (g6 << 5) | b5);
}

// The 4.12 floating-point form of a 16.32 iterator value (V2 p.48
// diagram): exponent = leading zeros of bits 31:16, mantissa the 12 bits
// below the leading one taken from bits 30:16 (lower bits are not used),
// stored inverted so integer comparisons keep their sense.  Returned as
// the depth adder sees it, carry-in included: 0 on underflow (a value
// >= 1.0 or negative, bits 47:32 nonzero — the adder's {1,1,$FFFF} + 1
// wraps to 0), $FFFF for a value below 2^-16 (mantissa 1, exponent $F,
// plus the carry), else the 16-bit code + 1.  Callers clamp to $FFFF.
V2_INLINE int32_t v2_wfloat(uint64_t v48) {
    if ((v48 >> 32) & 0xFFFFu)
        return 0;
    uint32_t f = (uint32_t)(v48 >> 16) & 0xFFFFu;
    if (!f)
        return 0xFFFE + 1;
    int e = __builtin_clz(f) - 16; // find_first_one over bits 31:16
    uint32_t mant = ((f << e) >> 3) & 0xFFFu;
    return (int32_t)(((uint32_t)e << 12) | (~mant & 0xFFFu)) + 1;
}

// The W iterator (2.30, sign-extended) as the chip's 16.32 value.
V2_INLINE uint64_t v2_w48(int64_t w_raw) {
    return ((uint64_t)w_raw << 2) & 0xFFFFFFFFFFFFull;
}

// The Z iterator for floating-point Z-buffering (fbzMode[21]): its 32
// bits "treated as a 4.28 value", lined up with the 16.32 W term.
V2_INLINE uint64_t v2_z48(int64_t z_raw) {
    return (uint64_t)(uint32_t)z_raw << 4;
}

// One alpha-blend factor (V2 §5.19.2), per channel where needed.
V2_INLINE uint32_t v2_blend_factor(uint32_t code, bool is_src, uint32_t src_a, uint32_t dst_a, uint32_t other_c,
                                   uint32_t prefog_c) {
    switch (code) {
    case 0x0:
        return 0;
    case 0x1:
        return src_a;
    case 0x2:
        return other_c; // "color": dst colour as src factor, src as dst
    case 0x3:
        return dst_a;
    case 0x4:
        return 255;
    case 0x5:
        return 255u - src_a;
    case 0x6:
        return 255u - other_c;
    case 0x7:
        return 255u - dst_a;
    case 0xF:
        // src: alpha-saturate; dst: colour before fog.
        return is_src ? (src_a < 255u - dst_a ? src_a : 255u - dst_a) : prefog_c;
    default:
        return 0;
    }
}

// factor multiply with the 255->256 promotion so AONE is exact.
V2_INLINE uint32_t v2_blend_mul(uint32_t c, uint32_t f) {
    return (c * (f + (f >> 7))) >> 8;
}

// The back half of the pipeline for one pixel.  Returns true if the
// pixel was written.  The caller has already applied clipping and
// computed the iterated values and the texture chain.
V2_INLINE bool v2_pixel_pipe_t(const v2_draw_state_t *st, v2_target_t *tgt, v2_pix_t *p, const bool dbg) {
    if (dbg)
        tgt->watch_now = v2_watch_find(tgt, p->x, p->y) != NULL;
    uint32_t fbz = st->fbz;
    uint32_t fcp = st->fcp;
    uint32_t amode = st->amode;

    tgt->pixels_in = (tgt->pixels_in + 1u) & 0xFFFFFFu;

    // Stipple (fbzMode[2]): rotate mode uses and rotates bit 31; pattern
    // mode indexes the 4x8 pattern by <x,y> (V2 p.47).
    if (fbz & 4u) {
        bool masked;
        if (fbz & 0x1000u) { // pattern mode
            uint32_t row = (tgt->stipple >> (8u * (p->y & 3))) & 0xFFu;
            masked = !((row >> (7 - (p->x & 7))) & 1u);
        } else {
            masked = !(tgt->stipple >> 31);
            tgt->stipple = (tgt->stipple << 1) | (tgt->stipple >> 31);
        }
        if (masked)
            return false;
    } else if (!(fbz & 0x1000u)) {
        // The stipple register rotates in rotate mode even when masking
        // is disabled (V2 p.47).
        tgt->stipple = (tgt->stipple << 1) | (tgt->stipple >> 31);
    }

    // c_other / a_other selection (fbzColorPath[1:0], [3:2]).
    uint32_t oc_r, oc_g, oc_b, oa;
    switch (fcp & 3u) {
    case 1:
        oc_r = (p->tex_argb >> 16) & 0xFFu;
        oc_g = (p->tex_argb >> 8) & 0xFFu;
        oc_b = p->tex_argb & 0xFFu;
        break;
    case 2:
        oc_r = (st->color1 >> 16) & 0xFFu;
        oc_g = (st->color1 >> 8) & 0xFFu;
        oc_b = st->color1 & 0xFFu;
        break;
    default:
        oc_r = p->r;
        oc_g = p->g;
        oc_b = p->b;
        break;
    }
    switch ((fcp >> 2) & 3u) {
    case 1:
        oa = p->tex_argb >> 24;
        break;
    case 2:
        oa = st->color1 >> 24;
        break;
    default:
        oa = p->a;
        break;
    }

    // Chroma-key / chroma-range on c_other, after texture, before the
    // combine units (V2 p.46).
    if (fbz & 2u) {
        uint32_t key = st->chromakey & 0xFFFFFFu;
        uint32_t c = (oc_r << 16) | (oc_g << 8) | oc_b;
        bool match;
        if (st->chromarange & (1u << 28)) {
            // Range compare [V2 §5.29 p.60]: each channel's band is
            // key..range inclusive.  An inclusive channel (bits 24 blue,
            // 25 green, 26 red clear) prohibits colours inside its band,
            // an exclusive one colours outside it; bit 27 blocks the
            // pixel when ANY channel prohibits (union), else only when
            // ALL do (intersection).
            uint32_t hi = st->chromarange & 0xFFFFFFu;
            uint32_t cv[3] = {oc_b, oc_g, oc_r};
            int prohib = 0;
            for (int ch = 0; ch < 3; ch++) {
                uint32_t lo_c = (key >> (8 * ch)) & 0xFFu, hi_c = (hi >> (8 * ch)) & 0xFFu;
                bool inside = lo_c <= cv[ch] && cv[ch] <= hi_c;
                bool excl = (st->chromarange >> (24 + ch)) & 1u;
                prohib += excl ? !inside : inside;
            }
            match = (st->chromarange & (1u << 27)) ? prohib > 0 : prohib == 3;
        } else {
            match = c == key;
        }
        if (match) {
            tgt->chroma_fail = (tgt->chroma_fail + 1u) & 0xFFFFFFu;
            return false;
        }
    }

    // c_local / a_local (fbzColorPath[4], [6:5], override [7]).
    uint32_t lc_r, lc_g, lc_b, la;
    bool local_is_c0 = (fcp >> 4) & 1u;
    if ((fcp >> 7) & 1u)
        local_is_c0 = (p->tex_argb >> 31) & 1u; // texture alpha bit 7
    if (local_is_c0) {
        lc_r = (st->color0 >> 16) & 0xFFu;
        lc_g = (st->color0 >> 8) & 0xFFu;
        lc_b = st->color0 & 0xFFu;
    } else {
        lc_r = p->r;
        lc_g = p->g;
        lc_b = p->b;
    }
    switch ((fcp >> 5) & 3u) {
    case 1:
        la = st->color0 >> 24;
        break;
    case 2:
        la = p->z16 >> 8; // clamped iterated Z, high byte (chosen)
        break;
    case 3:
        la = p->w8;
        break;
    default:
        la = p->a;
        break;
    }

    // Colour Combine Unit (fbzColorPath[16:8]).
    uint32_t cc_m_r, cc_m_g, cc_m_b;
    switch ((fcp >> 10) & 7u) {
    case 1:
        cc_m_r = lc_r;
        cc_m_g = lc_g;
        cc_m_b = lc_b;
        break;
    case 2:
        cc_m_r = cc_m_g = cc_m_b = oa;
        break;
    case 3:
        cc_m_r = cc_m_g = cc_m_b = la;
        break;
    case 4:
        cc_m_r = cc_m_g = cc_m_b = p->tex_argb >> 24;
        break;
    case 5:
        cc_m_r = (p->tex_argb >> 16) & 0xFFu;
        cc_m_g = (p->tex_argb >> 8) & 0xFFu;
        cc_m_b = p->tex_argb & 0xFFu;
        break;
    default:
        cc_m_r = cc_m_g = cc_m_b = 0;
        break;
    }
    uint32_t cc_ctl = ((fcp >> 8) & 3u) | (((fcp >> 13) & 1u) << 2) | (((fcp >> 16) & 1u) << 3);
    // The add mux: bit14 = cc_add_clocal, bit15 = cc_add_alocal.
    uint32_t add_r, add_g, add_b;
    if ((fcp >> 15) & 1u) {
        add_r = add_g = add_b = la;
    } else if ((fcp >> 14) & 1u) {
        add_r = lc_r;
        add_g = lc_g;
        add_b = lc_b;
    } else {
        add_r = add_g = add_b = 0;
    }
    uint32_t out_r = v2_combine(oc_r, lc_r, cc_m_r, cc_ctl, add_r);
    uint32_t out_g = v2_combine(oc_g, lc_g, cc_m_g, cc_ctl, add_g);
    uint32_t out_b = v2_combine(oc_b, lc_b, cc_m_b, cc_ctl, add_b);

    // Alpha Combine Unit (fbzColorPath[25:17]).
    uint32_t ca_m;
    switch ((fcp >> 19) & 7u) {
    case 1:
    case 3:
        ca_m = la;
        break;
    case 2:
        ca_m = oa;
        break;
    case 4:
        ca_m = p->tex_argb >> 24;
        break;
    default:
        ca_m = 0;
        break;
    }
    uint32_t ca_ctl = ((fcp >> 17) & 3u) | (((fcp >> 22) & 1u) << 2) | (((fcp >> 25) & 1u) << 3);
    uint32_t ca_add = ((fcp >> 24) & 1u) ? la : (((fcp >> 23) & 1u) ? la : 0u);
    uint32_t out_a = v2_combine(oa, la, ca_m, ca_ctl, ca_add);

    uint32_t prefog_r = out_r, prefog_g = out_g, prefog_b = out_b;

    // Fog (fogMode; V2 §5.18 and the p.42 diagram).  The table is
    // addressed by the 4.12 float of iterated W (the p.48 conversion):
    // {exponent, mantissa[11:10]} picks one of 64 entries, and
    // mantissa[9:2] blends towards the next through the entry's 6.2
    // delta — optionally negated (fogzones, by the delta's bit 1) and
    // with the product's fraction dithered into a carry (fogdither).
    uint32_t fog = st->fogmode;
    if (fog & 1u) {
        uint32_t fa; // fog alpha
        switch ((fog >> 3) & 3u) {
        case 1:
            fa = p->a;
            break;
        case 2:
            fa = p->z16 >> 8;
            break;
        case 3:
            fa = p->w8;
            break;
        default: {
            int32_t wf = v2_wfloat(v2_w48(p->w_raw));
            uint32_t wfl = wf > 0xFFFF ? 0xFFFFu : (uint32_t)wf;
            uint32_t idx = wfl >> 10, frac = (wfl >> 2) & 0xFFu;
            // Two entries per fogTable word: alpha in the high byte, the
            // 6.2 delta in the low byte of each half.
            uint32_t word = st->fogtable[idx >> 1];
            uint32_t entry = (idx & 1u) ? (word >> 16) : word;
            uint32_t falpha = (entry >> 8) & 0xFFu, delta = entry & 0xFFu;
            int32_t prod = (int32_t)((delta >> 2) * frac); // 6.0 x 0.8 = 6.8
            if ((fog & 0x80u) && (delta & 2u)) // fogzones
                prod = -prod;
            int32_t d74 = prod >> 4; // the 11 MSBs: 7.4
            int32_t sum = (int32_t)falpha + (d74 >> 4);
            if (fog & 0x40u) // fogdither: the 0.4 fraction plus the matrix carries
                sum += (int32_t)(((uint32_t)d74 & 0xFu) + v2_dither4[p->y & 3][p->x & 3]) >> 4;
            fa = sum < 0 ? 0u : (sum > 255 ? 255u : (uint32_t)sum);
            break;
        }
        }
        uint32_t fr = (st->fogcolor >> 16) & 0xFFu;
        uint32_t fg = (st->fogcolor >> 8) & 0xFFu;
        uint32_t fb = st->fogcolor & 0xFFu;
        if (fog & 0x20u) {
            // fogconstant takes precedence over bits 4:3: fogColor is
            // added to the incoming colour (V2 §5.18 p.42).
            out_r = out_r + fr > 255u ? 255u : out_r + fr;
            out_g = out_g + fg > 255u ? 255u : out_g + fg;
            out_b = out_b + fb > 255u ? 255u : out_b + fb;
        } else {
            bool fogadd_zero = (fog >> 1) & 1u; // 1 = add zero instead of fog colour
            bool fogmult_zero = (fog >> 2) & 1u; // 1 = multiply zero instead of Cin
            uint32_t add_r2 = fogadd_zero ? 0u : v2_blend_mul(fr, fa);
            uint32_t add_g2 = fogadd_zero ? 0u : v2_blend_mul(fg, fa);
            uint32_t add_b2 = fogadd_zero ? 0u : v2_blend_mul(fb, fa);
            uint32_t mul_r = fogmult_zero ? 0u : v2_blend_mul(out_r, 255u - fa);
            uint32_t mul_g = fogmult_zero ? 0u : v2_blend_mul(out_g, 255u - fa);
            uint32_t mul_b = fogmult_zero ? 0u : v2_blend_mul(out_b, 255u - fa);
            out_r = mul_r + add_r2 > 255u ? 255u : mul_r + add_r2;
            out_g = mul_g + add_g2 > 255u ? 255u : mul_g + add_g2;
            out_b = mul_b + add_b2 > 255u ? 255u : mul_b + add_b2;
        }
    }
    if (dbg && tgt->watch_now)
        LOG(V2_LOG_WATCH,
            "watch pipe tex=%08X iter=(%u,%u,%u,%u) cc=(%u,%u,%u) fogmode=%08X fogcolor=%08X post=(%u,%u,%u)",
            p->tex_argb, p->r, p->g, p->b, p->a, prefog_r, prefog_g, prefog_b, fog, st->fogcolor, out_r, out_g, out_b);

    // Alpha test (alphaMode[3:0]) and the alpha-channel mask
    // (fbzMode[13]) — both count fbiAfuncFail on rejection.
    if (amode & 1u) {
        uint32_t ref = amode >> 24;
        bool pass;
        switch ((amode >> 1) & 7u) {
        case 0:
            pass = false;
            break;
        case 1:
            pass = out_a < ref;
            break;
        case 2:
            pass = out_a == ref;
            break;
        case 3:
            pass = out_a <= ref;
            break;
        case 4:
            pass = out_a > ref;
            break;
        case 5:
            pass = out_a != ref;
            break;
        case 6:
            pass = out_a >= ref;
            break;
        default:
            pass = true;
            break;
        }
        if (!pass) {
            tgt->afunc_fail = (tgt->afunc_fail + 1u) & 0xFFFFFFu;
            return false;
        }
    }
    if ((fbz & 0x2000u) && !(out_a & 1u)) {
        tgt->afunc_fail = (tgt->afunc_fail + 1u) & 0xFFFFFFu;
        return false;
    }

    // Depth test (fbzMode[7:3], [16], [20], [21]; V2 §5.20.1).
    uint32_t depth_write = p->z16;
    if (fbz & 0x10u) {
        // The p.48 depth adder: the floating-point form (carry-in
        // included) or the clamped Z, plus the sign-extended zaColor
        // bias, clamped to 0..$FFFF.
        int32_t pre;
        if (fbz & 8u)
            pre = v2_wfloat((fbz & 0x200000u) ? v2_z48(p->z_raw) : v2_w48(p->w_raw));
        else
            pre = (int32_t)p->z16;
        if (fbz & 0x10000u) // depth bias, signed zaColor[15:0]
            pre += (int16_t)(st->zacolor & 0xFFFFu);
        uint32_t src = pre < 0 ? 0u : (pre > 0xFFFF ? 0xFFFFu : (uint32_t)pre);
        depth_write = src;
        uint32_t cmp_src = (fbz & 0x100000u) ? (st->zacolor & 0xFFFFu) : src;
        uint32_t dst = v2_fb_load(st, tgt, 3u, p->x, p->y);
        bool pass;
        switch ((fbz >> 5) & 7u) {
        case 0:
            pass = false;
            break;
        case 1:
            pass = cmp_src < dst;
            break;
        case 2:
            pass = cmp_src == dst;
            break;
        case 3:
            pass = cmp_src <= dst;
            break;
        case 4:
            pass = cmp_src > dst;
            break;
        case 5:
            pass = cmp_src != dst;
            break;
        case 6:
            pass = cmp_src >= dst;
            break;
        default:
            pass = true;
            break;
        }
        if (!pass) {
            tgt->zfunc_fail = (tgt->zfunc_fail + 1u) & 0xFFFFFFu;
            return false;
        }
    }

    // The colour buffer: fbzMode[15:14] for triangles, lfbMode[5:4] for
    // pipeline-processed LFB writes (the caller resolved it).
    uint32_t draw_buf = p->dst_buf;

    // Alpha blend (alphaMode[4], factors [23:8]).
    if (amode & 0x10u) {
        uint16_t dst565 = v2_fb_load(st, tgt, draw_buf, p->x, p->y);
        uint32_t dr = ((dst565 >> 11) & 0x1Fu);
        uint32_t dg = ((dst565 >> 5) & 0x3Fu);
        uint32_t db = dst565 & 0x1Fu;
        dr = display_expand5(dr);
        dg = display_expand6(dg);
        db = display_expand5(db);
        if ((fbz & 0x80000u) && (fbz & 0x100u)) {
            // Dither subtraction (fbzMode[19]): take the dither the
            // destination was written with back out before blending, so
            // repeated blends do not accumulate its bias (V2 p.49) — the
            // matrix value at (x, y) in the 8-bit channel's units (an LSB
            // of a 5-bit channel is 8, of the 6-bit green 4; the matrix
            // is in sixteenths of it), clamped at 0.
            uint32_t d = (fbz & 0x800u) ? v2_dither2[p->y & 1][p->x & 1] * 4u : v2_dither4[p->y & 3][p->x & 3];
            dr = dr > (d >> 1) ? dr - (d >> 1) : 0u;
            dg = dg > (d >> 2) ? dg - (d >> 2) : 0u;
            db = db > (d >> 1) ? db - (d >> 1) : 0u;
        }
        uint32_t dst_a = 255; // destination alpha planes not enabled
        uint32_t sf = (amode >> 8) & 0xFu, df = (amode >> 12) & 0xFu;
        uint32_t nr = v2_blend_mul(out_r, v2_blend_factor(sf, true, out_a, dst_a, dr, 0)) +
                      v2_blend_mul(dr, v2_blend_factor(df, false, out_a, dst_a, out_r, prefog_r));
        uint32_t ng = v2_blend_mul(out_g, v2_blend_factor(sf, true, out_a, dst_a, dg, 0)) +
                      v2_blend_mul(dg, v2_blend_factor(df, false, out_a, dst_a, out_g, prefog_g));
        uint32_t nb = v2_blend_mul(out_b, v2_blend_factor(sf, true, out_a, dst_a, db, 0)) +
                      v2_blend_mul(db, v2_blend_factor(df, false, out_a, dst_a, out_b, prefog_b));
        out_r = nr > 255u ? 255u : nr;
        out_g = ng > 255u ? 255u : ng;
        out_b = nb > 255u ? 255u : nb;
    }

    // Write masks and the stores (fbzMode[9], [10]).
    if (fbz & 0x200u)
        v2_fb_store(st, tgt, draw_buf, p->x, p->y, v2_pack565(st, p->x, p->y, out_r, out_g, out_b), dbg);
    if (fbz & 0x400u)
        v2_fb_store(st, tgt, 3u, p->x, p->y, (uint16_t)depth_write, dbg);
    tgt->pixels_out = (tgt->pixels_out + 1u) & 0xFFFFFFu;
    return true;
}
static bool v2_pixel_pipe_plain(const v2_draw_state_t *st, v2_target_t *tgt, v2_pix_t *p) {
    return v2_pixel_pipe_t(st, tgt, p, false);
}
static bool v2_pixel_pipe_dbg(const v2_draw_state_t *st, v2_target_t *tgt, v2_pix_t *p) {
    return v2_pixel_pipe_t(st, tgt, p, true);
}

// ============================================================
// The software walker — the normative rasteriser backend
// ============================================================
// The fill convention is 3dfx's own (Glide 2.4 Programming Guide pp.22,
// 38): sample points at pixel centres (x + 0.5, y + 0.5), "left edges
// are in, right edges are out; horizontal edges with the smaller y
// value are in, those with a larger y value are out" — the half-open
// top-left rule.  Orientation comes from the command's area sign (a
// sign that disagrees with the geometry draws nothing here; on SST-1
// hardware it is an infinite rendering loop, so no client issues one),
// and the parameters iterate from vertex A's truncated position — the
// start values are taken there unless sub-pixel correction
// (fbzColorPath[26]) has moved them to the centre of A's pixel.

// Clamp/wrap of an accumulated 12.12 colour iterator (V2 p.40).
V2_INLINE uint32_t v2_iter_rgba(int64_t it, bool clamp) {
    if (clamp) {
        int64_t i = it >> 12;
        return i < 0 ? 0u : (i > 255 ? 255u : (uint32_t)i);
    }
    uint32_t ipart = (uint32_t)(it >> 12) & 0xFFFu;
    if (ipart == 0xFFFu)
        return 0u;
    if (ipart == 0x100u)
        return 0xFFu;
    return (uint32_t)(it >> 12) & 0xFFu;
}

// Clamp/wrap of an accumulated 20.12 Z iterator.
V2_INLINE uint32_t v2_iter_z(int64_t it, bool clamp) {
    if (clamp) {
        int64_t i = it >> 12;
        return i < 0 ? 0u : (i > 0xFFFF ? 0xFFFFu : (uint32_t)i);
    }
    uint32_t ipart = (uint32_t)(it >> 12) & 0xFFFFFu;
    if (ipart == 0xFFFFFu)
        return 0u;
    if (ipart == 0x10000u)
        return 0xFFFFu;
    return (uint32_t)(it >> 12) & 0xFFFFu;
}

// Clamped W byte for the ACU/fog inputs (V2 §5.17 pp.40-41): the integer
// bits 39:32 of the 16.32 iterator, clamped to [0, $FF] with
// fbzColorPath[28], else wrapped by the spec's formula on bits 47:32.
V2_INLINE uint32_t v2_iter_w8(int64_t it, bool clamp) {
    int64_t i = it >> 30; // the integer part (16.32 bits 47:32, signed)
    if (clamp)
        return i < 0 ? 0u : (i > 255 ? 255u : (uint32_t)i);
    uint32_t hi = (uint32_t)i & 0xFFFFu;
    if (hi == 0xFFFFu)
        return 0u;
    if (hi == 0x0100u)
        return 0xFFu;
    return (uint32_t)i & 0xFFu;
}

// The texture chain for one pixel: TMU1 samples and combines first, its
// output feeding TMU0's c_other (single-pass multitexture).
V2_INLINE uint32_t v2_texture_chain_full_t(const v2_draw_state_t *st, v2_target_t *tgt, const voodoo2_tri_t *T,
                                           const int64_t *s_its, const int64_t *t_its, const int64_t *w_its,
                                           bool skip_tmu1, int32_t px, int32_t py, const bool dbg) {
    uint32_t chain = 0; // most-upstream c_other is zero
    for (int tmu = V2_RASTER_TMUS - 1; tmu >= 0; tmu--) {
        const v2_tmu_state_t *tm = &st->tmu[tmu];
        // When TMU0's combine provably consumes nothing from its chain
        // input (both zero_other bits set, no mselect of a_other, not
        // echoing config), the TMU1 sample is dead — its contribution is
        // multiplied by zero or never selected — and the whole sample is
        // skipped.  Quake's single-TMU configs hit this on every pixel.
        if (tmu == 1 && skip_tmu1)
            continue;
        uint32_t mode = tm->mode;
        uint32_t trex1 = tm->trex1;
        if (tm->send_config) {
            // "Send config": the TMU outputs its configuration word as
            // colour instead of texels — the only way software can ask
            // how many TMUs a board has (Glide's getTmuConfigData
            // renders a triangle and un-dithers the result).  The bit
            // layout is Bruce-internal; this encoding is derived from
            // Glide's own decode: 7 bits per TMU at 7n (revision in the
            // low 3), presence announced at bit 7n-1, and select 5
            // returns {fab, new-revision} bytes at 8n.  [3dfx-src
            // info.c; the Bruce spec nobody holds — divergence list]
            uint32_t sel = (trex1 >> 23) & 7u;
            uint32_t contrib = 0;
            if (sel == 0u) {
                contrib = 2u << (7 * tmu); // old revision
                if (tmu >= 1)
                    contrib |= 1u << (7 * tmu - 1); // presence flag
            } else if (sel == 5u) {
                contrib = ((1u << 4) | 1u) << (8 * tmu); // fab 1, rev+3 = 4
            }
            uint32_t rgb = (chain & 0xFFFFFFu) | contrib;
            chain = 0xFF000000u | rgb;
            continue;
        }
        int64_t s_it = s_its[tmu], t_it = t_its[tmu], w_it = w_its[tmu];
        // The sample point (s,t): the perspective divide, or the plain
        // 14.18 unscale.
        double s, t;
        bool w_clamped = tm->tclampw && w_it < 0;
        double w = w_it ? (double)w_it : 1.0;
        if (tm->persp) { // perspective correct
            if (w_clamped) {
                s = t = 0.0;
            } else {
                s = (double)s_it * 4096.0 / w;
                t = (double)t_it * 4096.0 / w;
            }
        } else {
            s = (double)s_it / 262144.0;
            t = (double)t_it / 262144.0;
        }
        // Per-pixel LOD from the analytic texel-space steps (chosen —
        // the hardware's exact LOD arithmetic is Bruce-spec material we
        // do not hold).  4.2 fixed, biased and clamped per tLOD.
        //
        // With lodmin == lodmax the clamp pins lod4 to lodmin whatever the
        // estimate says, and when the two filter bits agree `magnify`
        // selects nothing either — so the estimate (four more divides and a
        // log2 per pixel) is never computed.  Quake pins the level of its
        // lightmaps and most world textures.  Everything else takes the
        // full path.
        int32_t lod4;
        bool magnify;
        if (tm->lod_pinned && !(dbg && tgt->xcheck)) {
            lod4 = tm->lodmin;
            magnify = false; // moot: bilin_min == bilin_mag
        } else {
            double s1, t1, s2, t2;
            if (tm->persp) {
                if (w_clamped) {
                    s1 = t1 = s2 = t2 = 0.0;
                } else {
                    double wx = (w_it + T->dtwdx[tmu]) ? (double)(w_it + T->dtwdx[tmu]) : 1.0;
                    double wy = (w_it + T->dtwdy[tmu]) ? (double)(w_it + T->dtwdy[tmu]) : 1.0;
                    s1 = (double)(s_it + T->dsdx[tmu]) * 4096.0 / wx;
                    t1 = (double)(t_it + T->dtdx[tmu]) * 4096.0 / wx;
                    s2 = (double)(s_it + T->dsdy[tmu]) * 4096.0 / wy;
                    t2 = (double)(t_it + T->dtdy[tmu]) * 4096.0 / wy;
                }
            } else {
                s1 = s + (double)T->dsdx[tmu] / 262144.0;
                t1 = t + (double)T->dtdx[tmu] / 262144.0;
                s2 = s + (double)T->dsdy[tmu] / 262144.0;
                t2 = t + (double)T->dtdy[tmu] / 262144.0;
            }
            double stepx = (s1 - s) * (s1 - s) + (t1 - t) * (t1 - t);
            double stepy = (s2 - s) * (s2 - s) + (t2 - t) * (t2 - t);
            double step2 = stepx > stepy ? stepx : stepy;
            lod4 = 0;
            if (step2 > 1.0) {
                // floor(2*log2(step2)) — 0.5*log2 in 4.2 units — without
                // log2: step2 = m * 2^e with 2m in [1, 2), so the value is
                // 2(e - 1), plus one when 2*log2(2m) >= 1, i.e. 2m >= sqrt 2.
                int e;
                double m2 = 2.0 * frexp(step2, &e);
                lod4 = 2 * (e - 1) + (m2 >= M_SQRT2 ? 1 : 0);
            }
            lod4 += tm->lodbias;
            if (mode & 0x10u) // tloddither: + 0..3 in 4.2 (an average of 3/8, V2 p.80)
                lod4 += v2_dither4[py & 3][px & 3] >> 2;
            // tminfilter applies when LOD >= LODmin, tmagfilter below it
            // (V2 p.80; the p.83 diagram's open end is at LODmin).
            magnify = lod4 < tm->lodmin;
            lod4 = lod4 < tm->lodmin ? tm->lodmin : (lod4 > tm->lodmax ? tm->lodmax : lod4);
            if (dbg && tgt->xcheck && tm->lod_pinned) {
                // The shortcut's claim, checked: the pinned level and the
                // filter the estimate would have selected.
                if (lod4 != tm->lodmin)
                    v2_xcheck_fail("pinned lod4", (uint64_t)tm->lodmin, (uint64_t)lod4);
                if ((magnify ? tm->bilin_mag : tm->bilin_min) != tm->bilin_min)
                    v2_xcheck_fail("pinned filter", tm->bilin_min, magnify ? tm->bilin_mag : tm->bilin_min);
            }
        }
        int level = lod4 >> 2;
        if (tm->tsplit) { // split texture: snap to the loaded parity
            if (((uint32_t)level & 1u) != tm->lod_odd)
                level += 1;
        }
        uint32_t texel = dbg ? v2_tmu_sample_dbg(tm, tgt, tmu, s, t, level, magnify)
                             : v2_tmu_sample_plain(tm, tgt, tmu, s, t, level, magnify);

        // Texture Combine Unit (textureMode[29:12]; V2 p.82): c_local is
        // this TMU's texel, c_other the downstream chain.
        uint32_t lr = (texel >> 16) & 0xFFu, lg = (texel >> 8) & 0xFFu, lb = texel & 0xFFu, lA = texel >> 24;
        uint32_t or_ = (chain >> 16) & 0xFFu, og = (chain >> 8) & 0xFFu, ob = chain & 0xFFu, oA = chain >> 24;
        uint32_t m_r, m_g, m_b, m_a;
        // The LOD fraction; lod_zerofrac (tLOD[23]) forces it to 0.
        uint32_t lodfrac = (tm->tlod & (1u << 23)) ? 0u : (uint32_t)(lod4 & 3u) << 6;
        switch (tm->tc_msel) {
        case 1:
            m_r = lr;
            m_g = lg;
            m_b = lb;
            break;
        case 2:
            m_r = m_g = m_b = oA;
            break;
        case 3:
            m_r = m_g = m_b = lA;
            break;
        case 4:
            m_r = m_g = m_b = 0xFFu; // detail factor (tDetail): not modelled, full — divergence list
            break;
        case 5:
            m_r = m_g = m_b = lodfrac;
            break;
        default:
            m_r = m_g = m_b = 0;
            break;
        }
        switch (tm->tca_msel) {
        case 1:
        case 3:
            m_a = lA;
            break;
        case 2:
            m_a = oA;
            break;
        case 4:
            m_a = 0xFFu;
            break;
        case 5:
            m_a = lodfrac;
            break;
        default:
            m_a = 0;
            break;
        }
        uint32_t tc_ctl = tm->tc_ctl, tca_ctl = tm->tca_ctl;
        if ((mode & (1u << 30)) && (level & 1)) {
            // Trilinear (textureMode[30]): the blend factor inverts on odd
            // LOD levels — alpha_inv = !reverse_blend XOR (trilinear AND
            // LODB[0]) on the p.82 combine diagram.
            tc_ctl ^= 4u;
            tca_ctl ^= 4u;
        }
        uint32_t tc_add_r, tc_add_g, tc_add_b;
        if (tm->tc_add == 2u) {
            tc_add_r = tc_add_g = tc_add_b = lA; // tc_add_alocal
        } else if (tm->tc_add == 1u) {
            tc_add_r = lr;
            tc_add_g = lg;
            tc_add_b = lb; // tc_add_clocal
        } else {
            tc_add_r = tc_add_g = tc_add_b = 0;
        }
        uint32_t tca_add = tm->tca_add ? lA : 0u;
        uint32_t rr = v2_combine(or_, lr, m_r, tc_ctl, tc_add_r);
        uint32_t rg = v2_combine(og, lg, m_g, tc_ctl, tc_add_g);
        uint32_t rb = v2_combine(ob, lb, m_b, tc_ctl, tc_add_b);
        uint32_t ra = v2_combine(oA, lA, m_a, tca_ctl, tca_add);
        chain = (ra << 24) | (rr << 16) | (rg << 8) | rb;
    }
    return chain;
}
static uint32_t v2_texture_chain_full_plain(const v2_draw_state_t *st, v2_target_t *tgt, const voodoo2_tri_t *T,
                                            const int64_t *s_its, const int64_t *t_its, const int64_t *w_its,
                                            bool skip_tmu1, int32_t px, int32_t py) {
    return v2_texture_chain_full_t(st, tgt, T, s_its, t_its, w_its, skip_tmu1, px, py, false);
}
static uint32_t v2_texture_chain_full_dbg(const v2_draw_state_t *st, v2_target_t *tgt, const voodoo2_tri_t *T,
                                          const int64_t *s_its, const int64_t *t_its, const int64_t *w_its,
                                          bool skip_tmu1, int32_t px, int32_t py) {
    return v2_texture_chain_full_t(st, tgt, T, s_its, t_its, w_its, skip_tmu1, px, py, true);
}

// The texture chain for one pixel, with the dead-TMU shortcut — and,
// under the cross-check (tgt->xcheck), the unshortened chain beside it.
V2_INLINE uint32_t v2_texture_chain(const v2_draw_state_t *st, v2_target_t *tgt, const voodoo2_tri_t *T,
                                    const int64_t *s_its, const int64_t *t_its, const int64_t *w_its, int32_t px,
                                    int32_t py, const bool dbg) {
    if (!dbg)
        return v2_texture_chain_full_plain(st, tgt, T, s_its, t_its, w_its, st->skip_tmu1, px, py);
    uint32_t chain = v2_texture_chain_full_dbg(st, tgt, T, s_its, t_its, w_its, st->skip_tmu1, px, py);
    if (tgt->xcheck && st->skip_tmu1) {
        uint32_t full = v2_texture_chain_full_dbg(st, tgt, T, s_its, t_its, w_its, false, px, py);
        if (full != chain)
            v2_xcheck_fail("texture chain (TMU1 skip)", chain, full);
    }
    return chain;
}

// The per-pixel iterators of one triangle: closed form at the first
// pixel of a row's inside run, stepped by the X gradients along it.
// Integer fixed point throughout, so `start + k*d` accumulated equals
// the closed form bit for bit.
typedef struct v2_iters {
    int64_t r, g, b, a, z, w;
    int64_t s[V2_RASTER_TMUS], t[V2_RASTER_TMUS], tw[V2_RASTER_TMUS];
} v2_iters_t;

// Closed-form evaluation at pixel offset (dx,dy) from vertex A's
// truncated position — the reference the incremental path must match.
V2_INLINE void v2_iters_at(v2_iters_t *it, const voodoo2_tri_t *T, int32_t dx, int32_t dy) {
    it->r = T->r + (int64_t)T->drdx * dx + (int64_t)T->drdy * dy;
    it->g = T->g + (int64_t)T->dgdx * dx + (int64_t)T->dgdy * dy;
    it->b = T->b + (int64_t)T->dbdx * dx + (int64_t)T->dbdy * dy;
    it->a = T->a + (int64_t)T->dadx * dx + (int64_t)T->dady * dy;
    it->z = T->z + (int64_t)T->dzdx * dx + (int64_t)T->dzdy * dy;
    it->w = T->w + T->dwdx * dx + T->dwdy * dy;
    for (int tmu = 0; tmu < V2_RASTER_TMUS; tmu++) {
        it->s[tmu] = T->s[tmu] + T->dsdx[tmu] * dx + T->dsdy[tmu] * dy;
        it->t[tmu] = T->t[tmu] + T->dtdx[tmu] * dx + T->dtdy[tmu] * dy;
        it->tw[tmu] = T->tw[tmu] + T->dtwdx[tmu] * dx + T->dtwdy[tmu] * dy;
    }
}

// One pixel to the right.
V2_INLINE void v2_iters_step_x(v2_iters_t *it, const voodoo2_tri_t *T) {
    it->r += T->drdx;
    it->g += T->dgdx;
    it->b += T->dbdx;
    it->a += T->dadx;
    it->z += T->dzdx;
    it->w += T->dwdx;
    for (int tmu = 0; tmu < V2_RASTER_TMUS; tmu++) {
        it->s[tmu] += T->dsdx[tmu];
        it->t[tmu] += T->dtdx[tmu];
        it->tw[tmu] += T->dtwdx[tmu];
    }
}

V2_INLINE void v2_sw_triangle_t(const v2_draw_state_t *st, v2_target_t *tgt, const voodoo2_tri_t *T, const bool dbg) {
    // Orientation from the COMMAND's sign — a sign that disagrees with
    // the geometry fails every inside test and draws nothing.
    int64_t o = T->area_sign ? -1 : 1;
    int32_t ex[3][4] = {
        {T->ax, T->ay, T->bx, T->by},
        {T->bx, T->by, T->cx, T->cy},
        {T->cx, T->cy, T->ax, T->ay}
    };
    // The three edge functions val_e(x,y) = dxe*(sy - ey1) - dye*(sx - ex0)
    // at the pixel centre, sx = (x<<4) + 8, sy = (y<<4) + 8 in 12.4
    // (Glide 2.4 Programming Guide p.22: "(0.5, 0.5) represents the exact
    // center of the first visible pixel"; p.38: pixels are rendered "if
    // and only if their center lies within the triangle"), oriented by o:
    // affine in the pixel coordinates,
    // so along a row each steps by -16*o*dye per pixel.  The inclusion
    // rule is on the sign: > 0 inside, < 0 outside, == 0 by top-left.
    int64_t e_dxe[3], e_dye[3], e_stepx[3];
    bool e_topleft[3];
    for (int e = 0; e < 3; e++) {
        e_dxe[e] = ex[e][2] - ex[e][0];
        e_dye[e] = ex[e][3] - ex[e][1];
        // Top-left inclusion, derived for this cross/orient convention:
        // a "left" edge descends (o*dy < 0 in this sign convention), a
        // "top" edge is horizontal with o*dx > 0.
        e_topleft[e] = (o * e_dye[e] < 0) || (e_dye[e] == 0 && o * e_dxe[e] > 0);
        e_stepx[e] = -16 * o * e_dye[e];
    }

    int32_t minx, maxx, miny, maxy;
    v2_tri_bbox(T, &minx, &maxx, &miny, &maxy);

    int32_t cx0 = st->clip_x0, cx1 = st->clip_x1, cy0 = st->clip_y0, cy1 = st->clip_y1;
    int32_t x0 = minx >> 4, x1 = (maxx + 15) >> 4;
    int32_t y0 = miny >> 4, y1 = (maxy + 15) >> 4;
    if (x0 < cx0)
        x0 = cx0;
    if (x1 > cx1)
        x1 = cx1;
    if (y0 < cy0)
        y0 = cy0;
    if (y1 > cy1)
        y1 = cy1;

    bool clamp = (st->fcp >> 28) & 1u;
    bool tex_on = st->tex_on;
    bool uses_tex = st->uses_tex || (dbg && tgt->xcheck); // the soak run computes everything
    bool y_flip = (st->fbz >> 17) & 1u;
    int32_t ax_i = T->ax >> 4, ay_i = T->ay >> 4;
    uint32_t draw_buf = (st->fbz >> 14) & 3u; // fbzMode's draw buffer
    if (draw_buf > 1u)
        draw_buf = 0;

    for (int32_t y = y0; y < y1; y++) {
        int32_t sy = (y << 4) + 8;
        // Edge values at the row's first candidate pixel, closed form.
        int64_t ev[3];
        for (int e = 0; e < 3; e++)
            ev[e] = o * (e_dxe[e] * (sy - ex[e][1]) - e_dye[e] * ((int64_t)(x0 << 4) + 8 - ex[e][0]));
        int32_t dy = y - ay_i;
        int32_t py = y_flip ? (int32_t)st->y_sub - y : y;
        v2_iters_t it;
        bool in_run = false; // the row's inside pixels form ONE interval
        for (int32_t x = x0; x < x1; x++) {
            bool inside = true;
            for (int e = 0; e < 3; e++) {
                if (ev[e] < 0 || (ev[e] == 0 && !e_topleft[e])) {
                    inside = false;
                    break;
                }
            }
            if (dbg && tgt->xcheck) {
                // The reference test, pixel by pixel.
                bool ref = true;
                for (int e = 0; e < 3 && ref; e++) {
                    int64_t val = e_dxe[e] * (sy - ex[e][1]) - e_dye[e] * ((int64_t)(x << 4) + 8 - ex[e][0]);
                    int64_t t = o * val;
                    if (t > 0)
                        continue;
                    ref = t < 0 ? false : e_topleft[e];
                }
                if (ref != inside)
                    v2_xcheck_fail("edge test", inside, ref);
            }
            if (!inside) {
                if (in_run)
                    break; // left the interval: nothing more on this row
                for (int e = 0; e < 3; e++)
                    ev[e] += e_stepx[e];
                continue;
            }
            int32_t dx = x - ax_i;
            if (!in_run) {
                v2_iters_at(&it, T, dx, dy);
                in_run = true;
            } else {
                v2_iters_step_x(&it, T);
                if (dbg && tgt->xcheck) {
                    v2_iters_t ref;
                    v2_iters_at(&ref, T, dx, dy);
                    if (memcmp(&ref, &it, sizeof(ref)) != 0)
                        v2_xcheck_fail("iterators", (uint64_t)it.r, (uint64_t)ref.r);
                }
            }
            v2_pix_t p;
            p.x = x;
            p.y = py;
            p.r = v2_iter_rgba(it.r, clamp);
            p.g = v2_iter_rgba(it.g, clamp);
            p.b = v2_iter_rgba(it.b, clamp);
            p.a = v2_iter_rgba(it.a, clamp);
            p.z_raw = it.z;
            p.z16 = v2_iter_z(p.z_raw, clamp);
            p.w_raw = it.w;
            p.w8 = v2_iter_w8(p.w_raw, clamp);
            p.dst_buf = draw_buf;
            if (dbg)
                tgt->watch_now = v2_watch_find(tgt, p.x, p.y) != NULL;
            // The chain runs only when the pipeline reads its output
            // (uses_tex) — or the watch wants to print it.
            p.tex_argb = (tex_on && (uses_tex || (dbg && tgt->watch_now)))
                             ? v2_texture_chain(st, tgt, T, it.s, it.t, it.tw, p.x, p.y, dbg)
                             : 0u;
            if (dbg)
                v2_pixel_pipe_dbg(st, tgt, &p);
            else
                v2_pixel_pipe_plain(st, tgt, &p);
            for (int e = 0; e < 3; e++)
                ev[e] += e_stepx[e];
        }
    }
}

V2_INLINE void v2_sw_fastfill_t(const v2_draw_state_t *st, v2_target_t *tgt, const bool dbg) {
    // FASTFILL clears the clip rectangle with color1 (dithered) and/or
    // zaColor[15:0], honouring only the write masks and draw-buffer
    // select — the depth/alpha/blend stages are bypassed (V2 §5.24).
    int32_t x0 = st->fill_x0, x1 = st->fill_x1, y0 = st->fill_y0, y1 = st->fill_y1;
    uint32_t fbz = st->fbz;
    uint32_t draw_buf = (fbz >> 14) & 3u;
    if (draw_buf > 1u)
        draw_buf = 0;
    bool y_flip = (fbz >> 17) & 1u;
    uint32_t cr = (st->color1 >> 16) & 0xFFu;
    uint32_t cg = (st->color1 >> 8) & 0xFFu;
    uint32_t cb = st->color1 & 0xFFu;
    uint16_t za = (uint16_t)(st->zacolor & 0xFFFFu);
    for (int32_t y = y0; y < y1; y++) {
        int32_t py = y_flip ? (int32_t)st->y_sub - y : y;
        // The row's colour repeats with the dither period (x & 3): pack
        // it four times, not once per pixel.
        uint16_t pk[4];
        for (int32_t k = 0; k < 4; k++)
            pk[k] = v2_pack565(st, k, py, cr, cg, cb);
        for (int32_t x = x0; x < x1; x++) {
            if (fbz & 0x200u)
                v2_fb_store(st, tgt, draw_buf, x, py, pk[x & 3], dbg);
            if (fbz & 0x400u)
                v2_fb_store(st, tgt, 3u, x, py, za, dbg);
        }
    }
}

// One pixel entering the LFB path: either written raw (bypass — only
// dithering applies) or pushed through the full pixel pipeline with its
// depth/alpha from the data or zaColor (lfbMode[8]; V2 p.51-52).
V2_INLINE void v2_lfb_pixel_t(const v2_draw_state_t *st, v2_target_t *tgt, const v2_cmd_t *cmd, const bool dbg) {
    uint32_t buffer = cmd->u.lfb.buffer, x = cmd->u.lfb.x, y = cmd->u.lfb.y;
    uint32_t r = cmd->u.lfb.r, g = cmd->u.lfb.g, b = cmd->u.lfb.b, a = cmd->u.lfb.a;
    uint32_t mode = st->lfbmode;
    if (!((mode >> 8) & 1u)) { // not pipeline-processed: the bypass
        if (cmd->u.lfb.write_color)
            v2_fb_store(st, tgt, buffer, (int32_t)x, (int32_t)y, v2_pack565(st, (int32_t)x, (int32_t)y, r, g, b), dbg);
        if (cmd->u.lfb.write_z)
            v2_fb_store(st, tgt, 3u, (int32_t)x, (int32_t)y, cmd->u.lfb.z, dbg);
        return;
    }
    // Pipeline-processed: the Y origin is fbzMode[17]'s, clipping
    // applies, and depth/alpha default to zaColor when the format
    // carried none.  The clip rectangle is in the current origin's space
    // — tested BEFORE the flip, as for triangles and FASTFILL: Glide's
    // grSstOrigin "sets the y origin for all triangle operations, fast
    // fill, and clipping rectangles", and its driver writes the clip
    // registers unflipped.
    int32_t px = (int32_t)x, py = (int32_t)y;
    if (px < st->clip_x0 || px >= st->clip_x1 || py < st->clip_y0 || py >= st->clip_y1)
        return;
    if ((st->fbz >> 17) & 1u)
        py = (int32_t)st->y_sub - py;
    v2_pix_t p;
    p.x = px;
    p.y = py;
    p.r = r;
    p.g = g;
    p.b = b;
    p.a = a;
    p.z16 = cmd->u.lfb.has_z ? cmd->u.lfb.z : (uint16_t)(st->zacolor & 0xFFFFu);
    p.z_raw = (int64_t)p.z16 << 12;
    // The W handed to the pipeline: the 16 MSBs of the fraction come
    // from the pixel's Z or from zaColor per lfbMode[14] (V2 p.53).
    uint16_t wsrc = (mode & 0x4000u) ? (uint16_t)(st->zacolor & 0xFFFFu) : (uint16_t)p.z16;
    p.w_raw = (int64_t)wsrc << 14;
    p.w8 = v2_iter_w8(p.w_raw, (st->fcp >> 28) & 1u);
    // lfbMode[5:4] selects the buffer an LFB write goes to, pipeline or
    // not (V2 §5.21 p.51); fbzMode's draw buffer is for triangles.
    p.dst_buf = buffer > 1u ? 0u : buffer;
    p.tex_argb = 0;
    if (dbg)
        v2_pixel_pipe_dbg(st, tgt, &p);
    else
        v2_pixel_pipe_plain(st, tgt, &p);
}

// The 2D engine's SGRAM block fill (bltCommand FRECTFILL + GO), in page
// space: each "row" is one 4 KB page, x counts 8-byte units, y counts
// pages, and the 16-bit bltColor is replicated across the span
// [Glide-src incsrc/cvgdefs.h SSTG_*].  A memory fill, not the pixel
// pipeline: no stats counters.
static void v2_blt_fill(v2_target_t *tgt, const v2_cmd_t *cmd) {
    uint32_t base = cmd->u.blt.base, x0 = cmd->u.blt.x0, y0 = cmd->u.blt.y0;
    uint16_t color = cmd->u.blt.color;
    uint8_t le[2] = {(uint8_t)color, (uint8_t)(color >> 8)};
    for (uint32_t r = 0; r < cmd->u.blt.rows; r++) {
        uint32_t addr = (base + (y0 + r) * 4096u + x0 * 8u) & V2_FB_MASK;
        uint32_t n = cmd->u.blt.units * 4u; // four 565 pixels per unit
        if (addr + 2u * n <= V2_RASTER_FB_SIZE) {
            // The common case: one contiguous run of 16-bit stores.
            uint8_t *p = tgt->fb + addr;
            for (uint32_t i = 0; i < n; i++)
                memcpy(p + 2u * i, le, 2);
            continue;
        }
        for (uint32_t i = 0; i < n; i++) { // a run that wraps the 4 MB framebuffer
            uint32_t a = (addr + i * 2u) & V2_FB_MASK;
            tgt->fb[a] = le[0];
            tgt->fb[(a + 1u) & V2_FB_MASK] = le[1];
        }
    }
}

// ============================================================
// The executor entry
// ============================================================

// One body, two copies: v2_raster_execute (the plain walker) and
// v2_raster_execute_dbg (the instruments compiled in).
V2_INLINE void v2_raster_execute_t(const v2_draw_state_t *st, v2_target_t *tgt, const v2_cmd_t *cmd, const bool dbg) {
    switch ((v2_cmd_kind_t)cmd->kind) {
    case V2_CMD_TRIANGLE:
        v2_sw_triangle_t(st, tgt, &cmd->u.tri, dbg);
        break;
    case V2_CMD_FASTFILL:
        v2_sw_fastfill_t(st, tgt, dbg);
        break;
    case V2_CMD_LFB_PIXEL:
        v2_lfb_pixel_t(st, tgt, cmd, dbg);
        break;
    case V2_CMD_LFB_SPAN:
        for (uint32_t i = 0; i < cmd->u.span.n; i++) {
            v2_cmd_t px;
            v2_lfb_span_pixel(cmd, i, &px);
            v2_lfb_pixel_t(st, tgt, &px, dbg);
        }
        break;
    case V2_CMD_FB_STORE16: {
        uint32_t at = v2_fb_addr(st, cmd->u.store.buffer, cmd->u.store.x, cmd->u.store.y);
        tgt->fb[at] = (uint8_t)cmd->u.store.px;
        tgt->fb[(at + 1u) & V2_FB_MASK] = (uint8_t)(cmd->u.store.px >> 8);
        break;
    }
    case V2_CMD_TEX_WRITE:
        for (uint32_t i = 0; i < cmd->u.tex.n; i++) {
            uint32_t dis = (i == 0 ? cmd->u.tex.dis_first : 0u) | (i + 1u == cmd->u.tex.n ? cmd->u.tex.dis_last : 0u);
            v2_tex_write(st, tgt, cmd->u.tex.off + 4u * i, cmd->u.tex.words[i], dis);
        }
        break;
    case V2_CMD_PALETTE:
        tgt->palette[cmd->u.pal.tmu][cmd->u.pal.index] = cmd->u.pal.rgb;
        tgt->pal_gen[cmd->u.pal.tmu]++;
        break;
    case V2_CMD_NCC:
        tgt->ncc[cmd->u.ncc.tmu][cmd->u.ncc.table][cmd->u.ncc.off] = cmd->u.ncc.value;
        tgt->pal_gen[cmd->u.ncc.tmu]++;
        break;
    case V2_CMD_BLT_FILL:
        v2_blt_fill(tgt, cmd);
        break;
    case V2_CMD_STAT_CLEAR:
        tgt->pixels_in = tgt->chroma_fail = tgt->zfunc_fail = tgt->afunc_fail = tgt->pixels_out = 0;
        break;
    case V2_CMD_STIPPLE:
        tgt->stipple = cmd->u.stipple.value;
        break;
    case V2_CMD_GPU_ENGAGE:
    case V2_CMD_GPU_PRESENT:
    case V2_CMD_GPU_GAMMA:
    case V2_CMD_GPU_READBACK:
        break; // the takeover's own traffic: nothing for the walker
    }
}

void v2_raster_execute(const v2_draw_state_t *st, v2_target_t *tgt, const v2_cmd_t *cmd) {
    v2_raster_execute_t(st, tgt, cmd, false);
}

// The instrumented walker: the watch and the cross-check compiled in.
static void v2_raster_execute_dbg(const v2_draw_state_t *st, v2_target_t *tgt, const v2_cmd_t *cmd) {
    v2_raster_execute_t(st, tgt, cmd, true);
}

// ============================================================
// Backends — WHERE the executor runs
// ============================================================

#define V2_STATE_SLOTS 1024u // draw-state ring (power of two)
#define V2_QUEUE_DEPTH 4096u // thread backend command ring (power of two)

typedef enum v2_backend_kind {
    V2_BACKEND_SW,
    V2_BACKEND_SW_DEBUG, // the synchronous walker with an instrument on (watch, xcheck): reports "sw"
    V2_BACKEND_NULL,
    V2_BACKEND_THREAD,
    V2_BACKEND_WEBGPU // the thread backend whose worker translates for the browser's GPU (voodoo2_gpu.c)
} v2_backend_kind_t;

struct v2_raster {
    v2_backend_kind_t kind;
    v2_target_t *tgt;
    v2_state_build_fn build;
    void *ctx;
    rq_t rq; // the draw-state ring and, threaded, the worker (raster_queue.h)
    v2_gpu_t *gpu; // the WebGPU translator (V2_BACKEND_WEBGPU only)
    char stats_buf[1024];
};

// The producer's state build, as the queue calls it (rq_build_fn).
static void v2_state_build(void *ctx, void *state) {
    v2_raster_t *r = (v2_raster_t *)ctx;
    r->build(r->ctx, (v2_draw_state_t *)state);
}

// The worker's per-command step (rq_exec_fn): the translator when the
// WebGPU takeover attached one, else the walker.
static void v2_worker_exec(void *ctx, const void *cmd) {
    v2_raster_t *r = (v2_raster_t *)ctx;
    const v2_cmd_t *c = (const v2_cmd_t *)cmd;
    v2_draw_state_t *st = rq_state(&r->rq, c->state);
    if (r->gpu)
        v2_gpu_execute(r->gpu, st, r->tgt, c);
    else
        v2_raster_execute(st, r->tgt, c);
}

// The same with the cross-check compiled in (pci_option xcheck=on), the
// step v2_thread_start picks for that card: the plain step never tests.
static void v2_worker_exec_dbg(void *ctx, const void *cmd) {
    v2_raster_t *r = (v2_raster_t *)ctx;
    const v2_cmd_t *c = (const v2_cmd_t *)cmd;
    v2_draw_state_t *st = rq_state(&r->rq, c->state);
    if (r->gpu)
        v2_gpu_execute(r->gpu, st, r->tgt, c);
    else
        v2_raster_execute_dbg(st, r->tgt, c);
}

// The worker's step before it sleeps (rq_idle_fn): publish the
// translator's open draw range.
static void v2_worker_idle(void *ctx) {
    v2_raster_t *r = (v2_raster_t *)ctx;
    if (r->gpu)
        v2_gpu_idle(r->gpu);
}

// Starts the worker over the command ring.
static bool v2_thread_start(v2_raster_t *r) {
    return rq_start_thread(&r->rq, sizeof(v2_cmd_t), V2_QUEUE_DEPTH,
                           r->tgt->xcheck ? v2_worker_exec_dbg : v2_worker_exec, v2_worker_idle, r);
}

v2_raster_t *v2_raster_create(const char *kind, v2_target_t *tgt, v2_state_build_fn build, void *ctx) {
    v2_raster_t *r = (v2_raster_t *)calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->tgt = tgt;
    r->build = build;
    r->ctx = ctx;
    if (!rq_init(&r->rq, sizeof(v2_draw_state_t), V2_STATE_SLOTS, v2_state_build, r)) {
        free(r);
        return NULL;
    }
    r->kind = V2_BACKEND_SW;
    v2_dither_tables_init();
    if (kind && strcmp(kind, "null") == 0) {
        r->kind = V2_BACKEND_NULL;
    } else if (kind && strcmp(kind, "thread") == 0) {
#if GS_RASTER_THREAD_BACKEND
        if (v2_raster_watch_armed(tgt)) {
            LOG(1, "raster=thread refused while the pixel-provenance watch is armed — using the synchronous walker");
        } else if (v2_thread_start(r)) {
            r->kind = V2_BACKEND_THREAD;
        } else {
            LOG(0, "raster=thread: could not start the worker thread — using the synchronous walker");
        }
#else
        LOG(1, "raster=thread: this build compiled the thread backend out (GS_RASTER_THREAD_BACKEND=0) — using the "
               "synchronous walker");
#endif
    } else if (kind && strcmp(kind, "webgpu") == 0) {
        // The takeover: the thread backend with a translator in the
        // worker.  The translator attaches the browser's GPU worker (or
        // reports that it cannot); the pthread is started after it, so
        // the worker finds r->gpu set from its first command.
#if GS_RASTER_THREAD_BACKEND
        if (v2_raster_watch_armed(tgt)) {
            LOG(1, "raster=webgpu refused while the pixel-provenance watch is armed — using the synchronous walker");
        } else {
            r->gpu = v2_gpu_create(tgt);
            if (v2_thread_start(r))
                r->kind = r->gpu ? V2_BACKEND_WEBGPU : V2_BACKEND_THREAD;
            else
                LOG(0, "raster=webgpu: could not start the worker thread — using the synchronous walker");
        }
#else
        LOG(1, "raster=webgpu: this build compiled the thread backend out (GS_RASTER_THREAD_BACKEND=0) — using the "
               "synchronous walker");
#endif
    } else if (kind && strcmp(kind, "sw") != 0) {
        LOG(1, "unknown raster backend '%s' — using the synchronous walker", kind);
    }
    v2_raster_instruments_changed(r);
    return r;
}

void v2_raster_instruments_changed(v2_raster_t *r) {
    // Only the synchronous walker switches copies here; the worker's
    // step was chosen when it started (v2_thread_start)
    if (r->kind == V2_BACKEND_SW || r->kind == V2_BACKEND_SW_DEBUG)
        r->kind = (r->tgt->xcheck || v2_raster_watch_armed(r->tgt)) ? V2_BACKEND_SW_DEBUG : V2_BACKEND_SW;
}

bool v2_raster_is_walker(const v2_raster_t *r) {
    return r->kind == V2_BACKEND_SW || r->kind == V2_BACKEND_SW_DEBUG;
}

void v2_raster_destroy(v2_raster_t *r) {
    if (!r)
        return;
    bool threaded = r->rq.threaded;
    rq_stats_t st;
    rq_fini(&r->rq, &st); // drains and joins the worker first
    // The thread backend's decomposition, at teardown (V2_LOG_STATS)
    if (threaded)
        LOG(V2_LOG_STATS,
            "raster=thread stats: %llu commands, %llu syncs (%llu waited), %llu room waits, %llu state waits, "
            "%.3f s waited total, %llu worker sleeps, worker cpu %.1f s",
            (unsigned long long)st.n_submit, (unsigned long long)st.n_sync, (unsigned long long)st.n_sync_wait,
            (unsigned long long)st.n_room_wait, (unsigned long long)st.n_state_wait, (double)st.wait_ns * 1e-9,
            (unsigned long long)st.n_worker_sleep, st.worker_cpu_s);
    v2_gpu_destroy(r->gpu); // after the worker joined: the translator's ring is idle
    free(r);
}

const char *v2_raster_name(const v2_raster_t *r) {
    switch (r->kind) {
    case V2_BACKEND_NULL:
        return "null";
    case V2_BACKEND_THREAD:
        return "thread";
    case V2_BACKEND_WEBGPU:
        return "webgpu";
    default:
        return "sw";
    }
}

void v2_raster_state_dirty(v2_raster_t *r) {
    rq_state_dirty(&r->rq);
}

void v2_raster_sync(v2_raster_t *r) {
    rq_sync(&r->rq);
}

void v2_raster_submit(v2_raster_t *r, v2_cmd_t *cmd) {
    // Charge the command to the current draw state (built now if dirty)
    cmd->state = (uint16_t)rq_begin(&r->rq);
    switch (r->kind) {
    case V2_BACKEND_NULL:
        if (cmd->kind == V2_CMD_TRIANGLE)
            return; // the null backend draws nothing — fastfill stays: it is the clear path
        v2_raster_execute(rq_state(&r->rq, cmd->state), r->tgt, cmd);
        return;
    case V2_BACKEND_SW:
        v2_raster_execute(rq_state(&r->rq, cmd->state), r->tgt, cmd);
        return;
    case V2_BACKEND_SW_DEBUG:
        v2_raster_execute_dbg(rq_state(&r->rq, cmd->state), r->tgt, cmd);
        return;
    case V2_BACKEND_THREAD:
    case V2_BACKEND_WEBGPU:
        rq_enqueue(&r->rq, cmd);
        return;
    }
}

// ============================================================
// The WebGPU takeover's producer-side face (voodoo2_raster.h)
// ============================================================
// Each call becomes a command through the queue, so it lands in order
// with the draws around it; on every other backend they are no-ops.

static void v2_submit_gpu(v2_raster_t *r, v2_cmd_kind_t kind, uint32_t flags, uint32_t addr, uint32_t len) {
    v2_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.kind = (uint8_t)kind;
    cmd.u.gpu.flags = flags;
    cmd.u.gpu.addr = addr;
    cmd.u.gpu.len = len;
    v2_raster_submit(r, &cmd);
}

void v2_raster_sync_fb(v2_raster_t *r, uint32_t addr, uint32_t len, bool guest) {
    if (r->kind == V2_BACKEND_WEBGPU && v2_gpu_engaged(r->gpu))
        v2_submit_gpu(r, V2_CMD_GPU_READBACK, guest ? 1u : 0u, addr, len);
    v2_raster_sync(r);
}

void v2_raster_engage(v2_raster_t *r, bool drives, bool discard) {
    if (r->kind != V2_BACKEND_WEBGPU)
        return;
    v2_submit_gpu(r, V2_CMD_GPU_ENGAGE, (drives ? 1u : 0u) | (discard ? 0u : 2u), 0, 0);
}

void v2_raster_present(v2_raster_t *r, uint32_t fb_base) {
    if (r->kind != V2_BACKEND_WEBGPU)
        return;
    v2_submit_gpu(r, V2_CMD_GPU_PRESENT, 0, fb_base, 0);
}

void v2_raster_gamma(v2_raster_t *r, const uint8_t lut[3][256]) {
    if (r->kind != V2_BACKEND_WEBGPU)
        return;
    // Four 192-byte chunks: the command's texture-download payload is
    // the largest one it carries.
    const uint8_t *bytes = &lut[0][0];
    for (uint32_t chunk = 0; chunk < 4u; chunk++) {
        v2_cmd_t cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.kind = V2_CMD_GPU_GAMMA;
        cmd.u.tex.off = chunk;
        cmd.u.tex.n = V2_TEX_WRITE_MAX_WORDS;
        cmd.u.tex.dis_first = cmd.u.tex.dis_last = 0;
        memcpy(cmd.u.tex.words, bytes + chunk * 192u, 192u);
        v2_raster_submit(r, &cmd);
    }
}

bool v2_raster_presents(const v2_raster_t *r) {
    return r->kind == V2_BACKEND_WEBGPU && v2_gpu_engaged(r->gpu);
}

const char *v2_raster_gpu_stats(v2_raster_t *r, char *buf, size_t n) {
    if (r->kind != V2_BACKEND_WEBGPU) {
        if (n)
            buf[0] = 0;
        return buf;
    }
    return v2_gpu_stats(r->gpu, buf, n);
}
