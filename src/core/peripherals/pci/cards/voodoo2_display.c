// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// voodoo2_display.c
// The Voodoo2's display side: the ICS5342 DAC and its PLLs, the
// pass-through switch that hands the monitor to the 2D card, the gamma
// table, scanout into display_t, and the VBL.

#include "voodoo2_priv.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(voodoo2);

// The ICS5342 and its PLL
// ============================================================

void v2_dac_reset(voodoo2_t *v) {
    memset(v->dac_direct, 0, sizeof(v->dac_direct));
    v->dac_direct[DAC_REG_RMR] = 0xFFu; // read mask powers up all-ones
    memset(v->dac_pll, 0, sizeof(v->dac_pll));
    v->dac_pll[DAC_PLL_VCLK1][0] = DAC_PLL_VCLK1_M_RESET;
    v->dac_pll[DAC_PLL_VCLK7][0] = DAC_PLL_VCLK7_M_RESET;
    v->dac_pll[DAC_PLL_GCLK1][0] = DAC_PLL_GCLK1_M_RESET;
    // Only the M bytes above are detection-checked [3dfx-src]; the N/P
    // halves of the power-on values are not in our material, so they are
    // CHOSEN to make the unprogrammed clocks plausible (GCLK1 -> ~88 MHz
    // core; the driver reprograms GCLK0/VCLK0 before using either).
    v->dac_pll[DAC_PLL_VCLK1][1] = (1u << 5) | 4u;
    v->dac_pll[DAC_PLL_VCLK7][1] = (1u << 5) | 4u;
    v->dac_pll[DAC_PLL_GCLK1][1] = (2u << 5) | 3u;
    // Power-on clock routing: CLK1 (graphics) from GCLK1 [3dfx-src: the
    // driver programs GCLK0 and then CLEARS the select to switch over].
    v->dac_pll[DAC_PLL_CTRL][0] = 1u << 4;
    v->dac_pll_wr_addr = v->dac_pll_rd_addr = 0;
    v->dac_pll_wr_phase = v->dac_pll_rd_phase = 0;
    v->dac_read_latch = 0;
}

// One dacData write [V2 pp.75-76 §5.68]: data in [7:0], address in
// {13:12, 10:8}, bit 11 = read command.  A read parks its result in the
// latch that a remapped fbiInit2 read returns.
void v2_dac_access(voodoo2_t *v, uint32_t value) {
    uint32_t addr = ((value >> 8) & 7u) | ((value >> 9) & 0x18u);
    bool is_read = (value >> 11) & 1u;
    if (is_read) {
        uint8_t data = 0;
        switch (addr) {
        case DAC_REG_RMR:
            data = v->dac_direct[DAC_REG_RMR];
            break;
        case DAC_REG_PLL_DATA:
            // Reads walk M then P<<5|N and toggle; a PLL_RD write resets
            // the phase.  This is the ICS detection path: GCLK1/VCLK1/
            // VCLK7's power-on M values are the signature.  [3dfx-src]
            data = v->dac_pll[v->dac_pll_rd_addr][v->dac_pll_rd_phase & 1u];
            v->dac_pll_rd_phase ^= 1u;
            break;
        default:
            data = (addr < 8u) ? v->dac_direct[addr] : 0;
            break;
        }
        v->dac_read_latch = data;
        return;
    }
    uint8_t data = value & 0xFFu;
    switch (addr) {
    case DAC_REG_PLL_WR:
        v->dac_pll_wr_addr = data & 0xFu;
        v->dac_pll_wr_phase = 0;
        break;
    case DAC_REG_PLL_RD:
        v->dac_pll_rd_addr = data & 0xFu;
        v->dac_pll_rd_phase = 0;
        break;
    case DAC_REG_PLL_DATA:
        v->dac_pll[v->dac_pll_wr_addr][v->dac_pll_wr_phase & 1u] = data;
        v->dac_pll_wr_phase ^= 1u;
        break;
    case DAC_REG_WMA:
        // Also resets the AT&T/TI back-door state machine — which this
        // model does not carry, because RMR reads return the read mask
        // and their manufacturer-ID compares therefore fail (the
        // "answer one family exactly" rule).
        v->dac_direct[DAC_REG_WMA] = data;
        break;
    default:
        if (addr < 8u)
            v->dac_direct[addr] = data;
        break;
    }
}

// PLL output frequency in kHz: Fout = Fref x (M+2) / (2^P x (N+2)),
// Fref = 14.318 MHz [ICS5342 as programmed by 3dfx-src].
static uint32_t v2_pll_khz(const voodoo2_t *v, int pll_index) {
    uint32_t m = v->dac_pll[pll_index][0];
    uint32_t pn = v->dac_pll[pll_index][1];
    uint32_t p = pn >> 5, n = pn & 0x1Fu;
    return (uint32_t)(14318ull * (m + 2u) / ((1ull << p) * (n + 2u)));
}

uint32_t v2_video_pll_khz(const voodoo2_t *v) {
    // CLK0 (video) selects VCLK0-7 by the PLL control register's low bits.
    return v2_pll_khz(v, v->dac_pll[DAC_PLL_CTRL][0] & 7u);
}

uint32_t v2_graphics_pll_khz(const voodoo2_t *v) {
    // CLK1 (graphics): control bit 4 set selects GCLK1, clear GCLK0.
    return v2_pll_khz(v, (v->dac_pll[DAC_PLL_CTRL][0] & 0x10u) ? DAC_PLL_GCLK1 : DAC_PLL_GCLK0);
}

// ============================================================
// The pass-through switch and the display face (milestone 3d)
// ============================================================

static uint32_t v2_screen_width(const voodoo2_t *v) {
    // videoDimensions packs (x-1) in the low field [V2 §5.47].
    uint32_t w = (v->reg[R_VIDEODIM] & 0x7FFu) + 1u;
    return (w > 1u && w <= V2_SCANOUT_MAX_W) ? w : 640u;
}

// Does the card drive the monitor this frame?  fbiInit0[0] is the
// vga_pass/vga_pass_n control (V2 p.67 §5.52); fbiInit6[29:28] can
// override the pin outright on Voodoo2 (V2 p.73).  A card in video
// reset, or with software blanking set (fbiInit1[12], which DEFAULTS to
// blank), or with its output enables tristated (fbiInit1[16:13]), is
// not driving anything whatever the pass-through bit says.
//
// Convention: 1 = the Voodoo drives the monitor.  The single bit drives
// two complementary pins, so a convention has to be chosen; this is the
// driver's (sstfb calls the bit DIS_VGA_PASSTHROUGH and SETS it to take
// the display).  The fbiInit6 override maps accordingly: forcing
// vga_pass_n low (2) drives, forcing it high (3) passes through.
bool v2_drives_monitor(const voodoo2_t *v) {
    uint32_t ovr = (v->reg[R_FBIINIT6] >> 28) & 3u;
    if (ovr == 2u)
        return true;
    if (ovr == 3u)
        return false;
    if (!(v->reg[R_FBIINIT0] & FBIINIT0_VGA_PASS))
        return false;
    if (v->reg[R_FBIINIT1] & FBIINIT1_VIDEO_RESET)
        return false;
    if (v->reg[R_FBIINIT1] & FBIINIT1_SW_BLANK)
        return false;
    if ((v->reg[R_FBIINIT1] & FBIINIT1_OUT_ENABLES) != FBIINIT1_OUT_ENABLES)
        return false;
    return true;
}

// Re-derive the descriptor and convert the displayed buffer into the
// big-endian scanout raster the display layer consumes, through the
// gamma CLUT — Quake visibly gammas (Glide loads a 1.3 ramp at
// grSstWinOpen), which is exactly the trigger the old identity-scanout
// simplification was documented to wait for.

// Rebuild the 256-entry per-channel gamma ramp from the 33 CLUT
// entries: entry k anchors input k*8, and the hardware linearly
// interpolates the 8 steps to the next entry [Glide-src init/gamma.c
// — "SST-1 performs linear interpolation between each gamma table
// entry"].  The interpolation ROUNDING is not in our material; chosen
// as (delta*frac + 4) >> 3, which reproduces an identity table exactly
// on every segment but the last (whose top entry is 8-bit-clamped on
// real silicon too — the vendor source's own "BUG Fix" comment fights
// the same corner).
//
// A segment that DESCENDS is clamped flat.  The spec requires the table
// to be monotonically increasing (p.75) and says nothing about one that
// is not; Quake's table writes entry 32 as 0 (its 256-entry source read
// one past its end), and interpolating 248 towards 0 sent every
// saturated channel — explosion cores, flames, fullbright particles —
// to 31: white came out blue.  No Voodoo2 owner saw blue explosions, so
// whatever the silicon does with a bad top entry, it is not that;
// holding the segment at its lower entry is the least-surprising
// reading of "monotonic".  Divergence 10.
void v2_gamma_rebuild(voodoo2_t *v) {
    for (int ch = 0; ch < 3; ch++) {
        int sh = 16 - 8 * ch;
        for (int i = 0; i < 256; i++) {
            int k = i >> 3, f = i & 7;
            int e0 = (int)((v->clut[k] >> sh) & 0xFFu);
            int e1 = (int)((v->clut[k + 1] >> sh) & 0xFFu);
            if (e1 < e0)
                e1 = e0;
            int out = e0 + (((e1 - e0) * f + 4) >> 3);
            v->gamma_lut[ch][i] = (uint8_t)(out < 0 ? 0 : (out > 255 ? 255 : out));
        }
    }
    v->clut_dirty = false;
}

// Is the CLUT applied to the 16-bit video output?  The chip's gate is
// fbiInit5[22], "Enable gamma correction for 16-bit video output" [V2
// §5.57 p.71]; Glide's default fbiInit5 sets it.
bool v2_gamma_on(const voodoo2_t *v) {
    return (v->reg[R_FBIINIT5] >> 22) & 1u;
}

// Hand the gamma ramp to the WebGPU takeover (a no-op elsewhere): the
// interpolated CLUT while the gate is on, identity otherwise
// — the same bypass rule the scanout conversion applies.
void v2_push_gamma(voodoo2_t *v) {
    if (v->clut_dirty)
        v2_gamma_rebuild(v);
    if (v2_gamma_on(v)) {
        v2_raster_gamma(v->raster, (const uint8_t(*)[256])v->gamma_lut);
        return;
    }
    // The identity ramp, built once.
    static uint8_t identity[3][256];
    static bool identity_ready;
    if (!identity_ready) {
        for (int ch = 0; ch < 3; ch++)
            for (int i = 0; i < 256; i++)
                identity[ch][i] = (uint8_t)i;
        identity_ready = true;
    }
    v2_raster_gamma(v->raster, (const uint8_t(*)[256])identity);
}

// Convert the displayed buffer into the scanout raster (the walker-mode
// frame, and the screenshot path under the takeover).
static void v2_display_convert(voodoo2_t *v) {
    uint32_t w = v2_screen_width(v), h = v2_screen_height(v);
    if (v->clut_dirty)
        v2_gamma_rebuild(v);
    bool gamma = v2_gamma_on(v);
    // Scanout reads the framebuffer: the once-per-frame fence that
    // bounds how far a threaded backend may lag; under the takeover,
    // the readback of the displayed buffer.
    uint32_t stride = v2_tiles_in_x(v) * 32u * 2u;
    v2_raster_sync_fb(v->raster, v2_buffer_addr(v, 0u, 0u, 0u), h * stride, false);
    for (uint32_t y = 0; y < h; y++) {
        uint32_t src = v2_buffer_addr(v, 0u, 0u, y); // front = displayed
        uint8_t *dst = v->scanout + (size_t)y * w * 4u;
        for (uint32_t x = 0; x < w; x++) {
            // Little-endian card domain -> 5-6-5 -> 8-8-8.
            uint32_t at = (src + 2u * x) & (V2_FB_SIZE - 1u);
            uint32_t px = (uint32_t)v->fb_ram[at] | ((uint32_t)v->fb_ram[(at + 1u) & (V2_FB_SIZE - 1u)] << 8);
            uint32_t r5 = (px >> 11) & 0x1Fu, g6 = (px >> 5) & 0x3Fu, b5 = px & 0x1Fu;
            uint8_t r8 = display_expand5(r5);
            uint8_t g8 = display_expand6(g6);
            uint8_t b8 = display_expand5(b5);
            if (gamma) {
                r8 = v->gamma_lut[0][r8];
                g8 = v->gamma_lut[1][g8];
                b8 = v->gamma_lut[2][b8];
            }
            dst[4 * x] = 0;
            dst[4 * x + 1] = r8;
            dst[4 * x + 2] = g8;
            dst[4 * x + 3] = b8;
        }
    }
    display_mark_dirty(&v->display);
}

// The display's on-demand pixel sync (display_t.sync_pixels): a
// screenshot or checksum under the takeover reads the GPU back first.
static void v2_display_sync_pixels(void *ctx) {
    voodoo2_t *v = (voodoo2_t *)ctx;
    if (v->driving && v->display.presented_externally)
        v2_display_convert(v);
}

void v2_display_update(voodoo2_t *v) {
    uint32_t w = v2_screen_width(v), h = v2_screen_height(v);
    if (v->display.width != w || v->display.height != h || v->display.stride != w * 4u) {
        v->display.width = w;
        v->display.height = h;
        v->display.stride = w * 4u;
        v->display.shape_dirty = true;
    }
    // The DAC's output is 8 bits per channel AFTER the gamma CLUT, so
    // the display face is 32 bpp: 5-6-5 from the framebuffer, expanded
    // with the same replication rule the debug layer uses, then pushed
    // through the interpolated ramp.  While fbiInit5[22] is clear the
    // ramp is bypassed (v2_gamma_on), which keeps a non-gamma client's
    // output bit-identical to the plain 5-6-5 face.
    v->display.format = PIXEL_32BPP_XRGB;
    v->display.bits = v->scanout;
    v->display.clut = NULL;
    v->display.clut_len = 0;
    v->display.crt_response = NULL;
    v->display.sync_pixels = v2_display_sync_pixels;
    v->display.sync_ctx = v;
    if (v->clut_dirty)
        v2_push_gamma(v); // rebuilds gamma_lut, and the GPU gets the ramp
    // Under the WebGPU takeover the GPU presents the frame itself: the
    // scanout is not converted per frame (no fence, no pixel work on
    // this thread) and the renderer skips its upload.
    v->display.presented_externally = v2_raster_presents(v->raster);
    if (v->display.presented_externally)
        return;
    v2_display_convert(v);
}

// The pass-through contract: re-resolved every frame by
// pci_connected_display_card(), which calls this as its test.  Returning
// NULL yields the monitor to the 2D card; the ONE obligation on the
// card is to flag shape_dirty on BOTH edges of the switch, because two
// sources of different geometry share one screen texture.
display_t *v2_display(pci_device_t *dev) {
    voodoo2_t *v = (voodoo2_t *)dev->priv;
    bool drives = v2_drives_monitor(v);
    if (drives != v->driving) {
        v->driving = drives;
        v->display.shape_dirty = true;
        // The takeover's engagement rule: GPU mode from the edge
        // where the card drives the monitor to the edge where it stops,
        // reading the GPU's pixels back into the shadow on the way out.
        v2_raster_engage(v->raster, drives, false);
        if (drives) {
            v2_push_gamma(v);
            v2_display_update(v);
        } else {
            v->display.presented_externally = false;
        }
    }
    return drives ? &v->display : NULL;
}

// Per-frame housekeeping while driving: retire due swaps and re-convert
// the scanout (the guest may have drawn into the displayed buffer at
// any time, so the raster is re-presented each frame).
void v2_on_vbl(pci_device_t *dev, config_t *cfg) {
    (void)cfg;
    voodoo2_t *v = (voodoo2_t *)dev->priv;
    if (v->driving) {
        // The takeover presents the displayed buffer itself; the
        // conversion below then sees presented_externally and returns.
        if (!v->gpu_no_present)
            v2_raster_present(v->raster, v2_buffer_addr(v, 0u, 0u, 0u));
        v2_display_update(v);
    }
}

// ============================================================
