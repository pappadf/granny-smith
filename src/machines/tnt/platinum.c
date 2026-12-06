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

#include "regfile.h"
#include "tnt.h"

#include "display.h"
#include "log.h"
#include "ppc.h"
#include "scheduler.h"

#include <string.h>

LOG_USE_CATEGORY_NAME("platinum");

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

static tnt_platinum_t *plat(config_t *cfg) {
    return tnt_st(cfg)->plat;
}

static uint32_t plat_vram_size(config_t *cfg) {
    uint32_t kb = tnt_board(cfg)->vram_kb;
    if (kb == 0 || kb * 1024u > TNT_VRAM_SIZE)
        kb = 1024u;
    return kb * 1024u;
}

// ============================================================
// DRAM
// ============================================================

// The DIMMs as banks: the largest power-of-two DIMM (4..128 MB per bank)
// that fits the remainder goes in the next slot, one bank per DIMM.
static void plat_bank_inventory(config_t *cfg) {
    tnt_platinum_t *p = plat(cfg);
    uint32_t rest = cfg->ram_size, off = 0;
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
        LOG(0, "RAM size $%X does not decompose into banks; $%X unmapped", cfg->ram_size, rest);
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

static void plat_vram_map(config_t *cfg);

// The DRAM decode for one page (the claim's resolve): a bank decodes its
// DIMM, aliased, from its base up to the next bank's base or 128 MB (at
// least its own size) -- POST's probe walks the window for the highest
// address that holds a pattern, so the DRAM must echo through all of it and
// stop at the next bank.  A later bank wins where two meet; a page no bank
// decodes is empty.
static void plat_resolve(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    config_t *cfg = owner;
    tnt_platinum_t *p = plat(cfg);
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
            host = ram_native_pointer(cfg->memory_map, 0) + p->bank_host_off[k] + ((a - base) % size);
    }
    if (host)
        *rd = *wr = (decode_side_t){.kind = DECODE_HOST, .host = host};
    else
        *rd = *wr = (decode_side_t){.kind = DECODE_EMPTY};
}

// The DRAM decode (and the VRAM view) follow the bank registers.
static void tnt_plat_remap(config_t *cfg) {
    tnt_platinum_t *p = plat(cfg);
    plat_vram_map(cfg);
    for (unsigned k = 0; k < TNT_PLAT_BANKS; k++)
        if (p->bank_size[k])
            LOG(3, "bank %u: $%X bytes at $%08X", k, p->bank_size[k], plat_bank_base(p, k));
    memory_decode_changed(cfg->memory_map, 0, PLAT_DECODE_TOP);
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
static void plat_refresh_clut(config_t *cfg) {
    tnt_state_t *st = tnt_st(cfg);
    tnt_fb_refresh_clut(st, &st->plat->pal, st->plat->dac_reg[DAC_CTRL]);
}

// The DACula hardware cursor (control register bit 1): the same scheme as
// its RaDACal sibling on Control (control.c), composited by the shared
// code (tnt_fb.c) over the programmed scan.  X is DACula registers $10
// (high) / $11 (low).
static void plat_compose(config_t *cfg) {
    tnt_state_t *st = tnt_st(cfg);
    tnt_platinum_t *p = st->plat;
    tnt_fb_compose(st, &p->pal, p->dac_reg[DAC_CTRL], (uint32_t)p->dac_reg[0x10] << 8 | p->dac_reg[0x11],
                   plat_scan_base(p), plat_vram_size(cfg));
}

// Re-derive the display descriptor from the timing set and the DACula.
static void tnt_plat_update(config_t *cfg) {
    tnt_state_t *st = tnt_st(cfg);
    tnt_platinum_t *p = st->plat;
    if (!st->blank)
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
    st->display.format = tnt_fb_format(p->dac_reg[DAC_CTRL]);
    st->display.par_w = 0;
    st->display.par_h = 0;
    st->display.crt_response = NULL;
    uint32_t stride = pitch ? pitch : width * (bpp / 8u);
    uint32_t base = plat_scan_base(p);
    bool blanked = p->reg[PR_DISP_OFF] != 0 || pitch == 0;
    display_set_scanout(&st->display, blanked ? NULL : st->vram, plat_vram_size(cfg), base, stride, width, height,
                        st->blank, TNT_VRAM_SIZE);
    plat_refresh_clut(cfg);
    st->display.shape_dirty = true;
    st->display.fb_dirty = true;
    st->display.clut_dirty = true;
    plat_compose(cfg);
    LOG(2, "mode: %ux%u %ubpp stride=%u base=+$%X dac_ctrl=$%02X%s", width, height, bpp, stride, base,
        p->dac_reg[DAC_CTRL], st->display.bits == st->blank ? " BLANKED" : "");
}

// The raster's descriptor (substrate.display), NULL before init.
static struct display *tnt_plat_display(config_t *cfg) {
    tnt_state_t *st = tnt_st(cfg);
    if (!st || !st->blank)
        return NULL;
    tnt_display_fresh(cfg);
    return &st->display;
}

// The host frame: re-composite the cursor over live VRAM, mark the frame dirty.
static void tnt_plat_host_vbl(config_t *cfg) {
    tnt_state_t *st = tnt_st(cfg);
    if (!st || !st->blank)
        return;
    // Back to live VRAM, then the cursor composite over it (a frame's worth
    // of guest drawing bypasses the renderer either way).
    if (st->display.bits == st->compose)
        st->display.bits = st->vram + plat_scan_base(st->plat);
    plat_compose(cfg);
    st->display.fb_dirty = true;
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

static uint64_t plat_frame_ns(config_t *cfg) {
    tnt_platinum_t *p = plat(cfg);
    uint64_t dot = plat_dot_clock_hz(p);
    uint64_t htotal = ((uint64_t)p->reg[PR_HTOTAL] + 1u) * plat_hunit(p);
    uint64_t vtotal = p->reg[PR_VTOTAL] / 2u;
    if (!dot || !p->reg[PR_HTOTAL] || !vtotal || p->reg[PR_DISP_OFF])
        return TNT_VBL_FALLBACK_NS;
    return tnt_fb_period_ns(htotal, vtotal, dot);
}

// The frame phase as a line number, against the programmed totals.
static bool plat_in_vblank(config_t *cfg) {
    tnt_platinum_t *p = plat(cfg);
    uint32_t vtotal = p->reg[PR_VTOTAL] / 2u;
    uint32_t von = p->reg[PR_VACT_ON] / 2u, voff = p->reg[PR_VACT_OFF] / 2u;
    if (!vtotal || vtotal > 4096u || voff <= von || voff > vtotal) {
        vtotal = 525u;
        von = 45u;
        voff = 525u;
    }
    uint32_t line;
    if (!tnt_fb_scan_line(cfg, plat_frame_ns(cfg), vtotal, &line))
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
    config_t *cfg = (config_t *)source;
    tnt_platinum_t *p = plat(cfg);
    if (!p->reg[PR_DISP_OFF]) {
        p->vbl_pending = 1;
        tnt_gc_set_source(cfg, PLAT_INT_VBL, true);
    }
    p->vbl_armed = 1;
    scheduler_new_cpu_event(cfg->scheduler, plat_vbl_event, cfg, 0, 0, plat_frame_ns(cfg));
}

// Start the retrace clock once; it runs for the machine's lifetime (a reset
// does not cancel a pending scheduler event, so the armed flag survives it).
static void plat_vbl_arm(config_t *cfg) {
    tnt_platinum_t *p = plat(cfg);
    if (p->vbl_armed)
        return;
    p->vbl_armed = 1;
    scheduler_new_cpu_event(cfg->scheduler, plat_vbl_event, cfg, 0, 0, plat_frame_ns(cfg));
}

// ============================================================
// Monitor sense (reg 23): bits 2/1/0 = lines A/B/C; writing 0 drives a line
// low, 1 releases it.  The read returns the lines INVERTED — a bit reads 1
// where the line is low (driven, or strapped to ground by the monitor):
// with every driver off, the ROM's video driver picks 640x870 portrait
// (Apple sense 1, A and B grounded) from a read of 6 — Linux's
// read_platinum_sense complements the read for the same reason.
// ============================================================

static uint32_t plat_sense_read(config_t *cfg) {
    tnt_platinum_t *p = plat(cfg);
    uint32_t levels = p->reg[PR_SENSE] & ~(uint32_t)p->mon_grounded & 7u;
    return (p->reg[PR_SENSE] & ~7u) | (~levels & 7u);
}

// ============================================================
// The register window
// ============================================================

static uint32_t plat_reg_read(config_t *cfg, unsigned idx) {
    tnt_platinum_t *p = plat(cfg);
    switch (idx) {
    case PR_SENSE:
        return plat_sense_read(cfg);
    case PR_STATUS:
        return (p->reg[idx] & ~PLAT_STATUS_VBL) | (plat_in_vblank(cfg) ? PLAT_STATUS_VBL : 0u);
    case PR_VBL_ACK:
        if (p->vbl_pending) {
            p->vbl_pending = 0;
            tnt_gc_set_source(cfg, PLAT_INT_VBL, false);
        }
        return p->reg[idx];
    default:
        return p->reg[idx];
    }
}

static void plat_reg_written(config_t *cfg, unsigned idx) {
    if (idx >= PR_BANK0 && idx < PR_BANK0 + TNT_PLAT_BANKS) {
        tnt_plat_remap(cfg);
        return;
    }
    switch (idx) {
    case PR_VRAM_CFG:
        plat_vram_map(cfg);
        break;
    case PR_FB_BASE:
    case PR_PITCH:
    case PR_DISP_OFF:
    case PR_HACT_ON:
    case PR_HACT_OFF:
    case PR_VACT_ON:
    case PR_VACT_OFF:
        tnt_plat_update(cfg);
        break;
    default:
        break;
    }
}

// Byte read of the register window (offsets 0..$7FF), big-endian lanes.
static uint8_t tnt_plat_read(config_t *cfg, uint32_t offset) {
    if (offset >= TNT_PLAT_REGS * 0x10u) {
        LOG(2, "read beyond the register file: +$%03X", offset);
        return 0;
    }
    uint32_t lane = offset & 0xFu;
    uint32_t value = plat_reg_read(cfg, offset >> 4);
    uint8_t b = (lane < 4) ? be_lane8(value, lane) : 0;
    LOG(4, "read  +$%03X -> $%02X (reg $%08X) pc=$%08X", offset, b, value, ppc_get_pc(cfg->ppc));
    return b;
}

// Byte write of the register window; a register acts once its last lane lands.
static void tnt_plat_write(config_t *cfg, uint32_t offset, uint8_t value) {
    tnt_platinum_t *p = plat(cfg);
    if (offset >= TNT_PLAT_REGS * 0x10u || (offset & 0xFu) >= 4) {
        LOG(2, "write outside the register lanes: +$%03X = $%02X", offset, value);
        return;
    }
    unsigned idx = offset >> 4;
    be_lane8_set(&p->reg[idx], offset & 3u, value);
    if (idx == PR_ID)
        p->reg[PR_ID] = PLAT_ID;
    LOG(3, "write +$%03X = $%02X (reg now $%08X) pc=$%08X", offset, value, p->reg[idx], ppc_get_pc(cfg->ppc));
    // Act once the register's last lane lands (the bus writes longwords as
    // four byte lanes through the window's byte path).
    if ((offset & 3u) == 3u)
        plat_reg_written(cfg, idx);
}

// ============================================================
// DACula (Grand Central +$1B000)
// ============================================================

// A cell read: the indexed register port d2 (+$20) is the DACula's own
// file, the rest are the shared ports (tnt_fb.c).
static uint8_t dac_read(config_t *cfg, uint32_t offset, bool peek) {
    tnt_platinum_t *p = plat(cfg);
    if ((offset & 0x30u) != 0x20u)
        return tnt_dac_port_read(&p->dac, &p->pal, offset, peek);
    uint8_t a = ramdac_seq_addr(&p->dac);
    if (a == DAC_TYPE)
        return DAC_TYPE_NEW;
    return p->dac_reg[a];
}

// A DACula cell read (Grand Central +$1B000).
static uint8_t tnt_plat_dac_read(config_t *cfg, uint32_t offset) {
    return dac_read(cfg, offset, false);
}

// The same cell without the read's RGB-phase step.
static uint8_t tnt_plat_dac_peek(config_t *cfg, uint32_t offset) {
    return dac_read(cfg, offset, true);
}

// A DACula cell write.
static void tnt_plat_dac_write(config_t *cfg, uint32_t offset, uint8_t value) {
    tnt_platinum_t *p = plat(cfg);
    uint8_t idx, a = ramdac_seq_addr(&p->dac);
    if ((offset & 0x30u) == 0x20u) {
        LOG(2, "DACula reg[$%02X] = $%02X", a, value);
        p->dac_reg[a] = value;
        if (a == DAC_CTRL || a == 0x10u || a == 0x11u)
            tnt_plat_update(cfg);
    } else if (tnt_dac_port_write(&p->dac, &p->pal, offset, value, &idx)) {
        LOG(3, "CLUT[$%02X] = %02X %02X %02X pc=$%08X", idx, p->pal.clut[idx][0], p->pal.clut[idx][1],
            p->pal.clut[idx][2], ppc_get_pc(cfg->ppc));
        plat_refresh_clut(cfg);
    }
}

// ============================================================
// VRAM aperture past the fitted VRAM: reads nothing, drops writes
// ============================================================

static void vhole_log(void *ctx, uint32_t offset, bool write, uint32_t value) {
    config_t *cfg = (config_t *)ctx;
    LOG(2, "VRAM aperture +$%06X past the fitted VRAM: %s $%X pc=$%08X", offset + plat_vram_size(cfg),
        write ? "write" : "read", value, ppc_get_pc(cfg->ppc));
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

static bool plat_half_bank_wide(config_t *cfg) {
    return plat_vram_size(cfg) == 0x100000u && (plat(cfg)->reg[PR_VRAM_CFG] & PLAT_VRAM_WIDE);
}

static uint8_t vhalf_read8(void *ctx, uint32_t offset) {
    return (offset & 4u) ? 0 : tnt_st((config_t *)ctx)->vram[offset];
}
static uint16_t vhalf_read16(void *ctx, uint32_t offset) {
    return (uint16_t)((vhalf_read8(ctx, offset) << 8) | vhalf_read8(ctx, offset + 1));
}
static uint32_t vhalf_read32(void *ctx, uint32_t offset) {
    return ((uint32_t)vhalf_read16(ctx, offset) << 16) | vhalf_read16(ctx, offset + 2);
}
static void vhalf_write8(void *ctx, uint32_t offset, uint8_t value) {
    if (!(offset & 4u))
        tnt_st((config_t *)ctx)->vram[offset] = value;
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
    config_t *cfg = owner;
    tnt_state_t *st = tnt_st(cfg);
    uint32_t off = (page << MEM_PAGE_SHIFT) - PLAT_VRAM_BASE, vsize = plat_vram_size(cfg);
    if (off >= vsize) // offsets past the fitted VRAM (vhole_log)
        *rd = *wr = (decode_side_t){
            .kind = DECODE_DEVICE, .dev = &st->plat_vram_if, .dev_context = cfg, .base_addr = PLAT_VRAM_BASE + vsize};
    else if (plat_half_bank_wide(cfg))
        *rd = *wr = (decode_side_t){
            .kind = DECODE_DEVICE, .dev = &st->plat_vhalf_if, .dev_context = cfg, .base_addr = PLAT_VRAM_BASE};
    else
        *rd = *wr = (decode_side_t){.kind = DECODE_HOST, .host = st->vram + off};
}

// The aperture's decode follows the VRAM configuration register.
static void plat_vram_map(config_t *cfg) {
    memory_decode_changed(cfg->memory_map, PLAT_VRAM_BASE, PLAT_VRAM_APERTURE);
}

// ============================================================
// Lifecycle
// ============================================================

// The retrace event type (before the scheduler starts).
static void tnt_plat_register_events(config_t *cfg) {
    scheduler_new_event_type(cfg->scheduler, cfg, "vbl", plat_vbl_event);
}

// Power-on registers (VRAM and the DIMM inventory survive).
static void tnt_plat_reset(config_t *cfg) {
    tnt_platinum_t *p = plat(cfg);
    uint8_t mon = p->mon_grounded, armed = p->vbl_armed;
    uint32_t bsize[TNT_PLAT_BANKS], boff[TNT_PLAT_BANKS];
    memcpy(bsize, p->bank_size, sizeof bsize);
    memcpy(boff, p->bank_host_off, sizeof boff);
    memset(p, 0, sizeof(*p));
    p->mon_grounded = mon;
    p->vbl_armed = armed;
    memcpy(p->bank_size, bsize, sizeof bsize);
    memcpy(p->bank_host_off, boff, sizeof boff);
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
    plat_vbl_arm(cfg);
    tnt_plat_remap(cfg);
    tnt_plat_update(cfg);
}

static display_t *plat_fb_resolve(void *owner) {
    return tnt_plat_display((config_t *)owner);
}

static uint64_t plat_fb_base(void *owner) {
    config_t *cfg = (config_t *)owner;
    tnt_state_t *st = tnt_st(cfg);
    if (st->blank)
        tnt_display_fresh(cfg);
    return display_guest_addr(&st->display, st->vram, plat_vram_size(cfg), PLAT_VRAM_BASE);
}

// The DIMM inventory, the strap, the buffers, the empty aperture and
// machine.video; 0 on success.
static int tnt_plat_init(config_t *cfg) {
    tnt_state_t *st = tnt_st(cfg);
    plat_bank_inventory(cfg);
    st->plat->mon_grounded = (uint8_t)(~cfg->build_opts.builtin_sense & 7u);
    if (tnt_fb_alloc(cfg, "Platinum") != 0)
        return -1;
    // The aperture's claim: the fitted VRAM (plat_vram_resolve), the rest
    // of it answering as empty sockets.
    st->plat_vhalf_if.read_uint8 = vhalf_read8;
    st->plat_vhalf_if.read_uint16 = vhalf_read16;
    st->plat_vhalf_if.read_uint32 = vhalf_read32;
    st->plat_vhalf_if.write_uint8 = vhalf_write8;
    st->plat_vhalf_if.write_uint16 = vhalf_write16;
    st->plat_vhalf_if.write_uint32 = vhalf_write32;
    st->plat_vram_if.read_uint8 = vhole_read8;
    st->plat_vram_if.read_uint16 = vhole_read16;
    st->plat_vram_if.read_uint32 = vhole_read32;
    st->plat_vram_if.write_uint8 = vhole_write8;
    st->plat_vram_if.write_uint16 = vhole_write16;
    st->plat_vram_if.write_uint32 = vhole_write32;
    memory_claim(cfg->memory_map, &(decode_claim_t){.owner = cfg,
                                                    .base = PLAT_VRAM_BASE,
                                                    .size = PLAT_VRAM_APERTURE,
                                                    .level = 1,
                                                    .resolve = plat_vram_resolve,
                                                    .name = "Platinum VRAM"});
    st->display.response_dirty = true;
    tnt_fb_attach_node(cfg, plat_fb_resolve, plat_fb_base, "Video (Platinum)");
    return 0;
}

// Free the buffers and detach machine.video.
static void tnt_plat_teardown(config_t *cfg) {
    tnt_fb_free(cfg);
}

// Claim Platinum's decode at construction: the buffers, the VRAM
// aperture and the DRAM, through a power-on reset.
static int plat_map(config_t *cfg) {
    if (tnt_plat_init(cfg) != 0)
        return -1;
    memory_claim(cfg->memory_map, &(decode_claim_t){.owner = cfg,
                                                    .base = 0,
                                                    .size = PLAT_DECODE_TOP,
                                                    .level = 1,
                                                    .resolve = plat_resolve,
                                                    .name = "Platinum DRAM"});
    // The power-on registers, the retrace clock started (a restore's queue
    // replaces the queue the build left, and its block the armed flag)
    tnt_plat_reset(cfg);
    return 0;
}

// Platinum's chip state rides the "tnt.av" part after Control's block.
// The chip state: everything before the DIMM inventory and the monitor
// strap, which are construction data (tnt_platinum_t).
static void plat_save(tnt_state_t *st, checkpoint_t *cp) {
    system_write_checkpoint_data(cp, st->plat, offsetof(tnt_platinum_t, bank_size));
}

// Restore the chip state.  The decode and the VRAM pages it owns follow the
// registers just read (its own regions, one-machine-model §6.3); the display
// descriptor derived from them is stale.
static void plat_load(tnt_state_t *st, checkpoint_t *cp) {
    system_read_checkpoint_data(cp, st->plat, offsetof(tnt_platinum_t, bank_size));
    tnt_plat_remap(system_running());
    st->display_stale = true;
}

// The display descriptor from the registers (a reader's, after a load).
static void plat_refresh(config_t *cfg) {
    tnt_plat_update(cfg);
}

// Platinum as the Catalyst board's memory controller (tnt.h) ...
const tnt_mc_ops_t tnt_platinum_mc = {
    .name = "Platinum",
    .read = tnt_plat_read,
    .write = tnt_plat_write,
    .map = plat_map,
    .reset = tnt_plat_reset,
};

// ... and as its video, whose raster is no slot device.
const tnt_video_ops_t tnt_platinum_video_ops = {
    .register_events = tnt_plat_register_events,
    .dac_read = tnt_plat_dac_read,
    .dac_peek = tnt_plat_dac_peek,
    .dac_write = tnt_plat_dac_write,
    .save = plat_save,
    .load = plat_load,
    .refresh = plat_refresh,
    .teardown = tnt_plat_teardown,
    .host_vbl = tnt_plat_host_vbl,
    .display = tnt_plat_display,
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
