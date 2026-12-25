// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// platinum.c
// Platinum (343S1184) — the Power Macintosh 7200's ("Catalyst") memory and
// video controller, at $F8000000 where the 7500's Hammerhead sits, plus the
// DACula RAMDAC whose byte cells live in Grand Central at +$1B000.  One part
// controls the system bus, DRAM, ROM, L2 cache and the VRAM frame buffer
// (Apple, "Power Macintosh 7200 Computer" Developer Note, 1995, "Platinum
// Memory and Video Controller IC").
//
// Software shape:
//
//   * 128 x 32-bit registers on $10 centres, big-endian on the processor
//     bus (the Open Firmware node's `reg` is F8000000/800 — 128 x $10).
//     +$00 is the part identifier; the ROM's 68k identification picks the
//     Catalyst ProductInfo when its upper halfword reads $3001.
//   * The DRAM bank base registers, one per bank at +$60..+$D0 (8 banks:
//     four DIMM slots of up to two banks).  "Linear memory organization
//     only ... The base address for each bank is based on the sum of the
//     sizes of all the lower-numbered banks" (ibid., "Bank Base
//     Registers"); POST sizes each bank and writes those bases.
//   * The display: a timing set at reg 32..57 (horizontal in units of one
//     or two dot clocks, vertical in half-lines), the scan start as a
//     physical address (reg 16), the pitch (reg 18), the display-off
//     control (reg 24), the monitor sense lines (reg 23) and a status
//     register (reg 34) whose bit 2 is the vertical blank the video driver
//     spin-polls.
//   * VRAM: 1 MB soldered, 2 or 4 MB with expansion, linear at $F1000000
//     (a 16 MB aperture; the space past the fitted VRAM reads nothing back,
//     which is how drivers size it).
//   * DACula: addr (+$00), d1 (+$10), the indexed register port d2 (+$20,
//     index = addr) and the CLUT data port (+$30, R/G/B auto-advance).
//     Index $20 is the control register (bits 3:2 = 8/16/32 bpp, bit 1 the
//     hardware cursor, bit 4 the 64-bit VRAM organisation), $23 selects
//     which pixel-clock pair ($24/$25 or $27/$28) drives the dot clock,
//     $10/$11 the cursor X, $40 reads back the DACula type; d1 streams the
//     eight-entry cursor palette.
//   * The retrace interrupt is Grand Central line 30 (the node's
//     AAPL,interrupts), a level the driver acknowledges by reading reg 35.
//
// Register truth: the 7200 developer note; the OS driver corpus for this
// exact machine (Linux platinumfb, NetBSD platinumfb, OSF/Apple MkLinux
// video_platinum) for the register geometry, the DACula layout and the
// timing-set shape; the shipping ROM's own POST, Open Firmware and native
// video driver for the bank registers, the sense port and the status bit.

#include "display_class.h" // display_role_ops_t
#include "regfile.h"
#include "tnt.h"

#include "display.h"
#include "log.h"
#include "machine_build.h"
#include "ppc.h"
#include "scheduler.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_SHARED(control);

#define PLAT_VRAM_BASE     0xF1000000u // the frame-buffer aperture
#define PLAT_VRAM_APERTURE 0x01000000u // 16 MB decoded
#define PLAT_DECODE_TOP    0x40000000u // 1 GB of DRAM decode space

// Register indices (offset / $10).
#define PR_ID          0 // part identifier
#define PR_BANK0       6 // +$60: bank 0 base; banks 1..7 follow
#define PR_FB_BASE     16 // +$100: scan start (physical address)
#define PR_PITCH       18 // +$120: bytes per scan line
#define PR_MODE        19 // +$130
#define PR_VRAM_CFG    20 // +$140: VRAM bank configuration ($1000 = 64-bit banks)
#define PLAT_VRAM_WIDE 0x1000u
#define PR_SENSE       23 // +$170: monitor sense lines
#define PR_DISP_OFF    24 // +$180: nonzero = display off
#define PR_STATUS      34 // +$220: bit 2 = vertical blank
#define PR_VBL_ACK     35 // +$230: reading it acknowledges the retrace interrupt
#define PR_TIMING      32 // +$200: first of the 26-register timing set
#define PR_HTOTAL      44 // horizontal total - 1 (dot-clock units)
#define PR_HACT_ON     48 // horizontal display start
#define PR_HACT_OFF    49 // horizontal display end
#define PR_VTOTAL      51 // vertical total (half-lines)
#define PR_VACT_ON     55 // vertical display start (half-lines)
#define PR_VACT_OFF    56 // vertical display end (half-lines)

#define PLAT_STATUS_VBL 0x4u
#define PLAT_FB_OFF     16u

// The part identifier.  Upper halfword $3001: the 68k identification's
// Catalyst test (ROM $FFC14844 — "swap($F8000000) == $3001").
#define PLAT_ID 0x30010000u

// DACula
#define DAC_CTRL      0x20u // bits 3:2 depth, bit 1 hardware cursor (TNT_DAC_CURSOR_ON)
#define DAC_CLKSEL    0x23u // 2 = pair $24/$25 drives the clock, 3 = $27/$28
#define DAC_TYPE      0x40u // reads the DACula type
#define DAC_TYPE_NEW  0x84u // the "new" DACula (clock F = 15 MHz x c0 / (n+2) / 2^p)
#define DAC_CLOCK_REF 15000000u

// ============================================================
// DRAM
// ============================================================

// The DIMMs as banks: the largest power-of-two DIMM (4..128 MB per bank)
// that fits the remainder goes in the next slot, one bank per DIMM.
static void plat_bank_inventory(tnt_platinum_t *p, uint32_t ram) {
    uint32_t rest = ram, off = 0;
    memset(p->bank_size, 0, sizeof(p->bank_size));
    memset(p->bank_host_off, 0, sizeof(p->bank_host_off));
    for (unsigned k = 0; k < TNT_PLAT_BANKS && rest >= 0x400000u; k++) {
        uint32_t size = 0x8000000u; // 128 MB, the largest bank
        while (size > rest)
            size >>= 1;
        p->bank_size[k] = size;
        p->bank_host_off[k] = off;
        off += size;
        rest -= size;
    }
    if (rest)
        LOG_OBJ(p->object, 0, "RAM size $%X does not decompose into banks; $%X unmapped", ram, rest);
}

// A bank base register holds the bank's base address itself, on a 4 MB
// grain: POST's sizing pass (ROM $FFF04540) writes k x $08000000 to bank k,
// probes each 128 MB window, then rewrites the bases as running sums of the
// sizes it found ($FFF045C0) — an empty bank takes the end of memory.
#define PLAT_BANK_BASE_MASK 0xFFC00000u
#define PLAT_BANK_WINDOW    0x08000000u // 128 MB: the largest bank, and POST's probe stride

static uint32_t plat_bank_base(const tnt_platinum_t *p, unsigned k) {
    return p->reg[PR_BANK0 + k] & PLAT_BANK_BASE_MASK;
}

static void plat_vram_map(tnt_platinum_t *p);
static void plat_fresh(tnt_platinum_t *p);

// The DRAM decode for one page (the claim's resolve): a bank decodes its
// DIMM, aliased, from its base up to the next bank's base or 128 MB (at
// least its own size) -- POST's probe walks the window for the highest
// address that holds a pattern, so the DRAM must echo through all of it and
// stop at the next bank.  A later bank wins where two meet; a page no bank
// decodes is empty.
static void plat_resolve(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    tnt_platinum_t *p = owner;
    uint32_t a = page << MEM_PAGE_SHIFT;
    uint8_t *host = NULL;
    for (unsigned k = 0; k < TNT_PLAT_BANKS; k++) {
        uint32_t size = p->bank_size[k];
        uint32_t base = plat_bank_base(p, k);
        if (!size || base >= PLAT_DECODE_TOP || a < base)
            continue;
        uint32_t window = PLAT_BANK_WINDOW;
        for (unsigned j = 0; j < TNT_PLAT_BANKS; j++) {
            uint32_t other = plat_bank_base(p, j);
            if (j != k && other > base && other - base < window)
                window = other - base;
        }
        if (window < size)
            window = size;
        if (base + window > PLAT_DECODE_TOP)
            window = PLAT_DECODE_TOP - base;
        if (a - base < window)
            host = ram_native_pointer(p->map, 0) + p->bank_host_off[k] + ((a - base) % size);
    }
    if (host)
        *rd = *wr = (decode_side_t){.kind = DECODE_HOST, .host = host};
    else
        *rd = *wr = (decode_side_t){.kind = DECODE_EMPTY};
}

// The DRAM decode (and the VRAM view) follow the bank registers.
static void tnt_plat_remap(tnt_platinum_t *p) {
    plat_vram_map(p);
    for (unsigned k = 0; k < TNT_PLAT_BANKS; k++)
        if (p->bank_size[k])
            LOG_OBJ(p->object, 2, "bank %u: $%X bytes at $%08X", k, p->bank_size[k], plat_bank_base(p, k));
    memory_decode_changed(p->map, 0, PLAT_DECODE_TOP);
}

// ============================================================
// Display
// ============================================================

// The depth the DACula control register (index $20) selects.
static uint32_t plat_bpp(const tnt_platinum_t *p) {
    return tnt_fb_bpp(p->dac_reg[DAC_CTRL]);
}

// Where the scan starts in VRAM: pixel 0 is 16 bytes past the programmed
// scan start (the drivers' frame-buffer offset is reg 16 + $10).
static uint32_t plat_scan_base(const tnt_platinum_t *p) {
    return (p->reg[PR_FB_BASE] + PLAT_FB_OFF - PLAT_VRAM_BASE) & (PLAT_VRAM_APERTURE - 1u);
}

// Dot clocks per horizontal timing unit: the largest of 1/2/4 whose active
// width still fits the programmed pitch (the 512-wide modes count single
// dots, the 640..1152 modes pairs, the 1280 modes quads).
static uint32_t plat_hunit(const tnt_platinum_t *p) {
    uint32_t on = p->reg[PR_HACT_ON], off = p->reg[PR_HACT_OFF];
    uint32_t bpx = plat_bpp(p) / 8u, pitch = p->reg[PR_PITCH];
    if (off <= on || !pitch)
        return 2;
    uint32_t units = off - on, u = 1;
    while (u < 4 && units * (u * 2) * bpx <= pitch)
        u *= 2;
    return u;
}

// The DACula table, materialized for the depth (tnt_fb.c).
static void plat_refresh_clut(tnt_platinum_t *p) {
    tnt_fb_refresh_clut(&p->fb, &p->pal, p->dac_reg[DAC_CTRL]);
}

// The DACula hardware cursor (control register bit 1): the same scheme as
// its RaDACal sibling on Control (control.c), composited by the shared
// code (tnt_fb.c) over the programmed scan.  X is DACula registers $10
// (high) / $11 (low).
static void plat_compose(tnt_platinum_t *p) {
    tnt_fb_compose(&p->fb, &p->pal, p->dac_reg[DAC_CTRL], (uint32_t)p->dac_reg[0x10] << 8 | p->dac_reg[0x11],
                   plat_scan_base(p), p->vram_size);
}

// Re-derive the display descriptor from the timing set and the DACula.
static void tnt_plat_update(tnt_platinum_t *p) {
    if (!p->fb.blank)
        return;
    uint32_t bpp = plat_bpp(p);
    uint32_t pitch = p->reg[PR_PITCH];
    uint32_t hon = p->reg[PR_HACT_ON], hoff = p->reg[PR_HACT_OFF];
    uint32_t von = p->reg[PR_VACT_ON], voff = p->reg[PR_VACT_OFF];
    uint32_t width = (hoff > hon) ? (hoff - hon) * plat_hunit(p) : 640u;
    uint32_t height = (voff > von) ? (voff - von) / 2u : 480u;
    if (width == 0 || width > 2048u)
        width = 640u;
    if (height == 0 || height > 1536u)
        height = 480u;
    p->fb.display.format = tnt_fb_format(p->dac_reg[DAC_CTRL]);
    p->fb.display.par_w = 0;
    p->fb.display.par_h = 0;
    p->fb.display.crt_response = NULL;
    uint32_t stride = pitch ? pitch : width * (bpp / 8u);
    uint32_t base = plat_scan_base(p);
    bool blanked = p->reg[PR_DISP_OFF] != 0 || pitch == 0;
    display_set_scanout(&p->fb.display, blanked ? NULL : p->fb.vram, p->vram_size, base, stride, width, height,
                        p->fb.blank, TNT_VRAM_SIZE);
    plat_refresh_clut(p);
    p->fb.display.shape_dirty = true;
    p->fb.display.fb_dirty = true;
    p->fb.display.clut_dirty = true;
    plat_compose(p);
    LOG_OBJ(p->object, 2, "mode: %ux%u %ubpp stride=%u base=+$%X dac_ctrl=$%02X%s", width, height, bpp, stride, base,
            p->dac_reg[DAC_CTRL], p->fb.display.bits == p->fb.blank ? " BLANKED" : "");
}

// The raster's descriptor (the platinum class's display), NULL before init.
display_t *tnt_plat_display(tnt_platinum_t *p) {
    if (!p->fb.blank)
        return NULL;
    plat_fresh(p);
    return &p->fb.display;
}

// The host frame: re-composite the cursor over live VRAM, mark the frame dirty.
void tnt_plat_host_vbl(tnt_platinum_t *p) {
    if (!p->fb.blank)
        return;
    // Back to live VRAM, then the cursor composite over it (a frame's worth
    // of guest drawing bypasses the renderer either way).
    if (p->fb.display.bits == p->fb.compose)
        p->fb.display.bits = p->fb.vram + plat_scan_base(p);
    plat_compose(p);
    p->fb.display.fb_dirty = true;
}

// The programmed dot clock in Hz (the "new" DACula's formula), 0 while
// unprogrammed.
static uint64_t plat_dot_clock_hz(const tnt_platinum_t *p) {
    unsigned i = (p->dac_reg[DAC_CLKSEL] == 3u) ? 0x27u : 0x24u;
    uint32_t c0 = p->dac_reg[i], c1 = p->dac_reg[i + 1];
    if (!c0)
        return 0;
    return (uint64_t)DAC_CLOCK_REF * c0 / ((c1 & 0x1Fu) + 2u) / (1u << (c1 >> 5));
}

static uint64_t plat_frame_ns(tnt_platinum_t *p) {
    uint64_t dot = plat_dot_clock_hz(p);
    uint64_t htotal = ((uint64_t)p->reg[PR_HTOTAL] + 1u) * plat_hunit(p);
    uint64_t vtotal = p->reg[PR_VTOTAL] / 2u;
    if (!dot || !p->reg[PR_HTOTAL] || !vtotal || p->reg[PR_DISP_OFF])
        return TNT_VBL_FALLBACK_NS;
    return tnt_fb_period_ns(htotal, vtotal, dot);
}

// The frame phase as a line number, against the programmed totals.
static bool plat_in_vblank(tnt_platinum_t *p) {
    uint32_t vtotal = p->reg[PR_VTOTAL] / 2u;
    uint32_t von = p->reg[PR_VACT_ON] / 2u, voff = p->reg[PR_VACT_OFF] / 2u;
    if (!vtotal || vtotal > 4096u || voff <= von || voff > vtotal) {
        vtotal = 525u;
        von = 45u;
        voff = 525u;
    }
    uint32_t line;
    if (!tnt_fb_scan_line(&p->fb, plat_frame_ns(p), vtotal, 0, &line))
        return false;
    return line < von || line >= voff;
}

// ============================================================
// Retrace interrupt — Grand Central line 30
// ============================================================

#define PLAT_INT_VBL 30

// Every retrace raises line 30 as a LEVEL, held until the driver
// acknowledges it by reading reg 35 (+$230): the ROM's video driver's
// interrupt handler (the native routine the ndrv installs, decoded live at
// RAM $440F0 under System 7.5.3) is exactly two `lwz` of $F8000230 followed
// by its VBL service — which is where it applies the gamma and CLUT loads
// it defers.  The NanoKernel classifies a TNT interrupt from Levels & Mask,
// so an edge-only pulse never reaches the driver (System 7.6 then never
// loads its gamma table and the desktop shows as one flat grey).  The rate
// is the programmed raster's (dot clock over the totals), nominal 60 Hz
// until programmed.
static void plat_vbl_event(void *source, uint64_t data) {
    (void)data;
    tnt_platinum_t *p = source;
    if (!p->reg[PR_DISP_OFF]) {
        p->vbl_pending = 1;
        tnt_gc_set_source(p->gc, PLAT_INT_VBL, true);
    }
    p->vbl_armed = 1;
    scheduler_new_cpu_event(p->fb.sched, p->ev_vbl, 0, 0, plat_frame_ns(p));
}

// Start the retrace clock once; it runs for the machine's lifetime (a reset
// does not cancel a pending scheduler event, so the armed flag survives it).
static void plat_vbl_arm(tnt_platinum_t *p) {
    if (p->vbl_armed)
        return;
    p->vbl_armed = 1;
    scheduler_new_cpu_event(p->fb.sched, p->ev_vbl, 0, 0, plat_frame_ns(p));
}

// ============================================================
// Monitor sense (reg 23): bits 2/1/0 = lines A/B/C; writing 0 drives a line
// low, 1 releases it.  The read returns the lines INVERTED — a bit reads 1
// where the line is low (driven, or strapped to ground by the monitor):
// with every driver off, the ROM's video driver picks 640x870 portrait
// (Apple sense 1, A and B grounded) from a read of 6 — Linux's
// read_platinum_sense complements the read for the same reason.
// ============================================================

static uint32_t plat_sense_read(tnt_platinum_t *p) {
    uint32_t levels = p->reg[PR_SENSE] & ~(uint32_t)p->mon_grounded & 7u;
    return (p->reg[PR_SENSE] & ~7u) | (~levels & 7u);
}

// ============================================================
// The register window
// ============================================================

// `peek`: an inspection, which must not acknowledge the VBL.
static uint32_t plat_reg_read(tnt_platinum_t *p, unsigned idx, bool peek) {
    switch (idx) {
    case PR_SENSE:
        return plat_sense_read(p);
    case PR_STATUS:
        return (p->reg[idx] & ~PLAT_STATUS_VBL) | (plat_in_vblank(p) ? PLAT_STATUS_VBL : 0u);
    case PR_VBL_ACK:
        if (!peek && p->vbl_pending) {
            p->vbl_pending = 0;
            tnt_gc_set_source(p->gc, PLAT_INT_VBL, false);
        }
        return p->reg[idx];
    default:
        return p->reg[idx];
    }
}

static void plat_reg_written(tnt_platinum_t *p, unsigned idx) {
    if (idx >= PR_BANK0 && idx < PR_BANK0 + TNT_PLAT_BANKS) {
        tnt_plat_remap(p);
        return;
    }
    switch (idx) {
    case PR_VRAM_CFG:
        plat_vram_map(p);
        break;
    case PR_FB_BASE:
    case PR_PITCH:
    case PR_DISP_OFF:
    case PR_HACT_ON:
    case PR_HACT_OFF:
    case PR_VACT_ON:
    case PR_VACT_OFF:
        tnt_plat_update(p);
        break;
    default:
        break;
    }
}

// Byte read of the register window (offsets 0..$7FF), big-endian lanes.
static uint8_t tnt_plat_read(tnt_platinum_t *p, uint32_t offset, bool peek) {
    if (offset >= TNT_PLAT_REGS * 0x10u) {
        if (!peek)
            LOG_OBJ(p->object, 1, "read beyond the register file: +$%03X", offset);
        return 0;
    }
    uint32_t lane = offset & 0xFu;
    uint32_t value = plat_reg_read(p, offset >> 4, peek);
    uint8_t b = (lane < 4) ? be_lane8(value, lane) : 0;
    LOG_OBJ(p->object, 5, "read  +$%03X -> $%02X (reg $%08X) pc=$%08X", offset, b, value, ppc_get_pc(p->cpu));
    return b;
}

// Byte write of the register window; a register acts once its last lane lands.
static void tnt_plat_write(tnt_platinum_t *p, uint32_t offset, uint8_t value) {
    if (offset >= TNT_PLAT_REGS * 0x10u || (offset & 0xFu) >= 4) {
        LOG_OBJ(p->object, 1, "write outside the register lanes: +$%03X = $%02X", offset, value);
        return;
    }
    unsigned idx = offset >> 4;
    be_lane8_set(&p->reg[idx], offset & 3u, value);
    if (idx == PR_ID)
        p->reg[PR_ID] = PLAT_ID;
    LOG_OBJ(p->object, 4, "write +$%03X = $%02X (reg now $%08X) pc=$%08X", offset, value, p->reg[idx],
            ppc_get_pc(p->cpu));
    // Act once the register's last lane lands (the bus writes longwords as
    // four byte lanes through the window's byte path).
    if ((offset & 3u) == 3u)
        plat_reg_written(p, idx);
}

// ============================================================
// DACula (Grand Central +$1B000)
// ============================================================

// A cell read: the indexed register port d2 (+$20) is the DACula's own
// file, the rest are the shared ports (tnt_fb.c).
static uint8_t dac_read(tnt_platinum_t *p, uint32_t offset, bool peek) {
    if ((offset & 0x30u) != 0x20u)
        return tnt_dac_port_read(&p->dac, &p->pal, offset, peek);
    uint8_t a = ramdac_seq_addr(&p->dac);
    if (a == DAC_TYPE)
        return DAC_TYPE_NEW;
    return p->dac_reg[a];
}

// A DACula cell read (Grand Central +$1B000).
static uint8_t tnt_plat_dac_read(tnt_platinum_t *p, uint32_t offset) {
    return dac_read(p, offset, false);
}

// The same cell without the read's RGB-phase step.
static uint8_t tnt_plat_dac_peek(tnt_platinum_t *p, uint32_t offset) {
    return dac_read(p, offset, true);
}

// A DACula cell write.
static void tnt_plat_dac_write(tnt_platinum_t *p, uint32_t offset, uint8_t value) {
    uint8_t idx, a = ramdac_seq_addr(&p->dac);
    if ((offset & 0x30u) == 0x20u) {
        LOG_OBJ(p->object, 4, "DACula reg[$%02X] = $%02X", a, value);
        p->dac_reg[a] = value;
        if (a == DAC_CTRL || a == 0x10u || a == 0x11u)
            tnt_plat_update(p);
    } else if (tnt_dac_port_write(&p->dac, &p->pal, offset, value, &idx)) {
        LOG_OBJ(p->object, 4, "CLUT[$%02X] = %02X %02X %02X pc=$%08X", idx, p->pal.clut[idx][0], p->pal.clut[idx][1],
                p->pal.clut[idx][2], ppc_get_pc(p->cpu));
        plat_refresh_clut(p);
    }
}

// ============================================================
// VRAM aperture past the fitted VRAM: reads nothing, drops writes
// ============================================================

static void vhole_log(void *ctx, uint32_t offset, bool write, uint32_t value) {
    tnt_platinum_t *p = ctx;
    LOG_OBJ(p->object, 1, "VRAM aperture +$%06X past the fitted VRAM: %s $%X pc=$%08X", offset + p->vram_size,
            write ? "write" : "read", value, ppc_get_pc(p->cpu));
}
static uint8_t vhole_read8(void *ctx, uint32_t offset) {
    vhole_log(ctx, offset, false, 0);
    return 0;
}
static uint16_t vhole_read16(void *ctx, uint32_t offset) {
    vhole_log(ctx, offset, false, 0);
    return 0;
}
static uint32_t vhole_read32(void *ctx, uint32_t offset) {
    vhole_log(ctx, offset, false, 0);
    return 0;
}
static void vhole_write8(void *ctx, uint32_t offset, uint8_t value) {
    vhole_log(ctx, offset, true, value);
}
static void vhole_write16(void *ctx, uint32_t offset, uint16_t value) {
    vhole_log(ctx, offset, true, value);
}
static void vhole_write32(void *ctx, uint32_t offset, uint32_t value) {
    vhole_log(ctx, offset, true, value);
}

// ============================================================
// The half bank.  The soldered 1 MB is a 32-bit-wide half bank; under the
// 64-bit organisation (reg 20 bit 12, which every driver selects to size
// VRAM) it backs only the even longword of each doubleword.  The ROM's
// video driver writes two adjacent longwords at +0/+4 (and at +2 MB) and
// reads them back: +4 lost is "half bank, 1 MB" (driver state 984 = 0,
// 995 = 1), and it then programs the 32-bit organisation ($11) the 1 MB
// modes run in.  Without this the driver takes the soldered VRAM for a
// full 2 MB bank and sets 32 bpp modes the VRAM cannot hold.
// ============================================================

static bool plat_half_bank_wide(tnt_platinum_t *p) {
    return p->vram_size == 0x100000u && (p->reg[PR_VRAM_CFG] & PLAT_VRAM_WIDE);
}

static uint8_t vhalf_read8(void *ctx, uint32_t offset) {
    return (offset & 4u) ? 0 : ((tnt_platinum_t *)ctx)->fb.vram[offset];
}
static uint16_t vhalf_read16(void *ctx, uint32_t offset) {
    return (uint16_t)((vhalf_read8(ctx, offset) << 8) | vhalf_read8(ctx, offset + 1));
}
static uint32_t vhalf_read32(void *ctx, uint32_t offset) {
    return ((uint32_t)vhalf_read16(ctx, offset) << 16) | vhalf_read16(ctx, offset + 2);
}
static void vhalf_write8(void *ctx, uint32_t offset, uint8_t value) {
    if (!(offset & 4u))
        ((tnt_platinum_t *)ctx)->fb.vram[offset] = value;
}
static void vhalf_write16(void *ctx, uint32_t offset, uint16_t value) {
    vhalf_write8(ctx, offset, (uint8_t)(value >> 8));
    vhalf_write8(ctx, offset + 1, (uint8_t)value);
}
static void vhalf_write32(void *ctx, uint32_t offset, uint32_t value) {
    vhalf_write16(ctx, offset, (uint16_t)(value >> 16));
    vhalf_write16(ctx, offset + 2, (uint16_t)value);
}

// The frame-buffer aperture's page (the claim's resolve): the fitted VRAM,
// straight or through the half bank's even-longword view, and the empty
// sockets above it.
static void plat_vram_resolve(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    tnt_platinum_t *p = owner;
    uint32_t off = (page << MEM_PAGE_SHIFT) - PLAT_VRAM_BASE, vsize = p->vram_size;
    if (off >= vsize) // offsets past the fitted VRAM (vhole_log)
        *rd = *wr = (decode_side_t){
            .kind = DECODE_DEVICE, .dev = &p->vram_if, .dev_context = p, .base_addr = PLAT_VRAM_BASE + vsize};
    else if (plat_half_bank_wide(p))
        *rd = *wr =
            (decode_side_t){.kind = DECODE_DEVICE, .dev = &p->vhalf_if, .dev_context = p, .base_addr = PLAT_VRAM_BASE};
    else
        *rd = *wr = (decode_side_t){.kind = DECODE_HOST, .host = p->fb.vram + off};
}

// The aperture's decode follows the VRAM configuration register.
static void plat_vram_map(tnt_platinum_t *p) {
    memory_decode_changed(p->map, PLAT_VRAM_BASE, PLAT_VRAM_APERTURE);
}

// ============================================================
// Lifecycle
// ============================================================

// Power-on registers (VRAM and the DIMM inventory survive), and the decode
// and descriptor they give.
static void plat_reset_regs(tnt_platinum_t *p) {
    uint8_t armed = p->vbl_armed;
    memset(p, 0, offsetof(tnt_platinum_t, bank_size));
    p->vbl_armed = armed;
    p->reg[PR_ID] = PLAT_ID;
    p->reg[PR_SENSE] = 7u;
    p->reg[PR_DISP_OFF] = 7u;
    // Power-on: every bank at its sum-of-lower-banks base, the layout POST
    // re-establishes after sizing.
    uint32_t base = 0;
    for (unsigned k = 0; k < TNT_PLAT_BANKS; k++) {
        p->reg[PR_BANK0 + k] = base;
        base += p->bank_size[k];
    }
    ramdac_seq_init(&p->dac, 0);
    ramdac_seq_init(&p->pal.crsr_seq, 0);
}

// The board's /RESET: the power-on registers; the retrace clock keeps
// running (armed once, it re-arms itself).
void tnt_plat_reset(tnt_platinum_t *p) {
    plat_reset_regs(p);
    plat_vbl_arm(p);
    tnt_plat_remap(p);
    tnt_plat_update(p);
}

// A load marked the descriptor stale: derive it from the registers.
static void plat_fresh(tnt_platinum_t *p) {
    if (!p->fb.stale)
        return;
    p->fb.stale = false;
    tnt_plat_update(p);
}

static display_t *plat_fb_resolve(void *owner) {
    return tnt_plat_display(owner);
}

static uint64_t plat_fb_base(void *owner) {
    tnt_platinum_t *p = owner;
    if (p->fb.blank)
        plat_fresh(p);
    return display_guest_addr(&p->fb.display, p->fb.vram, p->vram_size, PLAT_VRAM_BASE);
}

// The DACula behind Grand Central +$1B000 (tnt.h).
static uint8_t plat_dac_read(void *chip, uint32_t offset) {
    return tnt_plat_dac_read(chip, offset);
}
static uint8_t plat_dac_peek(void *chip, uint32_t offset) {
    return tnt_plat_dac_peek(chip, offset);
}
static void plat_dac_write(void *chip, uint32_t offset, uint8_t value) {
    tnt_plat_dac_write(chip, offset, value);
}
const tnt_dac_ops_t tnt_platinum_dac = {.read = plat_dac_read, .peek = plat_dac_peek, .write = plat_dac_write};

// The register window at $F8000000: byte cycles, wider ones big-endian.
static uint8_t plat_win_read8(void *ctx, uint32_t offset) {
    return tnt_plat_read(ctx, offset, false);
}
static uint8_t plat_win_peek8(void *ctx, uint32_t offset) {
    return tnt_plat_read(ctx, offset, true);
}
static void plat_win_write8(void *ctx, uint32_t offset, uint8_t value) {
    tnt_plat_write(ctx, offset, value);
}
static uint16_t plat_win_read16(void *ctx, uint32_t offset) {
    return (uint16_t)((plat_win_read8(ctx, offset) << 8) | plat_win_read8(ctx, offset + 1));
}
static uint32_t plat_win_read32(void *ctx, uint32_t offset) {
    return ((uint32_t)plat_win_read16(ctx, offset) << 16) | plat_win_read16(ctx, offset + 2);
}
static void plat_win_write16(void *ctx, uint32_t offset, uint16_t value) {
    plat_win_write8(ctx, offset, (uint8_t)(value >> 8));
    plat_win_write8(ctx, offset + 1, (uint8_t)value);
}
static void plat_win_write32(void *ctx, uint32_t offset, uint32_t value) {
    plat_win_write16(ctx, offset, (uint16_t)(value >> 16));
    plat_win_write16(ctx, offset + 2, (uint16_t)value);
}

// ============================================================
// The object (machine_build.h)
// ============================================================

// Its block: the chip state -- everything before the DIMM inventory and the
// monitor strap, which are construction data -- and its VRAM.  The decode
// and the VRAM pages it owns follow the registers just read (its own
// regions); the display descriptor derived from them is stale.
static void plat_life_save(void *self, checkpoint_t *cp) {
    tnt_platinum_t *p = self;
    system_write_checkpoint_data(cp, p, offsetof(tnt_platinum_t, bank_size));
    system_write_checkpoint_data(cp, p->fb.vram, p->vram_size); // the fitted VRAM only
}
static void plat_life_load(void *self, checkpoint_t *cp) {
    tnt_platinum_t *p = self;
    system_read_checkpoint_data(cp, p, offsetof(tnt_platinum_t, bank_size));
    system_read_checkpoint_data(cp, p->fb.vram, p->vram_size);
    tnt_plat_remap(p);
    p->fb.stale = true;
}

// Power-on: the retrace clock, armed unless it
// runs already -- a power cycle keeps the phase of the free-running clock
// the build started.
static void plat_power_on(void *self) {
    plat_vbl_arm(self);
}
// The block: the registers, then the fitted VRAM (its size is board data,
// which the load reads the record against; any size passes here).
static bool plat_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)params, (void)facts;
    const uint64_t sizes[] = {offsetof(tnt_platinum_t, bank_size), 0};
    return checkpoint_check_record_sizes(cp, path, sizes, 2);
}
static const object_life_t plat_life = {
    .save = plat_life_save, .load = plat_life_load, .power_on = plat_power_on, .check = plat_check};

// The DIMM inventory, the strap, the buffers, the register window, the empty
// aperture, machine.video, the DRAM claim, and the power-on registers.
static void *plat_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    tnt_platinum_t *p = calloc(1, sizeof *p);
    if (!p)
        return NULL;
    p->object = self;
    uint32_t kb = tnt_board(cfg)->vram_kb;
    if (kb == 0 || kb * 1024u > TNT_VRAM_SIZE)
        kb = 1024u;
    p->vram_size = kb * 1024u;
    p->map = cfg->memory_map;
    p->cpu = cfg->ppc;
    plat_bank_inventory(p, memory_ram_size(cfg->memory_map));
    p->mon_grounded = (uint8_t)(~(uint8_t)desc_int(desc_root(cfg->desc), "builtin_sense", MACHINE_SENSE_NONE) & 7u);
    if (tnt_fb_alloc(&p->fb, cfg, "Platinum", p->object) != 0) {
        free(p);
        return NULL;
    }
    p->ev_vbl = scheduler_new_event_type(p->fb.sched, p, "vbl", plat_vbl_event);
    p->window = (memory_interface_t){.read_uint8 = plat_win_read8,
                                     .read_uint16 = plat_win_read16,
                                     .read_uint32 = plat_win_read32,
                                     .write_uint8 = plat_win_write8,
                                     .write_uint16 = plat_win_write16,
                                     .write_uint32 = plat_win_write32,
                                     .peek_uint8 = plat_win_peek8};
    memory_map_add(cfg->memory_map, TNT_HH_BASE, MEM_PAGE_SIZE, "Platinum", &p->window, p);
    // The aperture's claim: the fitted VRAM (plat_vram_resolve), the rest
    // of it answering as empty sockets.
    p->vhalf_if = (memory_interface_t){.read_uint8 = vhalf_read8,
                                       .read_uint16 = vhalf_read16,
                                       .read_uint32 = vhalf_read32,
                                       .write_uint8 = vhalf_write8,
                                       .write_uint16 = vhalf_write16,
                                       .write_uint32 = vhalf_write32};
    p->vram_if = (memory_interface_t){.read_uint8 = vhole_read8,
                                      .read_uint16 = vhole_read16,
                                      .read_uint32 = vhole_read32,
                                      .write_uint8 = vhole_write8,
                                      .write_uint16 = vhole_write16,
                                      .write_uint32 = vhole_write32};
    memory_claim(p->map, &(decode_claim_t){.owner = p,
                                           .base = PLAT_VRAM_BASE,
                                           .size = PLAT_VRAM_APERTURE,
                                           .level = 1,
                                           .resolve = plat_vram_resolve,
                                           .name = "Platinum VRAM"});
    p->fb.display.response_dirty = true;
    tnt_fb_attach_node(&p->fb, plat_fb_resolve, plat_fb_base, p, "Video (Platinum)");
    memory_claim(p->map, &(decode_claim_t){.owner = p,
                                           .base = 0,
                                           .size = PLAT_DECODE_TOP,
                                           .level = 1,
                                           .resolve = plat_resolve,
                                           .name = "Platinum DRAM"});
    plat_reset_regs(p);
    tnt_plat_remap(p);
    tnt_plat_update(p);
    return p;
}

static void plat_destroy(void *state, config_t *cfg) {
    tnt_platinum_t *p = state;
    scheduler_forget_source(cfg->scheduler, p);
    tnt_fb_free(&p->fb);
    free(p);
}
static const object_build_ops_t plat_build = {.construct = plat_construct, .destroy = plat_destroy};

// Its raster as the machine's display (display_role_ops_t): the Catalyst
// board's built-in video is no slot device.
static display_t *plat_role_display(void *self) {
    return tnt_plat_display(self);
}
static const display_role_ops_t plat_display_role = {.display = plat_role_display};

// The retrace clock (saved)
static const event_decl_t plat_events[] = {
    {"vbl", true },
    {NULL,  false}
};

const class_desc_t tnt_platinum_class = {
    .events = plat_events,
    .build = &plat_build,
    .life = &plat_life,
    .name = "platinum",
    .role = "display",
    .role_ops = &plat_display_role,
    .doc = "Platinum: the Catalyst board's memory controller and video",
};

// ============================================================
// The built-in port
// ============================================================

// The monitors the port can present, by passive sense code.
static const struct {
    const char *id, *monitor;
    uint8_t sense;
} plat_monitors[] = {
    {"hires",    "13in_rgb",      0x6u},
    {"twopage",  "21in_rgb",      0x0u},
    {"portrait", "15in_portrait", 0x1u},
    {"rubik",    "12in_rgb",      0x2u},
    {NULL,       NULL,            0   },
};

static bool plat_monitor_at(size_t i, const char **id, const char **monitor) {
    if (i >= sizeof plat_monitors / sizeof plat_monitors[0] - 1)
        return false;
    *id = plat_monitors[i].id;
    *monitor = plat_monitors[i].monitor;
    return true;
}

static bool plat_monitor_sense(const char *id, uint8_t *out_sense) {
    for (size_t i = 0; id && plat_monitors[i].id; i++)
        if (strcmp(plat_monitors[i].id, id) == 0) {
            *out_sense = plat_monitors[i].sense;
            return true;
        }
    return false;
}

const builtin_video_desc_t tnt_platinum_video = {
    .detail = "Platinum",
    .monitor_at = plat_monitor_at,
    .monitor_sense = plat_monitor_sense,
    .default_monitor = "13in_rgb",
};
