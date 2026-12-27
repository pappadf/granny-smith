// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// voodoo2_lfb.c
// The Voodoo2's linear frame buffer and texture memory addressing: the
// LFB's 1024-pixel logical scanline onto the tiled colour and aux buffers,
// its pixel formats and lane transforms, and the TMUs' LOD layout.

#include "voodoo2_priv.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(voodoo2);

// LFB addressing
// ============================================================
// Software addresses the LFB as a 1024-pixel logical scanline: offset =
// (y<<11 | x<<1) bytes for 16-bit formats [V2 p.114 §9].  The physical
// placement models the DRAM layout linearly: colour buffer K starts at
// K x memOffset pages (fbiInit2[19:11], 4 KB pages), the aux/depth
// buffer after the colour buffers (count per fbiInit5[10:9]), and a row
// is tilesInX x 32 pixels wide ({fbiInit1[24], fbiInit1[7:4],
// fbiInit6[30]} [V2 pp.68,73]).  The map is injective within the 4 MB
// framebuffer and ALIASES modulo its size — which is load-bearing:
// Glide and sstfb size memory by writing sentinels and watching which
// addresses alias, so unpopulated space must wrap, never read as zero
// or all-ones [3dfx-src fbiMemSize, GPL-src].

uint32_t v2_tiles_in_x(const voodoo2_t *v) {
    uint32_t t = ((v->reg[R_FBIINIT1] >> 24) & 1u) << 5;
    t |= ((v->reg[R_FBIINIT1] >> 4) & 0xFu) << 1;
    t |= (v->reg[R_FBIINIT6] >> 30) & 1u;
    return t ? t : 20u; // unprogrammed: 640 wide
}

uint32_t v2_color_buffers(const voodoo2_t *v) {
    // fbiInit5[10:9]: 0 = 2 colour + 1 aux, 1 = 3 + 0, 2 = 3 + 1.
    uint32_t alloc = (v->reg[R_FBIINIT5] >> 9) & 3u;
    return (alloc == 0u) ? 2u : 3u;
}

// Physical byte address of a 16-bit pixel in a selected buffer.
// `buffer` is the SOFTWARE select: 0 = front (the displayed buffer),
// 1 = back (the other colour buffer), 3 = the aux/depth buffer.  The
// front/back names follow the displayed buffer across swaps.
uint32_t v2_buffer_addr(const voodoo2_t *v, uint32_t buffer, uint32_t x, uint32_t y) {
    uint32_t mem_off_pages = (v->reg[R_FBIINIT2] >> FBIINIT2_MEMOFF_SHIFT) & FBIINIT2_MEMOFF_MASK;
    if (!mem_off_pages)
        mem_off_pages = 150u; // unprogrammed: one 640x480 16bpp buffer
    uint32_t phys;
    if (buffer == 3u)
        phys = v2_color_buffers(v);
    else if (buffer <= 1u)
        phys = buffer ^ v->displayed_buffer;
    else
        phys = buffer;
    uint32_t base = phys * mem_off_pages * 4096u;
    uint32_t stride = v2_tiles_in_x(v) * 32u * 2u;
    return (base + y * stride + x * 2u) & (V2_FB_SIZE - 1u);
}

// Resolve an LFB-face access to (buffer, x, y).  Reads are always two
// 16-bit pixels per doubleword whatever the write format [V2 p.56].
// The Y origin here is lfbMode[13]'s — which governs ALL reads and the
// bypass writes; pipeline-processed writes use fbzMode[17] instead
// (V2 p.53), which the pipeline path applies itself.
void v2_lfb_locate(const voodoo2_t *v, uint32_t off, bool write, uint32_t *buffer, uint32_t *x, uint32_t *y) {
    uint32_t mode = v->reg[R_LFBMODE];
    bool wide = write && (LFB_FMT(mode) >= 4u && LFB_FMT(mode) <= 5u);
    *x = wide ? ((off >> 2) & 0x3FFu) : ((off >> 1) & 0x3FFu);
    *y = wide ? ((off >> 12) & 0x3FFu) : ((off >> 11) & 0x3FFu);
    // lfbMode[13]'s bottom origin governs all reads and BYPASS writes;
    // a pipeline-processed write flips per fbzMode[17] inside
    // v2_lfb_pixel instead (V2 p.53).
    if (LFB_Y_ORIGIN(mode) && !(write && LFB_PIPELINE(mode)))
        *y = (v2_y_sub(v) - *y) & 0x3FFu;
    if (write) // bypassed depth+depth writes go straight to the aux buffer
        *buffer = (LFB_FMT(mode) == LFB_FMT_ZZ && !LFB_PIPELINE(mode)) ? 3u : LFB_WRITE_BUF(mode);
    else
        *buffer = (LFB_READ_BUF(mode) == 2u) ? 3u : LFB_READ_BUF(mode);
}

// Expand one 16-bit LFB colour datum to 8-bit channels per the write
// format and colour-lane selection (V2 §5.21.1).  Returns whether the
// format carried an alpha.
bool v2_lfb_expand16(uint32_t fmt, uint32_t lanes, uint16_t d, uint32_t *r, uint32_t *g, uint32_t *b, uint32_t *a) {
    bool bgr = lanes & 1u; // lanes 1 and 3 exchange red and blue
    uint32_t c1, c2, c3;
    bool has_a = false;
    if (fmt == 0u || fmt == 12u) { // 5-6-5
        c1 = (d >> 11) & 0x1Fu;
        c2 = (d >> 5) & 0x3Fu;
        c3 = d & 0x1Fu;
        c1 = display_expand5(c1);
        c2 = display_expand6(c2);
        c3 = display_expand5(c3);
        *a = 255;
    } else { // x-5-5-5 or 1-5-5-5
        // Lanes 0/1 put the alpha bit at 15 and the colour in 14:0;
        // lanes 2/3 the colour in 15:1 and the alpha in bit 0 (V2 p.54).
        bool alpha_low = lanes >= 2u;
        uint32_t c = alpha_low ? (uint32_t)d >> 1 : d;
        uint32_t abit = alpha_low ? d & 1u : (uint32_t)d >> 15;
        c1 = (c >> 10) & 0x1Fu;
        c2 = (c >> 5) & 0x1Fu;
        c3 = c & 0x1Fu;
        c1 = display_expand5(c1);
        c2 = display_expand5(c2);
        c3 = display_expand5(c3);
        if (fmt == 2u || fmt == 14u) {
            *a = abit ? 255u : 0u;
            has_a = true;
        } else {
            *a = 255;
        }
    }
    *r = bgr ? c3 : c1;
    *g = c2;
    *b = bgr ? c1 : c3;
    return has_a;
}

// The write transforms, applied in the documented order: byte swizzle
// FIRST (lfbMode[12], all incoming data), then 16-bit word swap
// (lfbMode[11]), then lane selection [V2 p.53 "Very Important Note"].
// The read path below applies the REVERSE order — lanes, word swap
// (lfbMode[15]), swizzle (lfbMode[16]) [V2 p.56].  Deliberately two
// functions: a shared helper with a direction flag is exactly the shape
// in which a later edit inverts the order.
uint32_t v2_lfb_write_transform(const voodoo2_t *v, uint32_t le_value) {
    uint32_t mode = v->reg[R_LFBMODE];
    if (LFB_WR_SWIZZLE(mode))
        le_value = __builtin_bswap32(le_value);
    // "16-bit word swapping is never performed on LFB data when data
    // formats 4 and 5 are used" (V2 p.53).
    if (LFB_WR_WORDSWAP(mode) && LFB_FMT(mode) != 4u && LFB_FMT(mode) != 5u)
        le_value = (le_value >> 16) | (le_value << 16);
    // Lane selection (ARGB orderings) applies to the colour formats when
    // pixels are composed; the 16-bit stores modelled here carry their
    // pixels through unchanged (lanes land with the rasteriser's colour
    // formats).
    return le_value;
}

uint32_t v2_lfb_read_transform(const voodoo2_t *v, uint32_t le_value) {
    uint32_t mode = v->reg[R_LFBMODE];
    if (LFB_RD_WORDSWAP(mode))
        le_value = (le_value >> 16) | (le_value << 16);
    if (LFB_RD_SWIZZLE(mode))
        le_value = __builtin_bswap32(le_value);
    return le_value;
}

void v2_lfb_store16(voodoo2_t *v, uint32_t buffer, uint32_t x, uint32_t y, uint16_t le_pixel) {
    v2_lfb_span_flush(v); // in submission order behind any gathered pixels
    v2_cmd_t cmd;
    cmd.kind = V2_CMD_FB_STORE16;
    cmd.u.store.buffer = buffer;
    cmd.u.store.x = x;
    cmd.u.store.y = y;
    cmd.u.store.px = le_pixel;
    v2_raster_submit(v->raster, &cmd);
}

// Only after v2_raster_sync(): the shadow is authoritative then.
uint16_t v2_lfb_load16(const voodoo2_t *v, uint32_t buffer, uint32_t x, uint32_t y) {
    uint32_t at = v2_buffer_addr(v, buffer, x, y);
    return (uint16_t)(v->fb_ram[at] | ((uint16_t)v->fb_ram[(at + 1u) & (V2_FB_SIZE - 1u)] << 8));
}

// ============================================================
// Texture memory
// ============================================================
// Write-only from PCI; reads return undefined data [V2 p.119].  The
// aperture address selects the TMU in bits 22:21 and the texel address
// below [V2 p.119 §10].  Writes alias modulo the ADDRESSABLE size: the
// populated size, further clamped to 2 MB while trexInit0's second-RAS
// bit is clear — which is exactly what Glide's sense() probe toggles to
// size the memory [3dfx-src sst1InitGetTmuMemory].
#define TREXINIT0_SECOND_RAS 0x00004000u

uint32_t v2_tmu_addressable(const voodoo2_t *v, int tmu) {
    uint32_t size = v->tex_size;
    if (!(v->tmu_reg[tmu][R_TREXINIT0 - V2_TMU_REG_FIRST] & TREXINIT0_SECOND_RAS) && size > V2_TMU_2MB)
        size = V2_TMU_2MB;
    return size;
}

// Per-TMU register shortcuts.
uint32_t v2_tmu_r(const voodoo2_t *v, int tmu, int idx) {
    return v->tmu_reg[tmu][idx - V2_TMU_REG_FIRST];
}

// True when the TMU's format is one of the 8-bit texel formats (0-7).
static bool v2_tmu_is8bit(const voodoo2_t *v, int tmu) {
    return ((v2_tmu_r(v, tmu, R_TEXTUREMODE) >> 8) & 0xFu) < 8u;
}

// The size of one LOD level in bytes, from the spec's own table — kept
// VERBATIM, because the small levels have alignment floors that pure
// arithmetic gets wrong (V2 p.118: LOD 5 at 8:1 is 2^2 units, not 2^1).
// Values are log2 of the size in 8-byte units for 16-bit texels; 8-bit
// texels are half, which the table's own examples accumulate in
// half-units ("a remaining half can not be used" by another texture).
static uint32_t v2_lod_bytes(int lod, uint32_t aspect, bool is8) {
    static const uint8_t log2_units[9][4] = {
        {14, 13, 12, 11},
        {12, 11, 10, 9 },
        {10, 9,  8,  7 },
        {8,  7,  6,  5 },
        {6,  5,  4,  3 },
        {4,  3,  2,  2 },
        {2,  1,  1,  1 },
        {0,  0,  0,  0 },
        {0,  0,  0,  0 },
    };
    if (lod > 8)
        lod = 8;
    uint32_t bytes = 8u << log2_units[lod][aspect & 3u];
    return is8 ? bytes / 2u : bytes;
}

// Byte offset of LOD `lod`'s data relative to where LOD 0 would start —
// the mip chain packed contiguously, honouring lod_tsplit/lod_odd (a
// split texture stores only every other level).  This function plus
// v2_lod_bytes IS the address calculator the spec's three worked
// examples pin (V2 p.118; asserted in the integration test).
uint32_t v2_lod_offset(const voodoo2_t *v, int tmu, int lod) {
    uint32_t tlod = v2_tmu_r(v, tmu, R_TLOD);
    uint32_t aspect = (tlod >> 21) & 3u;
    bool is8 = v2_tmu_is8bit(v, tmu);
    bool tsplit = (tlod >> 19) & 1u;
    uint32_t odd = (tlod >> 18) & 1u;
    uint32_t off = 0;
    for (int l = 0; l < lod && l <= 8; l++) {
        if (tsplit && ((uint32_t)l & 1u) != odd)
            continue; // split textures skip the other parity's levels
        off += v2_lod_bytes(l, aspect, is8);
    }
    return off;
}

// Width and height of LOD `lod` in texels (aspect and s-is-wider).
void v2_lod_dims(const voodoo2_t *v, int tmu, int lod, uint32_t *w, uint32_t *h) {
    uint32_t tlod = v2_tmu_r(v, tmu, R_TLOD);
    uint32_t aspect = (tlod >> 21) & 3u;
    bool s_wider = (tlod >> 20) & 1u;
    uint32_t major = 256u >> (lod > 8 ? 8 : lod);
    if (!major)
        major = 1;
    uint32_t minor = major >> aspect;
    if (!minor)
        minor = 1;
    *w = s_wider ? major : minor;
    *h = s_wider ? minor : major;
    if (aspect == 0u)
        *w = *h = major; // square
}

// Base DRAM address of LOD `lod`: texBaseAddr (or the supplemental
// register for its range under tmultibaseaddr) in 8-byte units, plus the
// packed-chain offset.  texbaseaddr legitimately wraps below zero (V2 p.116); the
// modulo of the addressable size makes that work.
uint32_t v2_tex_lod_base(const voodoo2_t *v, int tmu, int lod) {
    uint32_t tlod = v2_tmu_r(v, tmu, R_TLOD);
    int base_reg = R_TEXBASE;
    if ((tlod >> 24) & 1u) { // tmultibaseaddr
        if (lod == 1)
            base_reg = R_TEXBASE_1;
        else if (lod == 2)
            base_reg = R_TEXBASE_2;
        else if (lod >= 3)
            base_reg = R_TEXBASE_38;
    }
    // All four registers hold the VIRTUAL LOD-0 base of the chain
    // (V2 §5.89 p.85, defined through §10 p.116; Glide's multibase code
    // writes each one as its range's start minus the sizes of the levels
    // above it), so every level adds its packed-chain offset.
    return (v2_tmu_r(v, tmu, base_reg) & 0x7FFFFu) * 8u + v2_lod_offset(v, tmu, lod);
}

// The Y-origin flip's subtraction value: a bottom-origin row y lands on
// row y_sub - y.  The chip takes it from fbiInit3[31:22], "Y Origin Swap
// subtraction value" [V2 §5.55 p.70]; Glide's init programs the screen
// height minus one there.
uint32_t v2_y_sub(const voodoo2_t *v) {
    return (v->reg[R_FBIINIT3] >> 22) & 0x3FFu;
}

// Screen height, from videoDimensions.
uint32_t v2_screen_height(const voodoo2_t *v) {
    uint32_t h = (v->reg[R_VIDEODIM] >> 16) & 0x7FFu;
    return (h && h <= V2_SCANOUT_MAX_H) ? h : 480u;
}

// Clip rectangle in top-of-screen coordinates (always applied: the spec
// says rendering outside the screen with clipping off is undefined, so
// the model clips to the rectangle when enabled and to the raster
// otherwise).
void v2_clip_rect(const voodoo2_t *v, int32_t *x0, int32_t *x1, int32_t *y0, int32_t *y1) {
    if (v->reg[R_FBZMODE] & 1u) {
        *x0 = (int32_t)((v->reg[R_CLIPLR] >> 16) & 0xFFFu);
        *x1 = (int32_t)(v->reg[R_CLIPLR] & 0xFFFu);
        *y0 = (int32_t)((v->reg[R_CLIPTB] >> 16) & 0xFFFu);
        *y1 = (int32_t)(v->reg[R_CLIPTB] & 0xFFFu);
    } else {
        *x0 = 0;
        *x1 = 1024;
        *y0 = 0;
        *y1 = (int32_t)v2_screen_height(v);
    }
}

// ============================================================
