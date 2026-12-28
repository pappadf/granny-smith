// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// dafb.c
// DAFB built-in video — see dafb.h.  Register semantics are cross-checked
// against the access sequence captured from the Quadra 700 boot ROM:
//   * frame-buffer base $000/$004 (the ROM's 640×480 set programs $1000),
//     stride $008 (words; ROM uses $100 → 1024-byte rows for the gray screen)
//   * Swatch timing at +$100: HAL/HFP give 640 visible ($88/$308), VAL/VFP
//     halves give 480, VFPEQ/2 the vertical total — the derivations below
//     reproduce the ROM's programmed mode exactly
//   * AC842 CLUT at $200/$210 (RGB component phase, auto-increment; the
//     ROM's white/black gray-screen entries confirm the protocol) and
//     PCBR0 at $220 (depth field & $1C, pixel divider & $60)
//   * DP8531 at +$300: sixteen 4-bit registers, commit on register 15; the
//     frequency formula yields 25.18 MHz for the ROM's 640×480 values —
//     validated against the captured nibbles
//   * monitor sense at $01C: per-line drive/release protocol (active-low
//     drive bits); the attached monitor's passive code answers on released
//     lines.  A wrong echo here made the ROM pick a PAL convolution mode
//     during bring-up, so this register must never read back its own write.
// Unknown registers stay accept-and-log with readback.

#include "dafb.h"
#include "sense_ext.h"

#include "checkpoint.h"
#include "chip_classes.h"
#include "crt_response.h"
#include "display_class.h"
#include "display_ramdac.h"
#include "log.h"
#include "machine_build.h"
#include "monitor_catalog.h"
#include "regfile.h"
#include "scheduler.h"
#include "system.h"
#include "system_internal.h" // full config_t

#include <stdlib.h>
#include <string.h>

LOG_CLASS(dafb, .role = "display");

// === Register offsets ===
// DAFB core
#define DAFB_FB_BASE_HI   0x000u // base bits 20:9
#define DAFB_FB_BASE_LO   0x004u // base bits 8:5
#define DAFB_STRIDE       0x008u // row stride in 32-bit words
#define DAFB_TIMING_CTL   0x00Cu // bits 10:9 zero: the Swatch counts dots (pixel_multiplier)
#define DAFB_CONFIG       0x010u // bit 2 interlace, bit 3 convolution
#define DAFB_SENSE        0x01Cu // monitor sense drive/read
#define DAFB_TEST_VERSION 0x02Cu // version bits from 9 up
// Swatch (+$100)
#define SWATCH_MODE         0x100u
#define SWATCH_INTR_ENABLE  0x104u // bit0 VBL, bit1 aux, bit2 cursor
#define SWATCH_INTR_STATUS  0x108u // bit0 VBL pending, bit2 cursor pending
#define SWATCH_CLEAR_CURSOR 0x10Cu
#define SWATCH_CLEAR_VBL    0x114u
#define SWATCH_CURSOR_LINE  0x118u
#define SWATCH_HAL          0x140u // horizontal active start
#define SWATCH_HFP          0x144u // horizontal active end
#define SWATCH_HPIX         0x148u // horizontal total - 2
#define SWATCH_VAL          0x15Cu // vertical active start (half-lines)
#define SWATCH_VFP          0x160u // vertical active end (half-lines)
#define SWATCH_VFPEQ        0x164u // vertical total (half-lines)
#define SWATCH_FETCH        0x168u // horizontal tick at which a line's VRAM fetch starts
// AC842 RAMDAC (+$200)
#define AC842_ADDR  0x200u
#define AC842_DATA  0x210u
#define AC842_PCBR0 0x220u
// DP8531 (+$300): register = (offset >> 4) & 0xF; commit on reg 15

// The mfg/rev nibble an Antelope reports in PCBR1 (any non-zero value is
// what the driver tests).
#define DAFB_ANTELOPE_REV 0x1u

// Fallback frame period until the ROM programs real timing.
// Until the Swatch timing registers are programmed there is no mode line to
// derive a refresh from, so the fallback is the machine's own 60.15 Hz
// retrace -- taken from scheduler.h rather than re-rounded here, which is
// where the old 16625000 literal lost 103 ns a frame.
#define DAFB_FALLBACK_FRAME_NS MAC_VBL_PERIOD_NS

struct dafb {
    uint32_t regs[DAFB_REG_COUNT]; // raw register file ($000-$3FF)
    uint8_t touched[DAFB_REG_COUNT]; // log-once bitmap
    uint8_t *vram; // dedicated VRAM buffer
    uint32_t vram_size; // installed capacity (512K/1M/2M)
    uint8_t *blank; // black power-on raster, scanned out while `blanked`
    // Out of /RESET the Swatch has sync off: nothing is scanned out of VRAM
    // until the guest programs a complete mode (reconfigure).  Checkpointed.
    bool blanked;
    bool fetch_lags; // the shape in use has the lagging fetch; derived by reconfigure
    struct scheduler *sched;
    sched_event_t ev_swatch_frame; // its event types (scheduler handles)

    // Scanout state
    display_t display;
    // machine.video -- the framebuffer node every display source exposes
    // (display_class.h).
    display_fb_node_t fb_node;
    struct object *video_node;
    rgba8_t clut[256];
    // A monochrome monitor (the 15" Portrait, the 21" two-page) has one video
    // input, wired to the blue gun: the ROM's driver loads its grays into
    // blue only.  `mono_view` is the CLUT as that monitor shows it (blue as
    // luminance); derived from `clut`, so not checkpointed.
    bool mono;
    rgba8_t mono_view[256];

    // AC842 palette port: index + RGB component phase (the partial
    // triplet is real state and checkpoints with the device).
    ramdac_seq_t dac;
    uint8_t pcbr0;

    // AC842a (Q950): PCBR1 lives behind AddrReg==1 at the config register.
    // Bits 7:4 latch; the low nibble is
    // the read-only mfg/rev field (0 = non-Antelope → the driver uses the
    // sparse Trans5to8 CLUT load).  x555 16-bit direct mode is active when
    // the $C0 bits are set and PCBR0 selects direct color.
    bool ac842a; // true = AC842a model (PCBR1 exists)
    uint8_t pcbr1;
    // Antelope (the MEMC boards' AT&T/Sierra CLUT/DAC): an AC842a whose
    // PCBR1 mfg/rev nibble is non-zero, which tells the driver its 16 bpp
    // CLUT is linear.  The nibble the part reports when set.
    uint8_t pcbr1_rev;
    uint8_t version; // DAFB_Test bits 11:9 (0 Q700/Q900, 3 Q950)

    // DP8531 nibble registers + committed output
    uint8_t clk_reg[16];
    double clock_hz; // committed synthesizer output (0 = never committed)

    // Monitor sense
    uint8_t sense_code; // attached monitor's passive 3-bit code
    uint8_t sense_ext; // raw 6-bit extended-sense code (valid when sense_ext_on)
    bool sense_ext_on; // monitor answers the tie-matrix probe
    uint8_t monitor; // the strap these three came from: an indexed sense code (dafb.h)
    const uint8_t (*response)[256]; // the monitor's response in the CLUT modes; NULL = identity

    // TurboSCSI DRQ observation (per channel; bit 9): pulled lines
    const line_t *drq_in[2];

    // Derived timing
    uint64_t frame_ns; // full frame period (fallback until valid)
    bool timing_valid;

    // Video IRQ output
    line_t irq;
};

// ============================================================
// Video IRQ (level: status & enable)
// ============================================================

static bool irq_active(const dafb_t *dafb) {
    uint32_t enable = dafb->regs[SWATCH_INTR_ENABLE >> 2];
    uint32_t status = dafb->regs[SWATCH_INTR_STATUS >> 2];
    return (enable & status & 0x7u) != 0;
}

static void update_irq(dafb_t *dafb) {
    line_set(&dafb->irq, irq_active(dafb));
}

// ============================================================
// Swatch timing derivation
// ============================================================

// PCBR0's VidClk field (bits 6:5) selects the RAMDAC's PixClk/1, /2 or /4 tap
// (the DAFB driver's Wombat timing-adjust table is indexed by exactly this
// field, shifted right by 5).  That tap is what the SWATCH CRTC is clocked from, so
// every horizontal SWATCH count is in units of THIS MANY DOTS: the DAFB
// serialises `mult` pixels out of VRAM per CRTC tick, which is how a 100 MHz
// two-page dot rate is driven by a 25 MHz character clock.
//
// So the multiplier converts SWATCH units → pixels, and its reciprocal
// converts the dot clock → the CRTC's tick rate.  Measured on a Q700 ROM boot,
// one row per monitor sense code:
//
//   sense 6  13" RGB      HFP-HAL = 640  mult 1  ->  640 px
//   sense 1  portrait     HFP-HAL = 320  mult 2  ->  640 px
//   sense 0  21" 2-page   HFP-HAL = 288  mult 4  -> 1152 px
//   sense 2  12" RGB      HFP-HAL = 512  mult 1  ->  512 px
//
// The exception is 32 bpp on the monitors too fast for one longword per dot.
// The RAMDAC then takes two pixels per VidClk (PCBR0 = $3C), but the ROMs
// program the horizontal counts in whole dots, with the timing control at 0
// where every other mode has at least one of its bits 10:9 set:
//
//   16" 832x624   8 bpp   TIMING_CTL $600  HFP-HAL = 416  HPIX+2 =  576
//                16 bpp              $6FF            416            576  (Q950)
//                32 bpp              $000            832           1152
//   SVGA 800x600  8 bpp              $600            400            512
//                32 bpp              $000            800           1024
//
// The monitor's line is the same length at every depth, so the tick there is
// one dot.  That those two bits select it is inferred from the ROM tables; no
// source decodes the register.
#define DAFB_TIMING_VIDCLK 0x600u // TIMING_CTL bits 10:9

static uint32_t pixel_multiplier(const dafb_t *dafb) {
    if (!(dafb->regs[DAFB_TIMING_CTL >> 2] & DAFB_TIMING_VIDCLK))
        return 1; // the Swatch counts dots
    return 1u << ((dafb->pcbr0 & 0x60u) >> 5);
}

// The vertical counters run in half-lines, and so does the row address: it
// gains half a stride per half-line.  A line's fetch normally starts well
// into the line's first half; one that starts at the very beginning of the
// line comes before that half-line is counted, and still sees the last one.
// The ROMs program that for one mode, the 12" RGB at 1 bpp, whose short line
// leaves no room for the 1 bpp fetch lead.  They compensate in two registers:
//
//                      FETCH   VAL   base      active half-lines
//   12" 1 bpp           $0A    $28   $E00             770
//   12" 2, 4, 8 bpp  $3A-$5E   $2A   $1000            768
//
// with ScrnBase $1000 and 384 rows in both.  With the row address a half-line
// behind, line 0 falls before the active span and shows nothing, and line 1
// reads $E00 + $200 = $1000: the two rows describe the same picture.  The
// MEMC ROM ends with that fetch start at $2A and drops both compensations.
// The threshold lies between $0A and the earliest start used without them
// ($1A, the Q950's portrait at 1 bpp); the rule itself is inferred from the
// ROM tables, not documented.
#define SWATCH_FETCH_EARLY 0x10u

static bool fetch_lags_half_line(const dafb_t *dafb) {
    return (dafb->regs[SWATCH_FETCH >> 2] & 0xFFFu) < SWATCH_FETCH_EARLY;
}

// Map the PCBR0 depth field to a display format.  Direct color
// is 24-in-32 XRGB, except on an AC842a with PCBR1's x555 bits set —
// then pixels are big-endian x555 16-bit words (the driver writes
// PCBR1 = $C0 when entering the "Thousands" mode).
static bool depth_format(const dafb_t *dafb, pixel_format_t *fmt, uint32_t *bpp) {
    uint8_t pcbr0 = dafb->pcbr0;
    switch (pcbr0 & 0x1Cu) {
    case 0x00:
        *fmt = PIXEL_1BPP_MSB;
        *bpp = 1;
        return true;
    case 0x08:
        *fmt = PIXEL_2BPP_MSB;
        *bpp = 2;
        return true;
    case 0x10:
        *fmt = PIXEL_4BPP_MSB;
        *bpp = 4;
        return true;
    case 0x18:
        *fmt = PIXEL_8BPP;
        *bpp = 8;
        return true;
    case 0x1C:
        if (dafb->ac842a && (dafb->pcbr1 & 0xC0u) == 0xC0u) {
            *fmt = PIXEL_16BPP_555;
            *bpp = 16;
        } else {
            *fmt = PIXEL_32BPP_XRGB;
            *bpp = 32;
        }
        return true;
    default:
        return false; // undefined pattern: log, keep previous mode
    }
}

// The palette the scanout reads: the CLUT, or on a monochrome monitor its
// blue gun as luminance (the view rebuilt from the CLUT).
static const rgba8_t *clut_view(dafb_t *dafb) {
    if (!dafb->mono)
        return dafb->clut;
    for (int i = 0; i < 256; i++) {
        uint8_t b = dafb->clut[i].b;
        dafb->mono_view[i] = (rgba8_t){b, b, b, 255};
    }
    return dafb->mono_view;
}

// Put the monitor's response on the display for the format it now scans.  In
// the direct modes this model sends the frame buffer's bytes past the CLUT, so
// they do not carry the driver's correction and there is nothing to invert.
static void dafb_apply_response(dafb_t *dafb) {
    const uint8_t(*r)[256] = dafb->display.clut ? dafb->response : NULL;
    if (dafb->display.crt_response == r)
        return;
    dafb->display.crt_response = r;
    dafb->display.response_dirty = true;
}

// Recompute the scanout shape + frame period from the programmed state.
// Runs on Swatch mode/PCBR0/DP8531-commit/base/stride writes, and when the
// fetch start crosses SWATCH_FETCH_EARLY; incomplete programming (zeros
// mid-mode-set) leaves the previous shape.
// The black raster's geometry (dafb_present_blanked; the blank buffer).
#define DAFB_BLANK_STRIDE 1024u
#define DAFB_BLANK_HEIGHT 480u

static void reconfigure(dafb_t *dafb) {
    uint32_t hal = dafb->regs[SWATCH_HAL >> 2] & 0xFFFu;
    uint32_t hfp = dafb->regs[SWATCH_HFP >> 2] & 0xFFFu;
    uint32_t hpix = dafb->regs[SWATCH_HPIX >> 2] & 0xFFFu;
    uint32_t val = dafb->regs[SWATCH_VAL >> 2] & 0xFFFu;
    uint32_t vfp = dafb->regs[SWATCH_VFP >> 2] & 0xFFFu;
    uint32_t vfpeq = dafb->regs[SWATCH_VFPEQ >> 2] & 0xFFFu;

    if (hfp <= hal || vfp <= val || vfpeq == 0)
        return; // mid-mode-set

    pixel_format_t fmt;
    uint32_t bpp;
    if (!depth_format(dafb, &fmt, &bpp)) {
        LOG(1, "DAFB PCBR0 undefined depth pattern $%02X — keeping previous mode", dafb->pcbr0);
        return;
    }

    // Horizontal counts are SWATCH ticks; multiply up to dots.  Vertical
    // counts are half-lines, and VAL..VFP is the active span.  Measured
    // (VFP-VAL)/2 against every monitor the Q700 ROM programs:
    //
    //   13" RGB 640x480    960/2 = 480 ✓      21" 2-page 1152x870  1740/2 = 870 ✓
    //   portrait 640x870  1740/2 = 870 ✓      16"       832x624    1248/2 = 624 ✓
    //   12" RGB  512x384   768/2 = 384 ✓
    //
    // The 12" at 1 bpp programs 770, one line more: fetch_lags_half_line.
    uint32_t mult = pixel_multiplier(dafb);
    uint32_t hactive = hfp - hal;
    uint32_t width = hactive * mult;
    uint32_t height = (vfp - val) / 2u;
    // Convolution halves the effective horizontal fetch on the composite
    // modes; v1 renders the literal pixels (documented divergence).

    uint32_t fb_base =
        ((dafb->regs[DAFB_FB_BASE_HI >> 2] & 0xFFFu) << 9) | ((dafb->regs[DAFB_FB_BASE_LO >> 2] & 0xFu) << 5);
    fb_base &= 0x001FFFE0u;
    uint32_t stride = (dafb->regs[DAFB_STRIDE >> 2] & 0xFFFu) << 2;

    // The row address a half-line behind: line 0 shows nothing, and the
    // picture starts half a stride past the base.
    dafb->fetch_lags = fetch_lags_half_line(dafb);
    if (dafb->fetch_lags) {
        fb_base += stride / 2u;
        height--;
    }

    // Host safety: a raster the registers cannot describe is not a mode.
    if (width == 0 || width > 2048 || height == 0 || height > 2048 || stride == 0)
        return;

    dafb->blanked = false; // a complete mode is programmed: scan VRAM again
    dafb->display.format = fmt;
    // The raster scans VRAM unless Swatch's mode bit 0 disables the visible
    // display, or the mode does not fit: a row longer than the stride, or
    // rows past the installed VRAM.  Those are refused, not clamped
    // (display_set_scanout), and the black blank is presented instead.
    bool disabled = (dafb->regs[SWATCH_MODE >> 2] & 1u) != 0;
    bool row_fits = (uint64_t)width * bpp <= (uint64_t)stride * 8u;
    if (!row_fits)
        LOG(1, "DAFB row of %u x %u bpp is longer than the stride %u: refused", width, bpp, stride);
    if (disabled || !row_fits ||
        !display_set_scanout(&dafb->display, dafb->vram, dafb->vram_size, fb_base, stride, width, height, dafb->blank,
                             dafb->blank ? DAFB_BLANK_STRIDE * DAFB_BLANK_HEIGHT : 0)) {
        if (!disabled && row_fits)
            LOG(1, "DAFB scanout exceeds installed VRAM (base $%X stride %u height %u): refused", fb_base, stride,
                height);
        display_set_scanout(&dafb->display, NULL, 0, 0, stride, width, height, dafb->blank,
                            dafb->blank ? DAFB_BLANK_STRIDE * DAFB_BLANK_HEIGHT : 0);
    }
    dafb->display.clut = (fmt == PIXEL_32BPP_XRGB || fmt == PIXEL_16BPP_555) ? NULL : clut_view(dafb);
    dafb->display.clut_len = (fmt == PIXEL_32BPP_XRGB || fmt == PIXEL_16BPP_555) ? 0 : 256;
    dafb_apply_response(dafb);
    dafb->display.shape_dirty = true;
    display_mark_dirty(&dafb->display);

    // Frame period: line time = h_total SWATCH ticks at the CRTC tick rate;
    // v_total lines from the half-line total.
    // Stay in SWATCH units on both sides: HPIX is a tick count, and the CRTC
    // ticks at clock/mult.  (Scaling both by `mult` would give the same
    // period; keeping them unscaled keeps the comparison against `hactive`
    // meaningful.)
    double dot = dafb->clock_hz > 0 ? dafb->clock_hz / mult : 0;
    uint32_t h_total = hpix + 2u;
    uint32_t v_total = vfpeq / 2u;
    if (dot > 1e5 && h_total > hactive && v_total >= height) {
        dafb->frame_ns = (uint64_t)(1e9 * (double)h_total * (double)v_total / dot);
        // Host safety: clamp to a sane refresh range (20-200 Hz).
        if (dafb->frame_ns < 5000000ull || dafb->frame_ns > 50000000ull)
            dafb->frame_ns = DAFB_FALLBACK_FRAME_NS;
        dafb->timing_valid = true;
    }

    LOG(2, "DAFB mode: %ux%u %ubpp stride %u base $%X frame %.2f Hz", width, height, bpp, stride, fb_base,
        dafb->frame_ns ? 1e9 / (double)dafb->frame_ns : 0.0);
}

// ============================================================
// Swatch frame event: VBL (+ cursor) pending bits per frame
// ============================================================
// One event per frame raises both the VBL and cursor pending bits (the
// cursor line is inside the frame; a per-scanline model can split these
// later).  Status sets regardless of enables; the IRQ line is
// status & enable.

static void dafb_frame_event(void *source, uint64_t data) {
    (void)data;
    dafb_t *dafb = (dafb_t *)source;
    dafb->regs[SWATCH_INTR_STATUS >> 2] |= 0x5u; // VBL (bit 0) + cursor (bit 2)
    update_irq(dafb);
    scheduler_new_cpu_event(dafb->sched, dafb->ev_swatch_frame, 0, 0,
                            dafb->timing_valid ? dafb->frame_ns : DAFB_FALLBACK_FRAME_NS);
}

void dafb_attach_scheduler(dafb_t *dafb, struct scheduler *sched) {
    if (!dafb || !sched)
        return;
    dafb->sched = sched;
    dafb->ev_swatch_frame = scheduler_new_event_type(sched, dafb, "swatch_frame", dafb_frame_event);
}

// The frame event re-arms itself, so once armed it stays: a power cycle keeps
// its phase, and a load takes it from the checkpointed queue.
void dafb_start_frames(dafb_t *dafb) {
    if (!has_event(dafb->sched, dafb->ev_swatch_frame))
        scheduler_new_cpu_event(dafb->sched, dafb->ev_swatch_frame, 0, 0, DAFB_FALLBACK_FRAME_NS);
}

// ============================================================
// Monitor sense
// ============================================================
// The register's low 3 bits drive the sense lines active-low (0 = drive
// low, 1 = release).  A read returns each line's level: low when the host
// drives it low or the passive monitor ties it low; high otherwise.  The
// standard codes have the monitor grounding the zero bits of its code.

// Extended sense: the tie-matrix probe (sense_ext.h).  After each read the
// ROM masks with the drive mask, so only the two RELEASED lines survive:
//
//   drive A ($3) -> keeps bits 1,0 -> ext[5:4]
//   drive B ($5) -> keeps bits 2,0 -> ext[3:2]  (bit 2 is then shifted to 1)
//   drive C ($6) -> keeps bits 2,1 -> ext[1:0]  (then shifted right one)
static bool sense_read_extended(const dafb_t *dafb, uint8_t drive, uint8_t *lines) {
    return mac_sense_extended(dafb->sense_ext, drive, lines);
}

static uint8_t sense_read(dafb_t *dafb) {
    uint8_t drive = (uint8_t)(dafb->regs[DAFB_SENSE >> 2] & 0x7u);
    uint8_t lines = 0;
    if (dafb->sense_ext_on && sense_read_extended(dafb, drive, &lines)) {
        uint8_t ev = (uint8_t)(~lines & 0x7u);
        LOG(4, "sense read (ext $%02X): drive=$%X lines=$%X -> $%X", dafb->sense_ext, drive, lines, ev);
        return ev;
    }
    for (int i = 0; i < 3; i++) {
        bool host_low = !(drive & (1u << i));
        bool monitor_low = !(dafb->sense_code & (1u << i));
        lines |= (uint8_t)((host_low || monitor_low ? 0u : 1u) << i);
    }
    // The register interface presents the line states INVERTED: the ROM's
    // sense-line read NOTs the byte after reading.
    // Non-inverted readback made the ROM decode the 13" display's cross-
    // drive tuple as an NTSC television (observed in bring-up).
    uint8_t v = (uint8_t)(~lines & 0x7u);
    LOG(4, "sense read: drive=$%X lines=$%X -> $%X", drive, lines, v);
    return v;
}

// ============================================================
// DP8531 clock synthesizer
// ============================================================

static void dp8531_commit(dafb_t *dafb) {
    uint32_t R = ((uint32_t)dafb->clk_reg[6] << 8) | ((uint32_t)dafb->clk_reg[5] << 4) | dafb->clk_reg[4];
    uint32_t P = 1u << dafb->clk_reg[9];
    uint32_t modulus = ((uint32_t)dafb->clk_reg[3] << 12) | ((uint32_t)dafb->clk_reg[2] << 8) |
                       ((uint32_t)dafb->clk_reg[1] << 4) | dafb->clk_reg[0];
    uint32_t A = (~modulus) & 0x1Fu;
    uint32_t B = (modulus >> 5) & 0x7FFu;
    if (B < 2)
        B = 2;
    if (A > B)
        A = B;
    uint32_t N = 32u * (B - A) + 31u * (1u + A);
    if (R == 0 || P == 0) {
        LOG(1, "DP8531 commit with R=%u P=%u — ignored", R, P);
        return;
    }
    dafb->clock_hz = (20000000.0 / (double)R) * (double)N / (double)P;
    LOG(2, "DP8531 output %.3f MHz", dafb->clock_hz / 1e6);
    reconfigure(dafb);
}

// ============================================================
// AC842 RAMDAC
// ============================================================

static void ac842_write(dafb_t *dafb, uint32_t reg, uint8_t value) {
    switch (reg) {
    case AC842_ADDR:
        ramdac_seq_set_waddr(&dafb->dac, value);
        break;
    case AC842_DATA: {
        // Latched R, G, B; the entry is stored on blue (display_ramdac.h)
        uint8_t idx;
        if (ramdac_seq_write(&dafb->dac, value, &idx)) {
            const uint8_t *c = dafb->dac.pending;
            dafb->clut[idx] = (rgba8_t){c[0], c[1], c[2], 255};
            dafb->mono_view[idx] = (rgba8_t){c[2], c[2], c[2], 255};
            dafb->display.clut_dirty = true;
        }
        break;
    }
    case AC842_PCBR0:
        // On an AC842a, AddrReg == 1 routes the config register to PCBR1
        // (Apple's own driver: "Move.l #1,ACDC_AddrReg … Tell ACDC to use
        // PCBR1"); anything else reaches PCBR0.  On the plain AC842 there
        // is no PCBR1 — the write always lands in PCBR0, which is exactly
        // what PrimaryInit's presence probe exploits ($06 into PCBR0,
        // 0 "into PCBR1", read PCBR0 back: $06 ⇒ AC842a, 0 ⇒ AC842).
        if (dafb->ac842a && ramdac_seq_addr(&dafb->dac) == 1) {
            dafb->pcbr1 = (uint8_t)((value & 0xF0u) | dafb->pcbr1_rev); // low nibble = RO mfg/rev
            LOG(2, "AC842a PCBR1 = $%02X%s", dafb->pcbr1, (dafb->pcbr1 & 0xC0u) == 0xC0u ? " (x555 16bpp)" : "");
        } else {
            dafb->pcbr0 = value;
        }
        reconfigure(dafb);
        break;
    default:
        // AC842a hidden-control accesses and unmodeled slots: latched by the
        // raw register file; logged by the caller.
        break;
    }
}

static uint8_t ac842_read(dafb_t *dafb, uint32_t reg, bool peek) {
    switch (reg) {
    case AC842_ADDR:
        return ramdac_seq_addr(&dafb->dac);
    case AC842_DATA: {
        // The run-read advances the index after blue, as the write does
        uint8_t comp;
        uint8_t idx = ramdac_seq_read(&dafb->dac, peek, &comp);
        return ((const uint8_t *)&dafb->clut[idx])[comp];
    }
    case AC842_PCBR0:
        // AC842a: AddrReg == 1 reads PCBR1 (low nibble = mfg/rev, 0 here —
        // the non-Antelope answer, so the driver loads the sparse
        // Trans5to8 CLUT for x555).
        if (dafb->ac842a && ramdac_seq_addr(&dafb->dac) == 1)
            return (uint8_t)((dafb->pcbr1 & 0xF0u) | dafb->pcbr1_rev);
        return dafb->pcbr0;
    default:
        return (uint8_t)dafb->regs[reg >> 2];
    }
}

// ============================================================
// Register aperture dispatch
// ============================================================

static inline uint32_t reg_off(uint32_t offset) {
    return offset & 0x3FCu; // longword slot within the mirrored $400
}

static void log_touch(dafb_t *dafb, uint32_t offset, bool write, uint32_t value) {
    uint32_t idx = reg_off(offset) >> 2;
    if (dafb->touched[idx] && !write) {
        LOG(5, "DAFB read  $%03X -> $%08X", reg_off(offset), value); // the first read of each is at level 4
        return;
    }
    dafb->touched[idx] = 1;
    LOG(4, "DAFB %s $%03X %s $%08X", write ? "write" : "read", reg_off(offset), write ? "=" : "->", value);
}

// 32-bit-value write side effects, shared by all lanes once assembled.
static void reg_write_effects(dafb_t *dafb, uint32_t off, uint32_t value) {
    switch (off) {
    case DAFB_FB_BASE_HI:
    case DAFB_FB_BASE_LO:
    case DAFB_STRIDE:
    case DAFB_CONFIG:
    case SWATCH_MODE:
        reconfigure(dafb);
        break;
    case SWATCH_FETCH:
        // The MEMC ROM moves it after the mode is up.  Most writes come in the
        // middle of a mode set, whose half-programmed shape is not a mode.
        if (fetch_lags_half_line(dafb) != dafb->fetch_lags)
            reconfigure(dafb);
        break;
    case SWATCH_INTR_ENABLE:
        update_irq(dafb);
        break;
    case SWATCH_CLEAR_CURSOR:
        dafb->regs[SWATCH_INTR_STATUS >> 2] &= ~0x4u;
        update_irq(dafb);
        break;
    case SWATCH_CLEAR_VBL:
        dafb->regs[SWATCH_INTR_STATUS >> 2] &= ~0x1u;
        update_irq(dafb);
        break;
    default:
        if (off >= 0x200u && off < 0x300u)
            ac842_write(dafb, off, (uint8_t)value);
        else if (off >= 0x300u) {
            // DP8531: nibble register on the (offset>>4) index; only the
            // low byte lane carries data in the modeled interface.
            uint32_t creg = (off >> 4) & 0xFu;
            dafb->clk_reg[creg] = (uint8_t)(value & 0xFu);
            if (creg == 15)
                dp8531_commit(dafb);
        }
        break;
    }
}

// Reads with special sourcing (sense, RAMDAC, status side effects).  An
// inspection (`peek`) gets the same value with none of the side effects.
static bool reg_read_special(dafb_t *dafb, uint32_t off, uint32_t *out, bool peek) {
    if (off == DAFB_SENSE) {
        *out = sense_read(dafb);
        return true;
    }
    if (off == DAFB_TEST_VERSION) {
        // Version rides bits 11:9 of the 12-bit test register (the
        // driver's 33 MHz path shifts by 9 and compares to DAFB3Vers).
        *out = (dafb->regs[off >> 2] & 0x1FFu) | ((uint32_t)(dafb->version & 0x7u) << 9);
        return true;
    }
    if (off == 0x024u || off == 0x028u) {
        // TurboSCSI control readback: stored control bits + live DRQ in
        // bit 9.
        int chan = (off == 0x028u) ? 1 : 0;
        bool drq = line_get(dafb->drq_in[chan]);
        *out = (dafb->regs[off >> 2] & 0x1FFu) | (drq ? 0x200u : 0u);
        return true;
    }
    if (off >= 0x200u && off < 0x300u) {
        *out = ac842_read(dafb, off, peek);
        return true;
    }
    if (off == SWATCH_CLEAR_CURSOR) {
        if (!peek) {
            dafb->regs[SWATCH_INTR_STATUS >> 2] &= ~0x4u; // access clears
            update_irq(dafb);
        }
        *out = 0;
        return true;
    }
    if (off == SWATCH_CLEAR_VBL) {
        if (!peek) {
            dafb->regs[SWATCH_INTR_STATUS >> 2] &= ~0x1u;
            update_irq(dafb);
        }
        *out = 0;
        return true;
    }
    return false;
}

static uint32_t reg_read(dafb_t *dafb, uint32_t offset, bool peek) {
    uint32_t off = reg_off(offset);
    uint32_t v;
    if (!reg_read_special(dafb, off, &v, peek))
        v = dafb->regs[off >> 2];
    if (!peek)
        log_touch(dafb, offset, false, v);
    return v;
}

static uint32_t dafb_read32(void *ctx, uint32_t offset) {
    return reg_read(ctx, offset, false);
}
static uint8_t dafb_read8(void *ctx, uint32_t offset) {
    return be_lane8(reg_read(ctx, offset, false), offset);
}
static uint16_t dafb_read16(void *ctx, uint32_t offset) {
    return (uint16_t)(reg_read(ctx, offset & ~1u, false) >> (8 * (2 - (offset & 2))));
}
static uint32_t dafb_peek32(void *ctx, uint32_t offset) {
    return reg_read(ctx, offset, true);
}
static uint8_t dafb_peek8(void *ctx, uint32_t offset) {
    return be_lane8(reg_read(ctx, offset, true), offset);
}
static uint16_t dafb_peek16(void *ctx, uint32_t offset) {
    return (uint16_t)(reg_read(ctx, offset & ~1u, true) >> (8 * (2 - (offset & 2))));
}

static void dafb_write32(void *ctx, uint32_t offset, uint32_t value) {
    dafb_t *dafb = (dafb_t *)ctx;
    uint32_t off = reg_off(offset);
    if (off != SWATCH_INTR_STATUS) // read-only: the pending bits are the chip's
        dafb->regs[off >> 2] = value;
    log_touch(dafb, offset, true, value);
    reg_write_effects(dafb, off, value);
}

// Merge `n` big-endian byte lanes into the register file, then run the write
// side effects ONCE PER REGISTER.
//
// A word write is not two byte writes: running log_touch + reg_write_effects
// per byte would run them on a PARTIALLY ASSEMBLED register, and
// reg_write_effects is not idempotent:
//
//   - ac842_write(AC842_DATA) does `dac_phase++` unconditionally, so one guest
//     word write to the CLUT data port would consume TWO palette components,
//     the first of them the register's stale low byte
//   - dp8531_commit fires on `creg == 15`, so it would commit on a
//     half-assembled clock-register set
//   - reconfigure would run twice, the first time on a half-written mode
//
// Byte lanes that fall in DIFFERENT registers still get one effects call each,
// which is right -- that is two registers being written, not one written
// twice.  (A word write reaches that case only when misaligned, which a 68030
// permits; an aligned word never straddles a longword.)
static void dafb_write_lanes(dafb_t *dafb, uint32_t offset, const uint8_t *bytes, int n) {
    int i = 0;
    while (i < n) {
        uint32_t off = reg_off(offset + (uint32_t)i);
        uint32_t first = offset + (uint32_t)i;
        uint32_t v = dafb->regs[off >> 2];
        // Absorb every remaining byte that lands in THIS longword.
        while (i < n && reg_off(offset + (uint32_t)i) == off) {
            be_lane8_set(&v, offset + (uint32_t)i, bytes[i]);
            i++;
        }
        if (off != SWATCH_INTR_STATUS) // read-only: the pending bits are the chip's
            dafb->regs[off >> 2] = v;
        log_touch(dafb, first, true, v);
        reg_write_effects(dafb, off, v);
    }
}

static void dafb_write8(void *ctx, uint32_t offset, uint8_t value) {
    dafb_write_lanes((dafb_t *)ctx, offset, &value, 1);
}

static void dafb_write16(void *ctx, uint32_t offset, uint16_t value) {
    const uint8_t bytes[2] = {(uint8_t)(value >> 8), (uint8_t)value};
    dafb_write_lanes((dafb_t *)ctx, offset, bytes, 2);
}

static const memory_interface_t dafb_reg_iface = {
    .read_uint8 = dafb_read8,
    .read_uint16 = dafb_read16,
    .read_uint32 = dafb_read32,
    .write_uint8 = dafb_write8,
    .write_uint16 = dafb_write16,
    .write_uint32 = dafb_write32,
    .peek_uint8 = dafb_peek8,
    .peek_uint16 = dafb_peek16,
    .peek_uint32 = dafb_peek32,
};

// The pre-mode-set presentation state: 640x480x1 over the fallback frame
// period, so a capture taken before the ROM's first mode set shows a sane
// blank raster, plus the identity CLUT ramp the DAC powers up with.
//
// Shared by construction and /RESET.  Zeroing the register file alone would
// leave dafb->display holding the PRE-RESET width, height, stride, format and
// bits, and the CLUT at whatever the guest had programmed -- and with regs
// zeroed the next reconfigure() bails at its mid-mode-set guard (`hfp <=
// hal`), so the stale mode would persist rather than being re-derived.
//
// `cold` follows the same rule as the NuBus cards' set_poweron_defaults: VRAM
// keeps the previous frame across a warm /RESET, so only a cold build blanks
// it.
static void dafb_poweron_display(dafb_t *dafb, bool cold) {
    dafb->display.width = 640;
    dafb->display.height = 480;
    dafb->display.format = PIXEL_1BPP_MSB;
    dafb->display.stride = 1024;
    dafb->display.bits = dafb->vram + 0x1000;
    if (cold) // cold boot scans out black, not the white an all-zero 1 bpp buffer gives
        display_blank_raster(&dafb->display);
    for (int i = 0; i < 256; i++) {
        dafb->clut[i].r = dafb->clut[i].g = dafb->clut[i].b = (uint8_t)i;
        dafb->clut[i].a = 255;
    }
    dafb->display.clut = clut_view(dafb);
    dafb->display.clut_len = 256;
    dafb_apply_response(dafb);
    display_mark_all_dirty(&dafb->display);
}

// The power-on raster with the Swatch held off: the descriptor refuses VRAM
// and scans the black blank instead (display_set_scanout), so a warm /RESET
// does not keep showing the last picture until the ROM's first mode set.
static void dafb_present_blanked(dafb_t *dafb) {
    display_set_scanout(&dafb->display, NULL, dafb->vram_size, 0x1000, DAFB_BLANK_STRIDE, 640, DAFB_BLANK_HEIGHT,
                        dafb->blank, dafb->blank ? DAFB_BLANK_STRIDE * DAFB_BLANK_HEIGHT : 0);
    dafb->display.shape_dirty = true;
    display_mark_dirty(&dafb->display);
}

// ============================================================
// Lifecycle
// ============================================================

static void dafb_set_monitor_sense(dafb_t *dafb, uint8_t code);

// The chip's checkpointed state, one list for dafb_checkpoint and
// dafb_load: registers, CLUT, DAC, the clock registers, VRAM
// (vram_size is the construction's, so both sides agree) and the blank flag.
#define DAFB_CP_FIELDS(OP, cp, d)                                                                                      \
    CP_ARRAY(OP, cp, (d)->regs);                                                                                       \
    CP_ARRAY(OP, cp, (d)->clut);                                                                                       \
    CP_FIELD(OP, cp, (d)->dac);                                                                                        \
    CP_FIELD(OP, cp, (d)->pcbr0);                                                                                      \
    CP_FIELD(OP, cp, (d)->pcbr1);                                                                                      \
    CP_ARRAY(OP, cp, (d)->clk_reg);                                                                                    \
    CP_FIELD(OP, cp, (d)->clock_hz);                                                                                   \
    OP((cp), (d)->vram, (d)->vram_size);                                                                               \
    CP_FIELD(OP, cp, (d)->blanked)

dafb_t *dafb_init(uint32_t vram_size, uint8_t monitor) {
    dafb_t *dafb = (dafb_t *)calloc(1, sizeof(dafb_t));
    if (!dafb)
        return NULL;
    dafb->drq_in[0] = dafb->drq_in[1] = line_input_none(); // unconnected until the board connects them
    dafb->vram_size = vram_size;
    dafb->vram = (uint8_t *)calloc(1, vram_size);
    dafb->display.cpu_mem = dafb->vram; // CPU stores into it are tracked (display.h)
    dafb->display.cpu_mem_size = vram_size;
    dafb->blank = (uint8_t *)calloc(1, DAFB_BLANK_STRIDE * DAFB_BLANK_HEIGHT);
    if (!dafb->vram || !dafb->blank) {
        free(dafb->vram);
        free(dafb->blank);
        free(dafb);
        return NULL;
    }

    dafb_set_monitor_sense(dafb, monitor);
    // The sense drive lines wake up tristated: the ROM's very first $01C
    // read (before it writes anything) must return the monitor's passive
    // code.  A reset value of 0 reads as "all driven low" → code 0 → the
    // ROM silently configures a 21" two-page display (observed).
    dafb->regs[DAFB_SENSE >> 2] = 0x7u;

    dafb_poweron_display(dafb, /*cold*/ true);
    return dafb;
}

// Load a saved DAFB over one as built, then what derives from it.
void dafb_load(dafb_t *dafb, checkpoint_t *cp) {
    DAFB_CP_FIELDS(system_read_checkpoint_data, cp, dafb);
    clut_view(dafb); // the mono view follows the restored CLUT
    // Still between a /RESET and the ROM's mode set: stay blanked rather
    // than letting reconfigure() un-blank on registers half programmed.
    if (dafb->blanked)
        dafb_present_blanked(dafb);
    else
        reconfigure(dafb);
    // ...and the INTERRUPT LEVEL, which is derived from the register file
    // exactly as the descriptor is: put back, not driven -- the board's
    // /SLOTIRQ aggregate takes its copy from the VIA2 pins it drives, which
    // are VIA2's saved state.  Without it line_set's edge filter would
    // miss the next status change.  The Quadra's whole VBL chain hangs off
    // this level.
    line_restore(&dafb->irq, irq_active(dafb));
}

static display_t *dafb_fb_resolve(void *owner) {
    return dafb_display((dafb_t *)owner);
}
static uint64_t dafb_fb_base(void *owner) {
    // The guest physical address of the first displayed byte: the VRAM
    // window at DAFB_VRAM_BASE plus where the Swatch scan base points.  Held
    // blanked, the scan runs from the blank, which is not in VRAM: 0.
    dafb_t *d = (dafb_t *)owner;
    return d ? display_guest_addr(&d->display, d->vram, d->vram_size, DAFB_VRAM_BASE) : 0;
}

void dafb_attach_objects(dafb_t *dafb) {
    if (!dafb || dafb->video_node)
        return;
    dafb->fb_node = (display_fb_node_t){.owner = dafb, .resolve = dafb_fb_resolve, .base = dafb_fb_base};
    dafb->video_node = display_attach_video_node(&dafb->fb_node, "Video (DAFB)");
}

void dafb_delete(dafb_t *dafb) {
    if (!dafb)
        return;
    display_detach_video_node(dafb->video_node);
    dafb->video_node = NULL;
    scheduler_forget_source(dafb->sched, dafb);
    free(dafb->vram);
    free(dafb->blank);
    free(dafb);
}

void dafb_checkpoint(dafb_t *dafb, checkpoint_t *cp) {
    if (!dafb || !cp)
        return;
    DAFB_CP_FIELDS(system_write_checkpoint_data, cp, dafb);
}

line_t *dafb_irq(dafb_t *dafb) {
    return &dafb->irq;
}

// Apple maps the extended-sense monitors into the bottom of the normal sense
// table starting at 8.  `video_sense=` takes that same indexed numbering, so
// 0..7 is the passive code and 8..14 name a monitor that answers the tie
// matrix.  The raw codes are Apple's extended-sense codes.
//
// Which of these the Q700 ROM actually has timings for was measured by
// sweeping every documented raw code through a ROM boot: only GoldFish
// ($2D) produces a new raster (832x624).  The rest fall back to 640x480,
// including the ones with their own DAFB entry (VGA, PAL, 19") — this ROM
// predates their tables.
static const uint8_t k_indexed_ext[] = {
    [DAFB_SENSE_INDEXED_VGA] = MAC_SENSE_EXT_VGA,
    [DAFB_SENSE_INDEXED_PAL] = 0x30u, // extendedSensePAL
    [DAFB_SENSE_INDEXED_GF] = MAC_SENSE_EXT_GF, // Apple 16", 832x624
    [DAFB_SENSE_INDEXED_19] = 0x3Au, // extendedSense19
    [DAFB_SENSE_INDEXED_MSB1] = 0x03u, // extendedMSB1
    [DAFB_SENSE_INDEXED_MSB2] = 0x0Bu, // extendedMSB2
    [DAFB_SENSE_INDEXED_MSB3] = 0x23u, // extendedMSB3
};

void dafb_set_mono(dafb_t *dafb, bool mono) {
    dafb->mono = mono;
    if (dafb->display.clut) { // a CLUT format: scan the new view
        dafb->display.clut = clut_view(dafb);
        dafb->display.clut_dirty = true;
    }
}

uint8_t dafb_monitor(const dafb_t *dafb) {
    return dafb ? dafb->monitor : 0x6u;
}

static void dafb_set_monitor_sense(dafb_t *dafb, uint8_t code) {
    dafb->monitor = code;
    if (code >= DAFB_SENSE_INDEXED_VGA && code < DAFB_SENSE_INDEXED_MAX) {
        // Extended monitor: the pins read as no-connect ($7), which is what
        // makes the ROM run the tie-matrix probe in the first place.
        dafb->sense_code = 0x7u;
        dafb->sense_ext = k_indexed_ext[code];
        dafb->sense_ext_on = true;
        return;
    }
    dafb->sense_ext_on = false;
    dafb->sense_code = code & 0x7u;
}

void dafb_set_version(dafb_t *dafb, uint8_t version) {
    if (dafb)
        dafb->version = version & 0x7u;
}

void dafb_set_ac842a(dafb_t *dafb, bool ac842a) {
    if (dafb)
        dafb->ac842a = ac842a;
}

void dafb_set_antelope(dafb_t *dafb, bool antelope) {
    if (dafb)
        dafb->pcbr1_rev = antelope ? DAFB_ANTELOPE_REV : 0;
}

void dafb_set_page_white(dafb_t *dafb, bool page_white) {
    if (!dafb)
        return;
    bool corrected = dafb->monitor == DAFB_SENSE_INDEXED_GF || dafb->monitor == 0u; // 16" and 21" RGB
    dafb->response = page_white && corrected ? crt_response_page_white : NULL;
    dafb_apply_response(dafb);
}

const line_t **dafb_scsi_drq(dafb_t *dafb, int chan) {
    return &dafb->drq_in[chan & 1]; // channel 0 or 1
}

uint8_t *dafb_vram(dafb_t *dafb) {
    return dafb ? dafb->vram : NULL;
}

uint32_t dafb_vram_size(dafb_t *dafb) {
    return dafb ? dafb->vram_size : 0;
}

display_t *dafb_display(dafb_t *dafb) {
    return dafb ? &dafb->display : NULL;
}

void dafb_reset(dafb_t *dafb) {
    if (!dafb)
        return;
    memset(dafb->regs, 0, sizeof(dafb->regs));
    memset(dafb->touched, 0, sizeof(dafb->touched));
    dafb->regs[DAFB_SENSE >> 2] = 0x7u; // sense drives tristate at reset
    memset(dafb->clk_reg, 0, sizeof(dafb->clk_reg));
    dafb->pcbr0 = 0;
    dafb->pcbr1 = 0;
    ramdac_seq_init(&dafb->dac, 0);
    dafb->clock_hz = 0;
    dafb->timing_valid = false;
    line_set(&dafb->irq, false); // reset drops the line
    // ...and the presentation state that is DERIVED from those registers.
    // Zeroing the register file is not a reset of the chip if the descriptor
    // it produced survives.  The Swatch comes out of /RESET with sync off,
    // so the raster is black until the ROM programs a mode.
    dafb_poweron_display(dafb, /*cold*/ false);
    dafb->blanked = true;
    dafb_present_blanked(dafb);
}

// Power-on (its class's: a new machine, and a power cycle before the
// /RESET): VRAM is lost, and the controller comes up as a cold build does --
// the power-on raster, scanning out black -- instead of showing the last
// session's picture until the ROM's first mode set.
void dafb_power_on(dafb_t *dafb) {
    memset(dafb->vram, 0, dafb->vram_size);
    dafb_poweron_display(dafb, /*cold*/ true);
}

const memory_interface_t *dafb_reg_interface(dafb_t *dafb) {
    (void)dafb;
    return &dafb_reg_iface;
}

// ============================================================
// Built-in video as a display device
// ============================================================
// The DAFB's monitor straps, in Apple's indexed numbering (dafb.h): the
// passive 3-bit codes plus the GoldFish 16" on the extended probe, each
// measured through a Q700/Q900 ROM boot ("dafb.c": only GoldFish produced a
// new raster among the extended codes).  Code 7 with no extended answer is
// an unplugged port.  The MEMC's WombatDAFB drives the same set.

// One monitor the DAFB drives: its catalogue id and its strap.
typedef struct dafb_monitor {
    const char *monitor; // catalogue id (doubles as the strap's token)
    uint8_t sense;
} dafb_monitor_t;

static const dafb_monitor_t k_dafb_monitors[] = {
    {"13in_rgb",            0x6u                 },
    {"12in_rgb",            0x2u                 },
    {"15in_portrait",       0x1u                 },
    {"15in_portrait_color", 0x5u                 },
    {"16in_rgb",            DAFB_SENSE_INDEXED_GF},
    {"21in_rgb",            0x0u                 },
    {"21in_mono",           0x3u                 },
    {"none",                0x7u                 },
    {NULL,                  0                    },
};

// Whether the monitor strapped as `sense` is monochrome (the catalog's
// `grays`)
static bool dafb_monitor_grays(uint8_t sense) {
    for (const dafb_monitor_t *m = k_dafb_monitors; m->monitor; m++) {
        if (m->sense == sense) {
            const monitor_catalog_entry_t *c = monitor_catalog_find(m->monitor);
            return c && c->grays;
        }
    }
    return false;
}

// The table's rows a ROM can show: all of them, or the passive codes only.
static bool dafb_monitor_at(bool passive_only, size_t i, const char **id, const char **monitor) {
    size_t n = 0;
    for (const dafb_monitor_t *m = k_dafb_monitors; m->monitor; m++) {
        if (passive_only && m->sense > 7)
            continue;
        if (n++ == i) {
            *id = *monitor = m->monitor;
            return true;
        }
    }
    return false;
}

bool dafb_monitor_any_at(size_t i, const char **id, const char **monitor) {
    return dafb_monitor_at(false, i, id, monitor);
}

bool dafb_monitor_passive_at(size_t i, const char **id, const char **monitor) {
    return dafb_monitor_at(true, i, id, monitor);
}

bool dafb_monitor_sense(const char *id, uint8_t *out) {
    for (const dafb_monitor_t *m = k_dafb_monitors; m->monitor; m++) {
        if (strcmp(m->monitor, id) == 0) {
            *out = m->sense;
            return true;
        }
    }
    return false;
}

// ============================================================
// The object (machine_build.h): machine.board.display
// ============================================================

// Power-on: VRAM lost and the power-on raster (black), the Swatch's frame
// clock running (a power cycle leaves it where it is), and the registers at
// their reset values -- on the MEMC boards too, whose controller is not on
// the 040's /RESET: they go with the power.
static void dafb_life_power_on(void *self) {
    dafb_power_on((dafb_t *)self);
    dafb_start_frames((dafb_t *)self);
    dafb_reset((dafb_t *)self);
}

// The built-in video's parameters: the board's video and the monitor
// strapped on its sense lines.
// Built by the engine (machine_build.h): the video with its VRAM and the
// board's variant; its own nodes (machine.video) are its constructor's.
static void *dafb_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    const dafb_params_t *p = params;
    dafb_t *dafb = dafb_init(p->video.vram_size, p->sense);
    if (!dafb) {
        LOG(0, "Error: out of memory constructing the built-in video");
        return NULL;
    }
    dafb_set_mono(dafb, dafb_monitor_grays(p->sense)); // blue gun only on a mono monitor
    dafb_attach_scheduler(dafb, cfg->scheduler);
    dafb_attach_objects(dafb); // machine.video{,.framebuffer}
    dafb_set_version(dafb, p->video.version); // 3 on the Q950 (DAFB 3)
    dafb_set_ac842a(dafb, p->video.ac842a); // AC842a x555 (Q950; the MEMC's Antelope answers it too)
    dafb_set_antelope(dafb, p->video.antelope); // the Antelope's non-zero mfg/rev
    dafb_set_page_white(dafb, p->video.page_white); // the 16" and 21" RGB's response
    return dafb;
}
OBJECT_DESTROY_WITH(dafb_build_destroy, dafb_t, dafb_delete)
// DAFB's entry
static const param_field_t dafb_fields[] = {
    PARAM_FIELD(dafb_params_t, video.vram_size, PARAM_UINT, "vram_size"),
    PARAM_FIELD(dafb_params_t, video.version, PARAM_UINT, "version"),
    PARAM_FIELD(dafb_params_t, video.ac842a, PARAM_BOOL, "ac842a"),
    PARAM_FIELD(dafb_params_t, video.antelope, PARAM_BOOL, "antelope"),
    PARAM_FIELD(dafb_params_t, video.page_white, PARAM_BOOL, "page_white"),
    PARAM_FIELD(dafb_params_t, sense, PARAM_UINT, "sense"),
};
static const object_build_ops_t dafb_build = {PARAM_FIELDS(dafb_fields), .construct = dafb_build_construct,
                                              .destroy = dafb_build_destroy};
OBJECT_LIFE_SAVE_LOAD(dafb_node_life, dafb_t, dafb_checkpoint, dafb_load, .power_on = dafb_life_power_on);

// The built-in video's scanout as the machine's display (display_role_ops_t).
static display_t *dafb_role_display(void *self) {
    return dafb_display(self);
}
static const display_role_ops_t dafb_display_role = {.display = dafb_role_display};

// The frame clock (saved)
static const event_decl_t dafb_events[] = {
    {"swatch_frame", true },
    {NULL,           false}
};

const class_desc_t dafb_node_class = {
    .events = dafb_events,
    .build = &dafb_build,
    .params_size = sizeof(dafb_params_t),
    .name = "dafb",
    .role = "display",
    .role_ops = &dafb_display_role,
    .doc = "The DAFB built-in video: its registers, CLUT, clock and VRAM",
    .life = &dafb_node_life,
};
