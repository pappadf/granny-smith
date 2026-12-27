// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// civic.c
// CIVIC + Sebastian + clock-synthesizer model — see civic.h.
//
// Model shape:
//   * every CIVIC longword slot ($000..$6FF, stride 4) stores ONE bit; the
//     serial protocol (LSB ascending on write, MSB descending on read) and
//     the five direct longword pokes both reduce to slot reads/writes
//   * computed slots: VBLInt (live flag), VDCInt (constant 1 = idle,
//     active-low), SyncClr (reads inverted), ReadSense (monitor sense),
//     CntTest (side-effect-free settle delay, reads 0), CurLine (0)
//   * monitor sense: the strapped monitor's code (Hi-Res 640x480 = 6) — a
//     line reads low when the monitor ties it low (code bit 0) or the host
//     drives it: Sense2 = 1 pulls A, Sense1 = 1 pulls B, Sense0 = 0 pulls C
//     (the idle pattern is Sense0 = 1); the same static answer serves the
//     ROM's extended tie-matrix probe
//   * VBL: a scheduler event at the strapped monitor's refresh (66.67 Hz for
//     the Hi-Res); while the timing generator is on it latches VBLInt, and
//     with VBLEnb set it asserts PSC-VIA2 SInt bit 6 (active low) — the ack
//     is the driver's VBLClr 0-then-1 dance
//   * display: geometry fixed by the Hi-Res mode (640x480); depth from
//     Sebastian's PCBR depth code; sub-8bpp CLUT entries live at the
//     documented start/skip positions inside the 256-entry bank

#include "civic.h"
#include "display_class.h"
#include "display_ramdac.h"
#include "display_timing.h"

#include "av.h"
#include "psc.h"
#include "vdc.h"

#include "check_facts.h"
#include "checkpoint.h"
#include "cpu.h"
#include "log.h"
#include "machine_build.h"
#include "memory.h"
#include "mmu.h"
#include "scheduler.h"
#include "system.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(civic, .role = "display");

// CIVIC longword-slot indices (hardware byte offset >> 2).
#define SLOT_VBLINT    (0x000u >> 2)
#define SLOT_ENABLE    (0x004u >> 2)
#define SLOT_VDCINT    (0x008u >> 2)
#define SLOT_VDCCLR    (0x00Cu >> 2) // VDC field-int ack: write 0 then 1
#define SLOT_VDCENB    (0x010u >> 2) // VDC field-interrupt enable
#define SLOT_VIDINSIZE (0x014u >> 2) // video-in row stride: 0 = 1024, 1 = 1536
#define SLOT_VDCCLK    (0x018u >> 2) // VDC clock gate: 1 = clock OFF
#define SLOT_BUSSIZE   (0x04Cu >> 2) // 0 = 32-bit (video-in shares the bus)
#define SLOT_SYNCCLR   (0x06Cu >> 2)
#define SLOT_SENSE0    (0x05Cu >> 2) // drives line C
#define SLOT_SENSE1    (0x060u >> 2) // drives line B
#define SLOT_SENSE2    (0x064u >> 2) // drives line A
#define SLOT_RDSENSE0  (0x080u >> 2) // ReadSense bits 0-2 (LSB first)
#define SLOT_RDSENSE2  (0x088u >> 2)
#define SLOT_ROWWORDS  (0x08Cu >> 2) // 8 bits
#define SLOT_BASEADDR  (0x0C0u >> 2) // 9 bits
#define SLOT_VBLENB    (0x110u >> 2)
#define SLOT_VBLCLR    (0x120u >> 2)
#define SLOT_CNTTEST   (0x140u >> 2) // 12 bits, settle-delay reads
#define SLOT_VINHAL    (0x1C0u >> 2) // 12 bits, video-in H active start
#define SLOT_VINHFP    (0x240u >> 2) // 12 bits, video-in H front porch
#define SLOT_HAL       (0x380u >> 2) // 12 bits, graphics H active start
#define SLOT_VAL       (0x580u >> 2) // 12 bits, graphics V active start
#define SLOT_VINVAL    (0x5C0u >> 2) // 12 bits, video-in V active start
#define SLOT_VINVFP    (0x600u >> 2) // 12 bits, video-in V front porch
#define SLOT_CURLINE   (0x6C0u >> 2) // 12 bits, R/O
#define AV_CIVIC_SLOTS (0x700u >> 2)

// The frame cadence is the strapped monitor's vertical refresh (CIVIC's
// timing generator is not programmed from a mode line here); with nothing
// connected it falls back to the machine's 60.15 Hz retrace rate.  On this
// family that 60.15 Hz tick is a separate source (VIA1 CA1, PSC L6 bit 0).
static uint64_t civic_frame_ns(const av_civic_t *cv);

struct av_civic {
    // --- plain data (checkpointed up to the first pointer field) ---
    uint8_t slot[AV_CIVIC_SLOTS]; // one stored bit per longword slot
    bool vbl_flag; // VBLInt latch
    bool vbl_armed; // VBLClr wrote 1 after 0 (re-armed)
    bool vdc_flag; // VDCInt latch (reads inverted — active low)
    bool vdc_armed; // VDCClr wrote 1 after 0 (re-armed)
    rgba8_t clut[2][256]; // Sebastian CLUT banks (graphics, video-in)
    ramdac_seq_t seb; // CLUT address register and the phase within the R,G,B,A quad
    uint8_t seb_pcbr; // Pixel Bus Control Register
    uint8_t clk_reg[3]; // Endeavor M/N/Clk latches
    // Out of /RESET the timing generator has sync off: VRAM is not scanned
    // until the ROM writes Enable = 1 (av_civic_reset).
    bool blanked;

    // --- pointers and construction parameters (not checkpointed) ---
    config_t *cfg;
    uint32_t vram_fitted; // the graphics VRAM the board carries (1 or 2 MB; civic.h)
    sched_event_t ev_frame; // its event types (scheduler handles)
    // Peers (av_civic_connect): the PSC its slot line (VBL, VDC field) is a
    // source of, and the digitizer its VDCClk gate clocks.
    av_psc_t *psc;
    av_vdc_t *vdc;
    // The monitor strapped on the sense lines (the build's built-in
    // monitor): 6 = Hi-Res 640x480, 7 = nothing connected.
    uint8_t sense;
    uint64_t frame_ns; // the frame period, from the strapped monitor (civic_frame_ns)
    uint8_t *vram; // 2 MB, host-owned
    uint8_t *compose; // 640x480 XRGB scanout while the video-in overlay is on
    display_t display;
    // machine.video -- the framebuffer node every display source exposes
    // (display_class.h).
    display_fb_node_t fb_node;
    struct object *video_node;
    rgba8_t disp_clut[256]; // derived CLUT the display consumes
    memory_interface_t lo_iface; // the $50036000 register alias
};

// ============================================================
// Monitor sense
// ============================================================
// Line i (0 = C, 1 = B, 2 = A) reads LOW when the static monitor code has
// the bit clear or the host drives the line.  The ROM's patterns fix the
// polarity: idle is Sense2/1/0 = 0/0/1, drive A = 1/0/1, drive B = 0/1/1,
// drive C = 0/0/0 -- so Sense2 = 1 and Sense1 = 1 pull A and B, and
// Sense0 = 0 pulls C.  ReadSense returns the three line states as bits
// 0-2 — the idle read of a Hi-Res monitor yields the indexed code 6.
static uint8_t civic_sense_lines(av_civic_t *cv) {
    uint8_t drive = (uint8_t)((cv->slot[SLOT_SENSE0] ? 0 : 1u) | (cv->slot[SLOT_SENSE1] ? 2u : 0) |
                              (cv->slot[SLOT_SENSE2] ? 4u : 0));
    uint8_t lines = 0;
    for (int i = 0; i < 3; i++) {
        bool monitor_low = !(cv->sense & (1u << i));
        bool host_low = (drive & (1u << i)) != 0;
        lines |= (uint8_t)((monitor_low || host_low ? 0u : 1u) << i);
    }
    return lines;
}

// ============================================================
// Display derivation
// ============================================================

// Assemble a multi-bit logical register from its slots (LSB at lowest).
static uint32_t civic_get(av_civic_t *cv, uint32_t slot0, int width) {
    uint32_t v = 0;
    for (int i = width - 1; i >= 0; i--)
        v = (v << 1) | (cv->slot[slot0 + (uint32_t)i] & 1u);
    return v;
}

// Rebuild the derived display CLUT for the current depth: sub-8bpp modes
// keep their entries at start + i*skip inside the graphics bank; 8 bpp is
// identity.
static void civic_update_disp_clut(av_civic_t *cv) {
    int code = cv->seb_pcbr & 7;
    int depth = 1 << code; // 1,2,4,8 bpp use the CLUT
    if (depth > 8)
        return;
    int entries = 1 << depth;
    int skip = 256 / entries;
    int start = skip - 1;
    for (int i = 0; i < entries; i++) {
        rgba8_t e = cv->clut[0][(start + i * skip) & 0xFF];
        e.a = 255;
        cv->disp_clut[i] = e;
    }
    cv->display.clut_dirty = true;
}

// ============================================================
// Video-in overlay compositing
// ============================================================
// With fCivicVidInEnb (bit 4) + fCivicVidInOvly (bit 7) set in Sebastian's
// PCBR, the scanout shows the video-in buffer inside the window CIVIC's
// VInHAL/VInHFP/VInVAL/VInVFP registers place over the graphics raster.
// The model composes both planes into a 32-bpp XRGB buffer once per frame
// and points the display at it while the overlay is on.
//
// Approximations, documented in docs/internals/machines/av/vdc.md: the window wins
// unconditionally inside its rect (the vdTypeKey key-colour gating that
// clips video against overlapping windows is untraced), and VInDoubleLine's
// capture-side line doubling is not modelled (the shipping driver's geometry
// is 1:1, verified live).

static bool civic_overlay_active(av_civic_t *cv) {
    return (cv->seb_pcbr & 0x90) == 0x90; // fCivicVidInEnb + fCivicVidInOvly
}

// 5-bit colour component to 8 bits (v * 255 / 31), for the 1-5-5-5 pixels.
static uint8_t k5to8[32];

static void civic_init_5to8(void) {
    for (int v = 0; v < 32; v++)
        k5to8[v] = (uint8_t)(v * 255 / 31);
}

// One row of the graphics plane into `out` (XRGB, `width` pixels), the depth
// decided once per row rather than per pixel.
static void civic_gr_row(const av_civic_t *cv, const uint8_t *src, int code, uint32_t width, uint8_t *out) {
    if (code <= 3) { // 1/2/4/8 bpp through the derived CLUT
        unsigned bpp = 1u << code, per = 8u / bpp, mask = (1u << bpp) - 1u;
        for (uint32_t x = 0; x < width; x += per) {
            uint8_t byte = src[x / per];
            for (unsigned k = 0; k < per && x + k < width; k++) {
                rgba8_t e = cv->disp_clut[(byte >> (8u - bpp * (k + 1u))) & mask];
                uint8_t *o = out + (size_t)(x + k) * 4;
                o[0] = 0;
                o[1] = e.r;
                o[2] = e.g;
                o[3] = e.b;
            }
        }
    } else if (code == 4) { // 16 bpp 1-5-5-5, big-endian
        for (uint32_t x = 0; x < width; x++) {
            uint16_t v = RD_BE16(src + (size_t)x * 2);
            uint8_t *o = out + (size_t)x * 4;
            o[0] = 0;
            o[1] = k5to8[(v >> 10) & 31];
            o[2] = k5to8[(v >> 5) & 31];
            o[3] = k5to8[v & 31];
        }
    } else { // 32 bpp XRGB
        for (uint32_t x = 0; x < width; x++) {
            const uint8_t *p = src + (size_t)x * 4;
            uint8_t *o = out + (size_t)x * 4;
            o[0] = 0;
            o[1] = p[1];
            o[2] = p[2];
            o[3] = p[3];
        }
    }
}

// Rebuild the composed frame: graphics underlay + the video-in window,
// converted a row at a time with the window clipped per row.
static void civic_compose(av_civic_t *cv) {
    if (!cv->compose || cv->blanked)
        return; // held blanked, `compose` is serving as the black raster
    int code = cv->seb_pcbr & 7;
    if (code > 5)
        code = 5;
    uint32_t bpp = 1u << code;
    uint32_t width = cv->display.width, height = cv->display.height;
    uint32_t gr_stride = civic_get(cv, SLOT_ROWWORDS, 8) * 32u;
    if (gr_stride < width * bpp / 8u)
        gr_stride = width * bpp / 8u;
    // Nine bits, not eight.  See civic_update_display for why the mask went.
    uint32_t gr_off = ((civic_get(cv, SLOT_BASEADDR, 9)) << 5) % cv->vram_fitted;
    // The same discipline as the non-overlay scanout: a guest-programmed
    // stride the VRAM cannot back for every row draws no underlay (black)
    // rather than reading past the store.
    const uint8_t *gr = NULL;
    if ((uint64_t)gr_off + (uint64_t)gr_stride * height <= cv->vram_fitted)
        gr = cv->vram + gr_off;

    // The window rect, inverted from the driver's programming:
    // 16 bpp video-in: VInHAL = HAL + left - 1; 8 bpp video-in with <=8 bpp
    // graphics halves the horizontal units.  Vertical is progressive on the
    // modelled Hi-Res monitor: VInVAL = VAL + (top << 1).
    bool vi16 = (cv->seb_pcbr & 0x08) != 0;
    int hal = (int)civic_get(cv, SLOT_HAL, 12), val = (int)civic_get(cv, SLOT_VAL, 12);
    int left = (int)civic_get(cv, SLOT_VINHAL, 12) - hal + 1;
    int right = (int)civic_get(cv, SLOT_VINHFP, 12) - hal + 1;
    if (!vi16 && code <= 3) {
        left <<= 1;
        right <<= 1;
    }
    int top = ((int)civic_get(cv, SLOT_VINVAL, 12) - val) >> 1;
    int bottom = ((int)civic_get(cv, SLOT_VINVFP, 12) - val) >> 1;
    uint32_t vid_stride = cv->slot[SLOT_VIDINSIZE] ? 1536u : 1024u;
    // The window's columns on screen.
    int x0 = left < 0 ? 0 : left;
    int x1 = right > (int)width ? (int)width : right;

    for (int y = 0; y < (int)height; y++) {
        uint8_t *row = cv->compose + (size_t)y * width * 4;
        if (gr)
            civic_gr_row(cv, gr + (size_t)y * gr_stride, code, width, row);
        else
            memset(row, 0, (size_t)width * 4);
        if (y < top || y >= bottom || x0 >= x1)
            continue;
        uint32_t voff = 0x100800u + (uint32_t)(y - top) * vid_stride;
        if (voff + (vi16 ? (uint32_t)(right - left) * 2u : (uint32_t)(right - left)) > AV_CIVIC_VRAM_SIZE)
            continue;
        const uint8_t *vsrc = cv->vram + voff;
        for (int x = x0; x < x1; x++) {
            uint8_t *out = row + (size_t)x * 4;
            if (vi16) { // 1-5-5-5 from the capture buffer
                uint16_t v = RD_BE16(vsrc + (size_t)(x - left) * 2);
                out[1] = k5to8[(v >> 10) & 31];
                out[2] = k5to8[(v >> 5) & 31];
                out[3] = k5to8[v & 31];
            } else { // 8-bit greyscale capture
                uint8_t v = vsrc[x - left];
                out[1] = v;
                out[2] = v;
                out[3] = v;
            }
        }
    }
}

// Re-derive the display descriptor from the live registers.
//
// stride comes from RowWords, NOT from width*bpp/8: the VRAM row pitch is
// quantised well above the visible row.  PrimaryInit paints
// `cvpRowWords << 3` LONGWORDS per row, so the pitch is RowWords * 32
// bytes — 1024 at the Hi-Res 8 bpp setting, which is
// exactly what the booted System reports in ScreenRow.  Deriving it from
// the visible width instead renders 1024-byte rows at a 640-byte pitch and
// shears the picture into bands.
//
// width/height stay the mode constants.  They are not free parameters: the
// sense model answers "Hi-Res" (indexed code 6), which is what makes the
// ROM select this 640x480 mode and program these timings.  The vertical
// timing independently confirms the height — (VFP - VAL) / 2 half-lines =
// (1042 - 82) / 2 = 480 — but the horizontal count's units change with the
// pixel clock between depths, so the timing values are best treated as
// opaque per-mode signatures.
static void civic_update_display(av_civic_t *cv) {
    static const pixel_format_t fmt_by_code[6] = {
        PIXEL_1BPP_MSB, PIXEL_2BPP_MSB, PIXEL_4BPP_MSB, PIXEL_8BPP, PIXEL_16BPP_555, PIXEL_32BPP_XRGB,
    };
    int code = cv->seb_pcbr & 7;
    if (code > 5)
        code = 5;
    uint32_t bpp = 1u << code;
    // CIVIC's timing generator is not programmed with a mode line in this
    // model; the raster is whatever the attached monitor's sense code means,
    // which is the same table every other part reads rather than a literal
    // here.
    const display_timing_t *timing = display_timing_for_sense(cv->sense);
    uint32_t width = timing ? timing->width : 640;
    uint32_t height = timing ? timing->height : 480;
    uint32_t row_words = civic_get(cv, SLOT_ROWWORDS, 8);
    uint32_t stride = row_words * 32u;
    // Before the ROM programs RowWords there is no row pitch at all; fall
    // back to the packed width so the descriptor stays self-consistent.
    if (stride < width * bpp / 8u)
        stride = width * bpp / 8u;
    // BaseAddr is NINE slots wide -- the declaration says so, and the write
    // path decodes nine of them (`slot < SLOT_BASEADDR + 9`).  The `& 0xFFu`
    // that used to be here threw bit 8 away, capping the scan base at
    // 255 << 5 = 8,160 instead of 511 << 5 = 16,352, so a driver that
    // double-buffers by flipping the high bit scanned the wrong half
    // The width and the mask could not both be right.
    //
    // Dropping it is safe because the descriptor is decided against the store
    // below rather than assumed to fit.
    uint32_t base = civic_get(cv, SLOT_BASEADDR, 9) << 5;

    display_t *d = &cv->display;
    pixel_format_t fmt = fmt_by_code[code];
    uint8_t *bits = cv->vram; // the graphics plane; the offset is applied below
    const rgba8_t *clut = (bpp <= 8) ? cv->disp_clut : NULL;
    uint32_t clut_len = (bpp <= 8) ? (1u << bpp) : 0;

    if (cv->blanked) {
        // Held blanked after /RESET: a 1 bpp raster, whose black does not
        // depend on the CLUT the guest left behind (an 8 bpp fill of 0 is
        // the Mac CLUT's white).
        fmt = PIXEL_1BPP_MSB;
        stride = width / 8u;
        clut = NULL;
        clut_len = 0;
    } else if (civic_overlay_active(cv) && cv->compose) {
        // While the video-in overlay is on, scan out the composed XRGB frame
        // instead of the raw graphics plane (civic_compose refreshes it).
        fmt = PIXEL_32BPP_XRGB;
        bits = cv->compose;
        stride = width * 4;
        clut = NULL;
        clut_len = 0;
    }

    bool shape_changed = d->format != fmt || d->stride != stride || d->width != width;
    d->format = fmt;
    if (bits == cv->compose) {
        // The composed overlay frame: this buffer is sized by civic_compose
        // itself and its stride is width*4 by construction, so there is no
        // guest-programmed geometry to check here.
        d->width = width;
        d->height = height;
        d->stride = stride;
        d->bits = bits;
    } else {
        // The graphics plane, addressed by guest registers.  `base` was masked
        // into range but `stride` -- row_words * 32, from an 8-bit register --
        // never was, and nothing compared base + stride*height against the
        // store.  Decide them together; a descriptor the VRAM
        // cannot back scans nothing rather than reading past the end.
        // Held blanked after /RESET, VRAM is refused and the idle overlay
        // buffer (640x480x4, room for the 1 bpp raster) scans as black.
        uint32_t off = base % cv->vram_fitted;
        if (cv->blanked)
            display_set_scanout(d, NULL, cv->vram_fitted, off, stride, width, height, cv->compose, 640u * 480u * 4u);
        else
            display_set_scanout(d, cv->vram, cv->vram_fitted, off, stride, width, height, NULL, 0);
    }
    d->clut = clut;
    d->clut_len = clut_len;
    if (shape_changed)
        d->shape_dirty = true;
    civic_update_disp_clut(cv);
}

// ============================================================
// VBL + VDC field interrupts
// ============================================================
// Both share PSC-VIA2 slot-int bit 6: the guest disambiguates through the
// Slot Manager queue (CIVIC's handler checks VBLInt, the vdig's checks
// VDCInt), so the line is the OR of the two latches with independent acks.

// VBLEnb gates the slot line, not the VBLInt flag: the video driver
// disables its interrupt by clearing VBLEnb and then still waits on VBLInt
// (around every CLUT and depth change) with no exit.
static void civic_update_slot_line(av_civic_t *cv) {
    av_psc_slot_source(cv->psc, AV_PSC_SINT_VBL, (cv->vbl_flag && cv->slot[SLOT_VBLENB]) || cv->vdc_flag);
}

static void civic_set_vbl(av_civic_t *cv, bool active) {
    cv->vbl_flag = active;
    civic_update_slot_line(cv);
}

static void civic_frame_event(void *source, uint64_t data) {
    (void)data;
    av_civic_t *cv = (av_civic_t *)source;
    if (cv->slot[SLOT_ENABLE] && cv->vbl_armed)
        civic_set_vbl(cv, true);
    // Refresh the composed overlay frame while video-in is being shown.
    if (civic_overlay_active(cv)) {
        civic_compose(cv);
        display_mark_dirty(&cv->display); // the composed frame is the card's own
    }
    scheduler_new_cpu_event(cv->cfg->scheduler, cv->ev_frame, 0, 0, civic_frame_ns(cv));
}

static uint64_t civic_frame_ns(const av_civic_t *cv) {
    return cv->frame_ns;
}

// ============================================================
// CIVIC slot access (serial protocol + direct pokes)
// ============================================================

// A slot read: only byte lane 3 carries D[0].
static uint8_t civic_slot_read(av_civic_t *cv, uint32_t off) {
    if ((off & 3) != 3)
        return 0;
    uint32_t slot = off >> 2;
    if (slot >= AV_CIVIC_SLOTS)
        return 0;
    switch (slot) {
    case SLOT_VBLINT:
        return cv->vbl_flag ? 1 : 0; // active high
    case SLOT_VDCINT:
        return cv->vdc_flag ? 0 : 1; // active LOW — 1 means "no interrupt pending"
    case SLOT_SYNCCLR:
        return cv->slot[SLOT_SYNCCLR] ? 0 : 1; // reads inverted
    default:
        break;
    }
    if (slot >= SLOT_RDSENSE0 && slot <= SLOT_RDSENSE2)
        return (uint8_t)((civic_sense_lines(cv) >> (slot - SLOT_RDSENSE0)) & 1);
    if (slot >= SLOT_CNTTEST && slot < SLOT_CNTTEST + 12)
        return 0; // pure settle delay — side-effect-free
    if (slot >= SLOT_CURLINE && slot < SLOT_CURLINE + 12)
        return 0;
    return (uint8_t)(cv->slot[slot] & 1);
}

static void civic_slot_write(av_civic_t *cv, uint32_t off, uint8_t value) {
    if ((off & 3) != 3)
        return;
    uint32_t slot = off >> 2;
    if (slot >= AV_CIVIC_SLOTS)
        return;
    uint8_t bit = (uint8_t)(value & 1);
    cv->slot[slot] = bit;
    switch (slot) {
    case SLOT_VBLCLR:
        // Ack dance: write 0 clears + disarms, write 1 re-arms.
        if (bit == 0) {
            civic_set_vbl(cv, false);
            cv->vbl_armed = false;
        } else {
            cv->vbl_armed = true;
        }
        break;
    case SLOT_VDCCLR:
        // The VDC field-interrupt ack: same 0-then-1 dance, independent of
        // the VBL latch on the shared line.
        if (bit == 0) {
            cv->vdc_flag = false;
            cv->vdc_armed = false;
            civic_update_slot_line(cv);
        } else {
            cv->vdc_armed = true;
        }
        break;
    case SLOT_VBLENB:
        civic_update_slot_line(cv); // a latched VBLInt reaches the line now
        break;
    case SLOT_VDCCLK:
        // The capture-engine gate (1 = clock off); the digitizer model
        // tracks transitions for the host camera lifecycle.
        av_vdc_clock_gate(cv->vdc, bit != 0);
        break;
    case SLOT_ENABLE:
        // The ROM's video enable after /RESET: scan VRAM again.
        if (bit) {
            cv->blanked = false;
            civic_update_display(cv);
        }
        break;
    default:
        // BaseAddr moves the scanout pointer; RowWords changes the pitch.
        if (slot >= SLOT_BASEADDR && slot < SLOT_BASEADDR + 9)
            civic_update_display(cv);
        else if (slot >= SLOT_ROWWORDS && slot < SLOT_ROWWORDS + 8)
            civic_update_display(cv);
        break;
    }
}

// === Video-in datapath hooks (consumed by vdc.c) ============================

bool av_civic_vidin_clock_off(av_civic_t *cv) {
    return cv->slot[SLOT_VDCCLK] != 0; // 1 = clock OFF
}

bool av_civic_vidin_stride_big(av_civic_t *cv) {
    return cv->slot[SLOT_VIDINSIZE] != 0; // 1 = 1536-byte rows
}

bool av_civic_bus64(av_civic_t *cv) {
    return cv->slot[SLOT_BUSSIZE] != 0; // 1 = 64-bit, graphics only
}

uint8_t *av_civic_vram(av_civic_t *cv) {
    return cv->vram;
}

// A captured field landed in VRAM: latch the VDC interrupt if the guest has
// armed it (VDCEnb + the VDCClr re-arm) and assert the shared slot line.
void av_civic_vdc_field(av_civic_t *cv) {
    if (cv->slot[SLOT_VDCENB] && cv->vdc_armed) {
        cv->vdc_flag = true;
        civic_update_slot_line(cv);
    }
}

uint8_t av_civic_read(av_civic_t *cv, uint32_t off) {
    return civic_slot_read(cv, off & 0x1FFFu);
}

void av_civic_write(av_civic_t *cv, uint32_t off, uint8_t value) {
    civic_slot_write(cv, off & 0x1FFFu, value);
}

// The serial registers' port: the register is the window offset; a read has
// no side effects.
static uint8_t civic_port_read(void *chip, unsigned reg, bool peek) {
    (void)peek;
    return av_civic_read(chip, reg);
}
static void civic_port_write(void *chip, unsigned reg, uint8_t value) {
    av_civic_write(chip, reg, value);
}
const reg_port8_t av_civic_reg_port = {.read = civic_port_read, .write = civic_port_write};

// --- The $50036000 register alias (own region, byte-decomposed here) ---

static uint8_t civic_lo_read8(void *ctx, uint32_t off) {
    return civic_slot_read((av_civic_t *)ctx, off & 0x1FFFu);
}

static void civic_lo_write8(void *ctx, uint32_t off, uint8_t value) {
    civic_slot_write((av_civic_t *)ctx, off & 0x1FFFu, value);
}

// ============================================================
// Sebastian RAMDAC
// ============================================================

static uint8_t av_civic_seb_read_access(av_civic_t *cv, uint32_t off, bool peek) {
    uint32_t reg = (off & 0xFFu) >> 4;
    int bank = (cv->seb_pcbr >> 6) & 1;
    switch (reg) {
    case 0: // address register
        return ramdac_seq_addr(&cv->seb);
    case 1: { // data register: R,G,B,A with auto-increment after the quad
        uint8_t comp;
        uint8_t idx = ramdac_seq_read(&cv->seb, peek, &comp);
        return ((const uint8_t *)&cv->clut[bank][idx])[comp];
    }
    case 2:
        return cv->seb_pcbr;
    default:
        return 0;
    }
}

uint8_t av_civic_seb_read(av_civic_t *cv, uint32_t off) {
    return av_civic_seb_read_access(cv, off, false);
}

void av_civic_seb_write(av_civic_t *cv, uint32_t off, uint8_t value) {
    uint32_t reg = (off & 0xFFu) >> 4;
    int bank = (cv->seb_pcbr >> 6) & 1;
    switch (reg) {
    case 0:
        ramdac_seq_set_waddr(&cv->seb, value);
        break;
    case 1: {
        // R, G, B, A latch; the entry is stored in the selected bank on A
        uint8_t idx;
        if (ramdac_seq_write(&cv->seb, value, &idx)) {
            const uint8_t *c = cv->seb.pending;
            cv->clut[bank][idx] = (rgba8_t){c[0], c[1], c[2], c[3]};
            civic_update_disp_clut(cv);
        }
        break;
    }
    case 2:
        cv->seb_pcbr = value;
        LOG(2, "Sebastian PCBR = $%02X (depth code %d, vidin %s%s)", value, value & 7, (value & 0x10) ? "on" : "off",
            (value & 0x80) ? "+overlay" : "");
        // Compose before repointing so an overlay turn-on never scans out a
        // stale or blank frame.
        if (civic_overlay_active(cv))
            civic_compose(cv);
        civic_update_display(cv);
        break;
    default:
        break;
    }
}

// ============================================================
// Endeavor / Clifton / PUMA clock latches
// ============================================================
// Pure write-latches; the PUMA ID probe reads EndeavorM bit-serially and a
// Clifton answers all ones — return $FF so a 660AV detects Clifton.

uint8_t av_civic_clk_read(av_civic_t *cv, uint32_t off) {
    (void)cv;
    (void)off;
    return 0xFF;
}

void av_civic_clk_write(av_civic_t *cv, uint32_t off, uint8_t value) {
    uint32_t reg = (off & 0xFFu) >> 4;
    if (reg < 3)
        cv->clk_reg[reg] = value;
}

// Sebastian's port (an inspection takes no step of the RGBA phase) and the
// clock latches' port: the register is the window offset.
static uint8_t seb_port_read(void *chip, unsigned reg, bool peek) {
    return av_civic_seb_read_access(chip, reg, peek);
}
static void seb_port_write(void *chip, unsigned reg, uint8_t value) {
    av_civic_seb_write(chip, reg, value);
}
const reg_port8_t av_civic_seb_port = {.read = seb_port_read, .write = seb_port_write};

static uint8_t clk_port_read(void *chip, unsigned reg, bool peek) {
    (void)peek;
    return av_civic_clk_read(chip, reg);
}
static void clk_port_write(void *chip, unsigned reg, uint8_t value) {
    av_civic_clk_write(chip, reg, value);
}
const reg_port8_t av_civic_clk_port = {.read = clk_port_read, .write = clk_port_write};

// ============================================================
// Memory installation
// ============================================================

void av_civic_install_memory(config_t *cfg, av_civic_t *cv) {
    // VRAM: a claim of direct writable pages, which the 040 walker and DMA
    // reach by physical address too (they read the page table).
    // VRAM as fitted (civic.h): all 2 MB, or the first megabyte and the
    // video-in buffer's budget with the rest of the second megabyte unbacked.
    if (cv->vram_fitted >= AV_CIVIC_VRAM_SIZE) {
        memory_claim_host(cfg->memory_map, AV_CIVIC_VRAM_BASE, AV_CIVIC_VRAM_SIZE, cv->vram, AV_CIVIC_VRAM_SIZE, true,
                          1, "CIVIC VRAM");
    } else {
        memory_claim_host(cfg->memory_map, AV_CIVIC_VRAM_BASE, cv->vram_fitted, cv->vram, cv->vram_fitted, true, 1,
                          "CIVIC VRAM");
        memory_claim_host(cfg->memory_map, AV_CIVIC_VRAM_BASE + 0x100000u, AV_CIVIC_VIDIN_END - 0x100000u,
                          cv->vram + 0x100000u, AV_CIVIC_VIDIN_END - 0x100000u, true, 1, "CIVIC video-in VRAM");
    }

    // The low CIVIC register alias at $50036000 (the island row at $36000
    // serves the $50F36000 face).
    cv->lo_iface.read_uint8 = civic_lo_read8;
    cv->lo_iface.write_uint8 = civic_lo_write8;
    memory_map_add(cfg->memory_map, 0x50036000u, 0x00002000u, "CIVIC", &cv->lo_iface, cv);
}

// ============================================================
// Lifecycle
// ============================================================

static display_t *civic_fb_resolve(void *owner) {
    av_civic_t *cv = (av_civic_t *)owner;
    return cv ? &cv->display : NULL;
}
static uint64_t civic_fb_base(void *owner) {
    // The guest physical address of the first displayed byte: CIVIC's VRAM
    // window at AV_CIVIC_VRAM_BASE plus the scan offset.  While the video-in
    // overlay is up (or the raster is held blanked) the scan runs from the
    // composed frame instead, which is not in guest memory: 0.
    av_civic_t *cv = (av_civic_t *)owner;
    return cv ? display_guest_addr(&cv->display, cv->vram, AV_CIVIC_VRAM_SIZE, AV_CIVIC_VRAM_BASE) : 0;
}

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(av_civic_t, cfg);

av_civic_t *av_civic_init(config_t *cfg, uint8_t sense, uint32_t vram_fitted) {
    av_civic_t *cv = calloc(1, sizeof(*cv));
    if (!cv)
        return NULL;
    cv->cfg = cfg;
    cv->vram_fitted = (vram_fitted && vram_fitted < AV_CIVIC_VRAM_SIZE) ? vram_fitted : AV_CIVIC_VRAM_SIZE;
    ramdac_seq_init(&cv->seb, RAMDAC_RGBA); // Sebastian: four bytes per entry, one index
    cv->vram = calloc(1, AV_CIVIC_VRAM_SIZE);
    cv->display.cpu_mem = cv->vram; // CPU stores into it are tracked (display.h)
    cv->display.cpu_mem_size = AV_CIVIC_VRAM_SIZE;
    if (!cv->vram) {
        free(cv);
        return NULL;
    }
    // The overlay scanout buffer (640x480 XRGB); derived state, rebuilt
    // from VRAM + registers every frame the overlay is on.
    cv->compose = calloc(1, 640u * 480u * 4u);
    if (!cv->compose) {
        free(cv->vram);
        free(cv);
        return NULL;
    }
    // Power-on state: the VDC clock gate reads 1 (clock OFF) so the frame
    // engine is parked until the digitizer starts it.
    cv->slot[SLOT_VDCCLK] = 1;
    cv->slot[SLOT_SENSE0] = 1; // the sense drivers idle: no line pulled
    civic_init_5to8();
    cv->sense = sense;
    // The monitor's refresh: 66.67 Hz (15.000 ms) for the Hi-Res, the 60.15 Hz
    // machine rate when nothing is connected.
    const display_timing_t *t = display_timing_for_sense(sense);
    if (!t)
        cv->frame_ns = MAC_VBL_PERIOD_NS;
    else if (t->refresh_mhz == 66670u)
        cv->frame_ns = 15000000u; // the developer note's frame interval
    else
        cv->frame_ns = (1000000000000ull + t->refresh_mhz / 2u) / t->refresh_mhz;

    civic_update_display(cv);

    cv->ev_frame = scheduler_new_event_type(cfg->scheduler, cv, "frame", &civic_frame_event);

    cv->fb_node = (display_fb_node_t){.owner = cv, .resolve = civic_fb_resolve, .base = civic_fb_base};
    cv->video_node = display_attach_video_node(&cv->fb_node, "Video (CIVIC)");

    LOG(2, "CIVIC init (monitor sense %u, 2 MB VRAM)", sense);
    return cv;
}

// Load a saved CIVIC over one as built: registers and VRAM, then the views
// of its own derived from them.  The shared slot line (vbl_flag || vdc_flag)
// is the PSC's saved copy (sint_active): nothing is driven.
void av_civic_load(av_civic_t *cv, checkpoint_t *cp) {
    checkpoint_load_prefix(cp, cv, av_civic_t);
    system_read_checkpoint_data(cp, cv->vram, AV_CIVIC_VRAM_SIZE);
    civic_update_display(cv);
    // The overlay composite: with the overlay active, civic_update_display
    // points display.bits at cv->compose, which is still zero from the
    // build -- a black frame until the next frame event.
    civic_compose(cv);
}

// Power-on (a new machine, and a power cycle before the /RESET): VRAM is
// lost, so the graphics plane comes up black -- not the white an all-zero
// 1 bpp buffer gives, nor the last session's picture until the ROM redraws
// it -- and the frame clock runs.  The frame event re-arms itself, so a
// power cycle keeps its phase, and a load takes it from the checkpointed
// queue.
void av_civic_power_on(av_civic_t *cv) {
    memset(cv->vram, 0, AV_CIVIC_VRAM_SIZE);
    civic_update_display(cv);
    display_blank_raster(&cv->display);
    display_mark_dirty(&cv->display);
    if (!has_event(cv->cfg->scheduler, cv->ev_frame))
        scheduler_new_cpu_event(cv->cfg->scheduler, cv->ev_frame, 0, 0, civic_frame_ns(cv));
}

void av_civic_connect(av_civic_t *cv, av_psc_t *psc, av_vdc_t *vdc) {
    cv->psc = psc;
    cv->vdc = vdc;
}

// /RESET: the registers and VRAM are left as they are (not modelled as
// cleared), but the timing generator comes up with sync off, so the display
// shows black -- not the old VRAM picture -- until the ROM re-enables video.
void av_civic_reset(av_civic_t *cv) {
    cv->blanked = true;
    civic_update_display(cv);
    display_mark_dirty(&cv->display);
}

void av_civic_delete(av_civic_t *cv) {
    if (!cv)
        return;
    display_detach_video_node(cv->video_node);
    cv->video_node = NULL;
    if (cv->cfg)
        scheduler_forget_source(cv->cfg->scheduler, cv);
    free(cv->compose);
    free(cv->vram);
    free(cv);
}

size_t av_civic_registers_size(void) {
    return av_civic_t_cp_prefix;
}

void av_civic_checkpoint(av_civic_t *cv, checkpoint_t *cp) {
    if (!cv || !cp)
        return;
    checkpoint_save_prefix(cp, cv, av_civic_t);
    system_write_checkpoint_data(cp, cv->vram, AV_CIVIC_VRAM_SIZE);
}

display_t *av_civic_display(av_civic_t *cv) {
    return cv ? &cv->display : NULL;
}

// ============================================================
// The object (machine_build.h): machine.board.display
// ============================================================

static void av_civic_life_save(void *self, checkpoint_t *cp) {
    av_civic_checkpoint((av_civic_t *)self, cp);
}
static void av_civic_life_load(void *self, checkpoint_t *cp) {
    av_civic_load((av_civic_t *)self, cp);
}
static bool av_civic_life_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)params, (void)facts;
    const uint64_t sizes[] = {av_civic_registers_size(), AV_CIVIC_VRAM_SIZE};
    return checkpoint_check_record_sizes(cp, path, sizes, 2);
}

// Power-on: VRAM lost and the first picture black (a restore loads real
// pixels), the frame clock running.
static void part_power_on_av_civic(void *obj) {
    av_civic_power_on((av_civic_t *)obj);
}

// CIVIC + Sebastian video (Hi-Res 640x480 monitor, the board's VRAM).  On /RESET
// its sync goes off until the ROM re-enables video.
static void av_civic_life_reset(void *self) {
    av_civic_reset(self);
}
static const object_life_t av_civic_life = {.save = av_civic_life_save,
                                            .load = av_civic_life_load,
                                            .check = av_civic_life_check,
                                            .power_on = part_power_on_av_civic,
                                            .reset = av_civic_life_reset};
// Its scanout as the machine's display (display_role_ops_t).
static display_t *av_civic_role_display(void *self) {
    return av_civic_display(self);
}
static const display_role_ops_t av_civic_display_role = {.display = av_civic_role_display};
static void *av_civic_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    // The built-in port's sense lines, the strap the description gives, and
    // the VRAM the board carries
    const av_board_desc_t *desc = ((const av_board_t *)cfg->machine->board)->desc;
    return av_civic_init(cfg, (uint8_t)desc_int(desc_root(cfg->desc), "builtin_sense", MACHINE_SENSE_NONE),
                         desc->vram_size);
}
static void av_civic_destroy(void *state, config_t *cfg) {
    (void)cfg;
    av_civic_delete(state);
}
static const object_build_ops_t av_civic_build = {.construct = av_civic_construct, .destroy = av_civic_destroy};
// The frame clock (saved)
static const event_decl_t av_civic_events[] = {
    {"frame", true },
    {NULL,    false}
};

const class_desc_t av_civic_class = {
    .events = av_civic_events,
    .build = &av_civic_build,
    .life = &av_civic_life,
    .name = "civic",
    .role = "display",
    .role_ops = &av_civic_display_role,
    .doc = "CIVIC and Sebastian: the AV Quadras' built-in video",
};
