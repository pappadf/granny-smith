// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// voodoo2.c
// The 3dfx Voodoo2 ("CVG") — PCI $121A:$0002, a ROM-less 3D-only
// PASS-THROUGH accelerator.  The Mac boards (TechWorks Power3D II, Micro
// Conversions Game Wizard) were the PC reference design with Mac drivers
// and a monitor pass-through cable; none is an Apple product and none
// carries an expansion ROM.
//
// This card is the opposite of the Mach64 GX in nearly every respect.
// There is no FCode and no ndrv: Open Firmware sees a device with one
// BAR and no ROM, allocates address space, and builds a bare node named
// `pci121a,2` (Apple, "Designing PCI Cards and Drivers", printed p.91,
// p.164).  The guest driver is a USER-SPACE CFM Glide library that walks
// the Name Registry, finds the node by PCI ID, and drives the card
// through config space and the single 16 MB aperture.  What this model
// owes the guest is therefore narrow: a correct config header, the
// vendor block at $40-$57, and an aperture that answers.
//
// One BAR, three faces (legacy map, fbiInit7[8]=0 — V2 p.20 §4):
//   $000000..$3FFFFF  register file (wrap aliases, chip select, swizzle)
//   $400000..$7FFFFF  linear frame buffer
//   $800000..$FFFFFF  texture memory (write-only; reads undefined)
//
// THE IDLE CONTRACT is the single most important behaviour here.
// status[9] aggregates every engine and FIFO, and 3dfx's own drivers
// poll it in unbounded loops (V2 p.128 §12.3 mandates three consecutive
// idle reads; sstfb requires five and carries an in-source XXX about
// hanging the machine).  A busy bit that never clears does not fail —
// it spins the guest forever.  The model is therefore INVERTED from
// real silicon: work completes synchronously at the point of issue and
// the card reports idle unless there is a specific, bounded reason not
// to; every such reason must state what clears it.  This is a
// documented divergence (divergence 1 in
// docs/internals/core/peripherals/pci/cards/voodoo2.md).
//
// ENDIANNESS.  The register file and LFB are little-endian PCI domain.
// This card is not a TNT device — it must not use a family macro — so
// it applies its own swap at its own edge: VOODOO2_LE32 below is the
// one sanctioned swap point.  On top of that physical fact sit the
// guest-visible swizzle paths, each controlled separately (V2 p.52-57):
//   registers    fbiInit0[3] enables, REGISTER ADDRESS BIT 20 selects
//                per access (the alias the PPC driver writes through)
//   LFB          lfbMode[12]/[11] on writes, [16]/[15] on reads — and
//                the transform ORDER REVERSES between the directions
//   texture      tLOD[25]/[26]
//
// Register truth: 3dfx, *Voodoo2 Graphics Specification* rev 1.16
// (Dec 1999) — cited "[V2 p.N]"; sequence and constants from 3dfx's own
// released Glide 2.x source (glide2x/cvg/init/, first-party vendor
// source, no code copied) — cited "[3dfx-src]"; enumeration contract
// from Apple's PCI book (revised 1999) — cited "[Apple-doc]"; Linux
// sstfb is cross-check only for hardware facts — cited "[GPL-src]",
// no code copied.  NOTHING here is derived from another emulator:
// dingusppc and MAME's voodoo model sit quarantined in the project's
// do-not-read directory precisely so this boundary is unambiguous.
//
// The rasteriser's fill convention is 3dfx's documented one — pixel
// centres at (x + 0.5, y + 0.5), top-left ties (Glide 2.4 Programming
// Guide pp.22, 38); V2 §7.2 itself defers the TRIANGLE walk to the SST-1
// guide.  See voodoo2.md for the convention and the divergence list.

#include "card_view.h"
#include "checkpoint.h"
#include "config_space.h"
#include "display.h"
#include "log.h"
#include "memory.h"
#include "object.h"
#include "pci.h"
#include "platform_hooks.h"
#include "raster_float.h"
#include "regfile.h"
#include "scheduler.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"
#include "voodoo2_raster.h"

#include "voodoo2_priv.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif

LOG_CLASS(voodoo2);

static const class_desc_t v2_watch_entry_class; // card.watch's entries (below)
static float v2_f32(uint32_t bits);
// Beam position — derived from the scheduler, the mach64_scanline idiom
// ============================================================
// Only monotonic-within-frame matters: vRetrace/hvRetrace/status[6] must
// ADVANCE or a driver spinning on beam position hangs.  The frame is
// nominal 60 Hz against the programmed vertical total; no pixel clock is
// consumed.  (The DAC PLL frequency is modelled for the display timing
// that lands with the pass-through milestone.)

static uint32_t v2_vtotal(const voodoo2_t *v) {
    // vSync packs vSyncOff<<16 | vSyncOn; vSyncOff is the frame's total
    // line count for the shipped timings [V2 §13, 3dfx-src SST_VREZ_*].
    uint32_t total = (v->reg[R_VSYNC] >> 16) & 0x1FFFu;
    if (total < 2u || total > 4096u)
        total = 525u; // unprogrammed: nominal 640x480
    return total;
}

// The current line: the frame starts with vertical sync at the VBL that
// runs on_vbl (pci_card_frame_pos), and line 0 is the first of it.
static uint32_t v2_scanline(const voodoo2_t *v, uint32_t *out_vtotal) {
    uint32_t vtotal = v2_vtotal(v);
    if (out_vtotal)
        *out_vtotal = vtotal;
    uint64_t period;
    uint64_t at = pci_card_frame_pos(v->dev, v->cfg, &period);
    at %= period;
    return (uint32_t)(at * vtotal / period);
}

// The beam's position within the current line, scaled to `htotal`
// counts (a nominal 800 when unprogrammed): the fractional part of the
// scanline phase v2_scanline computes.
static uint32_t v2_line_phase(const voodoo2_t *v, uint32_t htotal) {
    if (htotal < 2u)
        htotal = 800u;
    uint64_t period;
    uint64_t at = pci_card_frame_pos(v->dev, v->cfg, &period);
    at %= period;
    uint64_t in_line = (at * v2_vtotal(v)) % period; // remainder of the line division
    return (uint32_t)(in_line * htotal / period);
}

// Vertical retrace is ACTIVE while the beam is inside vSyncOn lines at
// the top of the frame; status[6] is 0 while active [V2 p.29].
static bool v2_in_vretrace(const voodoo2_t *v) {
    uint32_t vsync_on = v->reg[R_VSYNC] & 0x1FFFu;
    if (vsync_on == 0 || vsync_on > 64u)
        vsync_on = 2u;
    return v2_scanline(v, NULL) < vsync_on;
}

// ============================================================
// status — composed live, never stored
// ============================================================
// The synchronous model's answer to the idle contract: the PCI FIFO is
// always empty ($3F free), the memory FIFO always empty, and every busy
// bit reads 0 — work completed when it was issued.  The live fields besides
// the FIFO constants are the retrace bit and the displayed buffer; the
// swap-pending count (bits 30:28) is 0, since a swap completes at issue.

static uint32_t v2_status(voodoo2_t *v) {
    uint32_t s = 0x3Fu; // PCI FIFO free space: empty
    if (!v2_in_vretrace(v))
        s |= 1u << 6; // 0 = retrace ACTIVE [V2 p.29]
    // bits 7 (Chuck busy), 8 (Bruce busy), 9 (busy) stay 0: idle.
    s |= (v->displayed_buffer & 3u) << 10;
    s |= 0xFFFFu << 12; // memory FIFO free space: empty
    // Bits 30:28 (swaps pending) stay 0: swaps complete at issue
    // (see R_SWAPBUFCMD), so nothing is ever pending.
    return s;
}

// ============================================================
// The producer side of the raster seam (voodoo2_raster.h)
// ============================================================
// The card owns the register file; the executor in voodoo2_raster.c
// owns the memories, the palettes/NCC tables and the statistics
// counters.  These helpers translate between the two: the draw-state
// snapshot the executor reads, the command wrappers, and v2_observe(),
// which makes the executor's guest-visible state readable through the
// register file (invariant 2 of the seam).

// Which Chuck registers the draw-state snapshot depends on: a write to
// one marks the snapshot dirty so the next command re-captures it (a
// write to any TMU register always does — the texture state, and the
// NCC/palette writes it routes, all live in or under the snapshot).
static bool v2_is_state_reg(int idx) {
    switch (idx) {
    case R_FBZCOLORPATH:
    case R_FOGMODE:
    case R_ALPHAMODE:
    case R_FBZMODE:
    case R_LFBMODE:
    case R_CLIPLR:
    case R_CLIPTB:
    case R_SWAPBUFCMD: // flips displayed_buffer, which the buffer bases resolve against
    case R_FOGCOLOR:
    case R_ZACOLOR:
    case R_CHROMAKEY:
    case R_CHROMARANGE:
    case R_COLOR0:
    case R_COLOR1:
    case R_VIDEODIM:
    case R_FBIINIT1:
    case R_FBIINIT2:
    case R_FBIINIT3:
    case R_FBIINIT5:
    case R_FBIINIT6:
        return true;
    default:
        // The NCC tables and the palette they alias are not in the
        // snapshot (they live in the target and travel as commands), so
        // a table load does not rebuild it word by word.
        if (idx >= R_NCC0_FIRST && idx <= R_NCC1_FIRST + 11)
            return false;
        return (idx >= R_FOGTABLE && idx < R_CMDFIFO_BASE) || idx >= V2_TMU_REG_FIRST;
    }
}

// Fill a draw-state slot from the live registers (the v2_state_build_fn
// the backend calls when a command needs a fresher snapshot).  Every
// derived field is the per-draw decode of the bits its comment names;
// the executor reads nothing else.
static void v2_build_state(void *ctx, v2_draw_state_t *st) {
    voodoo2_t *v = (voodoo2_t *)ctx;
    uint32_t fcp = v->reg[R_FBZCOLORPATH];
    st->fbz = v->reg[R_FBZMODE];
    st->fcp = fcp;
    st->amode = v->reg[R_ALPHAMODE];
    st->fogmode = v->reg[R_FOGMODE];
    st->fogcolor = v->reg[R_FOGCOLOR];
    st->color0 = v->reg[R_COLOR0];
    st->color1 = v->reg[R_COLOR1];
    st->zacolor = v->reg[R_ZACOLOR];
    st->chromakey = v->reg[R_CHROMAKEY];
    st->chromarange = v->reg[R_CHROMARANGE];
    st->lfbmode = v->reg[R_LFBMODE];
    memcpy(st->fogtable, &v->reg[R_FOGTABLE], sizeof(st->fogtable));
    v2_clip_rect(v, &st->clip_x0, &st->clip_x1, &st->clip_y0, &st->clip_y1);
    st->fill_x0 = (int32_t)((v->reg[R_CLIPLR] >> 16) & 0xFFFu);
    st->fill_x1 = (int32_t)(v->reg[R_CLIPLR] & 0xFFFu);
    st->fill_y0 = (int32_t)((v->reg[R_CLIPTB] >> 16) & 0xFFFu);
    st->fill_y1 = (int32_t)(v->reg[R_CLIPTB] & 0xFFFu);
    st->screen_h = v2_screen_height(v);
    st->y_sub = v2_y_sub(v);
    // The buffer bases resolve front/back against the displayed buffer
    // NOW — a swap issued later re-snapshots (R_SWAPBUFCMD is a state
    // register), so commands queued before it keep their buffers.
    for (uint32_t b = 0; b < 4u; b++)
        st->buf_base[b] = v2_buffer_addr(v, b, 0u, 0u);
    st->stride = v2_tiles_in_x(v) * 32u * 2u;
    st->tex_on = ((fcp >> 27) & 1u) && !(v->reg[R_FBIINIT3] & FBIINIT3_TEXMAP_DIS);
    // Does the pipeline read the texture chain's output at all?
    // c_other[1:0]=1, a_other[3:2]=1, the alpha-bit local override [7],
    // cc_mselect 4/5, ca_mselect 4 — the only consumers of tex_argb.
    uint32_t cc_msel = (fcp >> 10) & 7u, ca_msel = (fcp >> 19) & 7u;
    st->uses_tex = (fcp & 3u) == 1u || ((fcp >> 2) & 3u) == 1u || ((fcp >> 7) & 1u) || cc_msel == 4u || cc_msel == 5u ||
                   ca_msel == 4u;
    for (int t = 0; t < V2_NUM_TMUS; t++) {
        v2_tmu_state_t *tm = &st->tmu[t];
        uint32_t mode = v2_tmu_r(v, t, R_TEXTUREMODE);
        uint32_t tlod = v2_tmu_r(v, t, R_TLOD);
        tm->mode = mode;
        tm->tlod = tlod;
        tm->trex1 = v2_tmu_r(v, t, R_TREXINIT1);
        tm->texbase = v2_tmu_r(v, t, R_TEXBASE);
        tm->mask = v2_tmu_addressable(v, t) - 1u;
        for (int lod = 0; lod < V2_RASTER_LODS; lod++) {
            uint32_t w, h;
            tm->lod_base[lod] = v2_tex_lod_base(v, t, lod);
            v2_lod_dims(v, t, lod, &w, &h);
            tm->lod_w[lod] = (uint16_t)w;
            tm->lod_h[lod] = (uint16_t)h;
        }
        tm->fmt = (uint8_t)((mode >> 8) & 0xFu);
        tm->ncc_table = (uint8_t)((mode >> 5) & 1u);
        tm->is8 = tm->fmt < 8u;
        tm->clamp_s = (mode >> 6) & 1u;
        tm->clamp_t = (mode >> 7) & 1u;
        tm->persp = mode & 1u;
        tm->tclampw = (mode >> 3) & 1u;
        tm->bilin_min = (mode >> 1) & 1u;
        tm->bilin_mag = (mode >> 2) & 1u;
        tm->send_config = (tm->trex1 >> 18) & 1u;
        tm->tsplit = (tlod >> 19) & 1u;
        tm->lod_odd = (tlod >> 18) & 1u;
        tm->lodmin = (int32_t)(tlod & 0x3Fu);
        tm->lodmax = (int32_t)((tlod >> 6) & 0x3Fu);
        if (tm->lodmax > 32)
            tm->lodmax = 32;
        tm->lodbias = ((int32_t)((tlod >> 12) & 0x3Fu) << 26) >> 26; // 4.2 signed
        tm->lod_pinned = tm->lodmin == tm->lodmax && tm->bilin_min == tm->bilin_mag;
        tm->tc_ctl = ((mode >> 12) & 3u) | (((mode >> 17) & 1u) << 2) | (((mode >> 20) & 1u) << 3);
        tm->tca_ctl = ((mode >> 21) & 3u) | (((mode >> 26) & 1u) << 2) | (((mode >> 29) & 1u) << 3);
        tm->tc_msel = (mode >> 14) & 7u;
        tm->tca_msel = (mode >> 23) & 7u;
        tm->tc_add = ((mode >> 19) & 1u) ? 2u : (((mode >> 18) & 1u) ? 1u : 0u);
        tm->tca_add = ((mode >> 28) & 1u) || ((mode >> 27) & 1u);
        // The combine consumes nothing from its chain input when both
        // zero_other bits are set and neither mselect picks a_other — and
        // it is not echoing config words.
        tm->ignores_other =
            (tm->tc_ctl & 1u) && (tm->tca_ctl & 1u) && tm->tc_msel != 2u && tm->tca_msel != 2u && !tm->send_config;
    }
    st->skip_tmu1 = st->tmu[0].ignores_other;
}

// Make the executor's guest-visible state readable: retire every
// command, then mirror the counters and the stipple register into the
// register file.
static void v2_observe(voodoo2_t *v) {
    v2_raster_sync(v->raster);
    v->reg[R_PIXELS_IN] = v->tgt.pixels_in;
    v->reg[R_CHROMA_FAIL] = v->tgt.chroma_fail;
    v->reg[R_ZFUNC_FAIL] = v->tgt.zfunc_fail;
    v->reg[R_AFUNC_FAIL] = v->tgt.afunc_fail;
    v->reg[R_PIXELS_OUT] = v->tgt.pixels_out;
    v->reg[R_STIPPLE] = v->tgt.stipple;
}

// One pixel entering the LFB path: either written raw (bypass — only
// dithering applies) or pushed through the full pixel pipeline with its
// depth/alpha from the data or zaColor (lfbMode[8]; V2 p.51-52).  The
// executor decides which; the command carries the pixel.
void v2_lfb_span_flush(voodoo2_t *v) {
    if (v->lfb_span.cmd.u.span.n) {
        v2_raster_submit(v->raster, &v->lfb_span.cmd);
        v->lfb_span.cmd.u.span.n = 0;
    }
}

static void v2_lfb_pixel(voodoo2_t *v, uint32_t buffer, uint32_t x, uint32_t y, uint32_t r, uint32_t g, uint32_t b,
                         uint32_t a, bool has_z, uint16_t z, bool write_color, bool write_z) {
    if (v->lfb_span.on) {
        // Inside a packet-5 LFB run: pixels consecutive in x on one row,
        // with the same flags, travel as one span command instead of a
        // command each (one triangle-sized copy per pixel otherwise).
        v2_cmd_t *sp = &v->lfb_span.cmd;
        uint32_t n = sp->u.span.n;
        if (n &&
            (n == V2_LFB_SPAN_MAX || sp->u.span.buffer != buffer || sp->u.span.y != y || sp->u.span.x + n != x ||
             sp->u.span.has_z != has_z || sp->u.span.write_color != write_color || sp->u.span.write_z != write_z)) {
            v2_lfb_span_flush(v);
            n = 0;
        }
        if (!n) {
            sp->kind = V2_CMD_LFB_SPAN;
            sp->u.span.buffer = buffer;
            sp->u.span.x = x;
            sp->u.span.y = y;
            sp->u.span.has_z = has_z;
            sp->u.span.write_color = write_color;
            sp->u.span.write_z = write_z;
        }
        sp->u.span.argb[n] = ((a & 0xFFu) << 24) | ((r & 0xFFu) << 16) | ((g & 0xFFu) << 8) | (b & 0xFFu);
        sp->u.span.z[n] = z;
        sp->u.span.n = n + 1u;
        return;
    }
    v2_cmd_t cmd;
    cmd.kind = V2_CMD_LFB_PIXEL;
    cmd.u.lfb.buffer = buffer;
    cmd.u.lfb.x = x;
    cmd.u.lfb.y = y;
    cmd.u.lfb.r = r;
    cmd.u.lfb.g = g;
    cmd.u.lfb.b = b;
    cmd.u.lfb.a = a;
    cmd.u.lfb.z = z;
    cmd.u.lfb.has_z = has_z;
    cmd.u.lfb.write_color = write_color;
    cmd.u.lfb.write_z = write_z;
    v2_raster_submit(v->raster, &cmd);
}

// A texture-aperture download: `n` consecutive words starting at the
// field-encoded aperture offset `off` (V2 p.119), decoded by the
// executor against the TMU state in force now.
// `dis_first`/`dis_last` are byte-lane DISABLES (bit n = lane n, 1 = not
// written) for the first and the last word of the run — packet 5's
// partial words [V2 §11.3.8 p.127]; 0 everywhere else.
void v2_tex_write_words(voodoo2_t *v, uint32_t off, const uint32_t *words, uint32_t n, uint8_t dis_first,
                        uint8_t dis_last) {
    uint64_t t0 = v->stats.on ? v2_tsc() : 0;
    while (n > 0) {
        v2_cmd_t cmd;
        cmd.kind = V2_CMD_TEX_WRITE;
        cmd.u.tex.off = off;
        cmd.u.tex.n = n > V2_TEX_WRITE_MAX_WORDS ? V2_TEX_WRITE_MAX_WORDS : n;
        cmd.u.tex.dis_first = dis_first;
        cmd.u.tex.dis_last = cmd.u.tex.n == n ? dis_last : 0u;
        memcpy(cmd.u.tex.words, words, cmd.u.tex.n * sizeof(uint32_t));
        v2_raster_submit(v->raster, &cmd);
        off += 4u * cmd.u.tex.n;
        words += cmd.u.tex.n;
        n -= cmd.u.tex.n;
        dis_first = 0;
    }
    if (v->stats.on)
        v->stats.tex += v2_tsc() - t0;
}

// Hand a converged triangle to the backend.  The trace line — one
// per drawn triangle with its pixel-space bbox and the state that will
// shade it — is emitted HERE, on the producer, so the instrument reads
// the same under every backend.
static void v2_submit_triangle(voodoo2_t *v, const voodoo2_tri_t *T) {
    LOG_OBJ(v->dev->object, 5,
            "tri (%d,%d)(%d,%d)(%d,%d) fbzcp=%08X fbz=%08X alpha=%08X t0mode=%08X t0lod=%08X t0base=%08X", T->ax >> 4,
            T->ay >> 4, T->bx >> 4, T->by >> 4, T->cx >> 4, T->cy >> 4, v->reg[R_FBZCOLORPATH], v->reg[R_FBZMODE],
            v->reg[R_ALPHAMODE], v->tmu_reg[0][0], v->tmu_reg[0][1], v->tmu_reg[0][3]);
    v2_cmd_t cmd;
    cmd.kind = V2_CMD_TRIANGLE;
    cmd.u.tri = *T;
    v2_raster_submit(v->raster, &cmd);
    // fbiTrianglesOut counts at SUBMISSION, on the producer — part of the
    // seam's contract: tests read it without a fence.
    v->reg[R_TRIANGLESOUT] = (v->reg[R_TRIANGLESOUT] + 1u) & 0xFFFFFFu;
}

// ============================================================
// Triangle submission — both routes converge on voodoo2_tri_t
// ============================================================

// Sign extension helpers for the latch formats.
static int32_t v2_sx16(uint32_t x) {
    return (int32_t)(int16_t)x;
}
static int32_t v2_sx24(uint32_t x) {
    return ((int32_t)(x << 8)) >> 8;
}

// Read a triangle's vertices and parameters from the Chuck and per-TMU
// latches (the host-setup route's whole input; the setup engine's starting
// point for the parameter groups sSetupMode leaves out).
static void v2_tri_from_latches(const voodoo2_t *v, voodoo2_tri_t *T) {
    T->ax = v2_sx16(v->reg[0x02]);
    T->ay = v2_sx16(v->reg[0x03]);
    T->bx = v2_sx16(v->reg[0x04]);
    T->by = v2_sx16(v->reg[0x05]);
    T->cx = v2_sx16(v->reg[0x06]);
    T->cy = v2_sx16(v->reg[0x07]);
    T->r = v2_sx24(v->reg[0x08]);
    T->g = v2_sx24(v->reg[0x09]);
    T->b = v2_sx24(v->reg[0x0A]);
    T->z = (int32_t)v->reg[0x0B];
    T->a = v2_sx24(v->reg[0x0C]);
    T->drdx = v2_sx24(v->reg[0x10]);
    T->dgdx = v2_sx24(v->reg[0x11]);
    T->dbdx = v2_sx24(v->reg[0x12]);
    T->dzdx = (int32_t)v->reg[0x13];
    T->dadx = v2_sx24(v->reg[0x14]);
    T->drdy = v2_sx24(v->reg[0x18]);
    T->dgdy = v2_sx24(v->reg[0x19]);
    T->dbdy = v2_sx24(v->reg[0x1A]);
    T->dzdy = (int32_t)v->reg[0x1B];
    T->dady = v2_sx24(v->reg[0x1C]);
    T->w = (int32_t)v->reg[0x0F];
    T->dwdx = (int32_t)v->reg[0x17];
    T->dwdy = (int32_t)v->reg[0x1F];
    for (int t = 0; t < V2_NUM_TMUS; t++) {
        T->s[t] = (int32_t)v->tmu_param[t][0x0D];
        T->t[t] = (int32_t)v->tmu_param[t][0x0E];
        T->tw[t] = (int32_t)v->tmu_param[t][0x0F];
        T->dsdx[t] = (int32_t)v->tmu_param[t][0x15];
        T->dtdx[t] = (int32_t)v->tmu_param[t][0x16];
        T->dtwdx[t] = (int32_t)v->tmu_param[t][0x17];
        T->dsdy[t] = (int32_t)v->tmu_param[t][0x1D];
        T->dtdy[t] = (int32_t)v->tmu_param[t][0x1E];
        T->dtwdy[t] = (int32_t)v->tmu_param[t][0x1F];
    }
}

// Write a triangle's parameter groups back to the latches the host-setup
// route reads, selected by sSetupMode-style bits: 1 RGB, 2 alpha, 4 Z,
// 8 FBI W, and per TMU t the W (bit 4+2t) and S/T (bit 5+2t) groups.  The
// setup engine writes what it computed there, so a later triangle that
// leaves a group out uses the previous value (V2 §5.69).
static void v2_tri_to_latches(voodoo2_t *v, const voodoo2_tri_t *T, uint32_t groups, const uint32_t tmu_groups[2]) {
    if (groups & 1u) {
        v->reg[0x08] = (uint32_t)T->r, v->reg[0x09] = (uint32_t)T->g, v->reg[0x0A] = (uint32_t)T->b;
        v->reg[0x10] = (uint32_t)T->drdx, v->reg[0x11] = (uint32_t)T->dgdx, v->reg[0x12] = (uint32_t)T->dbdx;
        v->reg[0x18] = (uint32_t)T->drdy, v->reg[0x19] = (uint32_t)T->dgdy, v->reg[0x1A] = (uint32_t)T->dbdy;
    }
    if (groups & 2u) {
        v->reg[0x0C] = (uint32_t)T->a, v->reg[0x14] = (uint32_t)T->dadx, v->reg[0x1C] = (uint32_t)T->dady;
    }
    if (groups & 4u) {
        v->reg[0x0B] = (uint32_t)T->z, v->reg[0x13] = (uint32_t)T->dzdx, v->reg[0x1B] = (uint32_t)T->dzdy;
    }
    if (groups & 8u) {
        v->reg[0x0F] = (uint32_t)T->w, v->reg[0x17] = (uint32_t)T->dwdx, v->reg[0x1F] = (uint32_t)T->dwdy;
    }
    for (int t = 0; t < V2_NUM_TMUS; t++) {
        uint32_t *p = v->tmu_param[t];
        if (tmu_groups[t] & 1u) { // W
            p[0x0F] = (uint32_t)T->tw[t], p[0x17] = (uint32_t)T->dtwdx[t], p[0x1F] = (uint32_t)T->dtwdy[t];
        }
        if (tmu_groups[t] & 2u) { // S and T
            p[0x0D] = (uint32_t)T->s[t], p[0x15] = (uint32_t)T->dsdx[t], p[0x1D] = (uint32_t)T->dsdy[t];
            p[0x0E] = (uint32_t)T->t[t], p[0x16] = (uint32_t)T->dtdx[t], p[0x1E] = (uint32_t)T->dtdy[t];
        }
    }
}

// The host-setup route: build the triangle from the Chuck and per-TMU
// latches and hand it to the backend.  With sub-pixel correction
// enabled (fbzColorPath[26]) the correction is applied TO THE LATCHES —
// so a second triangle issued without resending its start parameters is
// corrected twice, exactly as V2 p.40 documents the hardware doing (a
// model that caches uncorrected values would be more correct than the
// hardware and disagree with it).
static void v2_triangle_cmd(voodoo2_t *v, bool sign_bit) {
    if ((v->reg[R_FBZCOLORPATH] >> 26) & 1u) {
        // Correct each start value from vertex A to the centre of A's
        // pixel, where the walker samples it: (8 - frac) sixteenths of a
        // pixel each way (V2 §12.4 p.128; Glide guide glossary,
        // "subpixel correction").
        int32_t fx = 8 - (v2_sx16(v->reg[0x02]) & 0xF);
        int32_t fy = 8 - (v2_sx16(v->reg[0x03]) & 0xF);
        for (int i = 0; i < 8; i++) { // the 8 start parameters
            // R, G, B and A are 12.12 in 24 bits; Z (i == 3) is 20.12
            // in all 32 and the W words are 2.30 (V2 §5.5).
            bool is24 = i < 3 || i == 4;
            int64_t s = is24 ? v2_sx24(v->reg[0x08 + i]) : (int32_t)v->reg[0x08 + i];
            int64_t ddx = is24 ? v2_sx24(v->reg[0x10 + i]) : (int32_t)v->reg[0x10 + i];
            int64_t ddy = is24 ? v2_sx24(v->reg[0x18 + i]) : (int32_t)v->reg[0x18 + i];
            v->reg[0x08 + i] = (uint32_t)(s + ((ddx * fx + ddy * fy) >> 4));
        }
        for (int t = 0; t < V2_NUM_TMUS; t++) {
            for (int i = 5; i < 8; i++) { // S, T, W per TMU
                int64_t s = (int32_t)v->tmu_param[t][0x08 + i];
                int64_t ddx = (int32_t)v->tmu_param[t][0x10 + i];
                int64_t ddy = (int32_t)v->tmu_param[t][0x18 + i];
                v->tmu_param[t][0x08 + i] = (uint32_t)(s + ((ddx * fx + ddy * fy) >> 4));
            }
        }
    }
    voodoo2_tri_t T;
    v2_tri_from_latches(v, &T);
    T.area_sign = sign_bit;
    v2_submit_triangle(v, &T);
}

// ============================================================
// The on-chip setup engine (V2 §5.69-5.85)
// ============================================================
// The host writes per-vertex data only; the engine computes the
// gradients, culls, and sequences strips and fans, then enters the SAME
// walker.

static float v2_f32(uint32_t bits) {
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

// Compute the gradients from the three float vertices and draw.
static void v2_setup_draw_body(voodoo2_t *v);
static void v2_setup_draw(voodoo2_t *v) {
    uint64_t t0 = v->stats.on ? v2_tsc() : 0;
    v2_setup_draw_body(v);
    if (v->stats.on)
        v->stats.setup += v2_tsc() - t0;
}
static void v2_setup_draw_body(voodoo2_t *v) {
    uint32_t sm = v->reg[R_SETUPMODE];
    float x0 = v->sv[0].x, y0 = v->sv[0].y;
    float x1 = v->sv[1].x, y1 = v->sv[1].y;
    float x2 = v->sv[2].x, y2 = v->sv[2].y;
    float area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
    bool sign = area < 0.0f;
    // Strips flip winding every other triangle; the ping-pong inversion
    // (unless disabled by bit 19, and never in fan mode) keeps CULLING
    // consistent along the strip.  It is not the triangle's orientation:
    // the rasteriser gets the geometric sign.
    bool strip_flip = v->sv_flip && !((sm >> 19) & 1u) && !((sm >> 16) & 1u);
    bool eff_sign = sign ^ strip_flip;
    if ((sm >> 17) & 1u) { // culling enabled: reject the matching sign
        bool cull_sign = (sm >> 18) & 1u;
        if (eff_sign == cull_sign)
            return;
    }
    if (area == 0.0f)
        return;
    float ooa = 1.0f / area;
    // Parameters whose sSetupMode bit is clear are not passed down: the
    // triangle uses the previous value (V2 §5.69), i.e. the latches.
    voodoo2_tri_t T;
    v2_tri_from_latches(v, &T);
    // The float->12.4 conversion keeps only the low 16 bits of the
    // fixed result, exactly as the classic vertex latches do (v2_sx16
    // over the float mirrors): clients hand the TSU coordinates still
    // carrying the +786432.0 (3<<18) snap bias — 3dfx's own splash
    // screen does, and so does Quake's GL wrapper — and the bias must
    // self-cancel in the modular truncation or every triangle lands
    // ~786k pixels off-screen and rasterises to nothing [Glide-src
    // glide/src/gsplash.c SNAP_CONSTANT; guclip.c vertex_snap_constant].
    // (The area and gradients above use float differences, where the
    // bias cancels arithmetically.)
    T.ax = (int16_t)raster_f2i64(x0 * 16.0f);
    T.ay = (int16_t)raster_f2i64(y0 * 16.0f);
    T.bx = (int16_t)raster_f2i64(x1 * 16.0f);
    T.by = (int16_t)raster_f2i64(y1 * 16.0f);
    T.cx = (int16_t)raster_f2i64(x2 * 16.0f);
    T.cy = (int16_t)raster_f2i64(y2 * 16.0f);
    // The parameter table: each sSetupMode group, the vertex field it
    // reads (per vertex), and where the fixed-point start and gradients go.
    struct {
        uint32_t bit;
        size_t field;
        double scale;
        int32_t *s32, *dx32, *dy32; // 32-bit destinations (colour, Z)
        int64_t *s64, *dx64, *dy64; // 64-bit destinations (W, S, T)
    } par[16];
    int n = 0;
#define V2_PAR32(b, f, sc, d, ddx, ddy)                                                                                \
    par[n++] = (typeof(par[0])){(b), offsetof(typeof(v->sv[0]), f), (sc), &(d), &(ddx), &(ddy), NULL, NULL, NULL}
#define V2_PAR64(b, f, sc, d, ddx, ddy)                                                                                \
    par[n++] = (typeof(par[0])){(b), offsetof(typeof(v->sv[0]), f), (sc), NULL, NULL, NULL, &(d), &(ddx), &(ddy)}
    uint32_t groups = sm & 0xFu, tmu_groups[V2_NUM_TMUS] = {0, 0};
    V2_PAR32(1u, r, 4096.0, T.r, T.drdx, T.drdy);
    V2_PAR32(1u, g, 4096.0, T.g, T.dgdx, T.dgdy);
    V2_PAR32(1u, b, 4096.0, T.b, T.dbdx, T.dbdy);
    V2_PAR32(2u, a, 4096.0, T.a, T.dadx, T.dady);
    V2_PAR32(4u, z, 4096.0, T.z, T.dzdx, T.dzdy);
    V2_PAR64(8u, wb, 1073741824.0, T.w, T.dwdx, T.dwdy);
    // sWtmu0, sS/W0 and sT/W0 go to ALL TMUs; the tmu1 registers then
    // override TMU1 only (V2 §5.73-5.76; the packet-3 parameter list,
    // V2 §11.3.6).  Per TMU: its own W if set, else W0 (all TMUs), else
    // the FBI's W; its own S/T if set, else S0/T0.
    for (int t = 0; t < V2_NUM_TMUS; t++) {
        bool own_w = t == 1 && (sm & 0x40u), own_st = t == 1 && (sm & 0x80u);
        if (own_w) {
            V2_PAR64(0x40u, w1, 1073741824.0, T.tw[t], T.dtwdx[t], T.dtwdy[t]);
        } else if (sm & 0x10u) {
            V2_PAR64(0x10u, w0, 1073741824.0, T.tw[t], T.dtwdx[t], T.dtwdy[t]);
        } else if (sm & 0x8u) {
            V2_PAR64(0x8u, wb, 1073741824.0, T.tw[t], T.dtwdx[t], T.dtwdy[t]);
        }
        if (own_w || (sm & 0x18u))
            tmu_groups[t] |= 1u;
        if (own_st) {
            V2_PAR64(0x80u, s1, 262144.0, T.s[t], T.dsdx[t], T.dsdy[t]);
            V2_PAR64(0x80u, t1, 262144.0, T.t[t], T.dtdx[t], T.dtdy[t]);
        } else if (sm & 0x20u) {
            V2_PAR64(0x20u, s0, 262144.0, T.s[t], T.dsdx[t], T.dsdy[t]);
            V2_PAR64(0x20u, t0, 262144.0, T.t[t], T.dtdx[t], T.dtdy[t]);
        }
        if (own_st || (sm & 0x20u))
            tmu_groups[t] |= 2u;
    }
#undef V2_PAR32
#undef V2_PAR64
    // Sub-pixel correction (fbzColorPath[26]) happens in the setup unit
    // [V2 §12.4 p.128]: each start value moves from vertex A to the
    // centre of A's pixel, where the walker samples it — (8 - frac)
    // sixteenths of a pixel each way, from the same truncated 12.4 vertex
    // the walker iterates from.  Without the bit the value at A is used
    // as given at the integer pixel.
    double corr_x = 0.0, corr_y = 0.0;
    if ((v->reg[R_FBZCOLORPATH] >> 26) & 1u) {
        corr_x = (8 - (T.ax & 15)) / 16.0;
        corr_y = (8 - (T.ay & 15)) / 16.0;
    }
    for (int i = 0; i < n; i++) {
        if (!(sm & par[i].bit))
            continue;
        const char *vb = (const char *)v->sv;
        size_t stride = sizeof(v->sv[0]);
        float p0, p1, p2;
        memcpy(&p0, vb + par[i].field, sizeof(float));
        memcpy(&p1, vb + stride + par[i].field, sizeof(float));
        memcpy(&p2, vb + 2 * stride + par[i].field, sizeof(float));
        float ddx = ((p1 - p0) * (y2 - y0) - (p2 - p0) * (y1 - y0)) * ooa;
        float ddy = ((p2 - p0) * (x1 - x0) - (p1 - p0) * (x2 - x0)) * ooa;
        double start = (double)p0 + (double)ddx * corr_x + (double)ddy * corr_y;
        double sc = par[i].scale;
        if (par[i].s32) {
            *par[i].s32 = raster_f2i32(start * sc);
            *par[i].dx32 = raster_f2i32(ddx * sc);
            *par[i].dy32 = raster_f2i32(ddy * sc);
        } else {
            *par[i].s64 = raster_f2i64(start * sc);
            *par[i].dx64 = raster_f2i64(ddx * sc);
            *par[i].dy64 = raster_f2i64(ddy * sc);
        }
    }
    v2_tri_to_latches(v, &T, groups, tmu_groups);
    T.area_sign = sign;
    v2_submit_triangle(v, &T);
}

static void v2_setup_vertex(voodoo2_t *v) {
    uint32_t sm = v->reg[R_SETUPMODE];
    if (v->sv_count < 3) {
        v->sv[v->sv_count++] = v->sv_cur;
        if (v->sv_count < 3)
            return;
        v->sv_flip = false;
    } else if ((sm >> 16) & 1u) { // fan: keep vertex 0
        v->sv[1] = v->sv[2];
        v->sv[2] = v->sv_cur;
    } else { // strip: slide the window, flipping winding
        v->sv[0] = v->sv[1];
        v->sv[1] = v->sv[2];
        v->sv[2] = v->sv_cur;
        v->sv_flip = !v->sv_flip;
    }
    v2_setup_draw(v);
}

// ============================================================
// The register file
// ============================================================

// What v2_alt_to_std returns when the alternate map has no such register.
#define V2_REG_NONE (-1)

// Alternate triangle mapping [V2 pp.27-29]: with fbiInit3[0]=1 and
// address bit 21 set, each parameter's start/dX/dY become adjacent.
// Generated from the same rule voodoo2-regs.py cross-validates: alt
// base+3i/+1/+2 -> std base+i / base+8+i / base+16+i, for the integer
// block at dword 0x08 and the float block at 0x28.
static int v2_alt_to_std(int idx) {
    if (idx >= 0x08 && idx < 0x20) {
        int i = (idx - 0x08) / 3, part = (idx - 0x08) % 3;
        return 0x08 + part * 8 + i;
    }
    if (idx >= 0x28 && idx < 0x40) {
        int i = (idx - 0x28) / 3, part = (idx - 0x28) % 3;
        return 0x28 + part * 8 + i;
    }
    if (idx == R_INTRCTRL)
        return V2_REG_NONE; // $004 is reserved in the alternate map
    return idx; // status, vertices, both triangleCMDs, and 0x41+ unchanged
}

static bool v2_is_fbiinit(int idx) {
    return idx == R_FBIINIT4 || (idx >= R_FBIINIT0 && idx <= R_FBIINIT3) || (idx >= R_FBIINIT5 && idx <= R_FBIINIT7);
}

// One register as the guest and an inspection both read it.  It retires the queue
// just as the guest's read does: waiting for issued work is synchronisation,
// not a side effect the guest could see.
static uint32_t v2_reg_read(voodoo2_t *v, int idx) {
    switch (idx) {
    case R_STATUS:
        return v2_status(v);
    case R_INTRCTRL:
        return v->reg[R_INTRCTRL]; // enables/flags stored; pin state lands
                                   // with the interrupt wiring
    case R_FBIINIT2:
        // The DAC read-back detour [V2 p.76]: while initEnable[2] remaps
        // {fbiInit2,fbiInit3}->{dacRead,videoChecksum}, bits 7:0 return
        // the last value read from the external DAC and 31:8 are
        // undefined (deterministically zero here).
        if (v->init_enable & INITEN_DAC_REMAP)
            return v->dac_read_latch;
        return v->reg[R_FBIINIT2];
    case R_VRETRACE: {
        // vSyncOff counter, 0 while vsync is active [V2 p.62].
        if (v2_in_vretrace(v))
            return 0;
        return v2_scanline(v, NULL) & 0x1FFFu;
    }
    case R_HVRETRACE: {
        // Beam counters [V2 §5.43 p.65]: 12:0 the vSyncOff counter (0
        // while vsync is active, as vRetrace reads), 26:16 the hRetrace
        // counter — the position within the current line, from the same
        // frame phase as the scanline so both halves move together.
        uint32_t vline = 0;
        if (!v2_in_vretrace(v))
            vline = v2_scanline(v, NULL) & 0x1FFFu;
        uint32_t hpos = v2_line_phase(v, (v->reg[R_HSYNC] >> 16) & 0x7FFu) & 0x7FFu;
        return (hpos << 16) | vline;
    }
    case R_SWAPHISTORY:
        return v->reg[R_SWAPHISTORY];
    case R_STIPPLE:
    case R_PIXELS_IN:
    case R_CHROMA_FAIL:
    case R_ZFUNC_FAIL:
    case R_AFUNC_FAIL:
    case R_PIXELS_OUT:
        // Executor-owned state: retire the queue and mirror it first
        // (invariant 2 — the read observes every command issued so far).
        v2_observe(v);
        return v->reg[idx];
    default:
        break;
    }
    if (idx >= V2_TMU_REG_FIRST)
        return 0; // Bruce-specific registers read undefined [V2 p.22];
                  // deterministically zero, and reads come from Chuck
    return v->reg[idx];
}

// Convert one IEEE-single float-mirror write into the corresponding
// fixed-point latch value (truncation toward zero — the conversion
// rounding is not in our material, so it is chosen and documented).
static uint32_t v2_float_to_latch(int fixed_idx, uint32_t bits) {
    double f = (double)v2_f32(bits);
    if (fixed_idx >= 0x02 && fixed_idx <= 0x07)
        return (uint32_t)raster_f2i32(f * 16.0); // 12.4 vertices
    switch (fixed_idx & 7) {
    case 5:
    case 6:
        return (uint32_t)raster_f2i32(f * 262144.0); // 14.18 S/W, T/W
    case 7:
        return (uint32_t)raster_f2i64(f * 1073741824.0); // 2.30 1/W
    default:
        return (uint32_t)raster_f2i32(f * 4096.0); // 12.12 colour, 20.12 Z
    }
}

// The 2D engine's SGRAM block fill (bltCommand FRECTFILL + GO).  The
// only 2D operation a held client issues: Mac Glide's grBufferClear
// clears the page-aligned span of the screen with it, using fastfillCMD
// solely for the sub-page remainder rows — often none — so without this
// fill the screen simply never clears [Glide-src glide/src/gglide.c,
// GLIDE_BLIT_CLEAR].  FRECTFILL works in page space, not pixel space
// [V2 §5.101-5.102, §8.4]: the starting page (row) in bltDstXY[24:16],
// the starting column (8-byte unit) in bltDstXY[8:0], the page count in
// bltSize[24:16] and the column count in bltSize[8:0]; the 16-bit
// bltColor is replicated across the span.  SGRAM fills do not use
// bltDstBaseAddr, the clip, the chroma tests or the ROPs [V2 §5.95].
// The general blit commands (screen-to-screen, CPU-to-screen, rectangle
// fill — V2 §5.93-5.105, §8) stay unimplemented — nothing we hold issues
// them; a level-1 warning records the gap if a client ever does.  A
// memory fill, not the pixel pipeline: no stats counters.
static void v2_blt_go(voodoo2_t *v) {
    uint32_t op = v->reg[R_BLT_COMMAND] & 7u;
    if (op != 3u) { // SSTG_FRECTFILL
        LOG_OBJ(v->dev->object, 1, "unimplemented 2D blit command %u ignored", op);
        return;
    }
    uint32_t rows = ((v->reg[R_BLT_SIZE] >> 16) & 0x1FFu) + 1u;
    uint32_t units = (v->reg[R_BLT_SIZE] & 0x1FFu) + 1u; // 8-byte units
    uint32_t y0 = (v->reg[R_BLT_DSTXY] >> 16) & 0x1FFu;
    uint32_t x0 = v->reg[R_BLT_DSTXY] & 0x1FFu;
    uint32_t base = 0; // SGRAM fills address pages from the start of memory
    uint16_t color = (uint16_t)v->reg[R_BLT_COLOR];
    LOG_OBJ(v->dev->object, 5, "sgram fill: %u page-rows at page %u, %u units from x %u, color %04X", rows, y0, units,
            x0, color);
    v2_cmd_t cmd;
    cmd.kind = V2_CMD_BLT_FILL;
    cmd.u.blt.rows = rows;
    cmd.u.blt.units = units;
    cmd.u.blt.y0 = y0;
    cmd.u.blt.x0 = x0;
    cmd.u.blt.base = base;
    cmd.u.blt.color = color;
    v2_raster_submit(v->raster, &cmd);
    display_mark_dirty(&v->display);
}

// One register write, already decoded: `chip_mask` bit 0 = Chuck, bits
// 1..2 = the two Bruces (0 = everything) [V2 p.21 §5].
void v2_reg_write(voodoo2_t *v, int idx, uint32_t chip_mask, uint32_t value) {
    if (chip_mask == 0)
        chip_mask = 0x7u; // 0 selects all chips
    // A write to anything the draw-state snapshot reads makes the next
    // command re-capture it (the latch ranges below are not state).
    if (v2_is_state_reg(idx))
        v2_raster_state_dirty(v->raster);

    // Triangle-parameter latches (vertices, starts, gradients) route by
    // chip select — startS/T and their gradients are Bruce-only, the
    // rest go to Chuck and/or the selected Bruces; every chip keeps its
    // own copy.  The float mirrors convert into the SAME latches.
    if (idx >= 0x02 && idx <= 0x1F) {
        if (chip_mask & 1u)
            v->reg[idx] = value;
        for (int t = 0; t < V2_NUM_TMUS; t++) {
            if (chip_mask & (2u << t))
                v->tmu_param[t][idx] = value;
        }
        return;
    }
    if (idx >= 0x22 && idx <= 0x3F) {
        uint32_t conv = v2_float_to_latch(idx - 0x20, value);
        if (chip_mask & 1u)
            v->reg[idx - 0x20] = conv;
        for (int t = 0; t < V2_NUM_TMUS; t++) {
            if (chip_mask & (2u << t))
                v->tmu_param[t][idx - 0x20] = conv;
        }
        return;
    }

    // The TMU block routes by chip select; everything below is Chuck.
    if (idx >= V2_TMU_REG_FIRST) {
        for (int t = 0; t < V2_NUM_TMUS; t++) {
            if (!(chip_mask & (2u << t)))
                continue;
            // NCC table writes with the data MSB set are PALETTE writes
            // (V2 §5.92.2): index[7:1] from data 30:24 [3dfx-src: Glide
            // writes 0x80000000 | (index & 0xFE) << 23 | RGB], index[0]
            // from the I/Q register's address parity.
            // Both tables and the palette are executor-owned (texel
            // fetches read them), so the writes travel as commands and
            // land in submission order with the draws around them.
            if (idx >= R_NCC0_FIRST && idx <= R_NCC0_FIRST + 11) {
                int off = idx - R_NCC0_FIRST;
                v2_cmd_t cmd;
                if (off >= 4 && (value & 0x80000000u)) {
                    cmd.kind = V2_CMD_PALETTE;
                    cmd.u.pal.tmu = (uint8_t)t;
                    cmd.u.pal.index = (uint16_t)(((value >> 23) & 0xFEu) | ((uint32_t)off & 1u));
                    cmd.u.pal.rgb = value & 0xFFFFFFu;
                } else {
                    cmd.kind = V2_CMD_NCC;
                    cmd.u.ncc.tmu = (uint8_t)t;
                    cmd.u.ncc.table = 0;
                    cmd.u.ncc.off = (uint8_t)off;
                    cmd.u.ncc.value = value;
                }
                v2_raster_submit(v->raster, &cmd);
                continue;
            }
            if (idx >= R_NCC1_FIRST && idx <= R_NCC1_FIRST + 11) {
                v2_cmd_t cmd;
                cmd.kind = V2_CMD_NCC;
                cmd.u.ncc.tmu = (uint8_t)t;
                cmd.u.ncc.table = 1;
                cmd.u.ncc.off = (uint8_t)(idx - R_NCC1_FIRST);
                cmd.u.ncc.value = value;
                v2_raster_submit(v->raster, &cmd);
                continue;
            }
            v->tmu_reg[t][idx - V2_TMU_REG_FIRST] = value;
        }
        return;
    }
    if (!(chip_mask & 1u))
        return;

    // fbiInit writes are silently dropped while initEnable[0] is clear —
    // the bit that bites: a model that always accepts appears to work
    // and a model that never accepts never leaves reset [V2 §5.52-5.59].
    if (v2_is_fbiinit(idx) && !(v->init_enable & INITEN_FBIINIT_WR))
        return;

    switch (idx) {
    case R_STATUS:
        return; // read-only on Voodoo2 (was R/W on Voodoo1) [V2 p.29]
    case R_VRETRACE:
    case R_HVRETRACE:
    case R_SWAPHISTORY:
    case R_TRIANGLESOUT:
    case R_PIXELS_IN:
    case R_CHROMA_FAIL:
    case R_ZFUNC_FAIL:
    case R_AFUNC_FAIL:
    case R_PIXELS_OUT:
        return; // read-only counters
    case R_DACDATA:
        v2_dac_access(v, value);
        return;
    case R_CLUTDATA:
        // Ignored while the video unit is in reset [V2 p.75, p.129
        // §12.5].  Entry index in bits 29:24 (0..32), packed 00RRGGBB
        // in the low 24 [Glide-src init/gamma.c]; the display path
        // interpolates the 33 entries into the per-channel gamma ramp.
        // The trace instrument at level 4 beside the init-block writes:
        // a gamma table the guest loads that never shows is either
        // dropped here or never arrives — this line tells which.
        LOG_OBJ(v->dev->object, 4, "clutData entry %u = %06X%s", (value >> 24) & 0x3Fu, value & 0xFFFFFFu,
                (v->reg[R_FBIINIT1] & FBIINIT1_VIDEO_RESET) ? " (DROPPED: video unit in reset)" : "");
        if (v->reg[R_FBIINIT1] & FBIINIT1_VIDEO_RESET)
            return;
        v->reg[R_CLUTDATA] = value;
        {
            uint32_t ent = (value >> 24) & 0x3Fu;
            if (ent <= 32u) {
                v->clut[ent] = value & 0xFFFFFFu;
                v->clut_written = true;
                v->clut_dirty = true;
                if (v->driving)
                    display_mark_dirty(&v->display);
            }
        }
        return;
    case R_NOPCMD:
        // Flush (synchronous: nothing to flush); bit 0 clears the pixel
        // statistics, bit 1 the triangle counter [V2 p.57].  The pixel
        // counters are executor-owned, so the clear is a COMMAND — it
        // must land after the draws issued before it and before those
        // after; the triangle counter is the producer's and clears here.
        if (value & 1u) {
            v2_cmd_t cmd;
            cmd.kind = V2_CMD_STAT_CLEAR;
            v2_raster_submit(v->raster, &cmd);
        }
        if (value & 2u)
            v->reg[R_TRIANGLESOUT] = 0;
        return;
    case R_STIPPLE: {
        // Rotate mode advances the register per pixel inside the
        // executor, so a guest write is ordered through the queue too.
        v2_cmd_t cmd;
        cmd.kind = V2_CMD_STIPPLE;
        cmd.u.stipple.value = value;
        v2_raster_submit(v->raster, &cmd);
        v->reg[idx] = value;
        return;
    }
    case R_SWAPBUFCMD: {
        // Queued like any command; [9] (new on Voodoo2) disables the
        // actual swap [V2 p.58].  The swap COMPLETES AT ISSUE — the
        // same contract as every other command in this file — because
        // on real hardware a fifo'd swapbufferCMD stalls execution of
        // everything behind it in the CMDFIFO until vsync retires the
        // swap, and Glide starts drawing the next frame the moment it
        // issues the swap.  A model that executes those later draws
        // instantly but defers the flip paints the NEXT frame's clear
        // and world pass into the still-displayed buffer: Quake's
        // supposedly-static view visibly strobes between a finished
        // frame and a half-drawn one (unlit world, no view model) —
        // how this contract was found.  With the flip at issue the
        // pending count in status is always 0, which also means a
        // client's grBufferNumPending() throttle never blocks.
        if (!(value & (1u << 9))) {
            v->displayed_buffer ^= 1u;
            display_mark_dirty(&v->display);
            // fbiSwapHistory shifts a 4-bit vsync count per swap.
            v->reg[R_SWAPHISTORY] = (v->reg[R_SWAPHISTORY] << 4) | 1u;
        }
        return;
    }
    case R_TRIANGLECMD:
        // Only bit 31 — the area sign — is used [V2 §5.16].
        v2_triangle_cmd(v, (value >> 31) & 1u);
        return;
    case R_FTRIANGLECMD:
        // The IEEE mirror: the float's sign bit is the same bit 31.
        v2_triangle_cmd(v, (value >> 31) & 1u);
        return;
    case R_FASTFILLCMD: {
        v2_cmd_t cmd;
        cmd.kind = V2_CMD_FASTFILL;
        v2_raster_submit(v->raster, &cmd);
        return;
    }
    case R_SDRAWTRICMD:
        v2_setup_vertex(v);
        return;
    case R_SBEGINTRICMD:
        // Begin a new strip at the current vertex; no drawing yet.
        v->sv[0] = v->sv_cur;
        v->sv_count = 1;
        v->sv_flip = false;
        return;
    // The on-chip setup vertex registers assemble sv_cur (V2 §5.69+).
    case 0x99: // sVx
        v->sv_cur.x = v2_f32(value);
        return;
    case 0x9A: // sVy
        v->sv_cur.y = v2_f32(value);
        return;
    case 0x9B: // sARGB: four packed bytes
        v->sv_cur.a = (float)(value >> 24);
        v->sv_cur.r = (float)((value >> 16) & 0xFFu);
        v->sv_cur.g = (float)((value >> 8) & 0xFFu);
        v->sv_cur.b = (float)(value & 0xFFu);
        return;
    case 0x9C: // sRed
        v->sv_cur.r = v2_f32(value);
        return;
    case 0x9D: // sGreen
        v->sv_cur.g = v2_f32(value);
        return;
    case 0x9E: // sBlue
        v->sv_cur.b = v2_f32(value);
        return;
    case 0x9F: // sAlpha
        v->sv_cur.a = v2_f32(value);
        return;
    case 0xA0: // sVz
        v->sv_cur.z = v2_f32(value);
        return;
    case 0xA1: // sWb
        v->sv_cur.wb = v2_f32(value);
        return;
    case 0xA2: // sWtmu0
        v->sv_cur.w0 = v2_f32(value);
        return;
    case 0xA3: // sS/W0
        v->sv_cur.s0 = v2_f32(value);
        return;
    case 0xA4: // sT/W0
        v->sv_cur.t0 = v2_f32(value);
        return;
    case 0xA5: // sWtmu1
        v->sv_cur.w1 = v2_f32(value);
        return;
    case 0xA6: // sS/Wtmu1
        v->sv_cur.s1 = v2_f32(value);
        return;
    case 0xA7: // sT/Wtmu1
        v->sv_cur.t1 = v2_f32(value);
        return;
    case R_BLT_COMMAND:
    case R_BLT_DSTXY:
    case R_BLT_SIZE:
        // Bit 31 of any of the three launches the operation bltCommand
        // names (V2 §5.101-5.102).
        v->reg[idx] = value;
        if (value & 0x80000000u) // SSTG_GO
            v2_blt_go(v);
        return;
    case R_CMDFIFO_BUMP:
        // Software-managed depth: the CPU announces N new words and the
        // parser runs (V2 §11.3.1.1).
        v->reg[R_CMDFIFO_DEPTH] += value & 0xFFFFu;
        v2_fifo_execute(v);
        return;
    default:
        break;
    }
    // Read-only strap bits keep their value through a write [V2 pp.68-73]:
    // fbiInit1[0] and [2], fbiInit3[12:8], fbiInit5[2:1] and [8:5],
    // fbiInit7[7:0] (the clock strap Glide reads back).
    uint32_t ro = idx == R_FBIINIT1   ? 0x00000005u
                  : idx == R_FBIINIT3 ? 0x00001F00u
                  : idx == R_FBIINIT5 ? 0x000001E6u
                  : idx == R_FBIINIT7 ? 0x000000FFu
                                      : 0u;
    value = (value & ~ro) | (v->reg[idx] & ro);
    if (idx == R_FBIINIT5 && ((v->reg[idx] ^ value) >> 22) & 1u)
        v->clut_dirty = true; // the gamma gate moved: re-push the ramp
    v->reg[idx] = value;
    switch (idx) { // the fifo range or the buffer geometry moved
    case R_CMDFIFO_BASE:
    case R_FBIINIT7:
    case R_FBIINIT1:
    case R_FBIINIT2:
    case R_FBIINIT5:
    case R_FBIINIT6:
    case R_VIDEODIM:
        v2_check_fifo_overlap(v);
        break;
    default:
        break;
    }
}

// ============================================================
// BAR0 — the aperture, three faces
// ============================================================

// Decode a register-face offset [V2 p.21 §5].  The wrap field (19:14) is
// 64 identical aliases and is deliberately discarded (it exists to
// defeat host write-combining).  Bit 21 selects the alternate mapping
// only if fbiInit3[0]; bit 20 requests the per-access byte swizzle only
// if fbiInit0[3].  The chip field is IGNORED for reads — reads always
// come from Chuck.
static uint32_t v2_reg_face_read(voodoo2_t *v, uint32_t off, bool peek) {
    int idx = (off >> 2) & 0xFFu;
    if ((off & (1u << 21)) && (v->reg[R_FBIINIT3] & FBIINIT3_ALT_REGMAP)) {
        idx = v2_alt_to_std(idx);
        if (idx < 0)
            return 0;
    }
    uint32_t value = v2_reg_read(v, idx);
    if (!peek)
        LOG_OBJ(v->dev->object, 6, "rd $%03X -> %08X", idx * 4, value);
    if ((off & (1u << 20)) && (v->reg[R_FBIINIT0] & FBIINIT0_SWIZZLE_EN))
        value = __builtin_bswap32(value);
    return value;
}

// The registers a direct write may still reach while the CMDFIFO address
// map is selected [V2 §11.2 p.121]: every fbiInit, intrCtrl, backPorch,
// videoDimensions, dacData, hSync, vSync, maxRgbDelta, hBorder, vBorder,
// borderColor and the cmdFifo control registers.
static bool v2_cmdfifo_direct_ok(int idx) {
    if (v2_is_fbiinit(idx) || (idx >= R_CMDFIFO_BASE && idx <= R_CMDFIFO_HOLES))
        return true;
    switch (idx) {
    case R_INTRCTRL:
    case R_BACKPORCH:
    case R_VIDEODIM:
    case R_DACDATA:
    case R_HSYNC:
    case R_VSYNC:
    case R_MAXRGBDELTA:
    case R_HBORDER:
    case R_VBORDER:
    case R_BORDERCOLOR:
        return true;
    default:
        return false;
    }
}

static void v2_reg_face_write(voodoo2_t *v, uint32_t off, uint32_t le_value) {
    int idx = (off >> 2) & 0xFFu;
    if ((off & (1u << 20)) && (v->reg[R_FBIINIT0] & FBIINIT0_SWIZZLE_EN))
        le_value = __builtin_bswap32(le_value);
    if ((off & (1u << 21)) && (v->reg[R_FBIINIT3] & FBIINIT3_ALT_REGMAP)) {
        idx = v2_alt_to_std(idx);
        if (idx < 0)
            return;
    }
    uint32_t chip_mask = (off >> 10) & 0xFu;
    // The trace instrument: writes to the non-FIFO'd init/video/DAC
    // block at level 4, everything else at level 5 (read the offsets
    // through scripts/voodoo2/voodoo2-regs.py for names).
    LOG_OBJ(v->dev->object, idx >= R_CMDFIFO_BASE && idx < V2_TMU_REG_FIRST ? 4 : 5, "wr $%03X = %08X (chip %X)",
            idx * 4, le_value, chip_mask);
    // With the CMDFIFO map enabled, direct writes outside the permitted
    // init/video/CMDFIFO set are accepted by the PCI slave and silently
    // dropped [V2 §11.2 p.121].
    if ((v->reg[R_FBIINIT7] & FBIINIT7_CMDFIFO_EN) && !v2_cmdfifo_direct_ok(idx)) {
        if (!v->warned_cmdfifo) {
            v->warned_cmdfifo = true;
            LOG_OBJ(v->dev->object, 1, "direct register write $%03X dropped while CMDFIFO mode is enabled", idx * 4);
        }
        return;
    }
    v2_reg_write(v, idx, chip_mask, le_value);
}

// --- the memory_interface_t face -------------------------------------------
// Handlers receive the BAR-relative offset and big-endian bus values
// (MSB = lowest addressed byte); the card swaps into its own domain at
// this edge and nowhere else.
//
// Each read is one function taking `peek`: false for the guest's read,
// true for an inspection (memory_interface_t.peek_*), which leaves the
// once-only warnings unset.  Both still retire the executor and fence the
// framebuffer: that is synchronisation, not a side effect -- it only waits
// for work the guest already issued, so a peek returns what the guest's own
// read would, and the executor may be a worker thread still drawing.

// The once-only notes on reads the face does not define.
static void v2_note_narrow_reg(voodoo2_t *v, uint32_t off, bool peek) {
    if (peek || v->warned_narrow_reg)
        return;
    v->warned_narrow_reg = true;
    LOG_OBJ(v->dev->object, 1, "narrow access to the register face at +$%06X — registers are 32-bit only", off);
}

static void v2_note_tex_read(voodoo2_t *v, uint32_t off, bool peek) {
    if (peek || v->warned_tex_read)
        return;
    v->warned_tex_read = true;
    LOG_OBJ(v->dev->object, 1, "read from write-only texture aperture at +$%06X", off);
}

static uint32_t v2_bar_rd32(voodoo2_t *v, uint32_t off, bool peek) {
    if (off < V2_OFF_LFB) {
        // With the CMDFIFO map, the second 2 MB is the write-only
        // command port; reads from it return undefined data.
        if ((v->reg[R_FBIINIT7] & FBIINIT7_CMDFIFO_EN) && off >= 0x200000u)
            return 0xFFFFFFFFu;
        return VOODOO2_LE32(v2_reg_face_read(v, off, peek));
    }
    if (off < V2_OFF_TEX) {
        // LFB reads are gated by fbiInit1[3], which starts CLEAR so a
        // random powerup read cannot hang the machine [V2 p.68]; they
        // return two 16-bit pixels whatever the write format [V2 p.56],
        // are blocking (automatic in the synchronous model) and read
        // through the authoritative shadow (the seam's invariant 2).
        if (!(v->reg[R_FBIINIT1] & FBIINIT1_LFB_READ_EN))
            return 0;
        uint32_t buffer, x, y;
        v2_lfb_locate(v, off - V2_OFF_LFB, false, &buffer, &x, &y);
        // The fence names the bytes it wants: under the WebGPU takeover
        // that is a readback of the row, elsewhere a plain sync.
        v2_raster_sync_fb(v->raster, v2_buffer_addr(v, buffer, x, y), 4u, true);
        uint16_t p0 = v2_lfb_load16(v, buffer, x, y);
        uint16_t p1 = v2_lfb_load16(v, buffer, x + 1u, y);
        // Colour-lane selection applies to reads of the colour buffers:
        // the BGR orderings exchange the red and blue fields [V2 p.115].
        if (buffer != 3u && (LFB_LANES(v->reg[R_LFBMODE]) & 1u)) {
            p0 = (uint16_t)(((p0 & 0x1Fu) << 11) | (p0 & 0x7E0u) | (p0 >> 11));
            p1 = (uint16_t)(((p1 & 0x1Fu) << 11) | (p1 & 0x7E0u) | (p1 >> 11));
        }
        uint32_t le = (uint32_t)p0 | ((uint32_t)p1 << 16);
        if (!peek)
            LOG_OBJ(v->dev->object, 5, "lfb rd32 +%06X -> %08X", off, v2_lfb_read_transform(v, le));
        return VOODOO2_LE32(v2_lfb_read_transform(v, le));
    }
    // Texture memory is write-only; reads return undefined data
    // [V2 p.119] — deterministically all-ones here, logged once.
    v2_note_tex_read(v, off, peek);
    return 0xFFFFFFFFu;
}

// One 32-bit LFB-face write, decoded per lfbMode's format and lanes
// into one or two pixel commands.
static void v2_lfb_write32(voodoo2_t *v, uint32_t off, uint32_t le) {
    uint64_t t0 = v->stats.on ? v2_tsc() : 0;
    uint32_t mode = v->reg[R_LFBMODE];
    uint32_t fmt = LFB_FMT(mode);
    uint32_t buffer, x, y;
    v2_lfb_locate(v, off - V2_OFF_LFB, true, &buffer, &x, &y);
    uint32_t t = v2_lfb_write_transform(v, le);
    LOG_OBJ(v->dev->object, 5, "lfb wr32 +%06X = %08X (lfbMode %05X buf %u x %u y %u)", off, le, mode, buffer, x, y);
    uint32_t r, g, b, a;
    switch (fmt) {
    case 0:
    case 1:
    case 2: { // two 16-bit colour pixels: left in the low half
        bool ha = v2_lfb_expand16(fmt, LFB_LANES(mode), (uint16_t)t, &r, &g, &b, &a);
        v2_lfb_pixel(v, buffer, x, y, r, g, b, ha ? a : (v->reg[R_ZACOLOR] >> 24), false, 0, true, false);
        ha = v2_lfb_expand16(fmt, LFB_LANES(mode), (uint16_t)(t >> 16), &r, &g, &b, &a);
        v2_lfb_pixel(v, buffer, x + 1u, y, r, g, b, ha ? a : (v->reg[R_ZACOLOR] >> 24), false, 0, true, false);
        goto done;
    }
    case 4:
    case 5: { // one 24/32-bit pixel; lanes reorder the byte channels
        uint32_t lanes = LFB_LANES(mode);
        if (lanes == 0u) { // ARGB
            a = t >> 24;
            r = (t >> 16) & 0xFFu;
            g = (t >> 8) & 0xFFu;
            b = t & 0xFFu;
        } else if (lanes == 1u) { // ABGR
            a = t >> 24;
            b = (t >> 16) & 0xFFu;
            g = (t >> 8) & 0xFFu;
            r = t & 0xFFu;
        } else if (lanes == 2u) { // RGBA
            r = t >> 24;
            g = (t >> 16) & 0xFFu;
            b = (t >> 8) & 0xFFu;
            a = t & 0xFFu;
        } else { // BGRA
            b = t >> 24;
            g = (t >> 16) & 0xFFu;
            r = (t >> 8) & 0xFFu;
            a = t & 0xFFu;
        }
        if (fmt == 4u) // x-8-8-8: the lanes still order the channels; no alpha
            a = v->reg[R_ZACOLOR] >> 24;
        v2_lfb_pixel(v, buffer, x, y, r, g, b, a, false, 0, true, false);
        goto done;
    }
    case 12:
    case 13:
    case 14: { // 16-bit depth + 16-bit colour (Z high after transform)
        bool ha = v2_lfb_expand16(fmt, LFB_LANES(mode), (uint16_t)t, &r, &g, &b, &a);
        v2_lfb_pixel(v, buffer, x, y, r, g, b, ha ? a : (v->reg[R_ZACOLOR] >> 24), true, (uint16_t)(t >> 16), true,
                     true);
        goto done;
    }
    case LFB_FMT_ZZ: // two depth values
        if (LFB_PIPELINE(mode)) {
            // Through the pipeline: two pixels whose RGB comes from
            // color1 and alpha from zaColor (V2 p.56).
            uint32_t c1 = v->reg[R_COLOR1], za = v->reg[R_ZACOLOR] >> 24;
            r = (c1 >> 16) & 0xFFu, g = (c1 >> 8) & 0xFFu, b = c1 & 0xFFu;
            v2_lfb_pixel(v, buffer, x, y, r, g, b, za, true, (uint16_t)t, true, true);
            v2_lfb_pixel(v, buffer, x + 1u, y, r, g, b, za, true, (uint16_t)(t >> 16), true, true);
            goto done;
        }
        v2_lfb_store16(v, 3u, x, y, (uint16_t)t);
        v2_lfb_store16(v, 3u, x + 1u, y, (uint16_t)(t >> 16));
        goto done;
    default: // reserved formats: the write vanishes
        goto done;
    }
done:
    if (v->stats.on)
        v->stats.lfb += v2_tsc() - t0;
}

static void v2_bar_write32_body(void *ctx, uint32_t off, uint32_t data);
void v2_bar_write32(void *ctx, uint32_t off, uint32_t data) {
    voodoo2_t *v = (voodoo2_t *)ctx;
    if (!v->stats.on) {
        v2_bar_write32_body(ctx, off, data);
        return;
    }
    // Nested: the fifo parser re-enters this handler for packet-5 LFB
    // spans; only the OUTERMOST entry counts toward the card total.
    uint64_t t0 = v2_tsc();
    v->stats.depth++;
    v2_bar_write32_body(ctx, off, data);
    if (--v->stats.depth == 0)
        v->stats.card += v2_tsc() - t0;
}
static void v2_bar_write32_body(void *ctx, uint32_t off, uint32_t data) {
    voodoo2_t *v = (voodoo2_t *)ctx;
    uint32_t le = VOODOO2_LE32(data);
    if (off < V2_OFF_LFB) {
        if ((v->reg[R_FBIINIT7] & FBIINIT7_CMDFIFO_EN) && off >= 0x200000u)
            v2_cmdfifo_write(v, off - 0x200000u, le);
        else
            v2_reg_face_write(v, off, le);
        return;
    }
    if (off < V2_OFF_TEX) {
        v2_lfb_write32(v, off, le);
        return;
    }
    uint32_t tex_off = off - V2_OFF_TEX;
    v2_tex_write_words(v, tex_off, &le, 1u, 0u, 0u);
}

static uint16_t v2_bar_rd16(voodoo2_t *v, uint32_t off, bool peek) {
    if (off < V2_OFF_LFB) {
        // Register accesses must be 32-bit [V2 p.22, p.128 §12.2]; a
        // narrower access is not a bus behaviour the spec defines, so it
        // is logged once and answers all-ones rather than inventing one.
        v2_note_narrow_reg(v, off, peek);
        return 0xFFFFu;
    }
    if (off < V2_OFF_TEX) {
        if (!(v->reg[R_FBIINIT1] & FBIINIT1_LFB_READ_EN))
            return 0;
        uint32_t buffer, x, y;
        v2_lfb_locate(v, off - V2_OFF_LFB, false, &buffer, &x, &y);
        v2_raster_sync_fb(v->raster, v2_buffer_addr(v, buffer, x, y), 2u, true);
        uint16_t p = v2_lfb_load16(v, buffer, x, y);
        if (buffer != 3u && (LFB_LANES(v->reg[R_LFBMODE]) & 1u))
            p = (uint16_t)(((p & 0x1Fu) << 11) | (p & 0x7E0u) | (p >> 11));
        if (!peek)
            LOG_OBJ(v->dev->object, 5, "lfb rd16 +%06X -> %04X (buf %u x %u y %u)", off, p, buffer, x, y);
        return VOODOO2_LE16(p);
    }
    v2_note_tex_read(v, off, peek);
    return 0xFFFFu;
}

void v2_bar_write16(void *ctx, uint32_t off, uint16_t data) {
    voodoo2_t *v = (voodoo2_t *)ctx;
    if (off < V2_OFF_LFB) {
        v2_note_narrow_reg(v, off, false);
        return;
    }
    if (off < V2_OFF_TEX) {
        // A single 16-bit datum; the Glide memory-sizing probes drive
        // exactly this path [3dfx-src fbiMemSize].
        LOG_OBJ(v->dev->object, 5, "lfb wr16 +%06X = %04X (lfbMode %05X)", off, data, v->reg[R_LFBMODE]);
        uint32_t mode = v->reg[R_LFBMODE];
        uint32_t fmt = LFB_FMT(mode);
        uint32_t buffer, x, y;
        v2_lfb_locate(v, off - V2_OFF_LFB, true, &buffer, &x, &y);
        uint16_t d = VOODOO2_LE16(data);
        if (LFB_WR_SWIZZLE(mode))
            d = (uint16_t)((d >> 8) | (d << 8));
        if (fmt <= 2u) {
            uint32_t r, g, b, a;
            bool ha = v2_lfb_expand16(fmt, LFB_LANES(mode), d, &r, &g, &b, &a);
            v2_lfb_pixel(v, buffer, x, y, r, g, b, ha ? a : (v->reg[R_ZACOLOR] >> 24), false, 0, true, false);
        } else if (fmt == LFB_FMT_ZZ) {
            v2_lfb_store16(v, 3u, x, y, d);
        } else {
            // A halfword into a 32-bit format is not a defined bus
            // shape; store raw into the write buffer (chosen).
            v2_lfb_store16(v, buffer, x, y, d);
        }
        return;
    }
    // Texture writes are dword transactions on real hardware; a halfword
    // is folded into the addressed half.  A raw store into executor-
    // owned memory: fence first (rare — nothing held issues these).
    v2_raster_sync(v->raster);
    uint32_t at = off - V2_OFF_TEX;
    int tmu = (at >> 21) & 1u;
    uint32_t masked = (at & 0x1FFFFEu) & (v2_tmu_addressable(v, tmu) - 1u);
    uint16_t le = VOODOO2_LE16(data);
    v->tex_ram[tmu][masked] = (uint8_t)le;
    v->tex_ram[tmu][masked + 1] = (uint8_t)(le >> 8);
}

static uint8_t v2_bar_rd8(voodoo2_t *v, uint32_t off, bool peek) {
    if (off < V2_OFF_LFB) {
        v2_note_narrow_reg(v, off, peek);
        return 0xFFu;
    }
    if (off < V2_OFF_TEX) {
        if (!(v->reg[R_FBIINIT1] & FBIINIT1_LFB_READ_EN))
            return 0;
        uint32_t buffer, x, y;
        v2_lfb_locate(v, (off - V2_OFF_LFB) & ~1u, false, &buffer, &x, &y);
        v2_raster_sync_fb(v->raster, v2_buffer_addr(v, buffer, x, y), 2u, true);
        uint16_t px = v2_lfb_load16(v, buffer, x, y);
        return (off & 1u) ? (uint8_t)(px >> 8) : (uint8_t)px;
    }
    return 0xFFu;
}

// The guest's read_* and the debugger's peek_* around the BAR's rd8/16/32
MEMORY_READ_FACE(v2_bar)

void v2_bar_write8(void *ctx, uint32_t off, uint8_t data) {
    voodoo2_t *v = (voodoo2_t *)ctx;
    if (off < V2_OFF_LFB) {
        v2_note_narrow_reg(v, off, false);
        return;
    }
    // Byte stores into executor-owned memory: fence first (rare paths),
    // behind any packet-5 pixels still being gathered.
    v2_lfb_span_flush(v);
    v2_raster_sync(v->raster);
    if (off < V2_OFF_TEX) {
        uint32_t buffer, x, y;
        v2_lfb_locate(v, (off - V2_OFF_LFB) & ~1u, true, &buffer, &x, &y);
        uint32_t at = v2_buffer_addr(v, buffer, x, y);
        v->fb_ram[(at + (off & 1u)) & (V2_FB_SIZE - 1u)] = data;
        return;
    }
    uint32_t at = off - V2_OFF_TEX;
    int tmu = (at >> 21) & 1u;
    v->tex_ram[tmu][(at & 0x1FFFFFu) & (v2_tmu_addressable(v, tmu) - 1u)] = data;
}

// ============================================================
// Vendor configuration space ($40-$57)
// ============================================================
// The card claims exactly its vendor block and falls through everywhere
// else, so the generic header keeps answering the standard registers —
// including the subsystem IDs at $2C, which MUST read zero: a nonzero
// subsystem renames the generated OF node after the subsystem vendor and
// the Glide library's match silently misses [Apple-doc p.100].  The
// generic layer's unimplemented-register behaviour (reads zero, writes
// vanish) is also exactly what the undocumented $C0/$E0 pokes that
// sstfb makes need — they must not fault [GPL-src; both specs call
// $58-$FF reserved].

static bool v2_cfg_read(pci_device_t *dev, uint32_t reg, uint32_t *out) {
    voodoo2_t *v = (voodoo2_t *)dev->priv;
    switch (reg) {
    case CFG_INIT_ENABLE:
        *out = (v->init_enable & ~INITEN_RO_MASK) | (V2_CHIP_REVISION << 12) | (V2_CHIP_FAB << 16);
        return true;
    case CFG_BUS_SNOOP0:
    case CFG_BUS_SNOOP1:
        *out = 0; // write-only, read as zero [V2 p.107 §6.17]
        return true;
    case CFG_STATUS:
        // An alias of the memory-mapped status register — readable
        // before the aperture is mapped [V2 p.107 §6.18].
        *out = v2_status(v);
        return true;
    case CFG_SCRATCH:
        *out = v->cfg_scratch;
        return true;
    case CFG_SIPROCESS:
        // The silicon-process monitor.  Glide measures the die's speed
        // grade with it INSIDE grSstQueryHardware: preload the PCI
        // down-counter, set RUN, then poll bits 27:16 until the
        // countdown drains and read the oscillator count from 15:0
        // [Glide-src init/util.c sst1InitMeasureSiProcess].  A
        // read-as-written model leaves the countdown frozen and that
        // poll spins forever — this register follows the same contract
        // as every busy bit on the card: the measurement completes at
        // issue.  Once RUN is set the countdown reads zero and the
        // count reads the die-grade constant for the selected tree; in
        // reset the preload reads back and the count is zero.
        if (v->si_process & SIPROCESS_OSC_RUN)
            *out = (v->si_process & SIPROCESS_CTRL_MASK) |
                   ((v->si_process & SIPROCESS_NOR_SEL) ? SIPROCESS_NOR_COUNT : SIPROCESS_NAND_COUNT);
        else
            *out = v->si_process & 0xFFFF0000u;
        return true;
    default:
        return false;
    }
}

static bool v2_cfg_write(pci_device_t *dev, uint32_t reg, uint32_t byte, uint8_t value) {
    voodoo2_t *v = (voodoo2_t *)dev->priv;
    switch (reg) {
    case CFG_INIT_ENABLE:
        le_lane8_set(&v->init_enable, byte, value);
        return true;
    case CFG_BUS_SNOOP0:
        le_lane8_set(&v->bus_snoop[0], byte, value);
        return true;
    case CFG_BUS_SNOOP1:
        le_lane8_set(&v->bus_snoop[1], byte, value);
        return true;
    case CFG_STATUS:
        return true; // the alias is read-only
    case CFG_SCRATCH:
        le_lane8_set(&v->cfg_scratch, byte, value);
        return true;
    case CFG_SIPROCESS:
        le_lane8_set(&v->si_process, byte, value);
        return true;
    default:
        if (reg >= 0x58u && !v->warned_cfg_unknown) {
            v->warned_cfg_unknown = true;
            LOG_OBJ(v->dev->object, 1, "write to reserved config offset $%02X ignored (sstfb pokes $C0/$E0)", reg);
        }
        return false; // generic behaviour: the write vanishes, no fault
    }
}

// ============================================================
// Lifecycle
// ============================================================

static void v2_reset(pci_device_t *dev, config_t *cfg) {
    (void)cfg;
    voodoo2_t *v = (voodoo2_t *)dev->priv;
    // Nothing may be in flight while the target is reset underneath it
    // (and the WebGPU takeover, if engaged, drops its frame: PCI RST#
    // hands the monitor back).
    v2_raster_engage(v->raster, false, true);
    v2_raster_sync(v->raster);
    memset(v->reg, 0, sizeof(v->reg));
    memset(v->tmu_reg, 0, sizeof(v->tmu_reg));
    memset(v->tmu_param, 0, sizeof(v->tmu_param));
    memset(v->tgt.ncc, 0, sizeof(v->tgt.ncc));
    memset(v->tgt.palette, 0, sizeof(v->tgt.palette));
    v->tgt.pixels_in = v->tgt.chroma_fail = v->tgt.zfunc_fail = v->tgt.afunc_fail = v->tgt.pixels_out = 0;
    v->tgt.stipple = 0;
    v->tgt.pal_gen[0]++;
    v->tgt.pal_gen[1]++;
    v2_raster_state_dirty(v->raster);
    memset(&v->sv_cur, 0, sizeof(v->sv_cur));
    memset(v->sv, 0, sizeof(v->sv));
    v->sv_count = 0;
    v->sv_flip = false;
    // Strapped power-on values [V2 pp.67-73].  fbiInit0[0]'s reset value
    // comes from the fb_addr_a[4] strap, modelled as 0: the board powers
    // on PASSING THROUGH, handing the monitor to the 2D card — which is
    // also what busSnoop-based reset protection exists to guarantee.
    v->reg[R_FBIINIT0] = FBIINIT0_RESET;
    v->reg[R_FBIINIT1] = FBIINIT1_RESET;
    v->reg[R_FBIINIT2] = FBIINIT2_RESET;
    v->reg[R_FBIINIT3] = FBIINIT3_RESET;
    v->reg[R_FBIINIT4] = FBIINIT4_RESET;
    v->reg[R_FBIINIT7] = FBIINIT7_RESET;
    v->init_enable = 0;
    v->bus_snoop[0] = v->bus_snoop[1] = 0;
    v->cfg_scratch = 0;
    v->si_process = 0;
    // Identity gamma ramp until the guest programs one (bypassed while
    // fbiInit5[22] is clear anyway; kept sane for debug reads).
    for (uint32_t k = 0; k < 32u; k++)
        v->clut[k] = (k << 3) * 0x010101u;
    v->clut[32] = 0xFFFFFFu;
    v->clut_written = false;
    v->clut_dirty = true;
    v->displayed_buffer = 0;
    // PCI RST# hands the monitor back: fbiInit0[0] returns to its
    // pass-through strap, so the predicate reads false and Control (or
    // whatever else) is the display again.
    v->driving = false;
    v->display.shape_dirty = true;
    v2_dac_reset(v);
    v2_check_fifo_overlap(v); // derived from the registers just reset
}

static void v2_teardown(pci_device_t *dev, config_t *cfg) {
    (void)cfg;
    voodoo2_t *v = (voodoo2_t *)dev->priv;
    if (!v)
        return;
    object_cache_clear(&v->watch.entries); // the watch's entry objects
    if (v->stats.on) {
        double run = (double)(v2_tsc() - v->stats.run0);
        LOG(V2_LOG_STATS,
            "producer stats: card handlers %.1f%% of the run (fifo parse %.1f%%, setup engine %.1f%%, lfb %.1f%%, "
            "tex %.1f%%)",
            100.0 * (double)v->stats.card / run, 100.0 * (double)v->stats.fifo / run,
            100.0 * (double)v->stats.setup / run, 100.0 * (double)v->stats.lfb / run,
            100.0 * (double)v->stats.tex / run);
    }
    v2_raster_destroy(v->raster); // fences and joins the worker before the memories go
    free(v->fb_ram);
    free(v->scanout);
    for (int t = 0; t < V2_NUM_TMUS; t++)
        free(v->tex_ram[t]); // `v` itself is the bus's (priv_size)
}

static const char *v2_name(const pci_device_t *dev) {
    (void)dev;
    return "3dfx Voodoo2";
}

// ============================================================
// Checkpoints — POD struct, then the memories as tail blobs
// ============================================================

typedef struct v2_ckpt {
    uint32_t reg[V2_NUM_REGS];
    uint32_t tmu_reg[V2_NUM_TMUS][64];
    uint32_t tmu_param[V2_NUM_TMUS][0x20];
    uint32_t ncc[V2_NUM_TMUS][2][12];
    uint32_t palette[V2_NUM_TMUS][256];
    float sv_cur[14], sv[3][14];
    int32_t sv_count;
    uint8_t sv_flip;
    uint8_t pad2[3];
    uint32_t init_enable, bus_snoop[2], cfg_scratch, si_process;
    uint8_t dac_direct[8];
    uint8_t dac_pll[16][2];
    uint8_t dac_pll_wr_addr, dac_pll_rd_addr, dac_pll_wr_phase, dac_pll_rd_phase;
    uint8_t dac_read_latch;
    uint8_t pad[3];
    uint32_t displayed_buffer;
    uint8_t driving;
    uint8_t clut_written;
    uint8_t pad3[2];
    uint32_t tex_size;
    uint32_t clut[33];
} v2_ckpt_t;

// The fields staged through v2_ckpt_t, one list for both directions
// (checkpoint.h, "Staging structs").  tex_size is not among them: the save
// records it and the restore resizes to it, below.
#define V2_STAGE_FIELDS(OP, c, v)                                                                                      \
    OP((c)->reg, (v)->reg);                                                                                            \
    OP((c)->tmu_reg, (v)->tmu_reg);                                                                                    \
    OP((c)->tmu_param, (v)->tmu_param);                                                                                \
    OP((c)->ncc, (v)->tgt.ncc);                                                                                        \
    OP((c)->palette, (v)->tgt.palette);                                                                                \
    OP((c)->sv_cur, (v)->sv_cur);                                                                                      \
    OP((c)->sv, (v)->sv);                                                                                              \
    OP((c)->sv_count, (v)->sv_count);                                                                                  \
    OP##_BOOL((c)->sv_flip, (v)->sv_flip);                                                                             \
    OP((c)->init_enable, (v)->init_enable);                                                                            \
    OP((c)->bus_snoop, (v)->bus_snoop);                                                                                \
    OP((c)->cfg_scratch, (v)->cfg_scratch);                                                                            \
    OP((c)->si_process, (v)->si_process);                                                                              \
    OP((c)->dac_direct, (v)->dac_direct);                                                                              \
    OP((c)->dac_pll, (v)->dac_pll);                                                                                    \
    OP((c)->dac_pll_wr_addr, (v)->dac_pll_wr_addr);                                                                    \
    OP((c)->dac_pll_rd_addr, (v)->dac_pll_rd_addr);                                                                    \
    OP((c)->dac_pll_wr_phase, (v)->dac_pll_wr_phase);                                                                  \
    OP((c)->dac_pll_rd_phase, (v)->dac_pll_rd_phase);                                                                  \
    OP((c)->dac_read_latch, (v)->dac_read_latch);                                                                      \
    OP((c)->displayed_buffer, (v)->displayed_buffer);                                                                  \
    OP##_BOOL((c)->driving, (v)->driving);                                                                             \
    OP##_BOOL((c)->clut_written, (v)->clut_written);                                                                   \
    OP((c)->clut, (v)->clut)

static void v2_checkpoint_save(pci_device_t *dev, checkpoint_t *cp) {
    voodoo2_t *v = (voodoo2_t *)dev->priv;
    // Retire the queue and mirror the executor's counters/stipple into
    // the register file first: the memories and the registers below are
    // then one consistent observation.  (The queue itself is never
    // checkpointed — it is empty at every point a checkpoint can happen.)
    // Under the takeover the whole framebuffer is read back as well.
    v2_observe(v);
    v2_raster_sync_fb(v->raster, 0, V2_FB_SIZE, false);
    v2_ckpt_t c;
    memset(&c, 0, sizeof(c));
    V2_STAGE_FIELDS(CP_STAGE_OUT, &c, v);
    c.tex_size = v->tex_size;
    system_write_checkpoint_data(cp, &c, sizeof(c));
    system_write_checkpoint_data(cp, v->fb_ram, V2_FB_SIZE);
    for (int t = 0; t < V2_NUM_TMUS; t++)
        system_write_checkpoint_data(cp, v->tex_ram[t], v->tex_size);
}

static void v2_checkpoint_restore(pci_device_t *dev, checkpoint_t *cp) {
    voodoo2_t *v = (voodoo2_t *)dev->priv;
    // Nothing may be in flight while the target is replaced underneath
    // it; the takeover drops its frame (the restored shadow is the
    // truth) and comes back up from the restored memories below.
    v2_raster_engage(v->raster, false, true);
    v2_raster_sync(v->raster);
    v2_ckpt_t c;
    system_read_checkpoint_data(cp, &c, sizeof(c));
    V2_STAGE_FIELDS(CP_STAGE_IN, &c, v);
    // The executor-owned counters and stipple were mirrored into the
    // register file at save; seed them back, and re-snapshot.
    v->tgt.pixels_in = c.reg[R_PIXELS_IN];
    v->tgt.chroma_fail = c.reg[R_CHROMA_FAIL];
    v->tgt.zfunc_fail = c.reg[R_ZFUNC_FAIL];
    v->tgt.afunc_fail = c.reg[R_AFUNC_FAIL];
    v->tgt.pixels_out = c.reg[R_PIXELS_OUT];
    v->tgt.stipple = c.reg[R_STIPPLE];
    v->tgt.pal_gen[0]++;
    v->tgt.pal_gen[1]++;
    v2_raster_state_dirty(v->raster);
    // The texture memory is a construction parameter (the board's size, from
    // the description): a block from a board of another size is not this
    // board's, and the restore fails -- nothing is resized to fit it.
    if (c.tex_size != v->tex_size) {
        LOG_OBJ(v->dev->object, 0, "Voodoo2: restore: checkpoint texture RAM is %u bytes, this board has %u",
                c.tex_size, v->tex_size);
        checkpoint_set_error(cp);
        return;
    }
    v->clut_dirty = true; // gamma_lut is derived state
    v2_check_fifo_overlap(v); // so is the fifo/buffer overlap flag
    system_read_checkpoint_data(cp, v->fb_ram, V2_FB_SIZE);
    for (int t = 0; t < V2_NUM_TMUS; t++)
        system_read_checkpoint_data(cp, v->tex_ram[t], v->tex_size);
    // The scanout raster is derived state: rebuild it and flag both
    // dirty bits so the renderer re-uploads whatever the restore shows.
    v->display.shape_dirty = true;
    if (v->driving) {
        v2_raster_engage(v->raster, true, false);
        v2_push_gamma(v);
        v2_display_update(v);
    }
}

static const pci_device_ops_t v2_ops = {
    .teardown = v2_teardown,
    .reset = v2_reset,
    .name = v2_name,
    .display = v2_display,
    // No fb_base: what the monitor shows is the gamma-converted XRGB shadow
    // of a 5-6-5 colour buffer, and the LFB that reaches that buffer is a
    // mode-dependent pixel port (lfbMode picks the buffer, the format and the
    // Y origin over a 1024-pixel logical line), not a linear raster -- so the
    // first displayed byte is in no guest-addressable memory and `base` reads
    // 0.  video.displayed_buffer says which colour buffer is scanned.
    .on_vbl = v2_on_vbl,
    .cfg_read = v2_cfg_read,
    .cfg_write = v2_cfg_write,
    .checkpoint_save = v2_checkpoint_save,
    .checkpoint_restore = v2_checkpoint_restore,
};

// ============================================================
// Config declaration
// ============================================================

// The Voodoo2's PCI face.  One BAR, 16 MB, prefetchable memory; no I/O
// BAR ("All I/O accesses to Voodoo2 Graphics are ignored", V2 p.128
// §12.1); no expansion ROM (rom_size 0 — the card is claimed from disk
// by PCI ID, Apple printed p.164).  Subsystem IDs at $2C read zero from
// the generic header — DO NOT "fill them in": a nonzero subsystem
// renames the guest's node and the driver match silently misses
// [Apple-doc p.100].
static const pci_config_decl_t v2_decl = {
    .vendor_id = V2_VENDOR_ID,
    .device_id = V2_DEVICE_ID,
    .revision = V2_REVISION,
    .class_code = V2_CLASS,
    .header_type = 0x00,
    .interrupt_pin = 0x01, // INTA#; declared sane, polled in practice —
                           // no Glide build installs an interrupt handler
    .command_writable = PCI_CMD_MEM_SPACE, // bit 1 is the ONLY writable
                                           // Command bit [V2 p.103 §6.3]
    .command_reset = 0x0000, // Apple clears Memory Space Enable before
                             // the OS loads; the driver sets it itself
                             // through ExpMgrConfigWrite [Apple-doc p.97]
    .status_reset = 0x0200, // medium DEVSEL
    .bar[0] = {.size = V2_BAR_SIZE, .kind = PCI_BAR_MEM_PREFETCH},
    .rom_size = 0, // no expansion ROM at all
};

// ============================================================
// Object model
// ============================================================

static voodoo2_t *node_card(struct object *self) {
    return (voodoo2_t *)object_data(self);
}

static DEF_GETTER(regs_attr_status) {
    voodoo2_t *v = node_card(self);
    return val_uint(4, v ? v2_status(v) : 0);
}
static DEF_GETTER(regs_attr_init_enable) {
    voodoo2_t *v = node_card(self);
    if (!v)
        return val_uint(4, 0);
    return val_uint(4, (v->init_enable & ~INITEN_RO_MASK) | (V2_CHIP_REVISION << 12) | (V2_CHIP_FAB << 16));
}
static DEF_GETTER(regs_attr_fbiinit0) {
    voodoo2_t *v = node_card(self);
    return val_uint(4, v ? v->reg[R_FBIINIT0] : 0);
}
static DEF_GETTER(regs_attr_fbiinit1) {
    voodoo2_t *v = node_card(self);
    return val_uint(4, v ? v->reg[R_FBIINIT1] : 0);
}
static DEF_GETTER(regs_attr_fbiinit2) {
    voodoo2_t *v = node_card(self);
    return val_uint(4, v ? v->reg[R_FBIINIT2] : 0);
}
static DEF_GETTER(regs_attr_fbiinit3) {
    voodoo2_t *v = node_card(self);
    return val_uint(4, v ? v->reg[R_FBIINIT3] : 0);
}
static DEF_GETTER(regs_attr_fbiinit7) {
    voodoo2_t *v = node_card(self);
    return val_uint(4, v ? v->reg[R_FBIINIT7] : 0);
}
static DEF_GETTER(regs_attr_fb_size) {
    return val_uint(4, V2_FB_SIZE);
}
static DEF_GETTER(regs_attr_tmu_size) {
    voodoo2_t *v = node_card(self);
    return val_uint(4, v ? v->tex_size : 0);
}
static DEF_GETTER(regs_attr_raster) {
    voodoo2_t *v = node_card(self);
    return val_str(v ? v2_raster_name(v->raster) : "");
}
// Swap the raster backend in place (regs.raster, card.watch): fence and join the old one, then build
// the new one on the same target.  The backends are equivalent by contract
// (queue order is submission order, every observation point fences), so a
// run can switch at any instruction boundary; tests use it to replay one
// restored checkpoint under each backend.  The WebGPU takeover holds
// pixels outside the shadow, so it neither gives up nor takes the card
// here.
static bool v2_swap_raster(voodoo2_t *v, const char *kind) {
    v2_raster_sync(v->raster);
    v2_raster_t *next = v2_raster_create(kind, &v->tgt, v2_build_state, v);
    if (!next)
        return false;
    v2_raster_destroy(v->raster);
    v->raster = next;
    v2_raster_state_dirty(v->raster);
    return true;
}
static DEF_SETTER(regs_attr_raster_set) {
    voodoo2_t *v = node_card(self);
    char kind[8];
    snprintf(kind, sizeof(kind), "%s", in.s ? in.s : "");
    value_free(&in);
    if (!v)
        return val_err("regs.raster: no card");
    if (strcmp(kind, "thread") != 0 && strcmp(kind, "sw") != 0 && strcmp(kind, "null") != 0)
        return val_err("regs.raster: %s is not one of thread, sw, null", kind);
    if (strcmp(v2_raster_name(v->raster), "webgpu") == 0)
        return val_err("regs.raster: the webgpu backend cannot be swapped at run time");
    if (v2_raster_watch_armed(&v->tgt) && strcmp(kind, "sw") != 0)
        return val_err("regs.raster: the pixel watch needs the synchronous walker (watch.clear first)");
    if (!v2_swap_raster(v, kind))
        return val_err("regs.raster: could not create the %s backend", kind);
    v->watch.restore[0] = '\0'; // chosen by hand: the watch puts nothing back
    return val_none();
}
static DEF_GETTER(regs_attr_gpu_engaged) {
    voodoo2_t *v = node_card(self);
    return val_bool(v && v2_raster_presents(v->raster));
}
static DEF_GETTER(regs_attr_gpu_present_get) {
    voodoo2_t *v = node_card(self);
    return val_bool(v && !v->gpu_no_present);
}
static DEF_SETTER(regs_attr_gpu_present_set) {
    voodoo2_t *v = node_card(self);
    if (!v)
        return val_err("regs.gpu_present: no card");
    v->gpu_no_present = !in.b;
    return val_none();
}
static DEF_GETTER(regs_attr_gpu_stats) {
    voodoo2_t *v = node_card(self);
    static char buf[2048];
    if (!v)
        return val_str("");
    return val_str(v2_raster_gpu_stats(v->raster, buf, sizeof(buf)));
}

static const arg_decl_t regs_tex_offset_args[] = {
    {.name = "tmu", .kind = VK_INT, .doc = "Which Bruce (0 or 1)"},
    {.name = "lod", .kind = VK_INT, .doc = "LOD level (0-8)"     },
};
static DEF_METHOD(regs_method_tex_offset) {
    voodoo2_t *v = node_card(self);
    int64_t tmu = argv[0].i, lod = argv[1].i;
    if (!v || tmu < 0 || tmu >= V2_NUM_TMUS || lod < 0 || lod > 8)
        return val_err("regs.tex_offset: tmu 0..1, lod 0..8");
    return val_uint(4, v2_lod_offset(v, (int)tmu, (int)lod));
}

static const arg_decl_t regs_gamma_args[] = {
    {.name = "channel", .kind = VK_INT, .doc = "0 red, 1 green, 2 blue"     },
    {.name = "input",   .kind = VK_INT, .doc = "8-bit scanout value (0-255)"},
};
// The gamma ramp as the scanout (and the takeover's present) applies it:
// the interpolated CLUT while fbiInit5[22] enables it, identity
// otherwise — the gate for the top segment's flat hold (divergence 10).
static DEF_METHOD(regs_method_gamma) {
    voodoo2_t *v = node_card(self);
    int64_t ch = argv[0].i, in = argv[1].i;
    if (!v || ch < 0 || ch > 2 || in < 0 || in > 255)
        return val_err("regs.gamma: channel 0..2, input 0..255");
    if (!v2_gamma_on(v))
        return val_uint(4, (uint32_t)in);
    if (v->clut_dirty)
        v2_gamma_rebuild(v);
    return val_uint(4, v->gamma_lut[ch][in]);
}

static const arg_decl_t regs_tex_save_args[] = {
    {.name = "tmu", .kind = VK_INT, .doc = "Which Bruce (0 or 1)"},
    {.name = "path",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .doc = "Host file to write the raw texture RAM to"},
};
static DEF_METHOD(regs_method_tex_save) {
    voodoo2_t *v = node_card(self);
    int64_t tmu = argv[0].i;
    if (!v || tmu < 0 || tmu >= V2_NUM_TMUS)
        return val_err("regs.tex_save: tmu 0..1");
    FILE *f = fopen(argv[1].s, "wb");
    if (!f)
        return val_err("regs.tex_save: cannot open %s", argv[1].s);
    v2_raster_sync(v->raster); // the texture RAM is executor-owned
    size_t n = fwrite(v->tex_ram[tmu], 1, v->tex_size, f);
    fclose(f);
    if (n != v->tex_size)
        return val_err("regs.tex_save: short write");
    return val_uint(4, (uint32_t)n);
}

static const arg_decl_t regs_read_arg[] = {
    {.name = "offset", .kind = VK_INT, .doc = "Register byte offset ($000-$3FC, V2 spec pp.22-26)"},
};
static DEF_METHOD(regs_method_read) {
    voodoo2_t *v = node_card(self);
    int64_t off = argv[0].i;
    if (!v || off < 0 || off > 0x3FC)
        return val_err("regs.read: offset must be $000..$3FC");
    return val_uint(4, v2_reg_read(v, (int)(off >> 2)));
}

static const member_t regs_members[] = {
    {.kind = MK_ATTR,
     .name = "status",
     .doc = "status ($000): FIFO free space, retrace, busy bits, swaps pending",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = regs_attr_status}                                                                                                                                },
    {.kind = MK_ATTR,
     .name = "init_enable",
     .doc = "initEnable (config $40): fbiInit gate, FIFO gate, DAC remap, real revision in 15:12",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = regs_attr_init_enable}                                                                                                                           },
    {.kind = MK_ATTR,
     .name = "fbi_init0",
     .doc = "fbiInit0: bit 0 VGA pass-through, bit 3 register swizzle enable, resets",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = regs_attr_fbiinit0}                                                                                                                              },
    {.kind = MK_ATTR,
     .name = "fbi_init1",
     .doc = "fbiInit1: video reset, LFB read enable, blanking, output enables",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = regs_attr_fbiinit1}                                                                                                                              },
    {.kind = MK_ATTR,
     .name = "fbi_init2",
     .doc = "fbiInit2: DRAM control, buffer offset, refresh (DAC data while remapped)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = regs_attr_fbiinit2}                                                                                                                              },
    {.kind = MK_ATTR,
     .name = "fbi_init3",
     .doc = "fbiInit3: bit 0 alternate register mapping, texture disable",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = regs_attr_fbiinit3}                                                                                                                              },
    {.kind = MK_ATTR,
     .name = "fbi_init7",
     .doc = "fbiInit7: bit 8 CMDFIFO enable; 7:0 the graphics-clock strap byte",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = regs_attr_fbiinit7}                                                                                                                              },
    {.kind = MK_ATTR,
     .name = "fb_size",
     .doc = "Framebuffer memory in bytes (4 MB on every retail SKU)",
     .attr = {.type = VK_UINT, .get = regs_attr_fb_size}                                                                                                                                                                },
    {.kind = MK_ATTR,
     .name = "tmu_size",
     .doc = "Texture memory per TMU in bytes (the 8/12 MB SKU choice)",
     .attr = {.type = VK_UINT, .get = regs_attr_tmu_size}                                                                                                                                                               },
    {.kind = MK_ATTR,
     .name = "raster",
     .doc = "The raster backend in use: sw (normative), null, thread, or webgpu (pci_option=\"raster=...\"); "
            "assigning thread, sw or null swaps the backend in place",                                             .attr = {.type = VK_STRING, .get = regs_attr_raster, .set = regs_attr_raster_set}                    },
    {.kind = MK_ATTR,
     .name = "gpu_engaged",
     .doc = "True while the WebGPU takeover draws and presents the card's frames (raster=webgpu, monitor driven)",
     .attr = {.type = VK_BOOL, .get = regs_attr_gpu_engaged}                                                                                                                                                            },
    {.kind = MK_ATTR,
     .name = "gpu_present",
     .doc = "The WebGPU takeover presents each vblank (default true); false keeps it rendering without touching the "
            "canvas — the headless-browser diagnostic (frames still read back through the shadow)",              .attr = {.type = VK_BOOL, .get = regs_attr_gpu_present_get, .set = regs_attr_gpu_present_set}        },
    {.kind = MK_ATTR,
     .name = "gpu_stats",
     .doc = "The WebGPU takeover's counters: engagements, fallbacks by reason, readbacks, texture uploads (\"\" "
            "elsewhere)",                                                                                          .attr = {.type = VK_STRING, .get = regs_attr_gpu_stats}                                              },
    {.kind = MK_METHOD,
     .name = "read",
     .doc = "Read any Chuck register by its byte offset",
     .method = {.args = regs_read_arg, .nargs = 1, .result = VK_UINT, .fn = regs_method_read}                                                                                                                           },
    {.kind = MK_METHOD,
     .name = "gamma",
     .doc = "The video gamma ramp's output for an 8-bit input on a channel (0 r, 1 g, 2 b): the interpolated "
            "33-entry CLUT once programmed, identity before",                                                      .method = {.args = regs_gamma_args, .nargs = 2, .result = VK_UINT, .fn = regs_method_gamma}          },
    {.kind = MK_METHOD,
     .name = "tex_offset",
     .doc = "Byte offset of a LOD level in the packed mip chain, per the TMU's live tLOD "
            "(the V2 p.118 size-table arithmetic; the spec's worked examples pin it)",                             .method = {.args = regs_tex_offset_args, .nargs = 2, .result = VK_UINT, .fn = regs_method_tex_offset}},
    {.kind = MK_METHOD,
     .name = "tex_save",
     .doc = "Dump a TMU's raw texture RAM to a host file (debug: offline texel forensics)",
     .method = {.args = regs_tex_save_args, .nargs = 2, .result = VK_UINT, .fn = regs_method_tex_save}                                                                                                                  },
};

static const class_desc_t v2_regs_class = {
    .name = "voodoo2_regs",
    .members = regs_members,
    .n_members = sizeof(regs_members) / sizeof(regs_members[0]),
};

static DEF_GETTER(dac_attr_video_khz) {
    voodoo2_t *v = node_card(self);
    return val_uint(4, v ? v2_video_pll_khz(v) : 0);
}
static DEF_GETTER(dac_attr_graphics_khz) {
    voodoo2_t *v = node_card(self);
    return val_uint(4, v ? v2_graphics_pll_khz(v) : 0);
}
static DEF_GETTER(dac_attr_read_latch) {
    voodoo2_t *v = node_card(self);
    return val_uint(4, v ? v->dac_read_latch : 0);
}

static const member_t dac_members[] = {
    {.kind = MK_ATTR,
     .name = "video_khz",
     .doc = "CLK0 (video) PLL output, from the ICS5342's programmed M/N/P",
     .attr = {.type = VK_UINT, .get = dac_attr_video_khz}                                  },
    {.kind = MK_ATTR,
     .name = "graphics_khz",
     .doc = "CLK1 (graphics) PLL output",
     .attr = {.type = VK_UINT, .get = dac_attr_graphics_khz}                               },
    {.kind = MK_ATTR,
     .name = "read_latch",
     .doc = "Last byte read from the DAC (what a remapped fbiInit2 returns)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = dac_attr_read_latch}},
};

static const class_desc_t v2_dac_class = {
    .name = "voodoo2_dac",
    .members = dac_members,
    .n_members = sizeof(dac_members) / sizeof(dac_members[0]),
};

// The displayed buffer: the video node's, beside the pass-through predicate.
// The `framebuffer` node is the generic layer's (the card's object, pci_class.c): it
// reads v2_display, which answers only while the card drives the monitor.
static DEF_GETTER(video_attr_displayed) {
    voodoo2_t *v = node_card(self);
    return val_uint(4, v ? v->displayed_buffer : 0);
}

static DEF_GETTER(video_attr_drives) {
    voodoo2_t *v = node_card(self);
    return val_bool(v && v2_drives_monitor(v));
}

static const member_t video_members[] = {
    {.kind = MK_ATTR,
     .name = "drives_monitor",
     .doc = "The pass-through predicate: true while the Voodoo drives the monitor "
            "(fbiInit0[0] set, video running, unblanked, outputs driven)", .attr = {.type = VK_BOOL, .get = video_attr_drives}},
    {.kind = MK_ATTR,
     .name = "displayed_buffer",
     .doc = "Physical colour buffer being scanned (status[11:10])",
     .attr = {.type = VK_UINT, .get = video_attr_displayed}                                                                   },
};
static const class_desc_t v2_video_class = {
    .name = "voodoo2_video",
    .doc = "The Voodoo2 video output: whether it drives the monitor",
    .members = video_members,
    .n_members = sizeof(video_members) / sizeof(video_members[0]),
};

// --- card.watch: the pixel-provenance watch ---------------------------------
//
// A logpoint on screen pixels, in the debug.logpoints shape: `add x y`
// returns the entry, `entries` lists them by id, `clear` and each entry's
// `remove` take them away.  While any is armed every colour-buffer store to
// a watched pixel, the texels that shaded it and the pipe's stages are
// logged under `voodoo2` at level 1 (V2_LOG_WATCH; `log.set class=voodoo2 level=1`).
// The instrument runs inside the executor, so it needs the synchronous
// walker: the first add swaps a thread backend for it at a fence (as
// regs.raster does) and the last removal swaps the thread back; the WebGPU
// takeover cannot be swapped at run time and the null backend draws no
// triangles, so there an add is refused.  The pixels live in the target
// (tgt.watch[]), written here only while the walker is the backend, i.e.
// while no worker reads them.

// The watch pixel entry `id` names, or NULL.
static v2_watch_px_t *v2_watch_by_id(voodoo2_t *v, int id) {
    for (int i = 0; i < v->tgt.n_watch; i++)
        if (v->tgt.watch[i].id == id)
            return &v->tgt.watch[i];
    return NULL;
}

// Is a cached entry object still a watch pixel? (object_cache_sweep)
static bool v2_watch_entry_live(struct object *entry, void *ud) {
    return v2_watch_by_id((voodoo2_t *)ud, object_entry_index(entry)) != NULL;
}

// The pixel set changed: pick the walker copy, drop dead entry objects, and
// once the last pixel is gone put back the backend the first add swapped out.
static void v2_watch_changed(voodoo2_t *v) {
    v2_raster_instruments_changed(v->raster);
    object_cache_sweep(&v->watch.entries, v2_watch_entry_live, v);
    if (v->tgt.n_watch == 0 && v->watch.restore[0]) {
        if (!v2_swap_raster(v, v->watch.restore))
            LOG_OBJ(v->dev->object, 0, "watch: could not put the %s backend back -- staying on the synchronous walker",
                    v->watch.restore);
        v->watch.restore[0] = '\0';
    }
}

// The card an entry or the container belongs to.
static voodoo2_t *watch_card(struct object *self) {
    return (voodoo2_t *)object_data(self);
}

// The card behind the `watch` view, whose entries are that view's children:
// the entry cache is parented to the view as it is reached (the view is the
// kind's declared view, card_view.h).
static voodoo2_t *watch_view(struct object *self) {
    voodoo2_t *v = watch_card(self);
    if (v)
        object_cache_set_parent(&v->watch.entries, self);
    return v;
}

static DEF_GETTER(watch_entry_attr_x) {
    v2_watch_px_t *w = watch_card(self) ? v2_watch_by_id(watch_card(self), object_entry_index(self)) : NULL;
    return w ? val_int(w->x) : val_err("watch entry removed");
}
static DEF_GETTER(watch_entry_attr_y) {
    v2_watch_px_t *w = watch_card(self) ? v2_watch_by_id(watch_card(self), object_entry_index(self)) : NULL;
    return w ? val_int(w->y) : val_err("watch entry removed");
}
static DEF_GETTER(watch_entry_attr_id) {
    return val_int(object_entry_index(self));
}
static DEF_GETTER(watch_entry_attr_hits) {
    voodoo2_t *v = watch_card(self);
    v2_watch_px_t *w = v ? v2_watch_by_id(v, object_entry_index(self)) : NULL;
    if (!w)
        return val_err("watch entry removed");
    v2_raster_sync(v->raster); // the walker counts (synchronous: a no-op)
    return val_uint(4, w->hits);
}
static DEF_METHOD(watch_entry_method_remove) {
    voodoo2_t *v = watch_card(self);
    int id = object_entry_index(self);
    v2_watch_px_t *w = v ? v2_watch_by_id(v, id) : NULL;
    if (!w)
        return val_err("watch entry #%d already removed", id);
    v2_raster_sync(v->raster);
    *w = v->tgt.watch[--v->tgt.n_watch]; // order is not observable
    v2_watch_changed(v); // frees this entry object: touch nothing after
    return val_none();
}

static const member_t watch_entry_members[] = {
    {.kind = MK_ATTR,
     .name = "x",
     .doc = "Screen pixel column watched",
     .attr = {.type = VK_INT, .get = watch_entry_attr_x}                                     },
    {.kind = MK_ATTR,
     .name = "y",
     .doc = "Screen pixel row watched",
     .attr = {.type = VK_INT, .get = watch_entry_attr_y}                                     },
    {.kind = MK_ATTR,
     .name = "hit_count",
     .doc = "Colour-buffer stores to this pixel since it was added",
     .attr = {.type = VK_UINT, .get = watch_entry_attr_hits}                                 },
    {.kind = MK_ATTR,
     .name = "id",
     .doc = "Stable identifier; survives the removal of other entries",
     .attr = {.type = VK_INT, .get = watch_entry_attr_id}                                    },
    {.kind = MK_METHOD,
     .name = "remove",
     .doc = "Stop watching this pixel",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = watch_entry_method_remove}},
};
static const class_desc_t v2_watch_entry_class = {
    .name = "watch_pixel",
    .doc = "One watched screen pixel",
    .members = watch_entry_members,
    .n_members = sizeof(watch_entry_members) / sizeof(watch_entry_members[0]),
};

static struct object *watch_entries_get(struct object *self, int index) {
    voodoo2_t *v = watch_view(self);
    if (!v || !v2_watch_by_id(v, index))
        return NULL;
    return object_cache_at(&v->watch.entries, index, v);
}
static int watch_entries_next(struct object *self, int prev_index) {
    voodoo2_t *v = watch_card(self);
    int best = -1;
    for (int i = 0; v && i < v->tgt.n_watch; i++)
        if (v->tgt.watch[i].id > prev_index && (best < 0 || v->tgt.watch[i].id < best))
            best = v->tgt.watch[i].id;
    return best;
}

// `card.watch.add x=320 y=240` -- watch one screen pixel; adding a pixel
// already watched returns its entry.
static DEF_METHOD(watch_method_add) {
    voodoo2_t *v = watch_view(self);
    if (!v)
        return val_err("watch.add: no card");
    int64_t x = argv[0].i, y = argv[1].i;
    if (x < 0 || y < 0 || x >= V2_SCANOUT_MAX_W || y >= V2_SCANOUT_MAX_H)
        return val_err("watch.add: (%lld,%lld) is off the largest screen (%ux%u)", (long long)x, (long long)y,
                       (unsigned)V2_SCANOUT_MAX_W, (unsigned)V2_SCANOUT_MAX_H);
    for (int i = 0; i < v->tgt.n_watch; i++)
        if (v->tgt.watch[i].x == x && v->tgt.watch[i].y == y)
            return val_obj(object_cache_at(&v->watch.entries, v->tgt.watch[i].id, v));
    if (v->tgt.n_watch >= V2_WATCH_MAX)
        return val_err("watch.add: at most %d pixels are watched at once", V2_WATCH_MAX);
    const char *backend = v2_raster_name(v->raster);
    if (strcmp(backend, "webgpu") == 0)
        return val_err("watch.add: the watch needs the synchronous walker, and the webgpu backend cannot be swapped "
                       "at run time -- boot with pci_option=\"raster=sw\"");
    if (strcmp(backend, "null") == 0)
        return val_err("watch.add: the null backend draws no triangles -- regs.raster = \"sw\" first");
    if (!v2_raster_is_walker(v->raster)) {
        // The thread backend: swap in the walker at a fence, put it back on the last removal
        snprintf(v->watch.restore, sizeof(v->watch.restore), "%s", backend);
        if (!v2_swap_raster(v, "sw")) {
            v->watch.restore[0] = '\0';
            return val_err("watch.add: could not switch to the synchronous walker");
        }
    }
    v2_watch_px_t *w = &v->tgt.watch[v->tgt.n_watch++];
    *w = (v2_watch_px_t){.x = (int32_t)x, .y = (int32_t)y, .id = v->watch.next_id++, .hits = 0};
    v2_raster_instruments_changed(v->raster);
    return val_obj(object_cache_at(&v->watch.entries, w->id, v));
}

static DEF_METHOD(watch_method_clear) {
    voodoo2_t *v = watch_view(self);
    if (!v)
        return val_err("watch.clear: no card");
    v2_raster_sync(v->raster);
    v->tgt.n_watch = 0;
    v2_watch_changed(v);
    return val_none();
}

static const arg_decl_t watch_add_args[] = {
    {.name = "x", .kind = VK_INT, .doc = "Screen pixel column"},
    {.name = "y", .kind = VK_INT, .doc = "Screen pixel row"   },
};

static const collection_desc_t v2_watch_entries = {
    .entry = &v2_watch_entry_class, .by_index = {.get = watch_entries_get, .next = watch_entries_next}
};

static const member_t watch_members[] = {
    {.kind = MK_METHOD,
     .name = "add",
     .examples = EXAMPLES("machine.board.pci_bridge[0].slot[1].card.watch.add x=320 y=240"),
     .doc = "Watch a screen pixel: log every colour-buffer store to it, the texels that shaded it and the pipe's "
            "stages, under voodoo2 at level 1; adding a watched pixel returns its entry", .method = {.result_doc = "the watch entry",
                .args = watch_add_args,
                .nargs = 2,
                .result = VK_OBJECT,
                .fn = watch_method_add}},
    {.kind = MK_METHOD,
     .name = "clear",
     .examples = EXAMPLES("machine.board.pci_bridge[0].slot[1].card.watch.clear"),
     .doc = "Stop watching every pixel",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = watch_method_clear}                                          },
    OBJ_ENTRIES(&v2_watch_entries, NULL),
};
static const class_desc_t v2_watch_class = {
    .name = "voodoo2_watch",
    .doc = "The pixel-provenance watch: logpoints on screen pixels; entries by id",
    .members = watch_members,
    .n_members = sizeof(watch_members) / sizeof(watch_members[0]),
};

// The card's views (card_view.h).
static const card_view_t v2_views[] = {
    {.name = "video", .cls = &v2_video_class, .label = "Video / Pass-through", .order = 20},
    {.name = "regs", .cls = &v2_regs_class, .label = "Registers", .order = 30, .advanced = true},
    {.name = "dac", .cls = &v2_dac_class, .label = "DAC (ICS5342)", .order = 40, .advanced = true},
    {.name = "watch", .cls = &v2_watch_class, .label = "Pixel watch", .order = 50, .advanced = true},
    {0},
};

// ============================================================
// Options, factory, and the card kind
// ============================================================

// One ADVERTISED option, the rasteriser (v2_options below).  The board
// memory is not a choice a user should have to make -- nothing needs the
// 8 MB board -- and neither are the rasteriser's other backends; they stay
// accepted through pci_option for the tests and the terminal:
// memory=8m|12m, raster=thread|sw|null, and the walker cross-check,
// xcheck=on|off (the soak run: every walker shortcut recomputed the long
// way, a mismatch logged and aborted on; off by default).

static bool v2_accepts_option(const char *key, const char *value) {
    if (strcmp(key, "memory") == 0)
        return strcmp(value, "8m") == 0 || strcmp(value, "12m") == 0;
    if (strcmp(key, "raster") == 0)
        return strcmp(value, "thread") == 0 || strcmp(value, "sw") == 0 || strcmp(value, "null") == 0;
    if (strcmp(key, "xcheck") == 0)
        return strcmp(value, "on") == 0 || strcmp(value, "off") == 0;
    return false;
}

// The one BAR face; the card rides beside the table at the mapping.
MEMORY_IFACE(v2_bar);

// The card's initialiser: the bus has allocated `dev` and its voodoo2_t and
// reset the header.  The WebGPU variant kind is built here too, with its
// raster=webgpu default merged into `opts` by the bus.
static int v2_init(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts) {
    (void)rom;
    voodoo2_t *v = (voodoo2_t *)dev->priv;
    v->dev = dev;
    v->cfg = cfg;

    const char *memory = slot_opts_option(opts, "memory");
    v->tex_size = (memory && strcmp(memory, "8m") == 0) ? V2_TMU_2MB : V2_TMU_4MB;
    v->fb_ram = (uint8_t *)calloc(1, V2_FB_SIZE);
    // Big-endian scanout raster for the display layer, sized for the
    // largest screen v2_screen_width / v2_screen_height report.
    v->scanout = (uint8_t *)calloc(1, (size_t)V2_SCANOUT_MAX_W * V2_SCANOUT_MAX_H * 4u);
    v->tex_ram[0] = (uint8_t *)calloc(1, v->tex_size);
    v->tex_ram[1] = (uint8_t *)calloc(1, v->tex_size);
    // The raster target points at the memories; the backend is the slot's
    // raster= option, else the kind's default.
    v->tgt.fb = v->fb_ram;
    v->tgt.tex[0] = v->tex_ram[0];
    v->tgt.tex[1] = v->tex_ram[1];
    // The debug instruments, this card's own: the walker cross-check
    // (pci_option xcheck=on), the producer decomposition (the voodoo2 log
    // category's level now), and the watch's entries (card.watch, none yet)
    const char *xcheck = slot_opts_option(opts, "xcheck");
    v->tgt.xcheck = xcheck && strcmp(xcheck, "on") == 0;
    v->watch.entries = (object_cache_t)OBJECT_CACHE(&v2_watch_entry_class, NULL);
    v->stats.on = LOG_ENABLED(V2_LOG_STATS);
    v->stats.run0 = v2_tsc();
    const char *raster = slot_opts_option(opts, "raster");
    v->raster = v2_raster_create(raster ? raster : V2_DEFAULT_RASTER, &v->tgt, v2_build_state, v);
    if (!v->fb_ram || !v->scanout || !v->tex_ram[0] || !v->tex_ram[1] || !v->raster) {
        v2_raster_destroy(v->raster);
        free(v->fb_ram);
        free(v->scanout);
        free(v->tex_ram[0]);
        free(v->tex_ram[1]);
        return -EINVAL;
    }

    v2_reset(dev, cfg);

    pci_bar_backing_iface(dev, 0, &v2_bar_iface, v);

    LOG(2, "seated in slot %d: 4 MB framebuffer + 2 x %u MB texture (%u MB board), raster backend %s", dev->slot_index,
        v->tex_size >> 20, (V2_FB_SIZE + 2u * v->tex_size) >> 20, v2_raster_name(v->raster));
    return 0;
}

// The WebGPU variant: the same card, rasterised by the host's GPU unless
// the boot document named a rasteriser itself.  Falls back to the exact
// thread backend at creation where no GPU worker attaches (a checkpoint
// restored without WebGPU, a native build), which regs.raster reports.
// Offered only where a WebGPU device exists (the page writes the answer
// before it reports ready, so no boot or catalog read precedes it);
// registered everywhere so the id resolves regardless.
static const pci_option_default_t v2_webgpu_defaults[] = {
    {"raster", "webgpu"},
    {NULL,     NULL    },
};

// The rasteriser is the one option a user is offered: the emulator's own
// (software) or the host GPU's, where the host has one.  WebGPU is a way of
// drawing the same card, not a second card (it used to be listed as one).
static const char *const v2_raster_values[] = {V2_DEFAULT_RASTER, "webgpu", NULL};
static const char *const v2_raster_labels[] = {"Software", "WebGPU", NULL};

// WebGPU is offered only where a WebGPU device exists.
static bool v2_raster_offered(const char *value) {
    return strcmp(value, "webgpu") != 0 || platform_gpu_available();
}

static const pci_card_option_t v2_options[] = {
    {.key = "raster",
     .label = "Rendering",
     .values = v2_raster_values,
     .labels = v2_raster_labels,
     .default_value = V2_DEFAULT_RASTER,
     .value_offered = v2_raster_offered},
    {.key = NULL},
};

const pci_card_kind_t voodoo2_kind = {
    .id = "voodoo2",
    .display_name = "3dfx Voodoo2",
    .attach = PCI_ATTACH_PCI,
    .requires_prom = false, // no expansion ROM exists for this card
    .card_class = "3d", // NOT "display" — a pass-through 3D card must
                        // never retire a machine's builtin-fallback video
    .passes_through_monitor = true,
    .monitors = NULL, // it drives a monitor, but it is not the machine's
                      // display device
    .ops = &v2_ops,
    .decl = &v2_decl,
    .priv_size = sizeof(voodoo2_t),
    .init = v2_init,
    .options = v2_options,
    .accepts_option = v2_accepts_option,
    .views = v2_views,
};

const pci_card_kind_t voodoo2_webgpu_kind = {
    .id = "voodoo2_webgpu",
    .class_name = "voodoo2",
    .display_name = "3dfx Voodoo2 (WebGPU)",
    .attach = PCI_ATTACH_PCI,
    .requires_prom = false,
    .card_class = "3d",
    .passes_through_monitor = true,
    .monitors = NULL,
    .views = v2_views,
    .offered = platform_gpu_available,
    .variant_of = "voodoo2", // its "Rendering: WebGPU" option
    .variant_defaults = v2_webgpu_defaults,
};
