// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// rage128_raster.c
// The ATI Rage 128 GL's 3D engine: the setup engine's primitives (points,
// lines, triangles from the CCE's vertex walker), the two texture units and
// their combine stages, texture lighting, specular, fog, colour key, alpha
// test, stencil and Z, alpha blending, dither, the 2D datapath's ROP3 and
// brush (polygon stipple) and the write mask.
//
// The engine draws what the CCE hands it (rage128_cce.c decodes the 3D
// packets into vertices) against a snapshot of its registers taken once per
// primitive batch.  The state is the 3D register set plus 2D state the 3D
// copies alias: DST_PITCH_OFFSET_C is DST_PITCH_OFFSET, SC_*_C the
// scissors, PLANE_3D_MASK_C the write mask, DP_GUI_MASTER_CNTL_C the data
// path whose DST_DATATYPE is the colour buffer's format (rage128_2d.c
// keeps those aliases).
//
// Conventions the manuals do not give, CHOSEN here and pinned by the
// rage128-3d test (docs/internals/core/peripherals/pci/cards/rage128.md):
//   * vertex X/Y snap to the sub-pixel grid (SUB_PIX_AMNT: 1/16 or 1/4) by
//     truncation, or rounding with FPU_ROUND_EN, after WINDOW_XY_OFFSET;
//   * a pixel is covered when its centre (x+0.5, y+0.5) is inside the
//     triangle, ties going to top and left edges;
//   * attributes are planes in screen space; S/T are perspective-correct
//     (S·W, T·W and W interpolated, divided per pixel; TEXTURE_ST_FORMAT
//     means the vertex S/T are already S·W) unless *_TEX_PERSPECTIVE_DIS
//     says otherwise; colours,
//     fog and Z are affine;
//   * Z = z·(2^N − 1), truncated, at Z_PIX_WIDTH's N;
//   * the mip level is log2 of the largest texel step of the pixel's
//     neighbours, less LOD_BIAS/128; a texel's centre is at (i + 0.5)/size;
//   * 8-bit channel arithmetic, products rounded (x·y + 127)/255;
//   * dither is a 4 x 4 ordered matrix;
//   * lines are DDA, the end pixel left off; points light one pixel.
// Tiled surfaces (DST_TILE, Z_TILE, TEX_n_TILE) are addressed linearly:
// the engine and the 2D engine agree, so a driver that only reaches its Z
// buffer through the engines sees a consistent buffer; one that reads a
// tiled buffer through an aperture would not (a log line says so once).
//
// Truth: ATI, *RAGE 128 Software Development Guide* (SDK-G04000 Rev 0.01,
// 1999), chapter 6 and appendix F; ATI, *RAGE 128 Register Reference
// Supplement: Registers for CCE 3D Packets*; ATI, *RAGE 128 VR / RAGE 128 GL
// Register Reference Guide* (RRG-G04100-C Rev 0.02, 1999).  Where the
// documents leave a field's meaning open, Mesa's classic r128 driver's
// usage decides, and the choice is a comment.

#include "common.h"
#include "display.h"
#include "log.h"
#include "platform_clock.h"
#include "rage128_gpu.h"
#include "rage128_raster_priv.h"
#include "raster_float.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static void tell_once(rage128_t *r, uint8_t bit, const char *what) {
    if (r->told3d & bit)
        return;
    r->told3d |= bit;
    // Shown on the console whatever the level: a dropped primitive can be
    // the whole picture missing
    log_status("Rage 128 3D: %s", what);
}

// ============================================================
// Vertices
// ============================================================

// A vertex word as a float; an infinity or NaN reads as 0.
static float f32(uint32_t v) {
    float f = f32_from_bits(v);
    return isfinite(f) ? f : 0.0f;
}

static inline col_t unpack_argb(uint32_t v);

uint32_t r128_3d_vertex_dwords(uint32_t fmt) {
    uint32_t n = 3; // X, Y, Z
    n += (fmt & VCF_RHW) ? 1 : 0;
    n += (fmt & VCF_DIFFUSE_BGR) ? 3 : 0;
    n += (fmt & VCF_DIFFUSE_A) ? 1 : 0;
    n += (fmt & VCF_DIFFUSE_ARGB) ? 1 : 0;
    n += (fmt & VCF_SPEC_BGR) ? 3 : 0;
    n += (fmt & VCF_SPEC_F) ? 1 : 0;
    n += (fmt & VCF_SPEC_FRGB) ? 1 : 0;
    n += (fmt & VCF_ST) ? 2 : 0;
    n += (fmt & VCF_S2T2) ? 2 : 0;
    n += (fmt & VCF_RHW2) ? 1 : 0;
    return n;
}

static float unit255(float f) {
    f *= 255.0f;
    return f < 0.0f ? 0.0f : f > 255.0f ? 255.0f : f;
}

// Fields absent from the format take neutral values (CHOSEN; the manuals
// are silent): W = 1, an opaque white diffuse, no specular, no fog.
void r128_3d_vertex_decode(uint32_t fmt, const uint32_t *d, r128_vertex_t *v) {
    uint32_t i = 0;
    v->x = f32(d[i++]);
    v->y = f32(d[i++]);
    v->z = f32(d[i++]);
    v->rhw = (fmt & VCF_RHW) ? f32(d[i++]) : 1.0f;
    v->c[0] = v->c[1] = v->c[2] = v->c[3] = 255.0f;
    v->spec[0] = v->spec[1] = v->spec[2] = 0.0f;
    v->fog = 255.0f;
    if (fmt & VCF_DIFFUSE_BGR) {
        v->c[2] = unit255(f32(d[i++]));
        v->c[1] = unit255(f32(d[i++]));
        v->c[0] = unit255(f32(d[i++]));
    }
    if (fmt & VCF_DIFFUSE_A)
        v->c[3] = unit255(f32(d[i++]));
    if (fmt & VCF_DIFFUSE_ARGB) {
        uint32_t c = d[i++];
        v->c[0] = (float)((c >> 16) & 0xFFu);
        v->c[1] = (float)((c >> 8) & 0xFFu);
        v->c[2] = (float)(c & 0xFFu);
        v->c[3] = (float)(c >> 24);
    }
    if (fmt & VCF_SPEC_BGR) {
        v->spec[2] = unit255(f32(d[i++]));
        v->spec[1] = unit255(f32(d[i++]));
        v->spec[0] = unit255(f32(d[i++]));
    }
    if (fmt & VCF_SPEC_F)
        v->fog = unit255(f32(d[i++]));
    if (fmt & VCF_SPEC_FRGB) {
        uint32_t c = d[i++];
        v->spec[0] = (float)((c >> 16) & 0xFFu);
        v->spec[1] = (float)((c >> 8) & 0xFFu);
        v->spec[2] = (float)(c & 0xFFu);
        v->fog = (float)(c >> 24);
    }
    v->s = v->t = v->s2 = v->t2 = 0.0f;
    if (fmt & VCF_ST) {
        v->s = f32(d[i++]);
        v->t = f32(d[i++]);
    }
    if (fmt & VCF_S2T2) {
        v->s2 = f32(d[i++]);
        v->t2 = f32(d[i++]);
    }
    v->rhw2 = (fmt & VCF_RHW2) ? f32(d[i++]) : v->rhw;
}

// Bytes per pixel of a colour-buffer datatype the 3D engine writes, or 0:
// every pixel format but packed 24 bpp.
static uint32_t dst_bytes(uint32_t type) {
    return type == 5u ? 0u : r128_datatype_bytes(type);
}

static int32_t s14(uint32_t v) {
    return (int32_t)((v & 0x3FFFu) ^ 0x2000u) - 0x2000;
}

// A register read by the gather, remembered with its value: a later batch
// whose reads would all see the same values has the same state.  Past
// R128_ST_READS reads the gather is not remembered.
static uint32_t gather_reg(rage128_t *r, uint32_t off) {
    uint32_t v = REG(r, off);
    if (r->st_nreads < R128_ST_READS)
        r->st_read_off[r->st_nreads] = off, r->st_read_val[r->st_nreads] = v;
    r->st_nreads++;
    return v;
}

static void tex_gather(rage128_t *r, tex_unit_t *u, bool on, uint32_t cntl_reg, uint32_t comb_reg, uint32_t off_reg,
                       uint32_t border_reg, uint32_t size_shift) {
    u->on = on;
    if (!on)
        return;
    u->cntl = gather_reg(r, cntl_reg);
    u->comb = gather_reg(r, comb_reg);
    u->fmt = TX_DATATYPE(u->cntl);
    uint32_t sp = gather_reg(r, R_TEX_SIZE_PITCH_C) >> size_shift;
    u->lpitch = sp & 0xFu;
    u->lsize = (sp >> 4) & 0xFu;
    u->lheight = (sp >> 8) & 0xFu;
    u->lmin = (sp >> 12) & 0xFu;
    if (u->lpitch > 10)
        u->lpitch = 10;
    if (u->lheight > 10)
        u->lheight = 10;
    if (u->lsize > 10)
        u->lsize = 10;
    if (u->lmin > u->lsize)
        u->lmin = u->lsize;
    // Only the maps a sample can reach count for the tiling note: drivers
    // leave stale values in the offsets of levels they do not use.
    uint32_t top = u->lsize - u->lmin;
    bool mip = !(u->cntl & TX_MIP_DIS) && TX_MIN_FN(u->cntl) >= MIN_NEAREST_MIP;
    for (uint32_t i = 0; i < 11; i++) {
        u->off[i] = gather_reg(r, off_reg + 4u * i);
        if (!(u->off[i] & R128_AGP_SPACE)) // VRAM, not AGP: wraps onto the memory fitted
            u->off[i] = (u->off[i] & ~0x1FFFFFFu) | r128_vram_wrap(r, u->off[i] & 0x1FFFFFFu);
        if ((u->off[i] & 0xC0000000u) && i <= top && (mip || i == top))
            tell_once(r, TOLD_TILED, "a tiled texture, surface or Z buffer is addressed linearly");
    }
    u->border = gather_reg(r, border_reg);
    u->persp = !(u->cntl & TX_PERSP_DIS);
    u->premult = (gather_reg(r, R_SETUP_CNTL) & SU_ST_PREMULT) != 0;
    r128_tex_levels(u);
}

static bool gather(rage128_t *r, st_t *s) {
    memset(s, 0, sizeof(*s));
    s->r = r;
    s->misc = gather_reg(r, R_MISC_3D_STATE);
    if (MISC_3D_FN(s->misc) != SCALE_3D_TEXMAP) {
        tell_once(r, TOLD_OFF, "a primitive with SCALE_3D_FCN not set to texture map/shade is not drawn");
        return false;
    }
    s->dst_type = gather_reg(r, R_DP_DATATYPE) & 0xFu;
    s->dst_bpp = dst_bytes(s->dst_type);
    if (!s->dst_bpp) {
        tell_once(r, TOLD_FORMAT, "a colour buffer format the 3D engine does not write — primitive dropped");
        return false;
    }
    // The AGP bit is tested on the register as written: the VRAM wrap
    // below removes it.
    uint32_t dst_off = gather_reg(r, R_DST_OFFSET) & 0x3FFFFF0u;
    r->diag.dst3d = dst_off; // as the driver placed it, before wrapping
    if (dst_off & R128_AGP_SPACE) {
        tell_once(r, TOLD_AGP_DST, "a colour buffer in AGP space is not drawn");
        return false;
    }
    s->dst_base = r128_vram_wrap(r, dst_off);
    s->dst_stride = (gather_reg(r, R_DST_PITCH) & 0x3FFu) * 8u * s->dst_bpp;
    s->sc_l = s14(gather_reg(r, R_SC_LEFT));
    s->sc_r = s14(gather_reg(r, R_SC_RIGHT));
    s->sc_t = s14(gather_reg(r, R_SC_TOP));
    s->sc_b = s14(gather_reg(r, R_SC_BOTTOM));
    s->aux_cntl = gather_reg(r, R_AUX_SC_CNTL);
    s->aux_scissor = (s->aux_cntl & 0x15u) != 0; // any of the three enables
    for (int k = 0; k < 3; k++)
        for (int e = 0; e < 4; e++)
            s->aux[k][e] = s14(gather_reg(r, R_AUX1_SC_LEFT + 16u * (uint32_t)k + 4u * (uint32_t)e));
    s->write_mask = gather_reg(r, R_DP_WRITE_MSK);
    s->rop = (gather_reg(r, R_DP_MIX) >> 16) & 0xFFu;
    uint32_t brush = (gather_reg(r, R_DP_DATATYPE) >> 8) & 0xFu;
    s->brush_masks = brush < 13u;
    s->scale = gather_reg(r, R_SCALE_3D_CNTL);
    s->tex_cntl = gather_reg(r, R_TEX_CNTL_C);
    s->fpu = gather_reg(r, R_PM4_VC_FPU_SETUP);
    s->setup = gather_reg(r, R_SETUP_CNTL);
    s->zs = gather_reg(r, R_Z_STEN_CNTL_C);
    s->sten = gather_reg(r, R_STEN_REF_MSK_C);
    switch (ZS_PIX_WIDTH(s->zs)) {
    case 0:
        s->z_bytes = 2, s->z_max = 0xFFFFu;
        break;
    case 1:
        s->z_bytes = 4, s->z_max = 0xFFFFFFu;
        break;
    default:
        s->z_bytes = 4, s->z_max = 0xFFFFFFFFu;
        break;
    }
    uint32_t z_off = gather_reg(r, R_Z_OFFSET_C) & 0x3FFFFF0u;
    r->diag.z3d = z_off;
    if (z_off & R128_AGP_SPACE) {
        tell_once(r, TOLD_AGP_Z, "a Z buffer in AGP space is not drawn");
        return false;
    }
    s->z_base = r128_vram_wrap(r, z_off);
    s->z_stride = (gather_reg(r, R_Z_PITCH_C) & 0x3FFu) * 8u * s->z_bytes;
    s->fog_color = gather_reg(r, R_FOG_COLOR_C);
    s->constant = gather_reg(r, R_CONSTANT_COLOR_C);
    s->constant_c = unpack_argb(s->constant);
    s->fog_c = unpack_argb(s->fog_color);
    s->key = gather_reg(r, R_TEX_CLR_CMP_CLR);
    s->key_mask = gather_reg(r, R_TEX_CLR_CMP_MSK);
    memcpy(s->fog_table, r->fog_table, sizeof(s->fog_table));
    // WINDOW_XY_OFFSET: signed, with SUB_PIX_AMNT's fraction bits.
    bool sub4 = (s->fpu & FPU_SUB_PIX_4) != 0;
    float unit = sub4 ? 16.0f : 4.0f;
    uint32_t w = gather_reg(r, R_WINDOW_XY_OFFSET);
    s->win_x = (float)(int16_t)(w >> 16) / unit;
    s->win_y = (float)(int16_t)(w & 0xFFFFu) / unit;
    s->snap = unit;
    s->round_xy = (s->fpu & FPU_ROUND_EN) != 0;
    bool t0 = (s->tex_cntl & TC_TEX_EN) != 0;
    tex_gather(r, &s->t[0], t0, R_PRIM_TEX_CNTL_C, R_PRIM_COMBINE_C, R_PRIM_TEX_0_OFF, R_PRIM_BORDER_C, 0);
    tex_gather(r, &s->t[1], t0 && (s->tex_cntl & TC_SEC_TEX_EN), R_SEC_TEX_CNTL_C, R_SEC_COMBINE_C, R_SEC_TEX_0_OFF,
               R_SEC_BORDER_C, 16);
    if (s->t[1].on) {
        s->t[1].sec_st = (s->t[1].cntl & TX_SEC_SEL_ST) != 0;
        s->t[1].sec_w = (s->t[1].cntl & TX_SEC_SEL_W) != 0;
    }
    // What shade() and sample() will read of a fragment, so make_frag
    // interpolates only that.
    bool fog_table = (s->tex_cntl & TC_FOG_EN) && (s->misc & MISC_FOG_TABLE);
    s->need_z = (s->tex_cntl & (TC_Z_EN | TC_STENCIL_EN)) || fog_table;
    s->need_spec = (s->tex_cntl & TC_SPECULAR) != 0;
    s->need_fog = (s->tex_cntl & TC_FOG_EN) && !fog_table;
    for (int u = 0; u < 2; u++) {
        // sample() reads the LOD to pick a map, and to choose between the
        // magnification and minification filters when they differ.
        const tex_unit_t *t = &s->t[u];
        uint32_t minf = TX_MIN_FN(t->cntl), magf = TX_MAG_FN(t->cntl);
        bool mip = !(t->cntl & TX_MIP_DIS) && minf >= MIN_NEAREST_MIP;
        bool min_linear = minf == MIN_LINEAR || minf == MIN_LINEAR_MIP || minf == MIN_TRILINEAR;
        s->need_lod[u] = t->on && ((mip && t->lsize != t->lmin) || ((magf & 1u) != 0) != min_linear);
    }
    return true;
}

// The batch's state: the last gather's when every register it read still
// holds what it read and the fog table has not been written since (the
// rest of what the gather reads, VRAM's size, is fixed); otherwise a new
// gather, remembered.  Quake III draws most of its 45,000 batches a second
// with the state of the one before.
static bool gather_cached(rage128_t *r, st_t *s) {
    if (r->st_valid && r->st_fog_gen == r->fog_gen) {
        uint32_t i = 0, n = r->st_nreads;
        while (i < n && REG(r, r->st_read_off[i]) == r->st_read_val[i])
            i++;
        if (i == n) {
            *s = *r->st_cache;
            return true;
        }
    }
    r->st_valid = false;
    r->st_nreads = 0;
    if (!gather(r, s))
        return false;
    s->gen = ++r->st_gen;
    if (r->st_nreads <= R128_ST_READS && (r->st_cache || (r->st_cache = malloc(sizeof(st_t))))) {
        *r->st_cache = *s;
        r->st_fog_gen = r->fog_gen;
        r->st_valid = true;
    }
    return true;
}

// ============================================================
// Channel arithmetic
// ============================================================

static int32_t clamp255(int32_t v) {
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

static int32_t mul255(int32_t a, int32_t b) {
    return (a * b + 127) / 255;
}

static inline col_t unpack_argb(uint32_t v) {
    col_t c = {
        {(int32_t)((v >> 16) & 0xFFu), (int32_t)((v >> 8) & 0xFFu), (int32_t)(v & 0xFFu), (int32_t)(v >> 24)}
    };
    return c;
}

// ============================================================
// Textures
// ============================================================

uint32_t r128_3d_texel_bits(uint32_t fmt) {
    switch (fmt) {
    case 1:
        return 4;
    case 2:
    case 7:
    case 8:
    case 9:
        return 8;
    case 3:
    case 4:
    case 10:
    case 11:
    case 12:
    case 15:
        return 16;
    case 6:
    case 14:
        return 32;
    default:
        return 0;
    }
}

// The per-map table and decoded fields of a texture unit (tex_unit_t's
// derived block), shared with the GPU upload.
void r128_tex_levels(tex_unit_t *u) {
    u->bits = r128_3d_texel_bits(u->fmt);
    u->minf = TX_MIN_FN(u->cntl);
    u->magf = TX_MAG_FN(u->cntl);
    u->wrap_s = TX_CLAMP_S(u->cntl);
    u->wrap_t = TX_CLAMP_T(u->cntl);
    u->mip = !(u->cntl & TX_MIP_DIS) && u->minf >= MIN_NEAREST_MIP;
    u->min_linear = u->minf == MIN_LINEAR || u->minf == MIN_LINEAR_MIP || u->minf == MIN_TRILINEAR;
    for (uint32_t lev = 0; lev < 11u; lev++) {
        // PRIM_TEX_0 holds the smallest map: register n is the map whose
        // largest side is 2^(TEX_MIN_SIZE + n) (the CCE supplement; Mesa's
        // uploads agree, the SDK's chapter 6 does not).
        int32_t idx = (int32_t)(u->lsize - u->lmin) - (int32_t)lev;
        if (idx < 0)
            idx = 0;
        if (idx > 10)
            idx = 10;
        u->lev_base[lev] = u->off[idx] & 0x3FFFFFFu;
        u->lev_lw[lev] = (uint8_t)(u->lpitch > lev ? u->lpitch - lev : 0);
        u->lev_lh[lev] = (uint8_t)(u->lheight > lev ? u->lheight - lev : 0);
    }
}

static inline __attribute__((always_inline)) uint32_t texel_argb(rage128_t *r, uint32_t fmt, uint32_t v, bool aen);

// One texel of `u` at level `lev` (0 = the largest map), as ARGB8888, and
// its raw value for the colour key.
static inline __attribute__((always_inline)) uint32_t texel(st_t *s, const tex_unit_t *u, uint32_t lev, uint32_t tx,
                                                            uint32_t ty, uint32_t *raw) {
    uint32_t v = r128_tex_raw(s->r, u, lev, tx, ty, true);
    *raw = v;
    return texel_argb(s->r, u->fmt, v, (s->scale & S3_TEX_MAP_AEN) != 0);
}

// A raw texel of datatype `fmt` as ARGB8888 — what texel() returns, shared
// with the WebGPU takeover's texture uploads (rage128_gpu.c).  `aen`:
// SCALE_3D_CNTL's TEX_MAP_AEN, without which textures carry no alpha.
uint32_t r128_3d_texel_argb(rage128_t *r, uint32_t fmt, uint32_t v, bool aen) {
    return texel_argb(r, fmt, v, aen);
}

// r128_3d_texel_argb, inlined into the per-texel path
static inline __attribute__((always_inline)) uint32_t texel_argb(rage128_t *r, uint32_t fmt, uint32_t v, bool aen) {
    uint32_t a = 0xFFu, rr, g, b;
    switch (fmt) {
    case 3: // ARGB1555
        a = (v & 0x8000u) ? 0xFFu : 0u;
        rr = (v >> 10) & 0x1Fu, g = (v >> 5) & 0x1Fu, b = v & 0x1Fu;
        rr = display_expand5(rr), g = display_expand5(g), b = display_expand5(b);
        break;
    case 4: // RGB565
        rr = (v >> 11) & 0x1Fu, g = (v >> 5) & 0x3Fu, b = v & 0x1Fu;
        rr = display_expand5(rr), g = display_expand6(g), b = display_expand5(b);
        break;
    case 6: // ARGB8888
        a = v >> 24, rr = (v >> 16) & 0xFFu, g = (v >> 8) & 0xFFu, b = v & 0xFFu;
        break;
    case 7: // RGB332
        rr = ((v >> 5) & 7u) * 255u / 7u, g = ((v >> 2) & 7u) * 255u / 7u, b = (v & 3u) * 255u / 3u;
        break;
    case 8: // Y8
        rr = g = b = v;
        break;
    case 9: // RGB8: one intensity in every channel, alpha included
        rr = g = b = a = v;
        break;
    case 15: // ARGB4444
        a = ((v >> 12) & 0xFu) * 17u, rr = ((v >> 8) & 0xFu) * 17u, g = ((v >> 4) & 0xFu) * 17u, b = (v & 0xFu) * 17u;
        break;
    default:
        // The palettised (CI4, CI8, A:CI) and YUV formats: the texture
        // palette's path is not modelled; the index reads as a grey.
        if (r)
            tell_once(r, TOLD_FORMAT, "a palettised or YUV texture reads as grey");
        rr = g = b = v & 0xFFu;
        break;
    }
    if (!aen)
        a = 0xFFu; // textures carry no alpha
    return (a << 24) | (rr << 16) | (g << 8) | b;
}

// A coordinate in texels through the clamp mode: the texel index, or -1
// for the border colour.
// `size` is a power of two (a map's side), so the modulo is a mask.
static inline int32_t wrap(int32_t i, uint32_t size, uint32_t mode) {
    int32_t n = (int32_t)size;
    switch (mode) {
    case WRAP_REPEAT:
        return i & (n - 1);
    case WRAP_MIRROR: {
        int32_t p = i & (2 * n - 1);
        return p < n ? p : 2 * n - 1 - p;
    }
    case WRAP_CLAMP:
        return i < 0 ? 0 : i >= n ? n - 1 : i;
    default:
        return (i < 0 || i >= n) ? -1 : i;
    }
}

static inline __attribute__((always_inline)) uint32_t fetch(st_t *s, const tex_unit_t *u, uint32_t lev, int32_t x,
                                                            int32_t y, uint32_t *raw) {
    uint32_t w = 1u << u->lev_lw[lev];
    uint32_t h = 1u << u->lev_lh[lev];
    int32_t tx = wrap(x, w, u->wrap_s), ty = wrap(y, h, u->wrap_t);
    if (tx < 0 || ty < 0) {
        *raw = 0;
        return u->border;
    }
    return texel(s, u, lev, (uint32_t)tx, (uint32_t)ty, raw);
}

// Per channel (x·(256 - f) + y·f + 128) >> 8, two channels a multiply: a
// lane's sum is at most 255·256 + 128, so it never carries into the next.
static inline uint32_t lerp_argb(uint32_t a, uint32_t b, uint32_t f) { // f in 0..256
    uint32_t g = 256u - f;
    uint32_t rb = ((a & 0x00FF00FFu) * g + (b & 0x00FF00FFu) * f + 0x00800080u) >> 8;
    uint32_t ag = ((a >> 8) & 0x00FF00FFu) * g + ((b >> 8) & 0x00FF00FFu) * f + 0x00800080u;
    return (rb & 0x00FF00FFu) | (ag & 0xFF00FF00u);
}

// One map, nearest or bilinear, at (s, t) in [0,1] units of the map.
static uint32_t sample_level(st_t *s, const tex_unit_t *u, uint32_t lev, double sc, double tc, bool linear,
                             uint32_t *raw) {
    double w = (double)(1u << u->lev_lw[lev]);
    double h = (double)(1u << u->lev_lh[lev]);
    double uu = sc * w, vv = tc * h;
    // (Guest coordinates over a near-zero W reach any magnitude: the
    // conversions saturate rather than overflow.)
    if (!linear)
        return fetch(s, u, lev, raster_f2i32(floor(uu)), raster_f2i32(floor(vv)), raw);
    uu -= 0.5, vv -= 0.5;
    double fu = floor(uu), fv = floor(vv);
    int32_t x0 = raster_f2i32(fu), y0 = raster_f2i32(fv);
    uint32_t wx = (uint32_t)((uu - fu) * 256.0), wy = (uint32_t)((vv - fv) * 256.0);
    uint32_t r0, r1, r2, r3;
    uint32_t t00 = fetch(s, u, lev, x0, y0, &r0), t10 = fetch(s, u, lev, x0 + 1, y0, &r1);
    uint32_t t01 = fetch(s, u, lev, x0, y0 + 1, &r2), t11 = fetch(s, u, lev, x0 + 1, y0 + 1, &r3);
    *raw = r0;
    return lerp_argb(lerp_argb(t00, t10, wx), lerp_argb(t01, t11, wx), wy);
}

// The unit's filtered texel at (s, t) with level-of-detail `lod` (log2 of
// the texel step on the largest map, LOD_BIAS already applied).
static uint32_t sample(st_t *s, const tex_unit_t *u, double sc, double tc, double lod, uint32_t *raw) {
    uint32_t minf = u->minf;
    if (lod <= 0.0 || u->lsize == u->lmin || !u->mip) {
        bool linear = lod <= 0.0 ? (u->magf & 1u) != 0 : u->min_linear;
        return sample_level(s, u, 0, sc, tc, linear, raw);
    }
    uint32_t top = u->lsize - u->lmin;
    bool linear = minf == MIN_LINEAR_MIP || minf == MIN_TRILINEAR;
    if (minf == MIN_NEAREST_MIP || minf == MIN_LINEAR_MIP) {
        uint32_t lev = raster_f2u32(floor(lod + 0.5));
        if (lev > top)
            lev = top;
        return sample_level(s, u, lev, sc, tc, linear, raw);
    }
    // Between two maps.
    uint32_t lev = raster_f2u32(floor(lod));
    if (lev >= top)
        return sample_level(s, u, top, sc, tc, linear, raw);
    uint32_t f = (uint32_t)((lod - floor(lod)) * 256.0);
    uint32_t raw2;
    uint32_t a = sample_level(s, u, lev, sc, tc, linear, raw);
    uint32_t b = sample_level(s, u, lev + 1, sc, tc, linear, &raw2);
    return lerp_argb(a, b, f);
}

// ============================================================
// Combine
// ============================================================

// The colour/alpha combine function (SDK chapter 6, the combine table).
static inline __attribute__((always_inline)) int32_t comb(uint32_t fn, int32_t a, int32_t b, int32_t pass,
                                                          int32_t a_interp, int32_t a_tex, int32_t a_const,
                                                          int32_t a_prev, int32_t c_const) {
    switch (fn) {
    case 0:
        return pass;
    case 1:
        return a;
    case 2:
        return b;
    case 3:
        return mul255(a, b);
    case 4:
        return clamp255(2 * mul255(a, b));
    case 5:
        return clamp255(4 * mul255(a, b));
    case 6:
        return clamp255(a + b);
    case 7:
        return clamp255(a + b - 128);
    case 8:
        return clamp255(mul255(a, a_interp) + mul255(b, 255 - a_interp));
    case 9:
        return clamp255(mul255(a, a_tex) + mul255(b, 255 - a_tex));
    case 10:
        return clamp255(mul255(a, a_const) + mul255(b, 255 - a_const));
    case 11:
        return clamp255(a + mul255(b, 255 - a_tex));
    case 12:
        return clamp255(mul255(a, a_prev) + mul255(b, 255 - a_prev));
    case 13:
        return clamp255(a + mul255(b, a_tex));
    case 14:
        return clamp255(2 * (a + b - 128));
    default: // 15: per-channel constant colour
        return clamp255(mul255(a, c_const) + mul255(b, 255 - c_const));
    }
}

// One texture unit's stage.  `tex` is its filtered texel, `prev` the
// previous stage (the interpolated colour for the primary unit), `diff`
// the interpolated diffuse colour.
static inline __attribute__((always_inline)) col_t stage(const st_t *s, const tex_unit_t *u, bool secondary, col_t tex,
                                                         col_t prev, col_t diff) {
    col_t cc = s->constant_c, out;
    uint32_t w = u->comb;
    uint32_t fn = w & 0xFu, cf = (w >> 4) & 0xFu, inf = (w >> 10) & 0xFu;
    uint32_t fa = (w >> 14) & 0xFu, af = (w >> 18) & 0xFu, ina = (w >> 25) & 7u;
    int32_t a_prev = secondary ? prev.c[3] : tex.c[3];
    for (int k = 0; k < 3; k++) {
        int32_t a, b;
        switch (cf) { // the first argument (Mesa's encodings for 0, 1 and 8)
        case 0:
            a = cc.c[k];
            break;
        case 1:
            a = 255 - cc.c[k];
            break;
        case 5:
            a = 255 - tex.c[k];
            break;
        case 6:
            a = tex.c[3];
            break;
        case 7:
            a = 255 - tex.c[3];
            break;
        case 8:
            a = prev.c[k];
            break;
        default:
            a = tex.c[k];
            break;
        }
        switch (inf) { // the second
        case 2:
            b = cc.c[k];
            break;
        case 3:
            b = cc.c[3];
            break;
        case 5:
            b = diff.c[3];
            break;
        case 8:
            b = prev.c[k];
            break;
        case 9:
            b = prev.c[3];
            break;
        default:
            b = secondary ? prev.c[k] : diff.c[k];
            break;
        }
        out.c[k] = comb(fn, a, b, tex.c[k], diff.c[3], tex.c[3], cc.c[3], a_prev, cc.c[k]);
    }
    int32_t a = af == 7 ? 255 - tex.c[3] : af == 0 ? cc.c[3] : af == 1 ? 255 - cc.c[3] : tex.c[3];
    int32_t b = ina == 1 ? cc.c[3] : ina == 4 ? prev.c[3] : (secondary && ina != 2) ? prev.c[3] : diff.c[3];
    out.c[3] = comb(fa, a, b, tex.c[3], diff.c[3], tex.c[3], cc.c[3], a_prev, cc.c[3]);
    return out;
}

// ============================================================
// The colour buffer
// ============================================================

static inline uint32_t dst_read(const st_t *s, uint32_t at) {
    r128_vram_access(s->r, at, s->dst_bpp, false);
    const uint8_t *p = s->r->vram + at;
    switch (s->dst_bpp) { // the pixel in one access per width
    case 1:
        return p[0];
    case 2:
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
    case 4:
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    default: {
        uint32_t v = 0;
        for (uint32_t i = 0; i < s->dst_bpp; i++)
            v |= (uint32_t)p[i] << (8u * i);
        return v;
    }
    }
}

static col_t dst_unpack(const st_t *s, uint32_t v) {
    col_t c;
    switch (s->dst_type) {
    case 3:
        c.c[0] = (int32_t)(((v >> 10) & 0x1Fu) * 255u / 31u);
        c.c[1] = (int32_t)(((v >> 5) & 0x1Fu) * 255u / 31u);
        c.c[2] = (int32_t)((v & 0x1Fu) * 255u / 31u);
        c.c[3] = (v & 0x8000u) ? 255 : 0;
        break;
    case 4:
        c.c[0] = (int32_t)(((v >> 11) & 0x1Fu) * 255u / 31u);
        c.c[1] = (int32_t)(((v >> 5) & 0x3Fu) * 255u / 63u);
        c.c[2] = (int32_t)((v & 0x1Fu) * 255u / 31u);
        c.c[3] = 255;
        break;
    case 6:
        c = unpack_argb(v);
        break;
    case 7:
        c.c[0] = (int32_t)(((v >> 5) & 7u) * 255u / 7u);
        c.c[1] = (int32_t)(((v >> 2) & 7u) * 255u / 7u);
        c.c[2] = (int32_t)((v & 3u) * 255u / 3u);
        c.c[3] = 255;
        break;
    case 15:
        c.c[0] = (int32_t)(((v >> 8) & 0xFu) * 17u);
        c.c[1] = (int32_t)(((v >> 4) & 0xFu) * 17u);
        c.c[2] = (int32_t)((v & 0xFu) * 17u);
        c.c[3] = (int32_t)(((v >> 12) & 0xFu) * 17u);
        break;
    default: // the 8-bit single-channel buffers
        c.c[0] = c.c[1] = c.c[2] = (int32_t)(v & 0xFFu);
        c.c[3] = 255;
        break;
    }
    return c;
}

// The 4 x 4 ordered dither (CHOSEN: the matrix is not documented).
static const uint8_t k_bayer[4][4] = {
    {0,  8,  2,  10},
    {12, 4,  14, 6 },
    {3,  11, 1,  9 },
    {15, 7,  13, 5 },
};

// Reduce a channel to `bits`: dither, round or truncate.
static uint32_t reduce(int32_t v, uint32_t bits, int32_t dither) {
    uint32_t drop = 8u - bits;
    if (!drop)
        return (uint32_t)v;
    int32_t step = 1 << drop;
    if (dither >= 0)
        v += (dither * step) / 16;
    v = clamp255(v);
    return (uint32_t)v >> drop;
}

static uint32_t dst_pack(const st_t *s, col_t c, int32_t x, int32_t y, bool blending) {
    int32_t d = -1; // no dither: truncate
    bool dither =
        (s->tex_cntl & TC_DITHER_EN) && !(blending && (s->scale & S3_DITHER_TABLE) && (s->scale & S3_DITHER_INIT));
    if (dither)
        d = k_bayer[y & 3][x & 3];
    else if (s->scale & S3_ROUND_EN)
        d = 8; // half a step
    switch (s->dst_type) {
    case 3:
        return (c.c[3] >= 128 ? 0x8000u : 0u) | (reduce(c.c[0], 5, d) << 10) | (reduce(c.c[1], 5, d) << 5) |
               reduce(c.c[2], 5, d);
    case 4:
        return (reduce(c.c[0], 5, d) << 11) | (reduce(c.c[1], 6, d) << 5) | reduce(c.c[2], 5, d);
    case 6:
        return ((uint32_t)c.c[3] << 24) | ((uint32_t)c.c[0] << 16) | ((uint32_t)c.c[1] << 8) | (uint32_t)c.c[2];
    case 7:
        return (reduce(c.c[0], 3, d) << 5) | (reduce(c.c[1], 3, d) << 2) | reduce(c.c[2], 2, d);
    case 15:
        return (reduce(c.c[3], 4, d) << 12) | (reduce(c.c[0], 4, d) << 8) | (reduce(c.c[1], 4, d) << 4) |
               reduce(c.c[2], 4, d);
    default:
        // Y8 and RGB8 store one channel — green, the reference's choice for
        // RGB8 writes.
        return (uint32_t)c.c[1];
    }
}

// ============================================================
// Per-pixel
// ============================================================

// Interpolated attributes at one pixel.
typedef struct frag {
    double z; // 0..1
    double c[4], spec[3], fog;
    double s[2], t[2], lod[2];
} frag_t;

static bool scissored(const st_t *s, int32_t x, int32_t y) {
    if (x < s->sc_l || x > s->sc_r || y < s->sc_t || y > s->sc_b)
        return true;
    if (!s->aux_scissor)
        return false;
    uint32_t ac = s->aux_cntl;
    bool any_add = false, in_add = false;
    for (int k = 0; k < 3; k++) {
        if (!(ac & (1u << (2 * k))))
            continue;
        bool in = x >= s->aux[k][0] && x <= s->aux[k][1] && y >= s->aux[k][2] && y <= s->aux[k][3];
        if (ac & (2u << (2 * k))) {
            if (in)
                return true; // subtractive
        } else {
            any_add = true;
            in_add |= in;
        }
    }
    return any_add && !in_add;
}

static inline __attribute__((always_inline)) bool cmp_op(uint32_t op, uint64_t a, uint64_t b) {
    switch (op) {
    case 0:
        return false;
    case 1:
        return a < b;
    case 2:
        return a <= b;
    case 3:
        return a == b;
    case 4:
        return a >= b;
    case 5:
        return a > b;
    case 6:
        return a != b;
    default:
        return true;
    }
}

static uint32_t sten_op(uint32_t op, uint32_t v, uint32_t ref) {
    switch (op) {
    case 1:
        return 0;
    case 2:
        return ref;
    case 3:
        return v < 255 ? v + 1 : 255;
    case 4:
        return v > 0 ? v - 1 : 0;
    case 5:
        return ~v & 0xFFu;
    default:
        return v;
    }
}

static inline __attribute__((always_inline)) int32_t blend_factor(uint32_t f, int k, col_t src, col_t dst, bool for_src,
                                                                  bool *force_dst, uint32_t *dst_f) {
    switch (f) {
    case 0:
        return 0;
    case 1:
        return 255;
    case 2:
        return src.c[k];
    case 3:
        return 255 - src.c[k];
    case 4:
        return src.c[3];
    case 5:
        return 255 - src.c[3];
    case 6:
        return dst.c[3];
    case 7:
        return 255 - dst.c[3];
    case 8:
        return dst.c[k];
    case 9:
        return 255 - dst.c[k];
    case 10:
        return k == 3 ? 255 : (src.c[3] < 255 - dst.c[3] ? src.c[3] : 255 - dst.c[3]);
    case 11:
        if (for_src) {
            *force_dst = true, *dst_f = 5;
            return src.c[3];
        }
        return 0;
    case 12:
        if (for_src) {
            *force_dst = true, *dst_f = 4;
            return 255 - src.c[3];
        }
        return 0;
    default:
        return 0;
    }
}

static void shade(st_t *s, int32_t x, int32_t y, const frag_t *f) {
    rage128_t *r = s->r;
    if (scissored(s, x, y) || x < 0 || y < 0)
        return;
    uint32_t at = s->dst_base + (uint32_t)y * s->dst_stride + (uint32_t)x * s->dst_bpp;
    if (at + s->dst_bpp > r->vram_size)
        return;
    if (s->brush_masks && !r128_2d_brush_covers(r, x, y))
        return; // polygon stipple
    col_t diff, spec;
    for (int k = 0; k < 4; k++)
        diff.c[k] = clamp255(raster_f2i32(f->c[k]));
    for (int k = 0; k < 3; k++)
        spec.c[k] = clamp255(raster_f2i32(f->spec[k]));
    spec.c[3] = 0;
    col_t c = diff;
    uint32_t raw0 = 0;
    if (s->t[0].on) {
        col_t tex[2];
        for (int u = 0; u < 2; u++) {
            if (!s->t[u].on)
                continue;
            uint32_t raw;
            tex[u] = unpack_argb(sample(s, &s->t[u], f->s[u], f->t[u], f->lod[u], &raw));
            if (!u)
                raw0 = raw;
        }
        c = stage(s, &s->t[0], false, tex[0], diff, diff);
        if (s->t[1].on)
            c = stage(s, &s->t[1], true, tex[1], c, diff);
        // Texture lighting: the combined colour against the interpolated one.
        uint32_t lf = TC_LIGHT_FN(s->tex_cntl), la = TC_ALIGHT(s->tex_cntl);
        col_t cc = s->constant_c, lit;
        for (int k = 0; k < 3; k++)
            lit.c[k] = comb(lf, c.c[k], diff.c[k], c.c[k], diff.c[3], tex[0].c[3], cc.c[3], c.c[3], cc.c[k]);
        lit.c[3] = comb(la, c.c[3], diff.c[3], c.c[3], diff.c[3], tex[0].c[3], cc.c[3], c.c[3], cc.c[3]);
        c = lit;
        // The colour key and the alpha mask (texel-level kills).
        if (s->tex_cntl & TC_CHROMA_KEY) {
            // CLR_CMP_FCN_3D (SDK, MISC_3D_STATE_CNTL_REG): 0 "False",
            // always write; 1 "True", never write; 2 "Texel !=
            // CLR_CMP_CLR_3D", write if the texel EQUALS the key; 3
            // "Texel =", write if it differs — a true comparison
            // suppresses the pixel, ATI's 2D convention too.
            uint32_t fn = MISC_CLR_CMP_FN(s->misc);
            bool eq = ((raw0 ^ s->key) & s->key_mask) == 0;
            bool draw = fn == 0 || (fn == 2 && eq) || (fn == 3 && !eq);
            if (!draw)
                return;
        }
        if ((s->tex_cntl & TC_AMASK) && !(tex[0].c[3] & 1))
            return;
    }
    if (s->tex_cntl & TC_SPECULAR)
        for (int k = 0; k < 3; k++)
            c.c[k] = clamp255(c.c[k] + spec.c[k]);
    if (s->tex_cntl & TC_FOG_EN) {
        int32_t ff;
        if (s->misc & MISC_FOG_TABLE)
            ff = s->fog_table[(uint32_t)raster_f2i64(f->z * 255.0) & 0xFFu];
        else
            ff = clamp255(raster_f2i32(f->fog));
        col_t fc = s->fog_c;
        for (int k = 0; k < 3; k++)
            c.c[k] = clamp255(mul255(c.c[k], ff) + mul255(fc.c[k], 255 - ff));
    }
    if ((s->tex_cntl & TC_ALPHA_TST) &&
        !cmp_op(MISC_TEST_OP(s->misc), (uint64_t)c.c[3], (uint64_t)MISC_REF_ALPHA(s->misc)))
        return;
    // Stencil and Z.
    bool z_en = (s->tex_cntl & TC_Z_EN) != 0, st_en = (s->tex_cntl & TC_STENCIL_EN) && s->z_max == 0xFFFFFFu;
    if (z_en || st_en) {
        uint32_t zat = s->z_base + (uint32_t)y * s->z_stride + (uint32_t)x * s->z_bytes;
        if (zat + s->z_bytes > r->vram_size)
            return;
        r128_vram_access(r, zat, s->z_bytes, false);
        uint32_t zw = 0;
        for (uint32_t i = 0; i < s->z_bytes; i++)
            zw |= (uint32_t)r->vram[zat + i] << (8u * i);
        uint64_t zsrc = (uint64_t)(!(f->z > 0.0) ? 0.0
                                   : f->z >= 1.0 ? (double)s->z_max
                                                 : f->z * (double)s->z_max); // NaN -> 0
        uint64_t zdst = s->z_max == 0xFFFFFFu ? (zw & 0xFFFFFFu) : zw;
        bool zpass = !z_en || cmp_op(ZS_Z_TEST(s->zs), zsrc, zdst);
        uint32_t nw = zw;
        bool spass = true;
        if (st_en) {
            uint32_t ref = s->sten & 0xFFu, msk = (s->sten >> 16) & 0xFFu, wm = (s->sten >> 24) & 0xFFu;
            uint32_t sv = zw >> 24;
            spass = cmp_op(ZS_S_TEST(s->zs), ref & msk, sv & msk);
            uint32_t op = !spass ? ZS_SFAIL(s->zs) : !zpass ? ZS_ZFAIL(s->zs) : ZS_ZPASS(s->zs);
            uint32_t ns = sten_op(op, sv, ref);
            ns = (ns & wm) | (sv & ~wm);
            nw = (nw & 0x00FFFFFFu) | (ns << 24);
        }
        if (spass && zpass && z_en && (s->tex_cntl & TC_Z_MASK))
            nw = s->z_max == 0xFFFFFFu ? ((nw & 0xFF000000u) | (uint32_t)zsrc) : (uint32_t)zsrc;
        if (nw != zw) {
            r128_vram_access(r, zat, s->z_bytes, true);
            for (uint32_t i = 0; i < s->z_bytes; i++)
                r->vram[zat + i] = (uint8_t)(nw >> (8u * i));
        }
        if (!spass || !zpass)
            return;
    }
    // Blend.
    uint32_t old = dst_read(s, at);
    bool blending = (s->tex_cntl & TC_ALPHA_EN) != 0;
    if (blending) {
        col_t d = dst_unpack(s, old), o;
        uint32_t fs = MISC_BLND_SRC(s->misc), fd = MISC_BLND_DST(s->misc);
        for (int k = 0; k < 4; k++) {
            bool force = false;
            uint32_t fd2 = fd;
            int32_t sf = blend_factor(fs, k, c, d, true, &force, &fd2);
            int32_t df = blend_factor(force ? fd2 : fd, k, c, d, false, &force, &fd2);
            int32_t a = mul255(c.c[k], sf), b = mul255(d.c[k], df);
            switch (MISC_COMB_FN(s->misc)) {
            case 0:
                o.c[k] = clamp255(a + b);
                break;
            case 1:
                o.c[k] = (a + b) & 0xFF; // unclamped: wraps (CHOSEN)
                break;
            case 2:
                o.c[k] = clamp255(a - b);
                break;
            default:
                o.c[k] = (a - b) & 0xFF;
                break;
            }
        }
        c = o;
    }
    uint32_t v = dst_pack(s, c, x, y, blending);
    if (s->rop != 0xCCu) {
        // The 3D pixel is the ROP's source; the brush colour its pattern.
        tell_once(r, TOLD_ROP, "3D pixels go through a ROP3 other than SRCCOPY");
        v = r128_2d_rop3(s->rop, REG(r, R_BRUSH_FRGD_CLR), v, old);
    }
    v = (v & s->write_mask) | (old & ~s->write_mask);
    r128_vram_access(r, at, s->dst_bpp, true);
    uint8_t *p = r->vram + at;
    if (s->dst_bpp == 2) {
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
    } else {
        for (uint32_t i = 0; i < s->dst_bpp; i++)
            p[i] = (uint8_t)(v >> (8u * i));
    }
}

// ============================================================
// Setup: attribute planes
// ============================================================

static double snap(const st_t *s, double v) {
    double q = v * s->snap;
    q = s->round_xy ? floor(q + 0.5) : (q < 0 ? ceil(q) : floor(q));
    return q / s->snap;
}

static void prepare(const st_t *s, const r128_vertex_t *v, const r128_vertex_t *flat, svtx_t *o) {
    o->x = snap(s, (double)v->x + s->win_x);
    o->y = snap(s, (double)v->y + s->win_y);
    o->a[A_Z] = v->z;
    const r128_vertex_t *cv = flat ? flat : v;
    for (int k = 0; k < 4; k++)
        o->a[A_R + k] = cv->c[k];
    for (int k = 0; k < 3; k++)
        o->a[A_SR + k] = cv->spec[k];
    o->a[A_FOG] = v->fog;
    if (FPU_COLOR_FN(s->fpu) == COLOR_FN_SOLID) {
        col_t cc = s->constant_c;
        for (int k = 0; k < 4; k++)
            o->a[A_R + k] = cc.c[k];
    }
    for (int u = 0; u < 2; u++) {
        const tex_unit_t *t = &s->t[u];
        bool second = u == 1 && t->sec_st;
        double sc = second ? v->s2 : v->s, tc = second ? v->t2 : v->t;
        double w = (u == 1 && t->sec_w) ? v->rhw2 : v->rhw;
        if (!t->persp)
            w = 1.0;
        // TEXTURE_ST_FORMAT: S and T arrive as S·W and T·W; the set-up
        // engine interpolates them directly and the divide still happens.
        double m = t->premult && t->persp ? 1.0 : w;
        o->a[A_S0 + 3 * u] = sc * m;
        o->a[A_T0 + 3 * u] = tc * m;
        o->a[A_W0 + 3 * u] = w;
    }
}

typedef struct plane {
    double a0, ax, ay; // a(x, y) = a0 + ax·x + ay·y
} plane_t;

// Interpolates what the pixel reads (st_t's need_*); the rest stays 0.
static void make_frag(const st_t *s, const plane_t *p, double px, double py, frag_t *f) {
    double av[A_COUNT];
#define MF_EVAL(i) (av[i] = p[i].a0 + p[i].ax * px + p[i].ay * py)
    f->z = s->need_z ? MF_EVAL(A_Z) : 0.0;
    for (int k = 0; k < 4; k++)
        f->c[k] = MF_EVAL(A_R + k);
    for (int k = 0; k < 3; k++)
        f->spec[k] = s->need_spec ? MF_EVAL(A_SR + k) : 0.0;
    f->fog = s->need_fog ? MF_EVAL(A_FOG) : 0.0;
    for (int u = 0; u < 2; u++) {
        const tex_unit_t *t = &s->t[u];
        f->s[u] = f->t[u] = f->lod[u] = 0.0;
        if (!t->on)
            continue;
        MF_EVAL(A_S0 + 3 * u);
        MF_EVAL(A_T0 + 3 * u);
        MF_EVAL(A_W0 + 3 * u);
        int is = A_S0 + 3 * u, it = A_T0 + 3 * u, iw = A_W0 + 3 * u;
        double w = av[iw];
        if (w == 0.0)
            w = 1e-30;
        double sc = av[is] / w, tc = av[it] / w;
        f->s[u] = sc;
        f->t[u] = tc;
        if (!s->need_lod[u])
            continue; // sample() does not read it
        // The texel step: the pixel's neighbours to the right and below,
        // in texels of the largest map.
        double w1 = av[iw] + p[iw].ax, w2 = av[iw] + p[iw].ay;
        if (w1 == 0.0)
            w1 = 1e-30;
        if (w2 == 0.0)
            w2 = 1e-30;
        double tw = (double)(1u << t->lpitch), th = (double)(1u << t->lheight);
        double dsx = ((av[is] + p[is].ax) / w1 - sc) * tw, dtx = ((av[it] + p[it].ax) / w1 - tc) * th;
        double dsy = ((av[is] + p[is].ay) / w2 - sc) * tw, dty = ((av[it] + p[it].ay) / w2 - tc) * th;
        double rho = fmax(fmax(fabs(dsx), fabs(dtx)), fmax(fabs(dsy), fabs(dty)));
        double lod = rho > 0.0 ? log2(rho) : -64.0;
        f->lod[u] = lod - (double)TC_LOD_BIAS(s->tex_cntl) / 128.0;
    }
#undef MF_EVAL
}

// ============================================================
// Primitives
// ============================================================

static void draw_point(st_t *s, const svtx_t *v) {
    plane_t p[A_COUNT];
    for (int i = 0; i < A_COUNT; i++)
        p[i] = (plane_t){v->a[i], 0.0, 0.0};
    frag_t f;
    int32_t x = raster_f2i32(floor(v->x)), y = raster_f2i32(floor(v->y));
    make_frag(s, p, v->x, v->y, &f);
    shade(s, x, y, &f);
}

// Clip the parameter range [*i0, *i1) of a line stepped as a + d*(i/n)
// to the pixels whose rounded coordinate lies in [lo, hi] on one axis —
// one pixel of slack each way, the per-pixel scissor test settling the
// edges.  False when nothing of it is inside.
static bool clip_axis(double a, double d, int32_t lo, int32_t hi, int32_t n, int32_t *i0, int32_t *i1) {
    double l = (double)lo - 0.5, h = (double)hi + 0.5; // rounding to the pixel
    if (d == 0.0)
        return a >= l && a < h;
    double t0 = (l - a) / d, t1 = (h - a) / d;
    if (t0 > t1) {
        double t = t0;
        t0 = t1;
        t1 = t;
    }
    double f0 = floor(t0 * (double)n) - 1.0, f1 = ceil(t1 * (double)n) + 2.0;
    int32_t j0 = f0 <= 0.0 ? 0 : raster_f2i32(f0), j1 = raster_f2i32(f1);
    if (j0 > *i0)
        *i0 = j0;
    if (j1 < *i1)
        *i1 = j1;
    return *i0 < *i1;
}

static void draw_line(st_t *s, const svtx_t *a, const svtx_t *b) {
    double dx = b->x - a->x, dy = b->y - a->y;
    double len = fmax(fabs(dx), fabs(dy));
    int32_t n = raster_f2i32(floor(len + 0.5));
    if (n <= 0)
        return;
    // Only the stretch inside the scissor box is walked: a guest line of
    // any length costs at most the pixels it can show.
    int32_t i0 = 0, i1 = n;
    if (!clip_axis(a->x, dx, s->sc_l, s->sc_r, n, &i0, &i1) || !clip_axis(a->y, dy, s->sc_t, s->sc_b, n, &i0, &i1))
        return;
    for (int32_t i = i0; i < i1; i++) {
        double t = (double)i / (double)n;
        double x = a->x + dx * t, y = a->y + dy * t;
        plane_t p[A_COUNT];
        for (int k = 0; k < A_COUNT; k++)
            p[k] = (plane_t){a->a[k] + (b->a[k] - a->a[k]) * t, 0.0, 0.0};
        frag_t f;
        make_frag(s, p, 0.0, 0.0, &f);
        // A line samples its texture at the largest map.
        f.lod[0] = f.lod[1] = -64.0;
        shade(s, raster_f2i32(floor(x + 0.5)), raster_f2i32(floor(y + 0.5)), &f);
    }
}

static bool top_left(int64_t dx, int64_t dy) {
    return (dy == 0 && dx > 0) || dy < 0;
}

static void draw_tri(st_t *s, const svtx_t *v0, const svtx_t *v1, const svtx_t *v2) {
    // Exact coverage on the sub-pixel grid: positions in 1/16 pixel.
    int64_t X[3], Y[3];
    const svtx_t *vv[3] = {v0, v1, v2};
    for (int i = 0; i < 3; i++) {
        // A guard band far beyond the 14-bit scissor keeps the edge
        // products inside int64_t (and the conversions defined).
        if (!(fabs(vv[i]->x) < 16777216.0) || !(fabs(vv[i]->y) < 16777216.0))
            return;
        X[i] = (int64_t)floor(vv[i]->x * 16.0 + 0.5);
        Y[i] = (int64_t)floor(vv[i]->y * 16.0 + 0.5);
    }
    int64_t area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
    if (area == 0)
        return;
    if (area < 0) {
        int64_t tx = X[1], ty = Y[1];
        X[1] = X[2], Y[1] = Y[2];
        X[2] = tx, Y[2] = ty;
        const svtx_t *t = vv[1];
        vv[1] = vv[2];
        vv[2] = t;
        area = -area;
    }
    // Attribute planes from the (possibly reordered) vertices.
    plane_t p[A_COUNT];
    double x0 = vv[0]->x, y0 = vv[0]->y;
    double x1 = vv[1]->x - x0, y1 = vv[1]->y - y0, x2 = vv[2]->x - x0, y2 = vv[2]->y - y0;
    double det = x1 * y2 - x2 * y1;
    if (det == 0.0)
        return;
    for (int i = 0; i < A_COUNT; i++) {
        double a0 = vv[0]->a[i], d1 = vv[1]->a[i] - a0, d2 = vv[2]->a[i] - a0;
        double ax = (d1 * y2 - d2 * y1) / det, ay = (d2 * x1 - d1 * x2) / det;
        p[i] = (plane_t){a0 - ax * x0 - ay * y0, ax, ay};
    }
    int64_t minx = X[0], maxx = X[0], miny = Y[0], maxy = Y[0];
    for (int i = 1; i < 3; i++) {
        minx = X[i] < minx ? X[i] : minx, maxx = X[i] > maxx ? X[i] : maxx;
        miny = Y[i] < miny ? Y[i] : miny, maxy = Y[i] > maxy ? Y[i] : maxy;
    }
    int32_t px0 = (int32_t)(minx >> 4), px1 = (int32_t)(maxx >> 4), py0 = (int32_t)(miny >> 4),
            py1 = (int32_t)(maxy >> 4);
    if (px0 < s->sc_l)
        px0 = s->sc_l;
    if (px1 > s->sc_r)
        px1 = s->sc_r;
    if (py0 < s->sc_t)
        py0 = s->sc_t;
    if (py1 > s->sc_b)
        py1 = s->sc_b;
    for (int32_t py = py0; py <= py1; py++) {
        int64_t cy = (int64_t)py * 16 + 8;
        for (int32_t px = px0; px <= px1; px++) {
            int64_t cx = (int64_t)px * 16 + 8;
            bool in = true;
            for (int e = 0; e < 3 && in; e++) {
                int a = e, b = (e + 1) % 3;
                int64_t ex = X[b] - X[a], ey = Y[b] - Y[a];
                int64_t E = ex * (cy - Y[a]) - ey * (cx - X[a]);
                in = E > 0 || (E == 0 && top_left(ex, ey));
            }
            if (!in)
                continue;
            frag_t f;
            make_frag(s, p, (double)px + 0.5, (double)py + 0.5, &f);
            shade(s, px, py, &f);
        }
    }
}

// A triangle through culling: which face it shows, and that face's mode.
// `first` and `last` are the triangle's first and third vertex in the
// primitive's own order, the flat-shading sources (PM4_COLOR_FCN: the
// first in the D3D convention, the third with FLAT_SHADE_VERTEX set);
// a, b, c may be reordered to keep the winding of a strip.
static void triangle(st_t *s, const r128_vertex_t *a, const r128_vertex_t *b, const r128_vertex_t *c,
                     const r128_vertex_t *first, const r128_vertex_t *last) {
    const r128_vertex_t *flat = NULL;
    if (FPU_COLOR_FN(s->fpu) == COLOR_FN_FLAT)
        flat = (s->fpu & FPU_FLAT_LAST) ? last : first;
    svtx_t v[3];
    prepare(s, a, flat, &v[0]);
    prepare(s, b, flat, &v[1]);
    prepare(s, c, flat, &v[2]);
    double area = (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y);
    // On the y-down screen a counter-clockwise triangle has negative area.
    bool front = (s->fpu & FPU_FRONT_CCW) ? area < 0.0 : area > 0.0;
    uint32_t mode = front ? FPU_FRONT_FN(s->fpu) : FPU_BACK_FN(s->fpu);
    if (mode == CULL_FN_CULL)
        return;
    s->r->prims3d++; // drawn primitives: a culled face is not one
    switch (mode) {
    case CULL_FN_POINTS:
        for (int i = 0; i < 3; i++)
            draw_point(s, &v[i]);
        return;
    case CULL_FN_LINES:
        draw_line(s, &v[0], &v[1]);
        draw_line(s, &v[1], &v[2]);
        draw_line(s, &v[2], &v[0]);
        return;
    default:
        if (s->gpu)
            r128_gpu_tri(s->r->gpu, &v[0], &v[1], &v[2]);
        else
            draw_tri(s, &v[0], &v[1], &v[2]);
        return;
    }
}

static void line(st_t *s, const r128_vertex_t *a, const r128_vertex_t *b) {
    const r128_vertex_t *flat = NULL;
    if (FPU_COLOR_FN(s->fpu) == COLOR_FN_FLAT)
        flat = (s->fpu & FPU_FLAT_LAST) ? b : a;
    svtx_t v[2];
    prepare(s, a, flat, &v[0]);
    prepare(s, b, flat, &v[1]);
    s->r->prims3d++;
    draw_line(s, &v[0], &v[1]);
}

void r128_3d_draw(rage128_t *r, uint32_t prim, const r128_vertex_t *v, uint32_t n) {
    st_t s;
    if (!n || !gather_cached(r, &s))
        return;
    // The batch's host time, for the status line: every 256th batch, scaled.
    // A host clock read is a JS call on the wasm build, dearer than many a
    // small batch (Quake III draws some 45,000 a second).
    bool timed = (++r->diag.timed_batches & 255u) == 0;
    double t0 = timed ? host_time_ms() : 0;
    // Under the WebGPU takeover the GPU draws the batch's triangles when it
    // can express them; otherwise the walker below draws everything, its
    // VRAM accesses fenced (r128_vram_access).
    if (r->gpu)
        s.gpu = r128_gpu_batch_begin(r->gpu, &s, prim, v, n);
    switch (prim) {
    case 1: // points
        for (uint32_t i = 0; i < n; i++) {
            svtx_t sv;
            prepare(&s, &v[i], NULL, &sv);
            r->prims3d++;
            draw_point(&s, &sv);
        }
        break;
    case 2: // independent lines
        for (uint32_t i = 0; i + 1 < n; i += 2)
            line(&s, &v[i], &v[i + 1]);
        break;
    case 3: // polyline
        for (uint32_t i = 0; i + 1 < n; i++)
            line(&s, &v[i], &v[i + 1]);
        break;
    case 7: // "type-2 triangles": undocumented; drawn as a list
        tell_once(r, TOLD_PRIM7, "primitive type 7 is drawn as a triangle list");
        // fall through
    case 4: // triangle list
        for (uint32_t i = 0; i + 2 < n; i += 3)
            triangle(&s, &v[i], &v[i + 1], &v[i + 2], &v[i], &v[i + 2]);
        break;
    case 5: // fan: v[0] is the first vertex of every triangle (SDK appendix F, the fan table)
        for (uint32_t i = 1; i + 1 < n; i++)
            triangle(&s, &v[0], &v[i], &v[i + 1], &v[0], &v[i + 1]);
        break;
    case 6: // strip: every other triangle reversed to keep the winding
        // Triangle i's first vertex is v[i] and its third v[i + 2] (SDK
        // appendix F, the strip table), whatever order the winding needs.
        for (uint32_t i = 0; i + 2 < n; i++) {
            if (i & 1u)
                triangle(&s, &v[i + 1], &v[i], &v[i + 2], &v[i], &v[i + 2]);
            else
                triangle(&s, &v[i], &v[i + 1], &v[i + 2], &v[i], &v[i + 2]);
        }
        break;
    default:
        break;
    }
    if (s.gpu)
        r128_gpu_batch_end(r->gpu);
    if (timed)
        r->diag.ms3d += 256.0 * (host_time_ms() - t0);
}
