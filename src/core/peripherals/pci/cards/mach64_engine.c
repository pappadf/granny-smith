// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mach64_engine.c
// The mach64 draw engine (RRG ch. 2; behaviour per PRG chapters 3-5): the
// GUI trajectories, host data, the context loads and Bresenham lines, shared
// by the GX and the Rage Pro (mach64_priv.h).

#include "mach64_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_SHARED(mach64);

// The draw engine
// ============================================================
//
// The first design reasoned this could stay store-and-readback: classic
// Mac OS draws through QuickDraw into the framebuffer, and the accelerated
// paths were expected to come from the separately installed ATI Graphics
// Accelerator extension, with the in-ROM ndrv being a display driver only.
//
// The first System 7.6 boot disproved that.  The ndrv issues a steady
// stream of engine operations — 3 467 register writes in a 200 M
// instruction window, overwhelmingly solid rectangle fills — and with the
// engine inert the desktop came up with the startup splash still painted
// over it, because the regions the driver clears through the blitter never
// cleared.  So the engine is modelled, from the register traffic the
// driver actually produces:
//
//   DP_FRGD_CLR / DP_BKGD_CLR   the colours
//   DP_SRC                      which generator feeds the foreground
//   DP_MIX                      the raster op (7 = source, plain overwrite)
//   DST_OFF_PITCH               destination base and pitch — the SAME
//                               $14100040 the CRTC uses, which independently
//                               confirms the field split in mach64_update()
//   DST_Y_X, DST_HEIGHT_WIDTH   the trajectory
//
// The TRIGGER is whichever write supplies DST_WIDTH.  That is not a guess:
// the trace shows both shapes, `DST_Y_X` then `DST_HEIGHT_WIDTH` for a
// rectangle, and `DST_HEIGHT` once then `DST_Y_X`/`DST_WIDTH` repeatedly
// for a run of single-pixel-tall lines.  Treating DST_Y_X as the trigger
// would fire every operation twice, once with a stale size.

// A destination or source surface, decoded from an OFF_PITCH register.
// Same layout as CRTC_OFF_PITCH: pitch in bits 31:22 (pixels / 8), offset
// in bits 19:0 (units of 8 bytes).
typedef struct mach64_surface {
    uint32_t base; // byte offset into VRAM
    uint32_t pitch; // bytes per row
} mach64_surface_t;

static mach64_surface_t mach64_surface(const mach64_t *m, int off_pitch_dw, uint32_t bpp) {
    uint32_t v = m->reg[off_pitch_dw];
    mach64_surface_t s;
    s.base = (v & 0xFFFFFu) * 8u;
    s.pitch = ((v >> 22) & 0x3FFu) * 8u * bpp;
    return s;
}

// What mach64_pixel_at returns when the pixel falls outside VRAM.
#define MACH64_PIXEL_NONE (-1)

// Byte address of a pixel, or MACH64_PIXEL_NONE when it falls outside VRAM.
static int64_t mach64_pixel_at(const mach64_t *m, const mach64_surface_t *s, uint32_t x, uint32_t y, uint32_t bpp) {
    uint64_t off = (uint64_t)s->base + (uint64_t)y * s->pitch + (uint64_t)x * bpp;
    if (off + bpp > m->vram_size)
        return MACH64_PIXEL_NONE;
    return (int64_t)off;
}

// The pixel ALU (PRG, "Source and Destination Mixing Logic").  Every
// function in ATI's table, so nothing has to be approximated by "source".
static uint32_t mach64_mix(uint32_t fn, uint32_t s, uint32_t d, uint32_t bpp) {
    switch (fn) {
    case 0x0:
        return ~d;
    case 0x1:
        return 0u;
    case 0x2:
        return ~0u;
    case 0x3:
        return d;
    case 0x4:
        return ~s;
    case 0x5:
        return d ^ s;
    case 0x6:
        return (~d) ^ s;
    case 0x7:
        return s;
    case 0x8:
        return (~d) | (~s);
    case 0x9:
        return d | (~s);
    case 0xA:
        return (~d) | s;
    case 0xB:
        return d | s;
    case 0xC:
        return d & s;
    case 0xD:
        return (~d) & s;
    case 0xE:
        return d & (~s);
    case 0xF:
        return (~d) & (~s);
    case DP_MIX_AVERAGE: {
        // (D+S) >> 1 with DP_CHAIN_MSK breaking the carry chain.  At every
        // depth this model renders, the documented mask value breaks it at
        // byte boundaries, so a per-byte average IS the specified result.
        uint32_t out = 0;
        for (uint32_t i = 0; i < bpp; i++) {
            uint32_t sh = 8u * i;
            uint32_t avg = ((((s >> sh) & 0xFFu) + ((d >> sh) & 0xFFu)) >> 1) & 0xFFu;
            out |= avg << sh;
        }
        return out;
    }
    default:
        return s;
    }
}

// Read one pixel out of VRAM (big-endian bytes) as a value.
static uint32_t mach64_get_pixel(const mach64_t *m, int64_t at, uint32_t bpp) {
    uint32_t v = 0;
    for (uint32_t i = 0; i < bpp; i++)
        v = (v << 8) | m->vram[at + i];
    return v;
}

static void mach64_put_pixel(mach64_t *m, int64_t at, uint32_t colour, uint32_t bpp, uint32_t mask) {
    for (uint32_t i = 0; i < bpp; i++) {
        // The framebuffer is big-endian bytes; the colour registers hold the
        // pixel value little-endian-wise, so byte i of an n-byte pixel is
        // value bits 8*(n-1-i).
        uint32_t shift = 8u * (bpp - 1u - i);
        uint8_t mbyte = (uint8_t)(mask >> shift);
        if (!mbyte)
            continue;
        uint8_t *dst = &m->vram[at + i];
        *dst = (uint8_t)((*dst & ~mbyte) | ((colour >> shift) & mbyte));
    }
}

// One axis of the source trajectory.  Both axes are walked the same way;
// only which registers feed them differs.
//
// General pattern (trajectory 3): the source restarts at `start` every
// `len1` steps, so a small block tiles across a larger destination.
//
// General pattern with rotation (trajectory 4): the pattern block is
// `len2` wide/tall and begins at `rot` (SRC_X_START / SRC_Y_START, "pattern
// source X start for pattern rotation", RRG p. 3-96/3-98).  `len1` is NOT
// the block's size here — it is "the horizontal distance (in pixels) from
// DST_X to the right edge of a pattern block" (SRC_WIDTH1, RRG p. 3-93; the
// same wording for SRC_HEIGHT1 and DST_Y on p. 3-88).  So the first `len1`
// steps consume the tail of the block starting at `start`, and from then on
// the source cycles over the whole block with period `len2`.  That is what
// lets QuickDraw's desktop pattern keep its phase: the driver rotates the
// tile instead of moving the destination.
//
// (For every operation this driver issues the two regions are contiguous —
// start + len1 == rot + len2 — so the alternative reading, in which the
// pair repeats as a unit, produces exactly the same walk.  This one is
// chosen because it matches the RRG's description of len1 as a one-off
// distance and needs only a counter and a comparator in hardware.)
typedef struct mach64_axis {
    uint32_t start; // SRC_X / SRC_Y
    uint32_t len1; // SRC_WIDTH1 / SRC_HEIGHT1
    uint32_t rot; // SRC_X_START / SRC_Y_START
    uint32_t len2; // SRC_WIDTH2 / SRC_HEIGHT2
    bool rotate;
    bool reverse; // the destination walks this axis backwards, so we do too
} mach64_axis_t;

// The source trajectory's DIRECTION is not its own: for a rectangular
// destination "SRC_X_DIR and SRC_Y_DIR track DST_X_DIR@DST_CNTL and
// DST_Y_DIR@DST_CNTL" (PRG, Source Trajectories 2, 3 and 4 — the sentence
// is repeated verbatim for each).  Both coordinates then name the FAR edge
// of their rectangle and count inward.
//
// Getting this wrong is invisible until something overlaps.  A driver
// scrolling a window DOWN copies upward-to-the-left and can walk forwards;
// scrolling BACK UP it must copy in the opposite order or it overwrites
// rows it has not read yet — so it clears the direction bits, and a model
// that walks the source forwards regardless reads from entirely the wrong
// place.  One pixel comes out right, the one at the starting corner where
// n == 0, which is why the first scroll of a fresh window looks fine.
static uint32_t mach64_axis_at(const mach64_axis_t *a, uint32_t n) {
    uint32_t base, step;
    if (a->rotate && a->len2) {
        base = (n < a->len1) ? a->start : a->rot;
        step = (n < a->len1) ? n : ((n - a->len1) % a->len2);
    } else {
        base = a->start;
        step = a->len1 ? (n % a->len1) : n;
    }
    return a->reverse ? base - step : base + step;
}

// Everything the pixel loop needs, gathered once per operation.  The
// streamed host-data path re-gathers it per HOST_DATA write, which is
// correct: a driver does not change the data path mid-stream, and reading
// it fresh means the two paths cannot drift apart.
typedef struct mach64_op {
    uint32_t bpp;
    mach64_surface_t dst, src;
    uint32_t frgd_sel, bkgd_sel, mono_sel;
    uint32_t frgd_mix, bkgd_mix;
    uint32_t sc_left, sc_right, sc_top, sc_bottom;
    uint32_t mask;
    mach64_traj_t traj;
    mach64_axis_t sx_axis, sy_axis;
    uint32_t cmp_fn, cmp_clr, cmp_msk;
    bool cmp_on_src;
} mach64_op_t;

static void mach64_op_gather(mach64_t *m, mach64_op_t *op) {
    // At packed 24 bpp the engine draws in 8 bpp (with its own rotations,
    // not modelled): a byte a pixel.
    op->bpp = mach64_bytes_per_pixel(m);
    if (op->bpp == 3)
        op->bpp = 1;
    op->dst = mach64_surface(m, DW_DST_OFF_PITCH, op->bpp);
    op->src = mach64_surface(m, DW_SRC_OFF_PITCH, op->bpp);
    op->frgd_sel = DP_FRGD_SRC(m->reg[DW_DP_SRC]);
    op->bkgd_sel = DP_BKGD_SRC(m->reg[DW_DP_SRC]);
    op->mono_sel = DP_MONO_SRC(m->reg[DW_DP_SRC]);
    op->frgd_mix = DP_FRGD_MIX(m->reg[DW_DP_MIX]);
    op->bkgd_mix = DP_BKGD_MIX(m->reg[DW_DP_MIX]);
    op->sc_left = m->reg[DW_SC_LEFT] & 0xFFFFu;
    op->sc_right = m->reg[DW_SC_RIGHT] & 0xFFFFu;
    op->sc_top = m->reg[DW_SC_TOP] & 0xFFFFu;
    op->sc_bottom = m->reg[DW_SC_BOTTOM] & 0xFFFFu;
    op->mask = m->reg[DW_DP_WRITE_MSK];
    // Which source trajectory is in force decides whether the source
    // window wraps at all, and what it wraps to.  Reading SRC_CNTL as a
    // single "does it wrap" bit is not enough: a plain screen-to-screen
    // blit would then tile whatever SRC_WIDTH1/SRC_HEIGHT1 happened to
    // hold from an earlier pattern operation, and a rotated pattern would
    // lose its phase after the first block.
    op->traj = mach64_src_traj(m->reg[DW_SRC_CNTL]);
    bool wraps = op->traj == SRC_TRAJ_PATTERN || op->traj == SRC_TRAJ_PATTERN_ROT;
    op->sx_axis.start = m->reg[DW_SRC_X] & 0xFFFFu;
    op->sy_axis.start = m->reg[DW_SRC_Y] & 0xFFFFu;
    op->sx_axis.len1 = wraps ? m->reg[DW_SRC_WIDTH1] & 0xFFFFu : 0u;
    op->sy_axis.len1 = wraps ? m->reg[DW_SRC_HEIGHT1] & 0xFFFFu : 0u;
    op->sx_axis.rot = m->reg[DW_SRC_X_START] & 0xFFFFu;
    op->sy_axis.rot = m->reg[DW_SRC_Y_START] & 0xFFFFu;
    op->sx_axis.len2 = m->reg[DW_SRC_WIDTH2] & 0xFFFFu;
    op->sy_axis.len2 = m->reg[DW_SRC_HEIGHT2] & 0xFFFFu;
    op->sx_axis.rotate = op->sy_axis.rotate = op->traj == SRC_TRAJ_PATTERN_ROT;
    // Direction is the destination's (see mach64_axis_at).  DST_CNTL is
    // authoritative here because GUI_TRAJ_CNTL writes now split into it.
    op->sx_axis.reverse = (m->reg[DW_DST_CNTL] & DST_X_DIR) == 0;
    op->sy_axis.reverse = (m->reg[DW_DST_CNTL] & DST_Y_DIR) == 0;
    op->cmp_fn = CLR_CMP_FN(m->reg[DW_CLR_CMP_CNTL]);
    op->cmp_clr = m->reg[DW_CLR_CMP_CLR];
    op->cmp_msk = m->reg[DW_CLR_CMP_MSK];
    op->cmp_on_src = CLR_CMP_SRC(m->reg[DW_CLR_CMP_CNTL]) != 0;
}

// The monochrome mux: one bit per pixel, deciding which colour source and
// which mix this pixel gets (RRG p. 3-40, PRG "Logical Pixel Data Path").
static bool mach64_mono_bit(mach64_t *m, const mach64_op_t *op, uint32_t x, uint32_t y, uint32_t col, uint32_t row) {
    switch (op->mono_sel) {
    case DP_MONO_ALWAYS_1:
        return true;
    case DP_MONO_PATTERN: {
        // An 8 x 8 bit pattern held in PAT_REG0 (rows 0-3) and PAT_REG1
        // (rows 4-7), addressed by the DESTINATION coordinates — which is
        // what makes a dithered fill line up across separate operations.
        uint32_t r = y & 7u;
        uint32_t word = (r < 4u) ? m->reg[DW_PAT_REG0] : m->reg[DW_PAT_REG1];
        uint32_t byte = le_lane8(word, r);
        return ((byte >> (7u - (x & 7u))) & 1u) != 0;
    }
    case DP_MONO_BLIT: {
        // The blit source area read as one bit per pixel — off the source
        // trajectory, the same walk the colour path uses.
        int64_t from =
            mach64_pixel_at(m, &op->src, mach64_axis_at(&op->sx_axis, col), mach64_axis_at(&op->sy_axis, row), op->bpp);
        return from >= 0 && mach64_get_pixel(m, from, op->bpp) != 0;
    }
    default:
        return true;
    }
}

// One pixel through the whole data path: mono mux -> colour mux -> ALU ->
// colour compare -> write mask.  `mono` is supplied by the caller because
// the two paths source it differently (pattern/blit versus a host stream).
static void mach64_emit(mach64_t *m, const mach64_op_t *op, uint32_t x, uint32_t y, uint32_t col, uint32_t row,
                        bool mono) {
    if (x < op->sc_left || x > op->sc_right || y < op->sc_top || y > op->sc_bottom) {
        m->tally.scissor++;
        return;
    }
    int64_t at = mach64_pixel_at(m, &op->dst, x, y, op->bpp);
    if (at < 0) {
        m->tally.off_dst++;
        return;
    }

    uint32_t colour_sel = mono ? op->frgd_sel : op->bkgd_sel;
    uint32_t mix = mono ? op->frgd_mix : op->bkgd_mix;
    uint32_t source;
    switch (colour_sel) {
    case DP_SRC_BKGD_CLR:
        source = m->reg[DW_DP_BKGD_CLR];
        break;
    case DP_SRC_BLIT: {
        uint32_t sx = mach64_axis_at(&op->sx_axis, col);
        uint32_t sy = mach64_axis_at(&op->sy_axis, row);
        int64_t from = mach64_pixel_at(m, &op->src, sx, sy, op->bpp);
        if (from < 0) {
            m->tally.off_src++;
            return;
        }
        source = mach64_get_pixel(m, from, op->bpp);
        break;
    }
    case DP_SRC_HOST:
        source = m->host_op.pixel; // colour host data (mach64_host_feed_colour)
        break;
    case DP_SRC_FRGD_CLR:
    case DP_SRC_PATTERN:
    default:
        source = m->reg[DW_DP_FRGD_CLR];
        break;
    }

    uint32_t dest = mach64_get_pixel(m, at, op->bpp);
    // A TRUE comparison leaves the destination as it is.
    if (op->cmp_fn == CLR_CMP_NE || op->cmp_fn == CLR_CMP_EQ) {
        uint32_t probe = (op->cmp_on_src ? source : dest) & op->cmp_msk;
        bool equal = probe == (op->cmp_clr & op->cmp_msk);
        if ((op->cmp_fn == CLR_CMP_EQ) == equal) {
            m->tally.vetoed++;
            return;
        }
    } else if (op->cmp_fn == CLR_CMP_TRUE) {
        m->tally.vetoed++;
        return;
    }
    m->tally.drawn++;
    mach64_put_pixel(m, at, mach64_mix(mix, source, dest, op->bpp), op->bpp, op->mask);
}

// Render the per-operation tally for the log.  Anything other than "all
// drawn" is worth seeing: a blit that was issued and drew nothing is the
// failure mode that is hardest to spot from a screenshot.
static const char *mach64_tally(const mach64_t *m) {
    static char buf[96];
    int n = snprintf(buf, sizeof buf, "drew=%u", m->tally.drawn);
    if (m->tally.scissor)
        n += snprintf(buf + n, sizeof buf - (size_t)n, " clipped=%u", m->tally.scissor);
    if (m->tally.off_dst)
        n += snprintf(buf + n, sizeof buf - (size_t)n, " off-dst=%u", m->tally.off_dst);
    if (m->tally.off_src)
        n += snprintf(buf + n, sizeof buf - (size_t)n, " off-src=%u", m->tally.off_src);
    if (m->tally.vetoed)
        snprintf(buf + n, sizeof buf - (size_t)n, " vetoed=%u", m->tally.vetoed);
    return buf;
}

// Run one trajectory.  `width`/`height` come from whichever register wrote
// last; everything else is the standing data-path state.
void mach64_engine_run(mach64_t *m) {
    uint32_t width = m->reg[DW_DST_WIDTH] & 0xFFFFu;
    uint32_t height = m->reg[DW_DST_HEIGHT] & 0xFFFFu;
    if (!width || !height)
        return;

    mach64_op_t op;
    mach64_op_gather(m, &op);
    memset(&m->tally, 0, sizeof m->tally);
    if ((op.frgd_mix > 0xFu && op.frgd_mix != DP_MIX_AVERAGE) && !m->mix_warned) {
        m->mix_warned = true;
        LOG_OBJ(m->dev->object, 0,
                "draw engine: DP_MIX foreground function $%02X is not in ATI's table — treating it as "
                "plain source, which will draw the wrong thing wherever it is used",
                op.frgd_mix);
    }

    uint32_t dst_x = m->reg[DW_DST_X] & 0xFFFFu;
    uint32_t dst_y = m->reg[DW_DST_Y] & 0xFFFFu;

    // A host-fed operation does not draw now: its pixels arrive later, one
    // HOST_DATA write at a time.  Arm the cursor and return.
    if (op.mono_sel == DP_MONO_HOST || op.frgd_sel == DP_SRC_HOST || op.bkgd_sel == DP_SRC_HOST) {
        m->host_op.active = true;
        m->host_op.x0 = dst_x;
        m->host_op.y0 = dst_y;
        m->host_op.w = width;
        m->host_op.h = height;
        m->host_op.col = 0;
        m->host_op.row = 0;
        LOG_OBJ(m->dev->object, 3, "Mach64: host-data operation armed: %ux%u at (%u,%u)", width, height, dst_x, dst_y);
        return;
    }

    uint32_t cntl = m->reg[DW_DST_CNTL];
    bool x_inc = (cntl & DST_X_DIR) != 0;
    bool y_inc = (cntl & DST_Y_DIR) != 0;
    // One DST_WIDTH write can start a 65535 x 65535 trajectory.  Iterate only
    // the pixels mach64_emit would not reject outright -- inside the scissor,
    // inside VRAM -- so a large operation clipped down to the screen costs the
    // screen.  The per-pixel path is unchanged; the rejects are skipped and
    // counted in bulk.  A surface whose pitch is smaller than its row can
    // still overdraw the same VRAM without end, so the emitted pixels are also
    // capped, at twice the pixels VRAM can hold.
    uint64_t budget = 2u * ((uint64_t)m->vram_size / op.bpp);
    for (uint32_t row = 0; row < height && budget; row++) {
        uint32_t y = y_inc ? dst_y + row : dst_y - row;
        // Columns [c0, c1) whose x lies in [sc_left, sc_right] and whose pixel
        // is inside VRAM (the offset rises with x, so that is x < xlim).  The
        // scissor is 16-bit, so a y or x that wrapped below 0 never passes.
        uint64_t row_off = (uint64_t)op.dst.base + (uint64_t)y * op.dst.pitch;
        uint64_t xlim = row_off + op.bpp <= m->vram_size ? (m->vram_size - op.bpp - row_off) / op.bpp + 1 : 0;
        uint64_t lo = op.sc_left, hi = (uint64_t)op.sc_right + 1; // x range [lo, hi)
        if (hi > xlim)
            hi = xlim;
        int64_t c0 = 0, c1 = 0;
        if (y >= op.sc_top && y <= op.sc_bottom && lo < hi) {
            if (x_inc) { // x = dst_x + col
                c0 = (int64_t)lo - dst_x;
                c1 = (int64_t)hi - dst_x;
            } else { // x = dst_x - col
                c0 = (int64_t)dst_x - (int64_t)hi + 1;
                c1 = (int64_t)dst_x - (int64_t)lo + 1;
            }
            if (c0 < 0)
                c0 = 0;
            if (c1 > (int64_t)width)
                c1 = width;
        }
        if (c1 < c0)
            c1 = c0;
        m->tally.scissor += width - (uint32_t)(c1 - c0); // off-VRAM folded in
        for (uint32_t col = (uint32_t)c0; col < (uint32_t)c1 && budget; col++, budget--) {
            uint32_t x = x_inc ? dst_x + col : dst_x - col;
            bool mono = mach64_mono_bit(m, &op, x, y, col, row);
            mach64_emit(m, &op, x, y, col, row, mono);
        }
    }
    if (!budget)
        LOG_OBJ(m->dev->object, 0, "Mach64: %ux%u operation overdraws VRAM past its pixel budget; the rest is dropped",
                width, height);
    m->blits++;
    display_mark_dirty(&m->display);
    if (op.frgd_sel == DP_SRC_BLIT || op.bkgd_sel == DP_SRC_BLIT || op.mono_sel == DP_MONO_BLIT)
        LOG_OBJ(m->dev->object, 3,
                "op #%llu %s %ux%u at (%u,%u) dst=$%X/%u BLIT src=(%u,%u) srcsurf=$%X/%u traj=%s "
                "w1/h1=%ux%u rot=(%u,%u) w2/h2=%ux%u mono=%u frgd=%u/%X bkgd=%u/%X sc=[%u..%u,%u..%u] "
                "wmask=$%08X cmp=%u/$%08X/$%08X %s",
                (unsigned long long)m->blits, m->in_context ? "CTX" : "DIR", width, height, dst_x, dst_y, op.dst.base,
                op.dst.pitch, op.sx_axis.start, op.sy_axis.start, op.src.base, op.src.pitch, mach64_traj_name(op.traj),
                op.sx_axis.len1, op.sy_axis.len1, op.sx_axis.rot, op.sy_axis.rot, op.sx_axis.len2, op.sy_axis.len2,
                op.mono_sel, op.frgd_sel, op.frgd_mix, op.bkgd_sel, op.bkgd_mix, op.sc_left, op.sc_right, op.sc_top,
                op.sc_bottom, op.mask, op.cmp_fn, op.cmp_clr, op.cmp_msk, mach64_tally(m));
    else
        LOG_OBJ(
            m->dev->object, 3,
            "Mach64: op #%llu %s %ux%u at (%u,%u) dst=$%X/%u mono=%u frgd=%u/%X bkgd=%u/%X clr=$%08X/$%08X wmask=$%08X "
            "%s",
            (unsigned long long)m->blits, m->in_context ? "CTX" : "DIR", width, height, dst_x, dst_y, op.dst.base,
            op.dst.pitch, op.mono_sel, op.frgd_sel, op.frgd_mix, op.bkgd_sel, op.bkgd_mix, m->reg[DW_DP_FRGD_CLR],
            m->reg[DW_DP_BKGD_CLR], op.mask, mach64_tally(m));
}

// Feed one dword of host data into the operation in flight.
//
// Bit order: DP_BYTE_PIX_ORDER (DP_PIX_WIDTH bit 31) selects MSBit-first
// (0, the value the driver programs) or LSBit-first within each byte, and
// bytes are consumed low-address first — which for this little-endian
// register domain is the dword's low byte first.
//
// HOST_CNTL's HOST_BYTE_ALIGN makes consumption jump to the next byte
// boundary whenever the trajectory steps in Y, so a glyph whose width is
// not a multiple of 8 still starts each row on a fresh byte.
// Colour host data: the stream carries pixels, packed at DP_HOST_PIX_WIDTH
// (DP_PIX_WIDTH bits 18:16, the destination-width encoding), the first
// pixel in the dword's low-order bytes.  HOST_BIG_ENDIAN_EN (HOST_CNTL bit
// 1) byte-swaps each 16-bit pixel at 15/16 bpp and the whole dword at 32
// bpp, so a big-endian host can store its own pixels unconverted (3D RAGE
// LT PRO Register Reference pp. 5-33, 5-34).  The Mac accelerator draws
// every alert, button and offscreen copy this way.
static void mach64_host_feed_colour(mach64_t *m, const mach64_op_t *op, uint32_t host_w, uint32_t value) {
    uint32_t bytes = host_w == 2u ? 1u : (host_w == 3u || host_w == 4u) ? 2u : host_w == 6u ? 4u : 0u;
    if (!bytes) {
        LOG_OBJ(m->dev->object, 1, "Mach64: colour host data at DP_HOST_PIX_WIDTH %u is not modelled — dropped",
                host_w);
        return;
    }
    if (m->reg[DW_HOST_CNTL] & HOST_CNTL_BIG_ENDIAN_EN) {
        if (bytes == 2u)
            value = ((value & 0x00FF00FFu) << 8) | ((value >> 8) & 0x00FF00FFu);
        else if (bytes == 4u)
            value = __builtin_bswap32(value);
    }
    uint32_t mask = bytes == 4u ? 0xFFFFFFFFu : (1u << (8u * bytes)) - 1u;
    for (uint32_t i = 0; i < 4u / bytes && m->host_op.active; i++) {
        m->host_op.pixel = (value >> (8u * bytes * i)) & mask;
        uint32_t x = m->host_op.x0 + m->host_op.col;
        uint32_t y = m->host_op.y0 + m->host_op.row;
        bool mono = op->mono_sel == DP_MONO_ALWAYS_1 || mach64_mono_bit(m, op, x, y, m->host_op.col, m->host_op.row);
        mach64_emit(m, op, x, y, m->host_op.col, m->host_op.row, mono);
        if (++m->host_op.col >= m->host_op.w) {
            m->host_op.col = 0;
            if (++m->host_op.row >= m->host_op.h) {
                m->host_op.active = false;
                m->blits++;
                display_mark_dirty(&m->display);
                LOG_OBJ(m->dev->object, 3, "Mach64: op #%llu HOST colour %ux%u at (%u,%u) dst=$%X/%u",
                        (unsigned long long)m->blits, m->host_op.w, m->host_op.h, m->host_op.x0, m->host_op.y0,
                        op->dst.base, op->dst.pitch);
            }
        }
    }
}

// One dword into the operation in flight, `op` its gathered state.
static void mach64_host_feed_op(mach64_t *m, const mach64_op_t *op, uint32_t value) {
    uint32_t host_w = (m->reg[DW_DP_PIX_WIDTH] >> 16) & 7u;
    if (host_w && op->mono_sel != DP_MONO_HOST) {
        mach64_host_feed_colour(m, op, host_w, value);
        return;
    }
    bool lsb_first = (m->reg[DW_DP_PIX_WIDTH] & 0x80000000u) != 0;
    bool byte_align = (m->reg[DW_HOST_CNTL] & 0x1u) != 0;

    for (uint32_t bit = 0; bit < 32u && m->host_op.active; bit++) {
        uint32_t byte = bit >> 3;
        uint32_t within = bit & 7u;
        uint32_t shift = 8u * byte + (lsb_first ? within : (7u - within));
        bool mono = ((value >> shift) & 1u) != 0;

        uint32_t x = m->host_op.x0 + m->host_op.col;
        uint32_t y = m->host_op.y0 + m->host_op.row;
        mach64_emit(m, op, x, y, m->host_op.col, m->host_op.row, mono);

        if (++m->host_op.col >= m->host_op.w) {
            m->host_op.col = 0;
            if (++m->host_op.row >= m->host_op.h) {
                m->host_op.active = false;
                m->blits++;
                display_mark_dirty(&m->display);
                LOG_OBJ(m->dev->object, 3, "Mach64: op #%llu HOST %ux%u at (%u,%u) dst=$%X/%u",
                        (unsigned long long)m->blits, m->host_op.w, m->host_op.h, m->host_op.x0, m->host_op.y0,
                        op->dst.base, op->dst.pitch);
                return;
            }
            if (byte_align)
                bit = ((bit >> 3) + 1u) * 8u - 1u; // resume on a byte boundary
        }
    }
}

void mach64_host_feed(mach64_t *m, uint32_t value) {
    if (!m->host_op.active)
        return;
    mach64_op_t op;
    mach64_op_gather(m, &op);
    mach64_host_feed_op(m, &op, value);
}

// Several dwords of host data at once -- a cache line's worth through
// aux_write_line -- with the operation's state gathered once.  Host data
// moves nothing that mach64_op_gather reads, so it is the same for each.
void mach64_host_feed_n(mach64_t *m, const uint32_t *values, uint32_t n) {
    if (!m->host_op.active)
        return;
    mach64_op_t op;
    mach64_op_gather(m, &op);
    for (uint32_t i = 0; i < n && m->host_op.active; i++)
        mach64_host_feed_op(m, &op, values[i]);
}

// ============================================================
// Draw-engine contexts
// ============================================================
//
// The mach64 can reload its whole draw-engine state from a 64-DWORD block
// in video memory with a single register write, optionally initiating a
// draw in the same operation (PRG, "Draw Engine Contexts").  System 7.6's
// ATI accelerator uses this almost exclusively: one boot issues 941
// CONTEXT_LOAD_CNTL writes against just 8 DP_SRC and 4 DP_MIX writes — and
// those twelve are all at init, in a write-pattern / write-zero register
// test that ENDS ON ZERO.  So without this, the data-path selectors sit at
// zero for the whole session and every operation runs as "background
// colour, mix 0 = not D" — an invert.  The desktop erase is one of them,
// which is why the startup splash used to survive on screen.
//
// Every part of this is from a primary source rather than inferred:
//   * the field layout — RRG p. 3-15, and ATI's own SDK constants;
//   * the block layout — the PRG's DWORD-offset table, reproduced below;
//   * the mask rule — "bit N inhibits DWORD N, except CONTEXT_MASK and
//     CONTEXT_LOAD_CNTL which are always loaded" (PRG);
//   * the address arithmetic — "64 DWORD chunks in reverse order from top
//     of memory", verified against two blocks found in live VRAM: pointer
//     $4008 lands on $1FF700 and $4028 on $1FD700, both of which hold
//     DP_MIX = $00070007 at DWORD $16, the value the driver programmed at
//     init and never wrote again.

// Apply one context DWORD to the register file.  This deliberately does
// NOT go through mach64_engine_write: a context load sets the trajectory
// registers, it does not trigger a draw — the COMMAND does that.
static void mach64_context_apply(mach64_t *m, uint32_t index, uint32_t v) {
    switch (index) {
    case 0x02:
        m->reg[DW_DST_OFF_PITCH] = v;
        break;
    case 0x03:
        m->reg[DW_DST_X] = (v >> 16) & 0xFFFFu;
        m->reg[DW_DST_Y] = v & 0xFFFFu;
        break;
    case 0x04:
        m->reg[DW_DST_WIDTH] = (v >> 16) & 0xFFFFu;
        m->reg[DW_DST_HEIGHT] = v & 0xFFFFu;
        break;
    case 0x08:
        m->reg[DW_SRC_OFF_PITCH] = v;
        break;
    case 0x09:
        m->reg[DW_SRC_X] = (v >> 16) & 0xFFFFu;
        m->reg[DW_SRC_Y] = v & 0xFFFFu;
        break;
    case 0x0A:
        m->reg[DW_SRC_WIDTH1] = (v >> 16) & 0xFFFFu;
        m->reg[DW_SRC_HEIGHT1] = v & 0xFFFFu;
        break;
    case 0x0B:
        m->reg[DW_SRC_X_START] = (v >> 16) & 0xFFFFu;
        m->reg[DW_SRC_Y_START] = v & 0xFFFFu;
        break;
    case 0x0C:
        m->reg[DW_SRC_WIDTH2] = (v >> 16) & 0xFFFFu;
        m->reg[DW_SRC_HEIGHT2] = v & 0xFFFFu;
        break;
    case 0x0D:
        m->reg[DW_PAT_REG0] = v;
        break;
    case 0x0E:
        m->reg[DW_PAT_REG1] = v;
        break;
    case 0x0F:
        m->reg[DW_SC_RIGHT] = (v >> 16) & 0xFFFFu;
        m->reg[DW_SC_LEFT] = v & 0xFFFFu;
        break;
    case 0x10:
        m->reg[DW_SC_BOTTOM] = (v >> 16) & 0xFFFFu;
        m->reg[DW_SC_TOP] = v & 0xFFFFu;
        break;
    case 0x11:
        m->reg[DW_DP_BKGD_CLR] = v;
        break;
    case 0x12:
        m->reg[DW_DP_FRGD_CLR] = v;
        break;
    case 0x13:
        m->reg[DW_DP_WRITE_MSK] = v;
        break;
    case 0x15:
        m->reg[DW_DP_PIX_WIDTH] = v;
        break;
    case 0x16:
        m->reg[DW_DP_MIX] = v;
        break;
    case 0x17:
        m->reg[DW_DP_SRC] = v;
        break;
    case 0x18:
        m->reg[DW_CLR_CMP_CLR] = v;
        break;
    case 0x19:
        m->reg[DW_CLR_CMP_MSK] = v;
        break;
    case 0x1A:
        m->reg[DW_CLR_CMP_CNTL] = v;
        break;
    case 0x1B:
        m->reg[DW_GUI_TRAJ_CNTL] = v;
        m->reg[DW_DST_CNTL] = v & 0xFFFFu;
        m->reg[DW_SRC_CNTL] = (v >> GUI_TRAJ_SRC_SHIFT) & 0x1Fu;
        break;
    default:
        break; // Bresenham terms, chain mask, reserved
    }
}

// The byte swap between the two views of VRAM: the XOR that turns an
// offset in the big-endian view (the one m->vram holds) into the same byte
// in the chip's own little-endian order, per MEM_PIX_WIDTH (0 at 8 bpp, 1
// at 15/16 bpp, 3 at 24/32 bpp).  Both the GX's and the Rage Pro's drivers
// program MEM_PIX_WIDTH alongside CRTC_PIX_WIDTH on every mode set.
uint32_t mach64_aper_swap(const mach64_t *m) {
    switch ((m->reg[DW_MEM_CNTL] >> 24) & 7u) { // MEM_PIX_WIDTH
    case CRTC_PIX_15BPP:
    case CRTC_PIX_16BPP:
        return 1;
    case CRTC_PIX_24BPP:
    case CRTC_PIX_32BPP:
        return 3;
    default:
        return 0;
    }
}

// A context DWORD out of VRAM.  The blocks are register images, so the
// chip reads them LITTLE-endian out of its own byte order — confirmed by
// DWORD $16 reading back as the $00070007 the driver wrote to DP_MIX.
// m->vram holds the big-endian view the Mac driver writes through, which
// is the chip's order swapped within each pixel of MEM_PIX_WIDTH, so the
// swap is undone first.  At 8 bpp the two orders are the same; at 15/16
// and 32 bpp, reading the bytes as they lie made every context load
// garbage ($08C80000 read as $C8080000) and the desktop broke the moment
// the depth went past 256 colours.
static uint32_t mach64_context_dword(const mach64_t *m, uint32_t base, uint32_t index) {
    uint32_t at = base + index * 4u;
    if (at + 4u > m->vram_size)
        return 0;
    uint32_t swap = mach64_aper_swap(m); // within a dword, so `at ^ swap` stays inside it
    uint32_t v = 0;
    for (uint32_t i = 0; i < 4; i++)
        v |= (uint32_t)m->vram[(at + i) ^ swap] << (8u * i); // byte i of the chip's order
    return v;
}

static void mach64_context_load(mach64_t *m, uint32_t value) {
    // Contexts may be CHAINED: each loaded block carries its own
    // CONTEXT_LOAD_CNTL entry, and the chain runs until one is a no-op.
    // Bound the walk so a corrupt block cannot hang the emulator.
    for (int hop = 0; hop < 64; hop++) {
        if (value & CTX_DISABLE)
            return;
        uint32_t cmd = CTX_CMD(value);
        if (cmd == CTX_CMD_NONE)
            return;
        // "64 DWORD chunks in reverse order from top of memory", wrapping
        // within video memory.
        uint32_t ptr = CTX_PTR(value);
        uint32_t base = (m->vram_size - ((ptr + 1u) * CTX_BLOCK_DWORDS * 4u)) % m->vram_size;
        base &= ~0xFFu;

        uint32_t mask = mach64_context_dword(m, base, 0);
        for (uint32_t i = 2; i < 0x1Cu; i++) {
            if (!(mask & (1u << i)))
                continue; // the block's own mask inhibits this DWORD
            mach64_context_apply(m, i, mach64_context_dword(m, base, i));
        }
        LOG_OBJ(m->dev->object, 3,
                "Mach64: context load: ptr $%04X -> VRAM +$%06X mask $%08X cmd %u (DP_MIX $%08X DP_SRC $%08X)", ptr,
                base, mask, cmd, m->reg[DW_DP_MIX], m->reg[DW_DP_SRC]);

        // A context command only draws if the BLOCK supplies the operands
        // that draw needs — the trajectory for a fill, the Bresenham terms
        // for a line.  This is not a licence taken with ATI's encoding; it
        // is what the driver's own context masks force.  System 7.6's
        // accelerator uses exactly two blocks:
        //
        //   $08C80000 (920x)  DP_WRITE_MASK, DP_MIX, DP_SRC, GUI_TRAJ_CNTL
        //   $00018000  (21x)  SC_LEFT_RIGHT, SC_TOP_BOTTOM
        //
        // Neither carries DST_Y_X, DST_HEIGHT_WIDTH or DST_BRES_ERR/INC/DEC,
        // and the driver never writes the Bresenham registers directly
        // either.  A "load and initiate line" with no start point and no
        // error terms would scribble on real silicon exactly as it does
        // here — drawing them produced diagonal streaks across the whole
        // desktop — so these are state loads whose command field this model
        // does not fully understand.  Loading and not drawing is what the
        // hardware visibly does; guessing new meanings for the command bits
        // to justify it would be worse.
        bool has_fill_traj = (mask & (1u << 4)) != 0;
        bool has_line_terms = (mask & (7u << 5)) != 0;
        if (cmd == CTX_CMD_FILL && has_fill_traj) {
            m->in_context = true;
            mach64_engine_run(m);
            m->in_context = false;
        } else if (cmd == CTX_CMD_LINE && has_line_terms) {
            m->in_context = true;
            mach64_engine_line(m);
            m->in_context = false;
        } else if (cmd != CTX_CMD_LOAD && !m->bres_warned) {
            m->bres_warned = true;
            LOG_OBJ(m->dev->object, 1,
                    "context load: command %u asks for a draw but the block's mask $%08X supplies no "
                    "trajectory, so it is loaded without drawing",
                    cmd, mask);
        }
        // The CONTEXT_LOAD_CNTL entry continues or halts the chain.
        value = mach64_context_dword(m, base, 0x1C);
    }
    LOG_OBJ(m->dev->object, 1, "Mach64: context chain exceeded 64 hops — stopping");
}

// ============================================================
// Bresenham lines
// ============================================================
//
// Every one of the 941 context loads System 7.6's accelerator issues in a
// boot is CONTEXT_LOAD_AND_DO_LINE — not one is a fill — so with lines
// unimplemented the whole of that traffic drew nothing.
//
// The algorithm is ATI's, from the PRG's "Line Draw" section:
//
//     DST_BRES_ERR = 2 * min(|dx|,|dy|) - max(|dx|,|dy|)
//     DST_BRES_INC = 2 * min(|dx|,|dy|)
//     DST_BRES_DEC = 2 * [min(|dx|,|dy|) - max(|dx|,|dy|)]
//     DST_BRES_LNTH = pixel count          (aliased to DST_WIDTH)
//
// with the direction and major-axis bits in DST_CNTL / GUI_TRAJ_CNTL.  The
// terms are 18-bit and signed, and ATI's own sample writes DEC as
// `0x3ffff - 2*(large-small)` — a ONE'S complement, so a sign-extended
// read is one less than the true negative term.  That one-pixel bias is
// invisible for the axis-aligned lines this driver actually draws (a
// horizontal line has min = 0, so INC = 0 and the error never turns over),
// and it is ATI's own encoding rather than something to second-guess.

// Sign-extend one of the 18-bit Bresenham terms.
static int32_t mach64_bres18(uint32_t v) {
    v &= 0x3FFFFu;
    return (v & 0x20000u) ? (int32_t)(v | 0xFFFC0000u) : (int32_t)v;
}

void mach64_engine_line(mach64_t *m) {
    uint32_t lnth = m->reg[DW_DST_WIDTH] & 0xFFFFu; // DST_BRES_LNTH aliases DST_WIDTH
    if (!lnth)
        return;

    mach64_op_t op;
    mach64_op_gather(m, &op);
    if (op.mono_sel == DP_MONO_HOST || op.frgd_sel == DP_SRC_HOST || op.bkgd_sel == DP_SRC_HOST)
        return; // a host-fed line would need the streaming cursor; not seen

    uint32_t cntl = m->reg[DW_GUI_TRAJ_CNTL] | m->reg[DW_DST_CNTL];
    int32_t xstep = (cntl & DST_X_DIR) ? 1 : -1;
    int32_t ystep = (cntl & DST_Y_DIR) ? 1 : -1;
    bool y_major = (cntl & DST_Y_MAJOR) != 0;
    bool zero_is_negative = (cntl & DST_BRES_SIGN) != 0;

    int32_t err = mach64_bres18(m->reg[DW_DST_BRES_ERR]);
    int32_t inc = mach64_bres18(m->reg[DW_DST_BRES_INC]);
    int32_t dec = mach64_bres18(m->reg[DW_DST_BRES_DEC]);
    int32_t x = (int32_t)(m->reg[DW_DST_X] & 0xFFFFu);
    int32_t y = (int32_t)(m->reg[DW_DST_Y] & 0xFFFFu);

    // DST_LAST_PEL decides only whether the final pixel is drawn; the
    // trajectory is the same either way (PRG).
    uint32_t drawn = (cntl & DST_LAST_PEL) ? lnth : lnth - 1u;
    for (uint32_t i = 0; i < lnth; i++) {
        if (i < drawn && x >= 0 && y >= 0) {
            bool mono = mach64_mono_bit(m, &op, (uint32_t)x, (uint32_t)y, i, 0);
            mach64_emit(m, &op, (uint32_t)x, (uint32_t)y, i, 0, mono);
        }
        bool turn = zero_is_negative ? (err > 0) : (err >= 0);
        if (turn) {
            if (y_major)
                x += xstep;
            else
                y += ystep;
            err += dec;
        } else {
            err += inc;
        }
        if (y_major)
            y += ystep;
        else
            x += xstep;
    }
    // The engine leaves the trajectory at the far end of the line.
    m->reg[DW_DST_X] = (uint32_t)(x & 0xFFFF);
    m->reg[DW_DST_Y] = (uint32_t)(y & 0xFFFF);
    m->blits++;
    display_mark_dirty(&m->display);
    LOG_OBJ(m->dev->object, 3, "Mach64: line #%llu %u px from (%d,%d) %s-major dir(%+d,%+d)",
            (unsigned long long)m->blits, lnth, (int)(m->reg[DW_DST_X]), (int)(m->reg[DW_DST_Y]), y_major ? "Y" : "X",
            xstep, ystep);
}

// The engine's register writes.  Returns true when the write was the
// engine's business, so the generic store below is skipped.
// ---- The Rage Pro's set-up shortcuts --------------------------------------
//
// The 3D RAGE family adds write-only registers that load several draw-engine
// fields from one dword.  ATI's Mac accelerator programs every fill and blit
// through DP_SET_GUI_ENGINE2 ($BE) and never writes DP_SRC or DP_MIX, so
// without it every operation inherits whatever DP_SRC last held — a host
// source after a glyph — and waits for HOST_DATA that never comes.
//
// Field layout and side effects: 3D RAGE LT PRO Register Reference
// (RRG-G03300, 1998), DP_SET_GUI_ENGINE2 p. 5-56/5-57, the SET_DST_PITCH
// table under DP_SET_GUI_ENGINE p. 5-53, USR_DST_PITCH p. 5-52.
#define DW_USR_DST_PITCH      0xBC
#define DW_DP_SET_GUI_ENGINE2 0xBE
#define GUI_TRAJ_PAT_MONO_EN  0x01000000u // GUI_TRAJ_CNTL bit 24
#define SRC_CNTL_PATT_ROT_EN  0x02u

// The same family's DST_X_Y ($BA) and DST_WIDTH_HEIGHT ($BB, which starts
// the operation): DST_Y_X and DST_HEIGHT_WIDTH with the halves the other way
// round, by the field-order rule below.  ATI's Mac accelerator starts its
// screen-to-screen blits -- a window's scroll -- through them; ignored, the
// scroll copied nothing and only the newly exposed strip was redrawn.  The
// field order is the trace's: $0044000D / $004100D1 for the 209 x 65 content
// of a window at (13,68).
#define DW_DST_X_Y          0xBA
#define DW_DST_WIDTH_HEIGHT 0xBB

// SET_DST_PITCH: 0 = USR_DST_PITCH, otherwise a pitch in pixels.
static const uint16_t gp_set_dst_pitch[16] = {0,    320,  352,  384, 640, 800,  896, 512,
                                              1024, 1152, 1280, 400, 832, 1600, 448, 2048};

static void gp_set_gui_engine2(mach64_t *m, uint32_t v) {
    uint32_t r = m->reg[DW_DP_MIX] & ~((0x1Fu << 16) | 0x1Fu);
    m->reg[DW_DP_MIX] = r | (((v >> 4) & 0xFu) << 16) | (v & 0xFu);
    r = m->reg[DW_DP_SRC] & ~((3u << 16) | (7u << 8) | 7u);
    m->reg[DW_DP_SRC] = r | (((v >> 14) & 3u) << 16) | (((v >> 11) & 7u) << 8) | ((v >> 8) & 7u);

    uint32_t dst_cntl = m->reg[DW_DST_CNTL] & ~(DST_X_DIR | DST_Y_DIR);
    dst_cntl |= ((v >> 16) & 1u) ? DST_X_DIR : 0u;
    dst_cntl |= ((v >> 17) & 1u) ? DST_Y_DIR : 0u;
    uint32_t src_cntl = (m->reg[DW_SRC_CNTL] & ~SRC_CNTL_PATT_ROT_EN) | (((v >> 19) & 1u) ? SRC_CNTL_PATT_ROT_EN : 0u);
    uint32_t traj = (m->reg[DW_GUI_TRAJ_CNTL] & ~GUI_TRAJ_PAT_MONO_EN) | (((v >> 18) & 1u) ? GUI_TRAJ_PAT_MONO_EN : 0u);
    m->reg[DW_GUI_TRAJ_CNTL] = traj;
    mach64_engine_write(m, DW_DST_CNTL, dst_cntl);
    mach64_engine_write(m, DW_SRC_CNTL, src_cntl);

    if ((v >> 22) & 1u)
        m->reg[DW_DP_WRITE_MSK] = 0xFFFFFFFFu;

    // DP_PIX_WIDTH: the destination depth, the source the same or mono, and
    // the host width and byte order cleared (Table 5-13).
    uint32_t dst_pw = (v >> 23) & 7u;
    uint32_t src_pw = ((v >> 26) & 1u) ? dst_pw : 0u;
    r = m->reg[DW_DP_PIX_WIDTH] & ~(0x80000000u | (7u << 16) | (7u << 8) | 7u);
    m->reg[DW_DP_PIX_WIDTH] = r | (src_pw << 8) | dst_pw;

    // DST_OFF_PITCH's pitch (bits 31:22, in 8-pixel units); the offset stays.
    uint32_t sel = (v >> 27) & 0xFu;
    uint32_t pitch_px = sel ? gp_set_dst_pitch[sel] : m->reg[DW_USR_DST_PITCH];
    uint32_t pitch_field = sel ? (pitch_px / 8u) : (pitch_px & 0x3FFu);
    m->reg[DW_DST_OFF_PITCH] = (m->reg[DW_DST_OFF_PITCH] & 0x003FFFFFu) | ((pitch_field & 0x3FFu) << 22);
    m->reg[DW_SRC_OFF_PITCH] = ((v >> 31) & 1u) ? m->reg[DW_DST_OFF_PITCH] : 0u;

    // The registers the write presets (Table 5-13).
    mach64_engine_write(m, DW_DST_Y_X, 0);
    m->reg[DW_DST_HEIGHT_WIDTH] = 0;
    m->reg[DW_DST_WIDTH] = 0;
    m->reg[DW_DST_HEIGHT] = 0;
    mach64_engine_write(m, DW_SRC_Y_X, 0);
    m->reg[DW_CLR_CMP_CNTL] = 0;
    m->reg[DW_DP_SET_GUI_ENGINE2] = v;
    LOG_OBJ(m->dev->object, 5,
            "Rage Pro: DP_SET_GUI_ENGINE2 $%08X -> DP_MIX $%08X DP_SRC $%08X DP_PIX_WIDTH $%08X DST_OFF_PITCH $%08X", v,
            m->reg[DW_DP_MIX], m->reg[DW_DP_SRC], m->reg[DW_DP_PIX_WIDTH], m->reg[DW_DST_OFF_PITCH]);
}

bool mach64_engine_write(mach64_t *m, int dw, uint32_t value) {
    switch (dw) {
    case DW_DP_SET_GUI_ENGINE2:
        if (!m->gp)
            return false;
        gp_set_gui_engine2(m, value);
        return true;
    case DW_DST_X_Y:
        if (!m->gp)
            return false;
        m->reg[DW_DST_X] = value & 0xFFFFu;
        m->reg[DW_DST_Y] = (value >> 16) & 0xFFFFu;
        m->reg[dw] = value;
        return true;
    case DW_DST_WIDTH_HEIGHT: // and GO
        if (!m->gp)
            return false;
        m->reg[DW_DST_WIDTH] = value & 0xFFFFu;
        m->reg[DW_DST_HEIGHT] = (value >> 16) & 0xFFFFu;
        m->reg[dw] = value;
        mach64_engine_run(m);
        return true;
    // FIELD ORDER.  In ATI's combined `A_B` register names the FIRST-named
    // field is the LOW halfword and the second is the HIGH halfword, so
    // DST_Y_X is (X << 16) | Y and DST_HEIGHT_WIDTH is (WIDTH << 16) |
    // HEIGHT.  Reading them the other way round is self-consistent for
    // most traffic — a scrollbar drawn as four lines looks equally
    // plausible transposed — which is exactly why it survived until
    // something GEOMETRICALLY IMPOSSIBLE turned up: the desktop erase,
    // $00140000/$028001C7, which transposed reads as a 640-pixel-tall
    // rectangle on a 480-line screen.  Read correctly it is 640 x 455 at
    // (0,20) — the desktop below the menu bar — followed by 638x2, 636x1,
    // 634x1 and 630x1 at y = 475..479, the desktop's rounded bottom
    // corners.  The SC_LEFT_RIGHT decode below always used this order and
    // was corroborated independently ($027F0000 = left 0, right 639).
    case DW_DST_Y_X:
        m->reg[DW_DST_X] = (value >> 16) & 0xFFFFu;
        m->reg[DW_DST_Y] = value & 0xFFFFu;
        m->reg[dw] = value;
        return true;
    case DW_DST_HEIGHT_WIDTH: // and GO
        m->reg[DW_DST_WIDTH] = (value >> 16) & 0xFFFFu;
        m->reg[DW_DST_HEIGHT] = value & 0xFFFFu;
        m->reg[dw] = value;
        mach64_engine_run(m);
        return true;
    case DW_DST_X_WIDTH: // and GO
        m->reg[DW_DST_WIDTH] = (value >> 16) & 0xFFFFu;
        m->reg[DW_DST_X] = value & 0xFFFFu;
        m->reg[dw] = value;
        mach64_engine_run(m);
        return true;
    case DW_DST_WIDTH: // supplies the width on its own — and GO
        m->reg[dw] = value;
        mach64_engine_run(m);
        return true;
    case DW_DST_BRES_LNTH: // aliased to DST_WIDTH, and starts a LINE
        m->reg[DW_DST_WIDTH] = value & 0xFFFFu;
        m->reg[dw] = value;
        mach64_engine_line(m);
        return true;
    case DW_SRC_Y_X:
        m->reg[DW_SRC_X] = (value >> 16) & 0xFFFFu;
        m->reg[DW_SRC_Y] = value & 0xFFFFu;
        m->reg[dw] = value;
        return true;
    case DW_SRC_HEIGHT1_WIDTH1:
        m->reg[DW_SRC_WIDTH1] = (value >> 16) & 0xFFFFu;
        m->reg[DW_SRC_HEIGHT1] = value & 0xFFFFu;
        m->reg[dw] = value;
        return true;
    case DW_SRC_Y_X_START:
        m->reg[DW_SRC_X_START] = (value >> 16) & 0xFFFFu;
        m->reg[DW_SRC_Y_START] = value & 0xFFFFu;
        m->reg[dw] = value;
        return true;
    case DW_SRC_HEIGHT2_WIDTH2:
        m->reg[DW_SRC_WIDTH2] = (value >> 16) & 0xFFFFu;
        m->reg[DW_SRC_HEIGHT2] = value & 0xFFFFu;
        m->reg[dw] = value;
        return true;
    // The combined scissor registers: high halfword is the far edge.
    case DW_SC_LEFT_RIGHT:
        m->reg[DW_SC_RIGHT] = (value >> 16) & 0xFFFFu;
        m->reg[DW_SC_LEFT] = value & 0xFFFFu;
        m->reg[dw] = value;
        return true;
    case DW_SC_TOP_BOTTOM:
        m->reg[DW_SC_BOTTOM] = (value >> 16) & 0xFFFFu;
        m->reg[DW_SC_TOP] = value & 0xFFFFu;
        m->reg[dw] = value;
        return true;
    // GUI_TRAJ_CNTL is not a register of its own: its low 16 bits ARE
    // DST_CNTL and bits 20:16 ARE SRC_CNTL (RRG p. 3-62).  The accelerator
    // writes only the combined register — DST_CNTL never appears in the
    // trace at all — so a model that reads DST_CNTL directly sees whatever
    // it held at reset.  With DST_X_DIR and DST_Y_DIR clear that is
    // right-to-left, bottom-to-top: every trajectory walks off the left
    // edge of its own rectangle and is clipped away.  The desktop erase
    // drew 21 pixels of 291,200 that way.
    case DW_GUI_TRAJ_CNTL:
        m->reg[DW_DST_CNTL] = value & 0xFFFFu;
        m->reg[DW_SRC_CNTL] = (value >> GUI_TRAJ_SRC_SHIFT) & 0x1Fu;
        m->reg[dw] = value;
        return true;
    case DW_DST_CNTL:
        m->reg[DW_GUI_TRAJ_CNTL] = (m->reg[DW_GUI_TRAJ_CNTL] & ~0xFFFFu) | (value & 0xFFFFu);
        m->reg[dw] = value;
        return true;
    case DW_SRC_CNTL:
        m->reg[DW_GUI_TRAJ_CNTL] =
            (m->reg[DW_GUI_TRAJ_CNTL] & ~(0x1Fu << GUI_TRAJ_SRC_SHIFT)) | ((value & 0x1Fu) << GUI_TRAJ_SRC_SHIFT);
        m->reg[dw] = value;
        return true;
    case DW_CONTEXT_LOAD_CNTL:
        m->reg[dw] = value;
        mach64_context_load(m, value);
        return true;
    default:
        if (dw >= DW_HOST_DATA0 && dw <= DW_HOST_DATA_LAST) {
            m->reg[dw] = value;
            mach64_host_feed(m, value);
            return true;
        }
        return false;
    }
}

// ============================================================
