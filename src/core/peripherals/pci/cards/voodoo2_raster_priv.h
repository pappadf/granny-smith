// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// voodoo2_raster_priv.h
// Helpers shared between the executor (voodoo2_raster.c) and the WebGPU
// translator (voodoo2_gpu.c): the framebuffer and texture-memory
// addressing, and the normative texel expansion the translator reuses
// to build GPU textures from the shadow texture RAM.  Private to the
// two translation units; the card never includes this.

#ifndef VOODOO2_RASTER_PRIV_H
#define VOODOO2_RASTER_PRIV_H

#include "voodoo2_raster.h"

#define V2_FB_MASK (V2_RASTER_FB_SIZE - 1u)

// The per-pixel leaf helpers are forced inline.
#define V2_INLINE static inline __attribute__((always_inline))

// Physical byte address of a 16-bit pixel in a software-selected
// buffer (0 front, 1 back, 3 aux); the bases were resolved by the
// producer against the displayed buffer when the state was snapshotted.
V2_INLINE uint32_t v2_fb_addr(const v2_draw_state_t *st, uint32_t buffer, uint32_t x, uint32_t y) {
    return (st->buf_base[buffer & 3u] + y * st->stride + x * 2u) & V2_FB_MASK;
}

// DRAM byte address of texel (s,t) at `lod`.
V2_INLINE uint32_t v2_texel_addr(const v2_tmu_state_t *tm, int lod, uint32_t s, uint32_t t) {
    uint32_t texel_bytes = tm->is8 ? 1u : 2u;
    uint32_t addr = tm->lod_base[lod] + (t * tm->lod_w[lod] + s) * texel_bytes;
    return addr & tm->mask;
}

// The triangle's vertex bounding box in 12.4 fixed point.  The walker and
// the GPU translator both derive their pixel box (and the translator its
// scissor and fallbacks) from it, so they must agree: one copy.
V2_INLINE void v2_tri_bbox(const voodoo2_tri_t *T, int32_t *minx, int32_t *maxx, int32_t *miny, int32_t *maxy) {
    int32_t x0 = T->ax, x1 = T->ax, y0 = T->ay, y1 = T->ay;
    // Widen by vertex B, then C, on each axis
    x0 = T->bx < x0 ? T->bx : x0;
    x0 = T->cx < x0 ? T->cx : x0;
    x1 = T->bx > x1 ? T->bx : x1;
    x1 = T->cx > x1 ? T->cx : x1;
    y0 = T->by < y0 ? T->by : y0;
    y0 = T->cy < y0 ? T->cy : y0;
    y1 = T->by > y1 ? T->by : y1;
    y1 = T->cy > y1 ? T->cy : y1;
    *minx = x0, *maxx = x1, *miny = y0, *maxy = y1;
}

// Pixel `i` of an LFB span command as the single-pixel command it stands
// for: the executor and the translator run spans through their LFB-pixel
// paths.
V2_INLINE void v2_lfb_span_pixel(const v2_cmd_t *span, uint32_t i, v2_cmd_t *out) {
    uint32_t argb = span->u.span.argb[i];
    out->kind = V2_CMD_LFB_PIXEL;
    out->state = span->state;
    out->u.lfb.buffer = span->u.span.buffer;
    out->u.lfb.x = span->u.span.x + i;
    out->u.lfb.y = span->u.span.y;
    out->u.lfb.a = argb >> 24;
    out->u.lfb.r = (argb >> 16) & 0xFFu;
    out->u.lfb.g = (argb >> 8) & 0xFFu;
    out->u.lfb.b = argb & 0xFFu;
    out->u.lfb.z = span->u.span.z[i];
    out->u.lfb.has_z = span->u.span.has_z;
    out->u.lfb.write_color = span->u.span.write_color;
    out->u.lfb.write_z = span->u.span.write_z;
}

// Clamp or wrap one texel coordinate against a level dimension.
V2_INLINE uint32_t v2_tex_coord(int32_t c, uint32_t dim, bool clamp) {
    if (clamp)
        return (uint32_t)(c < 0 ? 0 : (c >= (int32_t)dim ? (int32_t)dim - 1 : c));
    return (uint32_t)c & (dim - 1u);
}

// Read the raw texel at an already clamped/wrapped (s,t).
V2_INLINE uint32_t v2_texel_raw(const v2_tmu_state_t *tm, const v2_target_t *tgt, int tmu, int lod, uint32_t s,
                                uint32_t t) {
    uint32_t at = v2_texel_addr(tm, lod, s, t);
    const uint8_t *ram = tgt->tex[tmu];
    if (tm->is8)
        return ram[at];
    return ram[at] | ((uint32_t)ram[(at + 1u) & tm->mask] << 8);
}

// Expand one raw texel to 32-bit ARGB per the tformat table (V2 p.81).
uint32_t v2_texel_expand(const v2_tmu_state_t *tm, const v2_target_t *tgt, int tmu, uint32_t raw);
// The 256-entry expansion cache for the 8-bit formats, rebuilt when the
// (format, NCC select, palette/NCC generation) key changes.
const uint32_t *v2_expand_lut(const v2_tmu_state_t *tm, v2_target_t *tgt, int tmu);

#endif // VOODOO2_RASTER_PRIV_H
