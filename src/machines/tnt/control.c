// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// control.c
// Control (343S1154) — the TNT onboard video controller on the Chaos
// display (VCI) bus, plus the RaDACal RAMDAC whose byte registers live in
// Grand Central at +$1B000.  The 7200 uses Platinum instead; the AV
// subsystem (planb/sixty6) is a gated follow-up.
//
// Software shape (all boot-verified against the shipping ROM's own probe):
//
//   * PCI device 11 on the Chaos bus — a real pci_device_t on the generic
//     core (core/peripherals/pci/), whose type-0 header answers the ROM's
//     probe-slots and whose two BARs — $14 (the 4 KB register block) and
//     $18 (the 64 MB VRAM aperture) — the firmware sizes and assigns
//     inside the $90000000 VCI memory space.  The BAR sizes are the ROM's
//     own literals (OpenFW reg builder: $02000018/$4000000,
//     $02000014/$1000).
//   * 32 little-endian 32-bit registers on $10 centres (the controlfb
//     register map — struct control_regs, Linux fbdev, from Paul
//     Mackerras's 1996 driver for these exact machines).
//   * VRAM as two 2 MB banks behind a mode-dependent aperture view; the
//     usable framebuffer starts at aperture +$800000 and pixel 0 sits 16
//     bytes in (CTRLFB_OFF).  Both banks are populated here: the sizing
//     probe (write/readback at +$600000 and +0 under vram_attr $31/$39)
//     finds 4 MB.
//   * RaDACal: byte-wide index/data cells on $10 centres at GC +$1B000
//     (MkLinux video_control.c hard-codes the address; NetBSD agrees for
//     the 7200's DACula) — addr +$00, cursor +$10, misc data +$20, CLUT
//     +$30.  Misc register $20 carries the depth (bits 3:2: 0/1/2 =
//     8/16/32 bpp), $21 the VRAM bank select.
//   * VBL is Grand Central interrupt 26 (TNT_INT_VBL), IPL 2 through the
//     NanoKernel mapping.  An earlier interrupt map guessed 30; the
//     shipping System's video driver settles it by toggling GC mask bit
//     26 as it writes INTR_ENA (see tnt.h).  Line 30 is the 9500's
//     second-CPU doorbell in Apple's own external-interrupt table, and
//     26 is Bandit 2's error line on a two-Bandit board — free on TNT,
//     which is why Control could have it.
//
// The pixel clock is programmed over Cuda I2C (device $50, three RdWrIIC
// packets per mode-set) and never shows in Control's own register space;
// Cuda hands those writes here (tnt_control_i2c_write), and the retrace
// period is pixel_clock / (htotal x vtotal) from them plus the period
// registers.  Geometry derives from the blank-pair registers and pitch.
//
// Register truth: linux/drivers/video/fbdev/controlfb.{c,h} [GPL-src],
// mklinux POWERMAC/video_control.c [GPL-src], the shipping ROM's OpenFW
// control node (FCode at image ~$16400) and its mode tables [ROM-RE],
// Apple "Power Macintosh 7500 and 8500 Computers" Developer Note [Apple-doc].

#include "display_timing.h"
#include "regfile.h"
#include "tnt.h"

#include "card.h"
#include "card_registry.h"
#include "config_space.h"
#include "display.h"
#include "log.h"
#include "machine_build.h"
#include "monitor_catalog.h"
#include "of_nvram.h"
#include "pci.h"
#include "ppc.h"
#include "scheduler.h"
#include "sense_ext.h"

#include <assert.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_SHARED(control, .role = "display", .classes = {"control", "platinum"});

// Register indices (offset / $10) — controlfb's struct control_regs.
#define CR_VCOUNT     0 // vertical counter (read)
#define CR_VSBLANK    2 // vertical start blank (end of active, half-lines)
#define CR_VEBLANK    3 // vertical end blank (display start, half-lines)
#define CR_VPERIOD    7 // vertical period (half-lines)
#define CR_HPERIOD    9 // horizontal period - 2 (2-px units)
#define CR_HSBLANK    10 // horizontal start blank (end of active, 2-px units)
#define CR_HEBLANK    11 // horizontal end blank (display start, 2-px units)
#define CR_CTRL       18 // display control ($400 blanks; $03/$30 gate syncs)
#define CR_START_ADDR 19 // framebuffer start (low 5 bits zero)
#define CR_PITCH      20 // bytes between scan lines
#define CR_MON_SENSE  21 // monitor sense drive/read
#define CR_VRAM_ATTR  22 // VRAM bank enable/geometry ($31/$39/$51)
#define CR_MODE       23 // depth/mode pair (with RaDACal $20)
#define CR_INTR_ENA   25 // interrupt (VBL) enable
#define CR_INTR_STAT  26 // interrupt status

// Interrupt bit assignment within INTR_ENA/INTR_STAT: the VBL is BIT 2.
// The ROM's control ndrv enables $4 (then $C) and spin-polls INTR_STAT
// bit 2 for the vertical retrace during its mode-set — a status in bit 0
// leaves it polling forever.
#define CONTROL_INT_VBL 0x4u
// INTR_ENA bit 3 gates the interrupt OUTPUT, and dropping it is the
// ACKNOWLEDGE: the System driver's VBL ISR services each frame with the
// ENA $C -> $4 -> $C dance (never touching INTR_STAT, which it merely
// polls during the mode-set spin).  Without clearing the pending latch
// on that falling edge the line re-asserts on the $C and the ISR loops
// at interrupt speed — a 33 kHz storm that starves the cursor tasks.
#define CONTROL_INT_GATE 0x8u

// BAR geometry: the ROM's own reg-builder literals.
#define CONTROL_BAR_REGS_SIZE 0x1000u
#define CONTROL_BAR_VRAM_SIZE 0x4000000u

// Pixel 0 sits 16 bytes into the framebuffer (controlfb's CTRLFB_OFF).
#define CONTROL_FB_OFF 16u

// The pixel-clock synthesiser: Cuda I2C device $50, subaddresses 1..3
// carrying {p0, p1, p2}, dot clock = 3.9064 MHz x p1 x 2^p2 / p0 (the
// Apple RAMDAC-family M/N/P scheme; Valkyrie and Platinum use the same
// reference).  The retrace rate is then dot_clock / (htotal x vtotal),
// where htotal = (hperiod + 2) x 2 pixels and vtotal = vperiod / 2 lines.
// Until the chip is programmed — power-on, the blanked window of a
// mode-set, zero totals, a half-written mode line — the event keeps the
// nominal 60 Hz it always ran at, so boot behaviour is unchanged.
//
// What the shipping ROM's own driver programs, captured live [ROM-RE]:
//   * 640x480 (the 13"/14" strap, extended sense $2B): {14, 27, 2} =
//     30.135 MHz over hperiod 430 / vperiod 1050 = 864 x 525 -> 66.43 Hz.
//     That is Apple's 640x480 @ 66.67 Hz raster (30.24 MHz nominal), NOT
//     the VGA 60 Hz one -- so the old constant was 10% slow on the boot
//     mode, and the synthesiser's nearest ratio lands 0.35% under nominal.
//   * 1152x870 (the 21" strap, sense 0): {11, 35, 3} = 99.44 MHz over
//     hperiod 726 / vperiod 1830 = 1456 x 915 -> 74.63 Hz (100 MHz and
//     75.06 Hz nominal).  The 2-pixel horizontal unit holds above 1024
//     wide, at least for the ROM's own mode table.
#define CONTROL_I2C_CLOCK     0x50u
#define CONTROL_PIXCLOCK_BASE 3906400u // Hz

// The stock monitor on the sense lines (tnt_builtin_video's default): an
// AppleColor Hi-Res 13"/14"
// strap — line C tied to ground, A/B floating.  Raw sense 6, extended walk
// $2B, which selects the 640x480 timing set in the ROM's own mode table (the
// $2B literal sits at the head of the OpenFW timing-table list).  The pick
// lives in tnt_control_t.mon_grounded (bit mask, lines {A,B,C} = bits
// {2,1,0}); this was a compile-time constant, pinning every TNT machine to
// 640x480 whatever the guest asked for.

// The built-in port's monitors are the Control kind's rows (control_monitors,
// below), as the RBV's are its pseudo-slot card's.
const builtin_video_desc_t tnt_builtin_video = {
    .detail = "Control",
    .default_monitor = "13in_rgb",
    .slot_monitors = true,
};

static void control_compose(tnt_control_t *c);
static void tnt_control_update(tnt_control_t *c);
static void control_fresh(tnt_control_t *c);

// ============================================================
// Presentation — rebuild the display descriptor from the registers
// ============================================================

// Its node: its card's (the source of its log records); NULL for the board's
// bare clock synthesiser, which has no card.
static struct object *control_object(const tnt_control_t *c) {
    return c->dev ? c->dev->object : NULL;
}

// The depth the RaDACal control register (misc $20) selects.
static uint32_t depth_bpp(const tnt_control_t *c) {
    return tnt_fb_bpp(c->rad_ctrl);
}

// The RaDACal table, materialized for the depth (tnt_fb.c).
static void control_refresh_clut(tnt_control_t *c) {
    tnt_fb_refresh_clut(&c->fb, &c->pal, c->rad_ctrl);
}

// Scan base inside the 4 MB store: the bank the attribute selects (the 2 MB
// modes; the $40 bit marks the 4 MB interleaved layout at 0), plus the
// programmed start address and the 16-byte pixel-0 offset.  update() and
// compose() must agree on this or the cursor composites over the wrong page.
static uint32_t control_scan_base(const tnt_control_t *c) {
    uint32_t attr = c->reg[CR_VRAM_ATTR];
    uint32_t base = (!(attr & 0x40u) && (attr & 0x08u)) ? 0x200000u : 0u;
    return base + c->reg[CR_START_ADDR] + CONTROL_FB_OFF;
}

// Re-derive the whole descriptor from the register file.  Called on init,
// reset, restore and every geometry-relevant register write — all rare.
static void tnt_control_update(tnt_control_t *c) {
    if (!c->fb.blank)
        return; // registers poked before init (machine bring-up)

    uint32_t bpp = depth_bpp(c);
    uint32_t pitch = c->reg[CR_PITCH];
    // Active width comes from the horizontal blank pair (2-pixel units;
    // the ROM's 640x480 mode line: hsblank 393, heblank 73 -> 640).  The
    // pitch is the scan-line STRIDE and can carry a pan/scroll margin
    // (the boot's 32 bpp mode programs 2592 = 640*4 + 32), so deriving
    // width from it paints the margin as junk pixels.
    uint32_t hs = c->reg[CR_HSBLANK], he = c->reg[CR_HEBLANK];
    uint32_t width = (hs > he) ? (hs - he) * 2u : ((pitch != 0) ? pitch / (bpp / 8u) : 640u);
    uint32_t vs = c->reg[CR_VSBLANK], ve = c->reg[CR_VEBLANK];
    uint32_t height = (vs > ve) ? (vs - ve) / 2u : 480u;
    if (width == 0 || width > 2048u)
        width = 640u;
    if (height == 0 || height > 1536u)
        height = 480u;

    c->fb.display.format = tnt_fb_format(c->rad_ctrl);
    c->fb.display.par_w = 0;
    c->fb.display.par_h = 0;
    uint32_t stride = (pitch != 0) ? pitch : width * (bpp / 8u);
    uint32_t base = control_scan_base(c);

    // The $400 control bit blanks the raster, and so does an unprogrammed
    // pitch -- nothing sane is being scanned.  Either way the descriptor is
    // settled in one place: display_set_scanout decides `bits` and the
    // geometry together, so a scan the 4 MB store cannot back (CR_PITCH is
    // 12 bits wide, which reaches 12 MB at 32 bpp) falls to the blank buffer
    // with a height the blank buffer can actually serve, instead of keeping
    // the large geometry over a clamped fill.
    bool blanked = (c->reg[CR_CTRL] & 0x400u) || pitch == 0;
    display_set_scanout(&c->fb.display, blanked ? NULL : c->fb.vram, TNT_VRAM_SCAN_SIZE, base, stride, width, height,
                        c->fb.blank, TNT_VRAM_SIZE);
    blanked = c->fb.display.bits == c->fb.blank;

    control_refresh_clut(c);
    control_compose(c);
    c->fb.display.shape_dirty = true;
    display_mark_dirty(&c->fb.display);
    c->fb.display.clut_dirty = true;
    // Control derives its raster from the CRTC, which is right for a
    // programmable timing generator -- but naming the standard timing it
    // landed on makes a misprogrammed mode line obvious in the log.
    const char *timing = display_timing_name(width, height);
    LOG_OBJ(control_object(c), 2, "Control: mode: %ux%u%s%s %ubpp stride=%u mode_reg=%u rad_ctrl=$%02X clut=%s%s",
            width, height, timing ? " " : "", timing ? timing : "", bpp, c->fb.display.stride, c->reg[CR_MODE],
            c->rad_ctrl, c->fb.display.clut ? "yes" : "no", blanked ? " BLANKED" : "");
}

// The RaDACal hardware cursor (misc $20 bit 1).  Decoded live from the
// System driver's own draw code (RAM ndrv, clear loop / shifted-image
// blit at $1C1A24/$1C1B08 era pcs):
//   * The cursor image plane lives in the 16 bytes BEFORE each row's
//     pixel 0 — the very reason pixel 0 sits CONTROL_FB_OFF(16) bytes
//     into the framebuffer — with a row stride equal to the CURRENT
//     pitch: every depth's mode line programs a 32-byte row margin
//     (640-wide: 2592/1312/672 at 32/16/8 bpp).  plane(L) = scan_base
//     + L*pitch - 16.
//   * Each row is 8 bytes = 16 pixels at 4 bits: nibble bit 3 = opaque,
//     low 3 bits index the 8-entry cursor palette (the ColorSpec table
//     streamed through the RaDACal +$10 port with entry auto-advance).
//   * X position: misc $10 (high) / $11 (low), hotspot-biased by one.
//     Y is implicit — the driver clears the old rows and draws the new.
// The ROM ndrv leaves the cursor disabled (T11 unchanged).
//
// The composite itself is the shared one (tnt_fb.c), over the scan base
// update() programmed and the misc $10/$11 X pair.
static void control_compose(tnt_control_t *c) {
    tnt_fb_compose(&c->fb, &c->pal, c->rad_ctrl, RD_BE16(c->rad_misc), control_scan_base(c), TNT_VRAM_SCAN_SIZE);
}

static struct display *tnt_control_display(tnt_control_t *c) {
    if (!c->fb.blank)
        return NULL;
    control_fresh(c);
    return &c->fb.display;
}

// The host frame: refresh the cursor composite.  Live VRAM shown is tracked
// (display.h); a composite is the chip's own frame, rebuilt and so changed.
void tnt_control_host_vbl(tnt_control_t *c) {
    if (c->fb.blank) {
        control_compose(c); // refresh the hardware-cursor composite
        if (c->fb.display.bits == c->fb.compose)
            display_mark_dirty(&c->fb.display);
    }
}

// ============================================================
// VBL — Grand Central interrupt 26, a LEVEL held until acknowledged
// ============================================================

// The GC line mirrors INTR_STAT & INTR_ENA: the System's video driver
// services its VBL from an interrupt handler that reads INTR_STAT and
// W1Cs it — the line must stay ASSERTED until that acknowledge, or the
// kernel's dispatch (which samples the live Levels) never sees the
// source and the driver's SlotVBL chain (cursor tasks!) starves.  The
// ROM ndrv's polled use (T11) is indifferent to the line.
static void control_vbl_sync(tnt_control_t *c) {
    tnt_gc_set_source(c->gc, TNT_INT_VBL, c->vbl_pending && (c->reg[CR_INTR_ENA] & CONTROL_INT_VBL));
}

// Control's own vertical retrace, and NOT the Macintosh 60.15 Hz tick.
//
// Worth saying explicitly because the two look like the same number badly
// typed.  The frame tick (tnt_tick is the family's share of it) pulses VIA1
// CA1 once per scheduler frame-unit -- that is MAC_VBL_PERIOD, 60.15 Hz, and
// it is what paces Ticks, the Time Manager and cursor blink (tnt/tnt.md §1).
// This event is a different wire: Grand Central interrupt 26, the retrace the
// ndrv spin-polls during a mode-set.  Changing this 60 to 60.15 would conflate
// the monitor with the machine clock.
//
// The faithful model is neither constant: on the real chip the rate is
// pixel_clock / (htotal x vtotal), which control_frame_ns derives from the
// period registers and the synthesiser parameters the driver wrote over Cuda
// I2C.  The nominal 60 Hz survives only as the fallback for an unprogrammed
// chip; it is not a drifted copy of MAC_VBL_PERIOD, the two are not measuring
// the same thing.

// The programmed dot clock in Hz, 0 while the synthesiser is unprogrammed.
static uint64_t control_dot_clock_hz(const tnt_control_t *c) {
    uint32_t p0 = c->clk[0], p1 = c->clk[1], p2 = c->clk[2];
    if (p0 == 0 || p1 == 0 || p2 > 7u)
        return 0;
    return ((uint64_t)CONTROL_PIXCLOCK_BASE * p1 << p2) / p0;
}

// The retrace period in ns: the programmed raster against the programmed
// dot clock, or the nominal fallback until both are in place.
static uint64_t control_frame_ns(tnt_control_t *c) {
    uint64_t dot_hz = control_dot_clock_hz(c);
    uint64_t htotal = ((uint64_t)c->reg[CR_HPERIOD] + 2u) * 2u; // pixels per line
    uint64_t vtotal = c->reg[CR_VPERIOD] / 2u; // lines per frame
    if (dot_hz == 0 || c->reg[CR_HPERIOD] == 0 || vtotal == 0 || (c->reg[CR_CTRL] & 0x400u))
        return TNT_VBL_FALLBACK_NS; // unprogrammed or blanked
    return tnt_fb_period_ns(htotal, vtotal, dot_hz);
}

// Log the retrace the registers currently give, whenever a write could
// have moved it (mode-line, control and clock writes — all rare).
static void control_log_frame(tnt_control_t *c) {
    uint64_t ns = control_frame_ns(c);
    uint64_t dot_hz = control_dot_clock_hz(c);
    LOG_OBJ(control_object(c), 2,
            "Control: retrace %llu ns (%llu.%02llu Hz)%s: dot %llu Hz (p0=%u p1=%u p2=%u) htotal=%u vtotal=%u",
            (unsigned long long)ns, (unsigned long long)(1000000000ull / ns),
            (unsigned long long)((100000000000ull / ns) % 100u),
            (ns == TNT_VBL_FALLBACK_NS && dot_hz == 0) ? " [fallback]" : "", (unsigned long long)dot_hz, c->clk[0],
            c->clk[1], c->clk[2], (c->reg[CR_HPERIOD] + 2u) * 2u, c->reg[CR_VPERIOD] / 2u);
}

static void control_vbl_event(void *source, uint64_t data) {
    (void)data;
    tnt_control_t *c = source;
    c->vbl_armed = 0;
    if (!(c->reg[CR_INTR_ENA] & CONTROL_INT_VBL))
        return; // disabled while the event was in flight: go quiet
    c->vbl_pending = 1;
    c->vbl_origin = scheduler_cpu_cycles(c->fb.sched);
    control_vbl_sync(c);
    c->vbl_armed = 1;
    scheduler_new_cpu_event(c->fb.sched, c->ev_vbl, 0, 0, control_frame_ns(c));
}

static void control_vbl_arm(tnt_control_t *c) {
    if (c->vbl_armed || !(c->reg[CR_INTR_ENA] & CONTROL_INT_VBL))
        return;
    c->vbl_armed = 1;
    c->vbl_origin = scheduler_cpu_cycles(c->fb.sched); // the coming VBL lands one frame on
    scheduler_new_cpu_event(c->fb.sched, c->ev_vbl, 0, 0, control_frame_ns(c));
}

// The pixel-clock synthesiser on Cuda's I2C bus: subaddress i (1..3) takes
// clock parameter i-1.  Anything else on the bus is not ours.
bool tnt_control_i2c_write(void *ctx, uint8_t slave, const uint8_t *data, int len) {
    tnt_control_t *c = ctx;
    if (slave != CONTROL_I2C_CLOCK)
        return false;
    if (len < 2 || data[0] < 1u || data[0] > 3u) {
        LOG_OBJ(control_object(c), 1, "Control: clock synthesiser write ignored (sub=$%02X len=%d)",
                (len >= 1) ? data[0] : 0u, len);
        return true;
    }
    c->clk[data[0] - 1u] = data[1];
    LOG_OBJ(control_object(c), 2, "Control: clock synthesiser p%u = %u", data[0] - 1u, data[1]);
    if (data[0] == 3u)
        control_log_frame(c); // the third write completes the triple
    return true;
}

// ============================================================
// The register block (BAR $14): 32 x 32-bit LE on $10 centres
// ============================================================

// Live vertical counter: the time since the last vertical blank (the VBL
// event's own stamp) against the derived retrace period, scaled to the
// programmed vertical period, so it reads 0 as the VBL interrupt fires.
// Guests poll it for vertical-blank waits.
static uint32_t control_vcount(tnt_control_t *c) {
    uint32_t vtotal = c->reg[CR_VPERIOD] / 2u;
    if (vtotal == 0 || vtotal > 4096u)
        vtotal = 525u;
    uint32_t line;
    return tnt_fb_scan_line(&c->fb, control_frame_ns(c), vtotal, c->vbl_origin, &line) ? line : 0;
}

// Monitor sense readback: bits 5:3 tristate line A/B/C (1 = driver off),
// bits 2:0 the driven levels; lines read back at bits 8:6 (A/B/C), each
// low when driven low or strapped to ground (wired-AND).
// While the ROM drives exactly one line low (the extended walk), the other
// two read the monitor's tie answer (sense_ext.h); a monitor with no ties
// answers with its straps, so its extended code is its passive one.
static uint32_t control_sense_read(tnt_control_t *c) {
    uint32_t v = c->reg[CR_MON_SENSE] & 0x3Fu;
    uint8_t drive = 7u; // the lines driven low, active low: bit 2 = A .. bit 0 = C
    for (int i = 0; i < 3; i++)
        if (!((v >> (5 - i)) & 1u) && !((v >> (2 - i)) & 1u))
            drive &= (uint8_t) ~(1u << (2 - i));
    uint8_t ext = 0;
    if (mac_sense_extended(c->mon_ext, drive, &ext))
        return v | ((uint32_t)ext << 6);
    uint32_t lines = 0;
    for (int i = 0; i < 3; i++) { // i: 0=A, 1=B, 2=C
        uint32_t drive_off = (v >> (5 - i)) & 1u;
        uint32_t level = (v >> (2 - i)) & 1u;
        uint32_t line = drive_off ? 1u : level;
        if ((c->mon_grounded >> (2 - i)) & 1u)
            line = 0; // the monitor straps this line to ground
        lines |= line << (8 - i);
    }
    return v | lines;
}

static uint32_t control_reg_read(tnt_control_t *c, uint32_t offset) {
    uint32_t idx = offset >> 4;
    if ((offset & 0xFu) != 0 || idx >= TNT_CONTROL_REGS) {
        LOG_OBJ(control_object(c), 1, "Control: register read off-centre +$%03X", offset);
        return 0;
    }
    switch (idx) {
    case CR_VCOUNT:
        return control_vcount(c);
    case CR_MON_SENSE:
        return control_sense_read(c);
    case CR_INTR_STAT:
        return c->vbl_pending ? CONTROL_INT_VBL : 0;
    default:
        return c->reg[idx];
    }
}

static void control_reg_write(tnt_control_t *c, uint32_t offset, uint32_t value) {
    uint32_t idx = offset >> 4;
    if ((offset & 0xFu) != 0 || idx >= TNT_CONTROL_REGS) {
        LOG_OBJ(control_object(c), 1, "Control: register write off-centre +$%03X = $%08X", offset, value);
        return;
    }
    LOG_OBJ(control_object(c), 4, "Control: reg[%u] = $%08X", idx, value);
    if (idx == CR_VRAM_ATTR && value != c->reg[idx] && c->dev)
        pci_bar_host_changed(c->dev); // the aperture's layout decides its host pages
    c->reg[idx] = value;
    switch (idx) {
    case CR_START_ADDR:
    case CR_PITCH:
    case CR_VRAM_ATTR:
    case CR_MODE:
    case CR_VSBLANK:
    case CR_VEBLANK:
    case CR_HSBLANK:
    case CR_HEBLANK:
        tnt_control_update(c);
        break;
    case CR_VPERIOD:
    case CR_HPERIOD:
        control_log_frame(c); // the raster totals: the retrace period moved
        break;
    case CR_CTRL:
        tnt_control_update(c);
        control_log_frame(c); // blank/unblank switches the fallback in or out
        break;
    case CR_INTR_ENA:
        if (!(value & CONTROL_INT_VBL) || !(value & CONTROL_INT_GATE))
            c->vbl_pending = 0; // gate dropped: the acknowledge
        if (value & CONTROL_INT_VBL)
            control_vbl_arm(c);
        control_vbl_sync(c);
        break;
    case CR_INTR_STAT:
        c->vbl_pending = 0; // any status write acknowledges
        control_vbl_sync(c);
        break;
    default:
        break;
    }
}

// ============================================================
// VRAM aperture (BAR $18) — the mode-dependent bank view
// ============================================================
// The 64 MB aperture repeats the 8 MB view; the usable framebuffer is the
// +$800000 half ("the low half is a different view of the same memory").
// In the 2 MB modes bank 1 answers at +0 and bank 2 shows through at
// +$600000 — the sizing probe's contract; absent space between accepts
// writes and does not read back.  The $40 attribute bit selects the 4 MB
// linear layout.

// Map an aperture offset to a store offset; a negative errno = unbacked (probe hole).
static int64_t vram_map(tnt_control_t *c, uint32_t offset) {
    uint32_t off = offset & 0x7FFFFFu; // 8 MB view, repeated
    uint32_t attr = c->reg[CR_VRAM_ATTR];
    uint32_t m;
    if (attr & 0x40u)
        m = off & (TNT_VRAM_SIZE - 1u); // 4 MB linear (attr $51)
    else if (off < 0x200000u)
        m = off; // bank 1
    else if (off >= 0x600000u)
        m = 0x200000u + (off & 0x1FFFFFu); // bank 2 shows through
    else
        return -EINVAL; // the hole between the banks
    // An unfitted bank: the sizing probe's writes do not read back
    return m < c->vram_fitted ? (int64_t)m : -1;
}

// The aperture page at `offset` as host bytes (pci_bar_backing_host): the
// VRAM it maps, a byte for a byte -- every page lies in one bank or the hole.
static uint8_t *vram_host_page(void *ctx, uint32_t offset) {
    tnt_control_t *c = ctx;
    int64_t m = vram_map(c, offset);
    return m >= 0 ? c->fb.vram + m : NULL;
}

static uint8_t vram_read8(void *ctx, uint32_t offset) {
    tnt_control_t *c = ctx;
    int64_t m = vram_map(c, offset);
    return (m >= 0) ? c->fb.vram[m] : 0u;
}

static void vram_write8(void *ctx, uint32_t offset, uint8_t value) {
    tnt_control_t *c = ctx;
    int64_t m = vram_map(c, offset);
    if (m >= 0) {
        c->fb.vram[m] = value;
        display_host_written(&c->fb.display, c->fb.vram + m, 1);
    }
}

// ============================================================
// The PCI face: device 11 on the Chaos bus
// ============================================================
// Open Firmware's probe-slots reads this header through the Chaos config
// ports, then sizes and assigns exactly two BARs — $14 (the 4 KB register
// block) and $18 (the 64 MB VRAM aperture) — inside the $90000000 VCI
// memory space it claims.  The generic type-0 header (config_space.c)
// does all of that: the sizing mask, the latches and the decode.
//
// DOCUMENTED FIDELITY DEVIATION:
// Control's real vendor/device ids are unrecorded anywhere we have.  What
// the shipping ROM actually reads out of $00-$0C through Chaos is CHAOS's
// own header, because Chaos's restricted config space is all this model
// has ever exposed; those are the ids declared here, so the guest sees
// exactly the bytes it saw before this device existed.  Recovering
// Control's real ids (disassemble the Control ndrv's probe, or capture
// what the 7.6 Name Registry stores) is a one-line change here.
#define CONTROL_VENDOR_ID 0x106Bu // Apple
#define CONTROL_DEVICE_ID 0x0003u // (Chaos's id — see the note above)
#define CONTROL_REVISION  0x03u
#define CONTROL_BAR_REGS  1 // config $14
#define CONTROL_BAR_VRAM  2 // config $18

static const pci_config_decl_t control_decl = {
    .vendor_id = CONTROL_VENDOR_ID,
    .device_id = CONTROL_DEVICE_ID,
    .revision = CONTROL_REVISION,
    .class_code = 0x060000u, // (Chaos's class — see the note above)
    .header_type = 0x00u,
    // Chaos ignores config writes outside its two readable BAR offsets, so
    // software can never set the command register: the device decodes its
    // assigned BARs unconditionally, which is what the hardware does and
    // what this model did before the command register existed.
    .command_reset = PCI_CMD_MEM_SPACE,
    .bar =
        {
              [CONTROL_BAR_REGS] = {.size = CONTROL_BAR_REGS_SIZE, .kind = PCI_BAR_MEM},
              [CONTROL_BAR_VRAM] = {.size = CONTROL_BAR_VRAM_SIZE, .kind = PCI_BAR_MEM},
              },
};

// The device's own data is the chip: Control is one object, its PCI header
// and its registers, VRAM and RaDACal.
static tnt_control_t *control_chip(const pci_device_t *dev) {
    return dev->priv;
}

static display_t *control_pci_display(pci_device_t *dev) {
    return tnt_control_display(control_chip(dev));
}

// The VRAM a power cycle loses (the slot's default power cycle).
static size_t control_pci_vram(pci_device_t *dev, uint8_t **base) {
    *base = control_chip(dev)->fb.vram;
    return TNT_VRAM_SIZE;
}

static const char *control_pci_name(const pci_device_t *dev) {
    (void)dev;
    return "Control";
}

// The guest physical address of the first displayed byte: the VRAM BAR's
// base, plus the +$800000 half the usable framebuffer is in, plus the scan
// start's place in the bank view vram_map decodes (the inverse of that map:
// the 4 MB linear layout is the store itself; in the 2 MB modes bank 2 shows
// through at +$600000).  Taken from the registers, not from `bits`, which
// points at the composite while the hardware cursor is up.  0 while blanked.
static uint64_t tnt_control_fb_base(tnt_control_t *c) {
    if (c->fb.blank)
        control_fresh(c);
    if (!c->fb.vram || !c->fb.display.bits || c->fb.display.bits == c->fb.blank || !c->dev ||
        !pci_cfg_bar_enabled(c->dev, CONTROL_BAR_VRAM))
        return 0;
    uint32_t store = control_scan_base(c);
    uint32_t view = store; // bank 1, or the 4 MB linear layout
    if (!(c->reg[CR_VRAM_ATTR] & 0x40u) && store >= 0x200000u)
        view = 0x600000u + (store - 0x200000u); // bank 2 shows through
    return (uint64_t)pci_cfg_bar_base(c->dev, CONTROL_BAR_VRAM) + 0x800000u + view;
}

static uint64_t control_pci_fb_base(pci_device_t *dev) {
    return tnt_control_fb_base(control_chip(dev));
}

static void control_pci_teardown(pci_device_t *dev, config_t *cfg) {
    tnt_control_t *c = control_chip(dev);
    scheduler_forget_source(cfg->scheduler, c);
    tnt_control_free(c);
}

// PCI RST#: the chip's registers to power-on (VRAM survives).
static void control_pci_reset(pci_device_t *dev, config_t *cfg) {
    (void)cfg;
    tnt_control_reset(control_chip(dev));
}

// The card's block after its header: the chip's registers and VRAM.
static void control_pci_save(pci_device_t *dev, checkpoint_t *cp) {
    tnt_control_save(control_chip(dev), cp);
}
static void control_pci_load(pci_device_t *dev, checkpoint_t *cp) {
    tnt_control_load(control_chip(dev), cp);
}

// The card's records after its header: the registers and the VRAM.
static bool control_pci_check(checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)facts;
    return tnt_control_check(cp, path, true);
}

static const pci_device_ops_t control_pci_ops = {
    .teardown = control_pci_teardown,
    .reset = control_pci_reset,
    .display = control_pci_display,
    .fb_base = control_pci_fb_base,
    .vram = control_pci_vram,
    .checkpoint_save = control_pci_save,
    .checkpoint_restore = control_pci_load,
    .checkpoint_check = control_pci_check,
    .name = control_pci_name,
};

// The card kind.  Control is soldered down, so it attaches BUILTIN (the 9500's
// stand-in BUILTIN_FALLBACK) and is instantiable only where a machine's slot
// table names it — it can never be offered on a socket
// (pci_card_fits_socket).  The slot table makes it the display bridge's
// soldered function, machine.board.display_bridge.display: one object, its
// PCI header the generic layer's and its registers, VRAM and RaDACal the
// device's own data (tnt_control_t).
static const nubus_monitor_t control_monitors[];
static int control_init(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts) {
    (void)rom;
    // The monitor's extended answer: its row's (or its strap's), and every
    // line floating with no cable
    const card_monitor_t *row = card_monitor_row(control_monitors, opts->monitor);
    display_set_monitor(&((tnt_control_t *)dev->priv)->fb.display, row ? row->monitor : NULL);
    return tnt_control_start(dev->priv, dev, cfg, opts->sense, card_monitor_ext_sense(row));
}

// The monitors the built-in port can present, by the 3-bit passive sense
// code (display_timing.h): the ROM's extended walk reads the grounded lines
// and picks the timing set.  Restricted to the eight passive codes, as the
// PDM's list is: monitors Apple told apart by per-line strapping are not
// modelled.  Grounding all three (sense 0) is what makes Open Firmware
// program 1152x870.  The ids are the port's tokens (what the legacy
// monitor= argument names); the first is the stock monitor, which the 9500's
// stand-in senses when no card's monitor is there to borrow.
//
// "twopage" is sense 0, which the 21" Color and the 21" Two-Page displays
// share; without the extended answers that tell them apart it is offered as
// the one this port renders, the 21" Color.
static const nubus_monitor_t control_monitors[] = {
    {.id = "hires", .monitor = "13in_rgb", .width = 640, .height = 480, .sense_code = 0x6},
    {.id = "twopage", .monitor = "21in_rgb", .width = 1152, .height = 870, .sense_code = 0x0},
    {.id = "portrait", .monitor = "15in_portrait", .width = 640, .height = 870, .sense_code = 0x1},
    {.id = "rubik", .monitor = "12in_rgb", .width = 512, .height = 384, .sense_code = 0x2},
    // The multiple-scan displays (the developer notes' 15/17/20-inch rows):
    // the Hi-Res's passive code 6 with their own extended answers, one per
    // scan band.  Width and height are the raster Open Firmware and the ROM's
    // driver start each band in (measured).
    {.id = "multiscan_15",
     .monitor = "multiscan_15",
     .width = 640,
     .height = 480,
     .sense_code = 0x6,
     .ext_sense = MAC_SENSE_EXT_MSB1},
    {.id = "multiscan_17",
     .monitor = "multiscan_17",
     .width = 832,
     .height = 624,
     .sense_code = 0x6,
     .ext_sense = MAC_SENSE_EXT_MSB2},
    {.id = "multiscan_20",
     .monitor = "multiscan_20",
     .width = 1152,
     .height = 870,
     .sense_code = 0x6,
     .ext_sense = MAC_SENSE_EXT_MSB3},
    {0},
};

// The retrace clock (saved)
static const event_decl_t control_events[] = {
    {"vbl", true },
    {NULL,  false}
};

const pci_card_kind_t tnt_control_kind = {
    .id = "tnt_control",
    .events = control_events,
    .class_name = "control",
    .display_name = "Built-in video",
    .attach = PCI_ATTACH_BUILTIN,
    .card_class = "display",
    .monitors = control_monitors,
    .ops = &control_pci_ops,
    .decl = &control_decl,
    .priv_size = sizeof(tnt_control_t),
    .init = control_init,
};

// ============================================================
// RaDACal (Grand Central +$1B000) — byte cells on $10 centres
// ============================================================

// A cell read; the cursor and CLUT data ports step their RGB phase (and the
// entry) unless it is an inspection (`peek`).  The misc port (+$20) is
// RaDACal's own register file; the rest are the shared ports (tnt_fb.c).
static uint8_t rad_read(tnt_control_t *c, uint32_t offset, bool peek) {
    if ((offset & 0x30u) != 0x20u)
        return tnt_dac_port_read(&c->rad, &c->pal, offset, peek);
    switch (ramdac_seq_addr(&c->rad)) {
    case 0x20:
        return c->rad_ctrl;
    case 0x21:
        return c->rad_bank;
    case 0x10:
    case 0x11:
        return c->rad_misc[ramdac_seq_addr(&c->rad) & 1u];
    default:
        return c->rad_reg[ramdac_seq_addr(&c->rad)];
    }
}

static uint8_t tnt_control_rad_read(tnt_control_t *c, uint32_t offset) {
    return rad_read(c, offset, false);
}

static uint8_t tnt_control_rad_peek(tnt_control_t *c, uint32_t offset) {
    return rad_read(c, offset, true);
}

static void tnt_control_rad_write(tnt_control_t *c, uint32_t offset, uint8_t value) {
    uint8_t addr = ramdac_seq_addr(&c->rad);
    uint8_t idx;
    switch (offset & 0x30u) {
    case 0x20:
        LOG_OBJ(control_object(c), 4, "Control: RaDACal misc[$%02X] = $%02X", addr, value);
        switch (addr) {
        case 0x20:
            c->rad_ctrl = value; // depth control — geometry follows
            tnt_control_update(c);
            break;
        case 0x21:
            c->rad_bank = value;
            break;
        case 0x10:
        case 0x11:
            c->rad_misc[addr & 1u] = value;
            break;
        default:
            // Indices with no modelled function still hold what was
            // written: MacTest Pro's Color Look Up Register test walks
            // a bit through misc $22 and reads each pattern back.
            c->rad_reg[addr] = value;
            break;
        }
        break;
    case 0x10:
        LOG_OBJ(control_object(c), 5, "Control: cursor data [%u.%u] = $%02X (pc=%08X)", addr, c->pal.crsr_seq.phase,
                value, ppc_get_pc(c->cpu));
        tnt_dac_port_write(&c->rad, &c->pal, offset, value, &idx);
        break;
    default: // the address port, and the CLUT data port (+$30)
        if (tnt_dac_port_write(&c->rad, &c->pal, offset, value, &idx)) {
            LOG_OBJ(control_object(c), 4, "Control: CLUT[$%02X] = %02X %02X %02X", idx, c->pal.clut[idx][0],
                    c->pal.clut[idx][1], c->pal.clut[idx][2]);
            control_refresh_clut(c);
        }
        break;
    }
}

// ============================================================
// The two BAR-backed regions
// ============================================================
// The bus dispatches an access inside the Chaos memory window to whichever
// device BAR decodes it (pci.c); everything unclaimed faults recoverably,
// exactly as the empty Bandit memory space does.  Each interface here sees
// an offset into ITS OWN region, so the endianness rules are local: the
// register block is little-endian longwords, the VRAM aperture is a plain
// byte array.

// --- BAR $14: the register block ---
static uint8_t regs_read8(void *ctx, uint32_t offset) {
    // Byte lane of the LE register (lane j = value bits 8j+7:8j).
    tnt_control_t *c = ctx;
    return le_lane8(control_reg_read(c, offset & ~3u), offset);
}

static uint16_t regs_read16(void *ctx, uint32_t offset) {
    return (uint16_t)((regs_read8(ctx, offset) << 8) | regs_read8(ctx, offset + 1));
}

static uint32_t regs_read32(void *ctx, uint32_t offset) {
    return TNT_LE32(control_reg_read(ctx, offset));
}

static void regs_write8(void *ctx, uint32_t offset, uint8_t value) {
    // Read-modify-write the byte lane so byte pokes of a register work.
    tnt_control_t *c = ctx;
    uint32_t reg = offset & ~3u;
    uint32_t v = control_reg_read(c, reg);
    le_lane8_set(&v, offset, value);
    control_reg_write(c, reg, v);
}

static void regs_write16(void *ctx, uint32_t offset, uint16_t value) {
    regs_write8(ctx, offset, (uint8_t)(value >> 8));
    regs_write8(ctx, offset + 1, (uint8_t)value);
}

static void regs_write32(void *ctx, uint32_t offset, uint32_t value) {
    control_reg_write(ctx, offset, TNT_LE32(value));
}

// --- BAR $18: the VRAM aperture ---
static uint16_t vram_read16(void *ctx, uint32_t offset) {
    return (uint16_t)((vram_read8(ctx, offset) << 8) | vram_read8(ctx, offset + 1));
}

static uint32_t vram_read32(void *ctx, uint32_t offset) {
    return ((uint32_t)vram_read8(ctx, offset) << 24) | ((uint32_t)vram_read8(ctx, offset + 1) << 16) |
           ((uint32_t)vram_read8(ctx, offset + 2) << 8) | vram_read8(ctx, offset + 3);
}

static void vram_write16(void *ctx, uint32_t offset, uint16_t value) {
    vram_write8(ctx, offset, (uint8_t)(value >> 8));
    vram_write8(ctx, offset + 1, (uint8_t)value);
}

static void vram_write32(void *ctx, uint32_t offset, uint32_t value) {
    vram_write8(ctx, offset, (uint8_t)(value >> 24));
    vram_write8(ctx, offset + 1, (uint8_t)(value >> 16));
    vram_write8(ctx, offset + 2, (uint8_t)(value >> 8));
    vram_write8(ctx, offset + 3, (uint8_t)value);
}

// ============================================================
// Lifecycle
// ============================================================

void tnt_control_reset(tnt_control_t *c) {
    // Power-on registers.  VRAM contents survive reset (real DRAM decays
    // over seconds; a warm restart sees the old frame).  The armed flag
    // mirrors the scheduler's pending event, which reset does not cancel —
    // a stale VBL fires once into a disabled controller and goes quiet.
    memset(c->reg, 0, sizeof(c->reg));
    c->vbl_pending = 0;
    ramdac_seq_init(&c->rad, 0);
    ramdac_seq_init(&c->pal.crsr_seq, 0);
    c->rad_ctrl = 0;
    c->rad_bank = 0;
    memset(c->rad_misc, 0, sizeof(c->rad_misc));
    memset(c->rad_reg, 0, sizeof(c->rad_reg));
    memset(c->pal.clut, 0, sizeof(c->pal.clut));
    memset(c->pal.crsr, 0, sizeof(c->pal.crsr));
    memset(c->clk, 0, sizeof(c->clk)); // synthesiser unprogrammed: nominal retrace
    // Only a seated Control drives the VBL source: the board's
    // synthesiser-only instance has no raster, and on a Network Server
    // source 26 is the second SCSI controller's.
    if (c->dev)
        tnt_gc_set_source(c->gc, TNT_INT_VBL, false);
    tnt_control_update(c);
}

// A load marked the descriptor stale: derive it from the registers.
static void control_fresh(tnt_control_t *c) {
    if (!c->fb.stale)
        return;
    c->fb.stale = false;
    tnt_control_update(c);
}

static display_t *control_fb_resolve(void *owner) {
    return tnt_control_display(owner);
}
static uint64_t control_fb_base(void *owner) {
    return tnt_control_fb_base(owner);
}

void tnt_control_init_chip(tnt_control_t *c, config_t *cfg) {
    c->cpu = cfg->ppc;
    c->fb.sched = cfg->scheduler;
    c->fb.cpu_hz = cfg->machine->freq;
}

int tnt_control_start(tnt_control_t *c, pci_device_t *dev, config_t *cfg, uint8_t sense, uint8_t ext) {
    tnt_control_init_chip(c, cfg);
    c->dev = dev;
    c->ev_vbl = scheduler_new_event_type(c->fb.sched, c, "vbl", control_vbl_event);
    // The built-in port's monitor: its slot entry's sense (the build's
    // built-in monitor).  The only place the strap is set: the chip's block
    // leaves it out (tnt_control_save).
    c->mon_grounded = (uint8_t)(~sense & 7u);
    c->mon_ext = ext;
    // The VRAM fitted: the machine's "vram" option, else the board's
    const char *opt = machine_desc_option(cfg->desc, "vram");
    uint32_t kb = opt ? (strcmp(opt, "4mb") == 0 ? 4096u : 2048u) : tnt_board(cfg)->vram_kb;
    c->vram_fitted = (kb && kb * 1024u < TNT_VRAM_SIZE) ? kb * 1024u : TNT_VRAM_SIZE;
    if (tnt_fb_alloc(&c->fb, cfg, "Control", control_object(c)) != 0) {
        c->dev = NULL;
        return -EINVAL;
    }

    // The two BAR-backed regions, handed to the bus: it maps them wherever
    // Open Firmware assigns the BARs and faults on everything else in the
    // Chaos memory window.
    c->regs_if.read_uint8 = regs_read8;
    c->regs_if.read_uint16 = regs_read16;
    c->regs_if.read_uint32 = regs_read32;
    c->regs_if.write_uint8 = regs_write8;
    c->regs_if.write_uint16 = regs_write16;
    c->regs_if.write_uint32 = regs_write32;
    c->vram_if.read_uint8 = vram_read8;
    c->vram_if.read_uint16 = vram_read16;
    c->vram_if.read_uint32 = vram_read32;
    c->vram_if.write_uint8 = vram_write8;
    c->vram_if.write_uint16 = vram_write16;
    c->vram_if.write_uint32 = vram_write32;

    // The two regions back Control's BARs; the bus seats the device on the
    // Chaos bus at the IDSEL the machine's slot table declares.
    pci_bar_backing_iface(c->dev, CONTROL_BAR_REGS, &c->regs_if, c);
    pci_bar_backing_iface(c->dev, CONTROL_BAR_VRAM, &c->vram_if, c);
    pci_bar_backing_host(c->dev, CONTROL_BAR_VRAM, vram_host_page);

    tnt_control_update(c);
    c->fb.display.response_dirty = true;
    tnt_fb_attach_node(&c->fb, control_fb_resolve, control_fb_base, c, "Video (Control)");
    return 0;
}

// The chip's block: its registers (the monitor strap is construction data,
// not in the block) and, where it has a card, its VRAM.
void tnt_control_save(tnt_control_t *c, checkpoint_t *cp) {
    system_write_checkpoint_data(cp, c, offsetof(tnt_control_t, mon_grounded));
    if (c->fb.vram)
        system_write_checkpoint_data(cp, c->fb.vram, TNT_VRAM_SIZE);
}

// Load Control over the chip as built: the display descriptor derived from
// the registers is stale now.
void tnt_control_load(tnt_control_t *c, checkpoint_t *cp) {
    system_read_checkpoint_data(cp, c, offsetof(tnt_control_t, mon_grounded));
    if (c->fb.vram)
        system_read_checkpoint_data(cp, c->fb.vram, TNT_VRAM_SIZE);
    c->fb.stale = true;
}

bool tnt_control_check(checkpoint_t *cp, const char *path, bool vram) {
    const uint64_t sizes[] = {offsetof(tnt_control_t, mon_grounded), TNT_VRAM_SIZE};
    uint64_t left = 0;
    if (!checkpoint_check_record_sizes(cp, path, sizes, vram ? 2 : 1))
        return false;
    if (checkpoint_peek_record_size(cp, &left)) {
        LOG_OBJ(NULL, 0, "Error: the checkpoint's block '%s' runs past Control's records", path);
        return false;
    }
    return true;
}

void tnt_control_free(tnt_control_t *c) {
    tnt_fb_free(&c->fb);
}

// RaDACal behind Grand Central +$1B000 (tnt.h).
static uint8_t control_dac_read(void *chip, uint32_t offset) {
    return tnt_control_rad_read(chip, offset);
}
static uint8_t control_dac_peek(void *chip, uint32_t offset) {
    return tnt_control_rad_peek(chip, offset);
}
static void control_dac_write(void *chip, uint32_t offset, uint8_t value) {
    tnt_control_rad_write(chip, offset, value);
}
const tnt_dac_ops_t tnt_control_dac = {.read = control_dac_read, .peek = control_dac_peek, .write = control_dac_write};

// The card the VCI slot seats as Control, or NULL (a Network Server, a 7200,
// or a 9500 whose sockets supply the display).
pci_device_t *tnt_control_card(config_t *cfg) {
    for (const pci_slot_decl_t *d = cfg->machine->pci_slots; d && d->slot; d++) {
        pci_device_t *dev = pci_slot_device(cfg, d->slot);
        if (dev && dev->kind == &tnt_control_kind)
            return dev;
    }
    return NULL;
}

// ============================================================
// The depth Control's driver saves in the NVRAM (Grand Central's store)
// ============================================================

// control_depth: the built-in Control video's saved depth, in bits per
// pixel, in the store behind Grand Central (its nvram).  The
// driver keeps one Name Registry record, 'gprf', whose data is {0, display
// mode, depth index 0/1/2 = 8/16/32 bpp, monitor code, 0...}; it reads it
// at boot and rewrites it when the depth changes.  0 = no record yet.
static uint8_t *gprf_data(uint8_t *nv) {
    return of_nvram_nr_find(nv, "gprf");
}

// Control's saved depth in the store (machine.board.pci_bridge[0].gc.control_depth).
DEF_GETTER(tnt_gc_attr_control_depth) {
    tnt_gc_t *gc = object_data(self);
    uint8_t *d = gc && gc->nvram ? gprf_data(gc->nvram) : NULL;
    return val_uint(1, (d && d[2] <= 2) ? (8u << d[2]) : 0);
}

// The record a first save writes for each monitor sense (Control's own
// mode number and monitor code, measured per strap).
static void gprf_mode_for_sense(uint8_t sense, uint8_t *mode, uint8_t *code) {
    switch (sense) {
    case 0x0:
        *mode = 0x12;
        *code = 0x08;
        break; // 21" two-page, 1152x870
    case 0x1:
        *mode = 0x07;
        *code = 0x05;
        break; // portrait, 640x870
    case 0x2:
        *mode = 0x02;
        *code = 0x02;
        break; // 12", 512x384
    case 0x7:
        *mode = 0x06;
        *code = 0x00;
        break; // no monitor
    default:
        *mode = 0x06;
        *code = 0x03;
        break; // 13"/14" hi-res, 640x480
    }
}

DEF_SETTER(tnt_gc_attr_control_depth_set) {
    tnt_gc_t *gc = object_data(self);
    tnt_control_t *c = gc->control;
    bool ok = true;
    uint64_t bpp = val_as_u64(&in, &ok);
    value_free(&in);
    if (gc->desc->kind != TNT_BOARD_MAC)
        return val_err("control_depth: this board has no built-in Control video");
    uint8_t idx = bpp == 8 ? 0 : bpp == 16 ? 1 : bpp == 32 ? 2 : 0xFF;
    if (!ok || idx == 0xFF)
        return val_err("control_depth: 8, 16 or 32");
    uint8_t *d = gprf_data(gc->nvram);
    if (d) {
        d[2] = idx;
        return val_none();
    }
    // No record yet: write the one the driver's first save would, for the
    // monitor on the port.  Location: PCI bus 0 through one bridge, Chaos
    // device $0B -- the Control node's path.
    static const uint8_t control_location[6] = {0x11, 0x40, 0x00, 0x00, 0x10, 0x0B};
    uint8_t mode = 0, code = 0;
    gprf_mode_for_sense((uint8_t)(~c->mon_grounded & 7u), &mode, &code);
    const uint8_t data[OF_NVRAM_NR_DATA] = {0, mode, idx, code, 0, 0, 0, 0};
    if (!of_nvram_nr_add(gc->nvram, control_location, "gprf", data))
        return val_err("control_depth: the Name Registry area is full");
    return val_none();
}
