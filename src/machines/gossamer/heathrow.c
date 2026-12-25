// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// heathrow.c
// Heathrow (343S1201) — the beige G3's Mac I/O controller: interrupt
// controller, thirteen DBDMA channel blocks, and the apertures of MESH,
// BMAC, the ESCC, the DAVbus (Screamer), SWIM3, the VIA that fronts Cuda,
// two ATA channels and the 8 KB NVRAM.  Unlike Grand Central it is a real
// PCI function: device $10 on the Grackle bus, vendor $106B device $0010
// revision 1, class $FF0000, one 512 KB non-prefetchable memory BAR that
// the boot program itself programs to $F3000000 through configuration
// space before any other access (ROM $FFF03084).
//
// Register truth: the Rev C device tree (every node's `reg`), the ROM's
// boot program and its NanoKernel's kind-7 interrupt handler, Apple's
// AppleHeathrow driver, Linux heathrow.h/pic.c, and the TNT model of the
// Grand Central register file this chip extends (grand_central.c).
//
// Window map (offsets from BAR0):
//   +$00010..$1C  Events2/Mask2/Clear2/Levels2  (sources 32-63, LE)
//   +$00020..$2C  Events1/Mask1/Clear1/Levels1  (sources 0-31, LE)
//   +$00030..$3F  reg30, brightness/contrast (+$32/+$33), MBCR (+$34),
//                 FCR (+$38), aux (+$3C) — byte/half/word accessible
//   +$08000       DBDMA channel n at +$8000 + n*$100, n = 0..12 (LE)
//   +$10000       MESH (sixteen byte registers on $10 centres)
//   +$11000       BMAC (gossamer_bmac.c; 16-bit LE registers)
//   +$12000       ESCC, legacy (68k) addressing
//   +$13000       ESCC, MacRISC addressing (ch-b +$00, ch-a +$20)
//   +$14000       DAVbus / Screamer (core/peripherals/davbus.c)
//   +$15000       SWIM3 (sixteen byte registers on $10 centres)
//   +$16000       VIA (16 byte registers on $200 centres, 8 KB)
//   +$20000/+$21000  ATA cells 0/1 (gossamer_ata.c)
//   +$60000       NVRAM: byte n at +16n, 8 KB (128 KB window)
//
// The interrupt controller is Grand Central's per bank.  The Gossamer
// NanoKernel's kind-7 handler (ROM $316880) writes $80000000 to Clear1
// and to Clear2, then reads Mask & Levels of both banks and classifies:
// source 20 -> IPL 7; 15/16, 0-9 and bank-2 bits 0-1 -> IPL 4; bank-2
// bit 10 (BMAC) -> IPL 3; 11-14, 17, 19, 21-29 -> IPL 2; 18 -> IPL 1.
// That is exactly the TNT scheme (tnt.h tnt_gc_t): the $80000000 Clear is
// a mode acknowledge that drops the bank's output latch, the latch is set
// by any change of an enabled source (both edges) or an enabled event
// edge, and DBDMA completions are held levels until their Clear bit is
// written.  Before the first mode acknowledge (Mac OS X, Linux, the BSDs)
// the line is the controller's own request: a latched event of an enabled
// source, or the live level of an enabled level-type source (bank 1's
// sources 20-28; bank 2 has none).  An edge-type source held high (an ATA
// INTRQ nobody has serviced) requests nothing once its event is cleared.
// Mac OS X's Heathrow driver is built on exactly that: it dispatches
// (Events & ~$1FF00000) | (Levels & Mask & $1FF00000), clears with
// $1FF00000 | events, and reads no Levels for bank 2.
//
// Events latch whatever the mask says: a source edge sets its Events bit
// even while the source is masked, and Events reads those raw bits (the
// mask gates the CPU line, not the latch).  The drivers are consistent with
// that -- Linux and Apple's both AND Events with their own copy of the
// mask.  Linux's note that enabling a source whose line is already high
// does not set its event or request an interrupt is about a source with no
// new edge, which both a gated and an ungated latch agree on.  Writes to
// Events change nothing; every driver clears through Clear.

#include "gossamer.h"

#include "checkpoint.h"
#include "chip_classes.h"
#include "consistency.h"
#include "davbus.h"
#include "dbdma.h"
#include "dma_mem.h"
#include "escc_dbdma.h"
#include "floppy.h"
#include "irq_controller.h"
#include "log.h"
#include "machine.h"
#include "machine_build.h"
#include "machine_checkpoint.h"
#include "nvram8k.h"
#include "object.h"
#include "object_order.h"
#include "of_nvram.h"
#include "pci.h"
#include "ppc.h"
#include "regfile.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi.h"
#include "scsi_mesh.h"
#include "sound_surface.h"
#include "swim3.h"
#include "swim3_dbdma.h"
#include "via.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(heathrow, .role = "interrupt_router");

// Window offsets
#define HR_INTS2     0x00010u // bank 2: +$10 Events2 .. +$1C Levels2
#define HR_INTS1     0x00020u // bank 1: +$20 Events1 .. +$2C Levels1
#define HR_CTRL      0x00030u // +$30..+$3F byte-accessible control block
#define HR_DBDMA     0x08000u
#define HR_DBDMA_END (HR_DBDMA + 0x100u * DBDMA_CHANNELS_HEATHROW)
#define HR_MESH      0x10000u
#define HR_BMAC      0x11000u
#define HR_SCCLEG    0x12000u
#define HR_ESCC      0x13000u
#define HR_DAVBUS    0x14000u
#define HR_SWIM3     0x15000u
#define HR_VIA       0x16000u // 8 KB
#define HR_NVRAM     0x60000u // 128 KB window
#define HR_NVRAM_END 0x80000u

// Offsets within a bank's four registers
#define INT_EVENTS 0x0u
#define INT_MASK   0x4u
#define INT_CLEAR  0x8u
#define INT_LEVELS 0xCu

// The mode acknowledge (see the file comment).
#define INT_MODE_ACK 0x80000000u

// Level-type sources per bank: their live level requests an interrupt
// before the mode acknowledge; every other source only through its event.
static const uint32_t hr_level_sources[2] = {0x1FF00000u, 0};

// Control block, little-endian register view
#define CTRL_MBCR 0x34u
#define CTRL_FCR  0x38u
#define CTRL_AUX  0x3Cu

// FCR bits the model reacts to (the mac-io node's bit-name methods, Linux
// heathrow.h; LE numbering)
#define FCR_SCC_CELL_EN 0x00000200u
#define FCR_RESET_SCC   0x02000000u
#define FCR_ENET_EN     0x60000000u // BMAC enable (two bits)
#define FCR_ENET_RESET  0x80000000u // BMAC held in reset while set
#define FCR_IDE0_EN     0x00000020u
#define FCR_IDE0_RESETN 0x00000040u // active low
#define FCR_IDE1_EN     0x00000008u
#define FCR_IDE1_RESETN 0x00800000u // active low

// The cells the FCR gates, one row each: a cell answers only while all its
// enable bits are set and its reset is not asserted.  MESH, SWIM3, the VIA
// and DAVbus stay ungated on purpose: no FCR enable for them is documented
// here.  The boot program writes the FCR before it touches any cell, so the
// gate is invisible to firmware.
typedef enum { HR_CELL_SCC, HR_CELL_BMAC, HR_CELL_ATA0, HR_CELL_ATA1, HR_CELLS } hr_cell_t;
static const struct {
    const char *name;
    uint32_t enable; // all of these set
    uint32_t reset; // the reset bit
    bool reset_low; // reset asserted while the bit is CLEAR
} hr_cells[HR_CELLS] = {
    [HR_CELL_SCC] = {"SCC",   FCR_SCC_CELL_EN, FCR_RESET_SCC,   false},
    [HR_CELL_BMAC] = {"BMAC",  FCR_ENET_EN,     FCR_ENET_RESET,  false},
    [HR_CELL_ATA0] = {"ATA 0", FCR_IDE0_EN,     FCR_IDE0_RESETN, true },
    [HR_CELL_ATA1] = {"ATA 1", FCR_IDE1_EN,     FCR_IDE1_RESETN, true },
};

static bool fcr_cell_live(uint32_t fcr, hr_cell_t c) {
    bool in_reset = hr_cells[c].reset_low ? !(fcr & hr_cells[c].reset) : (fcr & hr_cells[c].reset) != 0;
    return (fcr & hr_cells[c].enable) == hr_cells[c].enable && !in_reset;
}

static bool hr_cell_live(const gos_heathrow_t *hr, hr_cell_t c) {
    return fcr_cell_live(hr->fcr, c);
}

// ============================================================
// DBDMA channel -> interrupt source (the Rev C tree's AAPL,interrupts:
// ide@20000 `0d 02`, ide@21000 `0e 03`, bmac `2a 20 21`)
// ============================================================

int gos_dbdma_source(int chan) {
    switch (chan) {
    case GOS_DMA_MESH:
    case GOS_DMA_SWIM3:
    case GOS_DMA_SCCA_TX:
    case GOS_DMA_SCCA_RX:
    case GOS_DMA_SCCB_TX:
    case GOS_DMA_SCCB_RX:
    case GOS_DMA_AUD_OUT:
    case GOS_DMA_AUD_IN:
        return chan; // Grand Central's identity survives for 0, 1, 4-9
    case GOS_DMA_ATA0:
        return 2; // Grand Central's Ethernet-DMA bits, reassigned
    case GOS_DMA_ATA1:
        return 3;
    case GOS_DMA_BMAC_TX:
        return 32; // bank 2
    case GOS_DMA_BMAC_RX:
        return 33;
    default:
        return -1; // channel 10: no owner, no interrupt
    }
}

// ============================================================
// Interrupt controller
// ============================================================

// The sources of bank `b` requesting the CPU interrupt.
static uint32_t hr_request(const gos_heathrow_t *hr, int b) {
    if (hr->mode1[b])
        return hr->latch[b] & hr->mask[b];
    return (hr->events[b] | (hr->levels[b] & hr_level_sources[b])) & hr->mask[b];
}

void gos_recompute_irq(gos_heathrow_t *hr) {
    ppc_set_ext_irq(hr->cpu, (hr_request(hr, 0) | hr_request(hr, 1)) != 0);
}

// The consistency pass's invariant (consistency.h): the CPU's latched
// external-interrupt level is the one the controller's saved inputs compute.
static bool gos_irq_consistent(void *ctx, char *why, size_t n) {
    const gos_heathrow_t *hr = ctx;
    bool want = (hr_request(hr, 0) | hr_request(hr, 1)) != 0;
    if (ppc_ext_irq(hr->cpu) == want)
        return true;
    snprintf(why, n, "Heathrow requests %d, the CPU's input is %d", want, !want);
    return false;
}

// An enabled source edge sets the bank's output latch.
static void hr_edge(gos_heathrow_t *hr, int b, uint32_t bit) {
    hr->events[b] |= bit;
    if (hr->mask[b] & bit)
        hr->latch[b] |= bit;
}

void gos_set_source(gos_heathrow_t *hr, int n, bool level) {
    if (n < 0 || n >= GOS_INT_SOURCES)
        return;
    int b = n >> 5;
    uint32_t bit = 1u << (n & 31);
    bool was = (hr->levels[b] & bit) != 0;
    if (level) {
        hr->levels[b] |= bit;
        if (!was)
            hr_edge(hr, b, bit);
    } else {
        hr->levels[b] &= ~bit;
        // The deassertion of an enabled source latches too: the kind-7
        // handler learns a source went away only through the change that
        // brings it back in, finding Levels quiet (the TNT law).
        if (was && (hr->mask[b] & bit))
            hr->latch[b] |= bit;
    }
    if (was != level)
        LOG(3, "source %d %s (bank %d events=$%08X levels=$%08X mask=$%08X latch=$%08X)", n,
            level ? "asserted" : "cleared", b + 1, hr->events[b], hr->levels[b], hr->mask[b], hr->latch[b]);
    gos_recompute_irq(hr);
}

static uint32_t int_read(gos_heathrow_t *hr, int b, uint32_t reg) {
    switch (reg) {
    case INT_EVENTS:
        return hr->events[b];
    case INT_MASK:
        return hr->mask[b];
    case INT_CLEAR:
        return 0; // write-only (reads 0 on the sibling 8600)
    default:
        return hr->levels[b]; // live, never latched
    }
}

// `top_lane` says whether the access covers bit 31 (a 32-bit write, or the
// byte lane that carries it): only such a write selects the clear mode; a
// byte write to another lane of Clear is a plain write-1-to-clear.
static void int_write(gos_heathrow_t *hr, int b, uint32_t reg, uint32_t value, bool top_lane) {
    switch (reg) {
    case INT_EVENTS:
        // No driver surveyed clears through Events (all use Clear), so a
        // write here changes nothing until one is found that does.
        LOG(2, "write to Events%d ($%08X) ignored", b + 1, value);
        break;
    case INT_CLEAR:
        // Write-1-to-clear into Events, bit 31 excepted: $80000000 is the
        // NanoKernel's mode acknowledge and clears no device bits.
        hr->events[b] &= ~(value & ~INT_MODE_ACK);
        if (top_lane) {
            hr->mode1[b] = (value & INT_MODE_ACK) != 0;
            if (hr->mode1[b])
                hr->latch[b] = 0; // the acknowledge drops the line
        }
        LOG(4, "clear%d $%08X -> events $%08X (mode %d)", b + 1, value, hr->events[b], hr->mode1[b]);
        // DBDMA completions are held levels until acknowledged here.
        for (int ch = 0; ch < DBDMA_CHANNELS_HEATHROW; ch++) {
            int src = gos_dbdma_source(ch);
            if (src < 0 || (src >> 5) != b)
                continue;
            uint32_t bit = 1u << (src & 31);
            if ((value & bit) && (hr->levels[b] & bit))
                gos_set_source(hr, src, false);
        }
        break;
    case INT_MASK: {
        // Enabling a source whose event or level is already pending counts
        // as an edge for the mode-1 latch.
        uint32_t newly = value & ~hr->mask[b];
        hr->mask[b] = value;
        hr->latch[b] |= (hr->events[b] | hr->levels[b]) & newly;
        LOG(4, "mask%d = $%08X (pc=$%08X)", b + 1, value, ppc_get_pc(hr->cpu));
        break;
    }
    default:
        // SCSI Manager 4.3 writes Levels in its clear path; nothing happens.
        LOG(4, "write to read-only Levels%d ($%08X) ignored", b + 1, value);
        break;
    }
    gos_recompute_irq(hr);
}

// ============================================================
// Control block (+$30..+$3F): byte-addressable
// ============================================================

// The 32-bit little-endian value of the control longword at `reg`.
static uint32_t ctrl_read32le(gos_heathrow_t *hr, uint32_t reg) {
    switch (reg) {
    case 0x30u:
        // +$30/+$31 unknown on the desktop; +$32 brightness, +$33 contrast.
        return (uint32_t)hr->reg30 | ((uint32_t)hr->brightness << 16) | ((uint32_t)hr->contrast << 24);
    case CTRL_MBCR:
        return hr->mbcr;
    case CTRL_FCR:
        return hr->fcr;
    default:
        return hr->aux;
    }
}

static void fcr_changed(gos_heathrow_t *hr, uint32_t old, uint32_t fcr) {
    for (int c = 0; c < HR_CELLS; c++)
        if (fcr_cell_live(old, (hr_cell_t)c) != fcr_cell_live(fcr, (hr_cell_t)c))
            LOG(2, "%s cell %s", hr_cells[c].name, fcr_cell_live(fcr, (hr_cell_t)c) ? "live" : "gated off");
    // reset_scc: the cell is held in reset while the bit is set (it does
    // not answer: hr_cell_live); entering reset clears it, and the falling
    // edge releases it (Apple and Linux pulse it for 15 ms).
    if ((fcr & FCR_RESET_SCC) && !(old & FCR_RESET_SCC))
        scc_reset(hr->core.scc);
    gos_ata_fcr_changed(hr->ata, old, fcr); // the ATA cells' enables and RESET- lines
    gos_bmac_fcr_changed(hr->bmac, old, fcr); // the Ethernet cell's enable and reset pulse
    if (old != fcr)
        LOG(2, "FCR $%08X -> $%08X (pc=$%08X)", old, fcr, ppc_get_pc(hr->cpu));
}

static void ctrl_write32le(gos_heathrow_t *hr, uint32_t reg, uint32_t v) {
    switch (reg) {
    case 0x30u:
        hr->reg30 = (uint16_t)v;
        hr->brightness = (uint8_t)(v >> 16);
        hr->contrast = (uint8_t)(v >> 24);
        break;
    case CTRL_MBCR:
        // The media-bay ID nibble (bits 14-12) is the board's: 7 = no bay.
        hr->mbcr = (v & ~0x7000u) | 0x7000u;
        break;
    case CTRL_FCR: {
        uint32_t old = hr->fcr;
        hr->fcr = v;
        fcr_changed(hr, old, v);
        break;
    }
    default:
        hr->aux = v;
        break;
    }
}

// Byte `k` (0..3) of the control longword at `reg`: byte k of the
// little-endian register (the 8600 byte dump returned exactly that).
static uint8_t ctrl_read8(gos_heathrow_t *hr, uint32_t off) {
    uint32_t reg = off & 0x3Cu;
    return le_lane8(ctrl_read32le(hr, reg), off);
}

static void ctrl_write8(gos_heathrow_t *hr, uint32_t off, uint8_t value) {
    uint32_t reg = off & 0x3Cu;
    uint32_t v = ctrl_read32le(hr, reg);
    le_lane8_set(&v, off, value);
    ctrl_write32le(hr, reg, v);
}

// ============================================================
// NVRAM: byte n at +$60000 + 16n (flat, no bank port)
// ============================================================

static uint8_t nvram_read(gos_heathrow_t *hr, uint32_t off) {
    uint32_t idx = (off >> 4) & (GOS_NVRAM_SIZE - 1u);
    if ((off & 0xFu) != 0)
        LOG(1, "NVRAM read off-centre +$%05X", off);
    return hr->nvram[idx];
}

static void nvram_write(gos_heathrow_t *hr, uint32_t off, uint8_t value) {
    uint32_t idx = (off >> 4) & (GOS_NVRAM_SIZE - 1u);
    // The bus decodes address bits 16-4 only, so an off-centre access hits
    // the cell, as a read does.
    if ((off & 0xFu) != 0)
        LOG(1, "NVRAM write off-centre +$%05X = $%02X", off, value);
    LOG(4, "NVRAM nv[$%04X] = $%02X", idx, value);
    hr->nvram[idx] = value;
}

// ============================================================
// ESCC apertures and its DBDMA ports
// ============================================================

// The aperture decode (only the four channel registers +$00..+$3F reach
// the cell) and the four DBDMA ports are shared with Grand Central
// (runtime/escc_dbdma.c); Heathrow puts channel A's on GOS_DMA_SCCA_TX/RX
// and B's two above each.

// The legacy SCC aperture, gated like the ESCC one.
static uint8_t hr_scc_leg_read(void *chip, unsigned reg, bool peek) {
    gos_heathrow_t *hr = chip;
    return hr_cell_live(hr, HR_CELL_SCC) ? scc_reg_port.read(hr->core.scc, reg, peek) : 0;
}
static void hr_scc_leg_write(void *chip, unsigned reg, uint8_t value) {
    gos_heathrow_t *hr = chip;
    if (hr_cell_live(hr, HR_CELL_SCC))
        scc_reg_port.write(hr->core.scc, reg, value);
}
static const reg_port8_t hr_scc_leg_port = {.read = hr_scc_leg_read, .write = hr_scc_leg_write};

void gos_heathrow_take_core(gos_heathrow_t *hr, const ppc_core_t *core, const char *model) {
    hr->core = *core;
    escc_dbdma_init(&hr->escc_dma, core->scc, hr->dbdma, (int)GOS_DMA_SCCA_TX, (int)GOS_DMA_SCCA_RX);
    board_io_bind_port(&hr->io, BOARD_DEV_VIA1, core->via1, &via_reg_port);
    board_io_bind_port(&hr->io, BOARD_DEV_SCC, hr, &hr_scc_leg_port);
    board_io_validate(&hr->io, model);
}

// The interrupt lines into Heathrow: VIA1's (source $12), and the SCC's,
// split per channel (sources $0F/$10).
void gos_heathrow_via1_irq(void *hr, bool active) {
    gos_set_source(hr, GOS_INT_VIA, active);
}
void gos_heathrow_scc_irq(void *ctx, bool active) {
    gos_heathrow_t *hr = ctx;
    unsigned chans = active ? scc_irq_channels(hr->core.scc) : 0;
    gos_set_source(hr, GOS_INT_SCCA, (chans & 1) != 0);
    gos_set_source(hr, GOS_INT_SCCB, (chans & 2) != 0);
}

// ============================================================
// Island dispatch
// ============================================================

// One row per register block, read / peek / write side by side, walked by the
// shared I/O engine (board_io.h).

// A byte store to a block that only answers reads: nothing latches it.
static void hr_open_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)owner, (void)win_off;
    LOG(1, "byte write of unwired Heathrow offset +$%05X = $%02X", addr, value);
}

// The two interrupt banks (+$10 bank 2, +$20 bank 1), byte j of each
// little-endian register; +$00..+$0F decodes nothing and reads 0.
static uint8_t hr_ints_read8(void *owner, uint32_t off, uint32_t addr) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    if (off < HR_INTS2)
        return 0;
    int b = (off < HR_INTS1) ? 1 : 0;
    uint32_t base = b ? HR_INTS2 : HR_INTS1;
    return le_lane8(int_read(hr, b, (off - base) & 0xCu), off);
}

// A byte store into an interrupt register merges into its current value
// (only the mask holds one; the others are strobes).
static void hr_ints_write8(void *owner, uint32_t off, uint32_t addr, uint8_t value) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    if (off < HR_INTS2)
        return;
    int b = (off < HR_INTS1) ? 1 : 0;
    uint32_t base = b ? HR_INTS2 : HR_INTS1;
    uint32_t reg = (off - base) & 0xCu;
    uint32_t cur = (reg == INT_MASK) ? hr->mask[b] : 0;
    le_lane8_set(&cur, off, value);
    int_write(hr, b, reg, cur, (off & 3u) == 3u);
}

// The byte-accessible control block (+$30..+$3F), addressed by island offset.
static uint8_t hr_ctrl_read8(void *owner, uint32_t win_off, uint32_t addr) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    return ctrl_read8(hr, HR_CTRL + win_off);
}
static void hr_ctrl_write8(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    ctrl_write8(hr, HR_CTRL + win_off, value);
}

// Byte k of a DBDMA channel's little-endian register.
static uint8_t hr_dbdma_read8(void *owner, uint32_t win_off, uint32_t addr) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    uint32_t v = dbdma_reg_read(hr->dbdma, (int)(win_off >> 8), win_off & 0xFCu);
    return le_lane8(v, win_off);
}

// MESH, the internal SCSI controller.
static uint8_t hr_mesh_read(void *owner, uint32_t win_off, uint32_t addr) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    return mesh_read(hr->mesh, win_off);
}
static uint8_t hr_mesh_peek(void *owner, uint32_t win_off, uint32_t addr) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    return mesh_peek(hr->mesh, win_off);
}
static void hr_mesh_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    mesh_write(hr->mesh, win_off, value);
}

// BMAC Ethernet (gossamer_bmac.c), byte face.
// A gated cell reads 0 and drops writes (hr_cell_live).
static uint8_t hr_bmac_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    if (!hr_cell_live(owner, HR_CELL_BMAC))
        return 0;
    return gos_bmac_read8(((gos_heathrow_t *)owner)->bmac, win_off);
}
static uint8_t hr_bmac_peek(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    if (!hr_cell_live(owner, HR_CELL_BMAC))
        return 0;
    return gos_bmac_peek8(((gos_heathrow_t *)owner)->bmac, win_off);
}
static void hr_bmac_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)addr;
    if (hr_cell_live(owner, HR_CELL_BMAC))
        gos_bmac_write8(((gos_heathrow_t *)owner)->bmac, win_off, value);
}

// The ESCC aperture: only the four channel registers (+$00..+$3F) reach the
// cell (runtime/escc_dbdma.c).
static uint8_t hr_escc_read(void *owner, uint32_t win_off, uint32_t addr) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    if (!hr_cell_live(hr, HR_CELL_SCC))
        return 0;
    return escc_aperture_read(hr->core.scc, win_off, false);
}
static uint8_t hr_escc_peek(void *owner, uint32_t win_off, uint32_t addr) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    if (!hr_cell_live(hr, HR_CELL_SCC))
        return 0;
    return escc_aperture_read(hr->core.scc, win_off, true);
}
static void hr_escc_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    if (!hr_cell_live(hr, HR_CELL_SCC))
        return;
    if (!escc_aperture_write(&hr->escc_dma, win_off, value))
        LOG(1, "ESCC +$%03X = $%02X (not a channel register; ignored)", win_off, value);
}

// Byte k of a DAVbus (Screamer) little-endian register; the block answers
// byte stores only as longwords (hr_write32).
static uint8_t hr_davbus_read8(void *owner, uint32_t win_off, uint32_t addr) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    uint32_t v = davbus_read32(&hr->screamer->host, win_off & ~3u);
    return le_lane8(v, win_off);
}

// SWIM3: sixteen byte-wide registers on $10 centres (the row's STRIDE_16
// hands over the register number).
static uint8_t hr_swim3_read(void *owner, uint32_t reg, uint32_t addr) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    return swim3_read(&hr->fdc->chip, reg);
}
static uint8_t hr_swim3_peek(void *owner, uint32_t reg, uint32_t addr) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    return swim3_peek(&hr->fdc->chip, reg);
}
static void hr_swim3_write(void *owner, uint32_t reg, uint32_t addr, uint8_t value) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    swim3_write(&hr->fdc->chip, reg, value);
}

// The two ATA cells (gossamer_ata.c), which decode by island offset.
static uint8_t hr_ata_read8(void *owner, uint32_t win_off, uint32_t addr) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    return gos_ata_read8(hr->ata, GOS_HR_ATA0 + win_off);
}
static uint8_t hr_ata_peek8(void *owner, uint32_t win_off, uint32_t addr) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    return gos_ata_peek8(hr->ata, GOS_HR_ATA0 + win_off);
}
static void hr_ata_write8(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    gos_ata_write8(hr->ata, GOS_HR_ATA0 + win_off, value);
}

// The NVRAM window: byte j at +j*$10.
BOARD_IO_AT_READ(hr_nvram_read, gos_heathrow_t, nvram_read)
BOARD_IO_AT_WRITE(hr_nvram_write, gos_heathrow_t, nvram_write)

// Heathrow's byte-wide island map.  No bus penalty on any row (the island is
// untimed).  The legacy SCC aperture's low offset bits carry the chip's A/B
// and D/C pins directly, so it is a plain device route.
//
//   base         end            device           pen xform  rd wr  read_fn  write_fn  name
static const board_io_range_t hr_io_ranges[] = {
    {0x00000u, HR_CTRL, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "ints", .read_at = hr_ints_read8,
     .write_at = hr_ints_write8},
    {HR_CTRL, 0x00040u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "ctrl", .read_at = hr_ctrl_read8,
     .write_at = hr_ctrl_write8},
    {HR_DBDMA, HR_DBDMA_END, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "dbdma", .read_at = hr_dbdma_read8,
     .write_at = hr_open_write},
    {HR_MESH, HR_MESH + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "mesh", .read_at = hr_mesh_read,
     .write_at = hr_mesh_write, .peek_at = hr_mesh_peek},
    {HR_BMAC, HR_BMAC + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "bmac", .read_at = hr_bmac_read,
     .write_at = hr_bmac_write, .peek_at = hr_bmac_peek},
    {HR_SCCLEG, HR_SCCLEG + 0x1000u, BOARD_DEV_SCC, 0, BOARD_IO_REG, NULL, NULL, "scc_legacy", .reg_shift = 1,
     .reg_mask = 3},
    {HR_ESCC, HR_ESCC + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "escc", .read_at = hr_escc_read,
     .write_at = hr_escc_write, .peek_at = hr_escc_peek},
    {HR_DAVBUS, HR_DAVBUS + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "davbus", .read_at = hr_davbus_read8,
     .write_at = hr_open_write},
    {HR_SWIM3, HR_SWIM3 + 0x1000u, 0, 0, BOARD_IO_STRIDE_16, NULL, NULL, "swim3", .read_at = hr_swim3_read,
     .write_at = hr_swim3_write, .peek_at = hr_swim3_peek},
    {HR_VIA, HR_VIA + 0x2000u, BOARD_DEV_VIA1, 0, BOARD_IO_REG, NULL, NULL, "via1", .reg_shift = 9, .reg_mask = 15,
     .lane_mask = 1, .lane_sel = 0, .lane_idle = 0},
    {GOS_HR_ATA0, GOS_HR_ATA_END, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "ata", .read_at = hr_ata_read8,
     .write_at = hr_ata_write8, .peek_at = hr_ata_peek8},
    {HR_NVRAM, HR_NVRAM_END, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "nvram", .read_at = hr_nvram_read,
     .write_at = hr_nvram_write},
    {0}, // sentinel: end == 0
};

// Install Heathrow's byte decode table and bind its VIA and SCC rows.
static void hr_io_install(gos_heathrow_t *hr, config_t *cfg) {
    board_io_t *io = &hr->io;
    // Undecoded island space reads 0, as it always has here.
    board_io_install_table(io, cfg, hr_io_ranges, GOS_HEATHROW_SIZE - 1u, 0);
    board_io_set_owner(io, hr);
    board_io_mark_untimed(io);
}

// One island byte: the guest's read, or an inspection (`peek`) routed to each
// chip's side-effect-free peek.
static uint8_t hr_access8(void *ctx, uint32_t off, bool peek) {
    board_io_t *io = &((gos_heathrow_t *)ctx)->io;
    return peek ? board_io_direct_peek_uint8(io, off) : board_io_direct_read_uint8(io, off);
}

static uint8_t hr_read8(void *ctx, uint32_t off) {
    return hr_access8(ctx, off, false);
}
static uint8_t hr_peek8(void *ctx, uint32_t off) {
    return hr_access8(ctx, off, true);
}

static void hr_write8(void *ctx, uint32_t off, uint8_t value) {
    board_io_direct_write_uint8(&((gos_heathrow_t *)ctx)->io, off, value);
}

// 32-bit access: the little-endian register blocks.  `value` at this edge
// is the big-endian bus view; GOS_LE32 recovers the register value the
// guest composed with stwbrx.
static uint32_t hr_access32(void *ctx, uint32_t off, bool peek) {
    gos_heathrow_t *hr = ctx;
    if (off >= HR_INTS2 && off < HR_CTRL) {
        int b = (off < HR_INTS1) ? 1 : 0;
        return GOS_LE32(int_read(hr, b, (off - (b ? HR_INTS2 : HR_INTS1)) & 0xCu));
    }
    if (off >= HR_CTRL && off < 0x40u)
        return GOS_LE32(ctrl_read32le(hr, off & 0x3Cu));
    if (off >= HR_DBDMA && off < HR_DBDMA_END) {
        int chan = (int)((off - HR_DBDMA) >> 8);
        return GOS_LE32(dbdma_reg_read(hr->dbdma, chan, off & 0xFFu));
    }
    if ((off & 0xFF000u) == HR_DAVBUS)
        return GOS_LE32(davbus_read32(&hr->screamer->host, off - HR_DAVBUS));
    if (off >= GOS_HR_ATA0 && off < GOS_HR_ATA_END)
        return peek ? gos_ata_peek32(hr->ata, off) : gos_ata_read32(hr->ata, off);
    if ((off & 0xFF000u) == HR_BMAC) {
        if (!hr_cell_live(hr, HR_CELL_BMAC))
            return 0;
        return peek ? gos_bmac_peek32(hr->bmac, off - HR_BMAC) : gos_bmac_read32(hr->bmac, off - HR_BMAC);
    }
    // A longword cycle to a byte-wide cell: the cell drives lane 0, the
    // most significant byte on this big-endian bus.
    return ((uint32_t)hr_access8(ctx, off, peek) << 24);
}

static uint32_t hr_read32(void *ctx, uint32_t off) {
    return hr_access32(ctx, off, false);
}
static uint32_t hr_peek32(void *ctx, uint32_t off) {
    return hr_access32(ctx, off, true);
}

static void hr_write32(void *ctx, uint32_t off, uint32_t value) {
    gos_heathrow_t *hr = ctx;
    if (off >= HR_INTS2 && off < HR_CTRL) {
        int b = (off < HR_INTS1) ? 1 : 0;
        int_write(hr, b, (off - (b ? HR_INTS2 : HR_INTS1)) & 0xCu, GOS_LE32(value), true);
        return;
    }
    if (off >= HR_CTRL && off < 0x40u) {
        ctrl_write32le(hr, off & 0x3Cu, GOS_LE32(value));
        return;
    }
    if (off >= HR_DBDMA && off < HR_DBDMA_END) {
        int chan = (int)((off - HR_DBDMA) >> 8);
        dbdma_reg_write(hr->dbdma, chan, off & 0xFFu, GOS_LE32(value));
        return;
    }
    if ((off & 0xFF000u) == HR_DAVBUS) {
        davbus_write32(&hr->screamer->host, off - HR_DAVBUS, GOS_LE32(value));
        return;
    }
    if (off >= GOS_HR_ATA0 && off < GOS_HR_ATA_END) {
        gos_ata_write32(hr->ata, off, value);
        return;
    }
    if ((off & 0xFF000u) == HR_BMAC) {
        if (hr_cell_live(hr, HR_CELL_BMAC))
            gos_bmac_write32(hr->bmac, off - HR_BMAC, value);
        return;
    }
    hr_write8(ctx, off, (uint8_t)(value >> 24));
}

// 16-bit access decomposes into bytes, big-endian — the bus's view of a
// halfword (the factory nvramrc's `90b7 f3000032 w!`).
// The ATA data register and BMAC's registers are the exceptions: 16-bit
// ports (gossamer_ata.c, gossamer_bmac.c).
static uint16_t hr_access16(void *ctx, uint32_t off, bool peek) {
    gos_heathrow_t *hr = ctx;
    if (off >= GOS_HR_ATA0 && off < GOS_HR_ATA_END)
        return peek ? gos_ata_peek16(hr->ata, off) : gos_ata_read16(hr->ata, off);
    if ((off & 0xFF000u) == HR_BMAC) {
        if (!hr_cell_live(hr, HR_CELL_BMAC))
            return 0;
        return peek ? gos_bmac_peek16(hr->bmac, off - HR_BMAC) : gos_bmac_read16(hr->bmac, off - HR_BMAC);
    }
    return (uint16_t)((hr_access8(ctx, off, peek) << 8) | hr_access8(ctx, off + 1, peek));
}

static uint16_t hr_read16(void *ctx, uint32_t off) {
    return hr_access16(ctx, off, false);
}
static uint16_t hr_peek16(void *ctx, uint32_t off) {
    return hr_access16(ctx, off, true);
}

static void hr_write16(void *ctx, uint32_t off, uint16_t value) {
    if (off >= GOS_HR_ATA0 && off < GOS_HR_ATA_END) {
        gos_ata_write16(((gos_heathrow_t *)ctx)->ata, off, value);
        return;
    }
    if ((off & 0xFF000u) == HR_BMAC) {
        if (hr_cell_live(ctx, HR_CELL_BMAC))
            gos_bmac_write16(((gos_heathrow_t *)ctx)->bmac, off - HR_BMAC, value);
        return;
    }
    hr_write8(ctx, off, (uint8_t)(value >> 8));
    hr_write8(ctx, off + 1, (uint8_t)value);
}

// ============================================================
// PCI presence: device $10, BAR0 512 KB
// ============================================================

static const char *hr_pci_name(const pci_device_t *dev) {
    (void)dev;
    return "Heathrow";
}

// Identity from the Rev C tree and the Rev A/B lspci: $106B:$0010 rev 1,
// class $FF0000, BAR0 32-bit non-prefetchable 512 KB, medium DEVSEL.
static const pci_config_decl_t hr_decl = {
    .vendor_id = 0x106Bu,
    .device_id = 0x0010u,
    .revision = 0x01u,
    .class_code = 0xFF0000u,
    .header_type = 0x00u,
    .command_writable = PCI_CMD_MEM_SPACE | PCI_CMD_MASTER | 0x0010u, // + MWI (the boot program writes $0016)
    .status_reset = 0x0200u, // DEVSEL medium
    .bar = {{.size = GOS_HEATHROW_SIZE, .kind = PCI_BAR_MEM}},
};

static const pci_device_ops_t hr_pci_ops = {
    .name = hr_pci_name,
};

void gos_heathrow_pci_attach(gos_heathrow_t *hr, pci_bus_t *bus) {
    hr->interface.read_uint8 = hr_read8;
    hr->interface.read_uint16 = hr_read16;
    hr->interface.read_uint32 = hr_read32;
    hr->interface.peek_uint8 = hr_peek8;
    hr->interface.peek_uint16 = hr_peek16;
    hr->interface.peek_uint32 = hr_peek32;
    hr->interface.write_uint8 = hr_write8;
    hr->interface.write_uint16 = hr_write16;
    hr->interface.write_uint32 = hr_write32;
    hr->dev.ops = &hr_pci_ops;
    hr->dev.decl = &hr_decl;
    hr->dev.priv = hr;
    pci_cfg_reset(&hr->dev);
    pci_bar_backing_iface(&hr->dev, 0, &hr->interface, hr);
    pci_bus_add_device(bus, &hr->dev, GOS_DEV_HEATHROW); // its header: the heathrow node's block
}

// ============================================================
// Power-on state
// ============================================================

void gos_heathrow_reset(gos_heathrow_t *hr) {
    // Everything masked, nothing latched, the power-on clear mode.  The
    // NVRAM contents are deliberately untouched: the store is non-volatile.
    memset(hr->events, 0, sizeof(hr->events));
    memset(hr->mask, 0, sizeof(hr->mask));
    memset(hr->levels, 0, sizeof(hr->levels));
    memset(hr->latch, 0, sizeof(hr->latch));
    memset(hr->mode1, 0, sizeof(hr->mode1));
    hr->reg30 = 0;
    hr->brightness = hr->contrast = 0;
    // MBCR: no media bay (ID 7 in bits 14-12), low byte 0 — the value the
    // boot program's SPD-address selector keys on (ROM $FFF055F0: a zero
    // low byte selects I2C $A0/$A2/$A4 for DIMMs 0-2).
    hr->mbcr = 0x00007000u;
    // FCR: 0, every gated cell off.  Firmware cannot observe the power-on
    // value -- the boot program's first FCR access is a write ($033EFF3A,
    // then $01BEFFFA), before any cell is touched -- so the plain reset
    // value is used.  The cells follow it (fcr_changed).
    uint32_t old_fcr = hr->fcr;
    hr->fcr = 0;
    if (hr->ata && hr->bmac) // connected (not during the build's first reset)
        fcr_changed(hr, old_fcr, 0);
    hr->aux = 0;
}

// ============================================================
// Object nodes: machine.board.grackle.heathrow (interrupt controller) and
// its nvram
// ============================================================

static gos_heathrow_t *hr_obj(void *ctx) {
    return (gos_heathrow_t *)ctx;
}

static uint32_t hr_obj_pending(void *ctx) {
    const gos_heathrow_t *hr = hr_obj(ctx);
    return hr->events[0] | hr->levels[0];
}
static uint32_t hr_obj_enabled(void *ctx) {
    return hr_obj(ctx)->mask[0];
}
static uint32_t hr_obj_active(void *ctx) {
    return hr_request(hr_obj(ctx), 0);
}
static int hr_obj_ipl(void *ctx) {
    const gos_heathrow_t *hr = hr_obj(ctx);
    return (hr_request(hr, 0) | hr_request(hr, 1)) ? 1 : 0;
}

static const irq_controller_ops_t hr_irq_ops = {
    .chip = "Heathrow",
    .pending = hr_obj_pending,
    .enabled = hr_obj_enabled,
    .active = hr_obj_active,
    .ipl = hr_obj_ipl,
};

#define HR_U32_ATTR(NAME, EXPR)                                                                                        \
    static value_t hr_attr_##NAME(struct object *self, const member_t *m) {                                            \
        (void)m;                                                                                                       \
        const gos_heathrow_t *hr = hr_obj(object_data(self));                                                          \
        value_t v = val_uint(4, (EXPR));                                                                               \
        v.flags |= VFLAG_HEX;                                                                                          \
        return v;                                                                                                      \
    }

HR_U32_ATTR(events, hr->events[0])
HR_U32_ATTR(levels, hr->levels[0])
HR_U32_ATTR(mask, hr->mask[0])
HR_U32_ATTR(latch, hr->latch[0])
HR_U32_ATTR(events2, hr->events[1])
HR_U32_ATTR(levels2, hr->levels[1])
HR_U32_ATTR(mask2, hr->mask[1])
HR_U32_ATTR(latch2, hr->latch[1])
HR_U32_ATTR(active2, hr_request(hr, 1))
HR_U32_ATTR(fcr, hr->fcr)
HR_U32_ATTR(mbcr, hr->mbcr)

static value_t hr_attr_clear_mode(struct object *self, const member_t *m) {
    (void)m;
    return val_uint(1, hr_obj(object_data(self))->mode1[0] ? 1u : 0u);
}

#define HR_RO_ATTR(NAME, DOC, FLAGS)                                                                                   \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = #NAME, .doc = DOC, .attr = {                                                          \
            .type = VK_UINT,                                                                                           \
            .presentation_flags = (FLAGS),                                                                             \
            .get = hr_attr_##NAME,                                                                                     \
            .set = NULL                                                                                                \
        }                                                                                                              \
    }

static const member_t hr_members[] = {
    IRQ_CONTROLLER_MEMBERS(&hr_irq_ops)
        HR_RO_ATTR(events, "Bank 1 edge-latched events (sources 0-31)", VFLAG_HEX | VFLAG_VOLATILE),
    {.kind = MK_ATTR,
                                                                                       .name = "source_levels",
                                                                                       .doc = "Bank 1 live source picture, never latched",
                                                                                       .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX | VFLAG_VOLATILE, .get = hr_attr_levels, .set = NULL}},
    HR_RO_ATTR(mask, "Bank 1 per-source enables", VFLAG_HEX),
    HR_RO_ATTR(latch, "Bank 1 mode-1 output latch", VFLAG_HEX | VFLAG_VOLATILE),
    HR_RO_ATTR(events2, "Bank 2 edge-latched events (sources 32-63)", VFLAG_HEX | VFLAG_VOLATILE),
    HR_RO_ATTR(levels2, "Bank 2 live source picture", VFLAG_HEX | VFLAG_VOLATILE),
    HR_RO_ATTR(mask2, "Bank 2 per-source enables", VFLAG_HEX),
    HR_RO_ATTR(latch2, "Bank 2 mode-1 output latch", VFLAG_HEX | VFLAG_VOLATILE),
    HR_RO_ATTR(active2, "Bank 2 sources requesting the CPU line (pending/enabled/active cover bank 1; ipl both)",
               VFLAG_HEX | VFLAG_VOLATILE),
    HR_RO_ATTR(fcr, "Feature Control Register (+$38)", VFLAG_HEX),
    HR_RO_ATTR(mbcr, "Media-bay control / ID register (+$34)", VFLAG_HEX),
    {.kind = MK_ATTR,
                                                                                       .name = "clear_mode",
                                                                                       .doc = "Bank 1: 0 = power-on ((events | level-type levels) & mask); 1 = NanoKernel acknowledge (latch & mask)",
                                                                                       .attr = {.type = VK_UINT, .get = hr_attr_clear_mode, .set = NULL}                                              },
};

// ============================================================
// Its cells (machine_build.h)
// ============================================================

// The DBDMA engine's view of memory: the RAM a bus master reaches, DMA
// writes over cached code marked.
// One page run at a time, resolved through the page table Grackle's bank
// decode programs (RAM is not assumed host-identity): host memory by
// memcpy, anything else through the bus.
static void gos_dbdma_mem_move(uint32_t phys, uint8_t *buf, uint32_t len, bool write) {
    const uint32_t pmask = MEM_PAGE_SIZE - 1u;
    for (uint32_t i = 0; i < len;) {
        uint32_t p = phys + i;
        uint32_t off = p & pmask;
        uint32_t run = MEM_PAGE_SIZE - off;
        if (run > len - i)
            run = len - i;
        const page_entry_t *pe = memory_phys_page(p >> MEM_PAGE_SHIFT);
        uint8_t *host = pe ? (write ? pe->host_wr : pe->host_rd) : NULL;
        if (host && write) {
            memory_host_written(host + off, run); // bus-master DMA over cached code
            memcpy(host + off, buf + i, run);
        } else if (host) {
            memcpy(buf + i, host + off, run);
        } else {
            for (uint32_t j = 0; j < run; j++) {
                if (write)
                    memory_write_uint8_slow(p + j, buf[i + j]);
                else
                    buf[i + j] = memory_read_uint8_slow(p + j);
            }
        }
        i += run;
    }
}

static void gos_dbdma_mem_read(void *ctx, uint32_t phys, uint8_t *buf, uint32_t len) {
    (void)ctx;
    gos_dbdma_mem_move(phys, buf, len, false);
}

static void gos_dbdma_mem_write(void *ctx, uint32_t phys, const uint8_t *buf, uint32_t len) {
    (void)ctx;
    gos_dbdma_mem_move(phys, (uint8_t *)buf, len, true);
}

// A channel's completion: its interrupt source (the table, gos_dbdma_source).
static void gos_dbdma_irq(void *ctx, uint32_t chan) {
    int src = gos_dbdma_source((int)chan);
    if (src >= 0)
        gos_set_source(ctx, src, true);
}

// The DBDMA engine (heathrow.dma): thirteen channel blocks; Heathrow gives
// it its memory port and takes its interrupts in connect.
static void *dma_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    (void)cfg;
    return dbdma_init(DBDMA_CHANNELS_HEATHROW);
}
static void dma_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    dbdma_delete(state);
}
static const object_build_ops_t dma_build = {.construct = dma_build_construct, .destroy = dma_build_destroy};

// The SWIM3 cell (heathrow.floppy.fdc): the chip and its DBDMA channel-1
// port, the ring in its block.
static void fdc_life_save(void *self, checkpoint_t *cp) {
    gos_fdc_t *f = self;
    swim3_checkpoint(&f->chip, cp);
    CP_FIELD(system_write_checkpoint_data, cp, f->port.ring);
}
static void fdc_life_load(void *self, checkpoint_t *cp) {
    gos_fdc_t *f = self;
    swim3_restore(&f->chip, cp);
    CP_FIELD(system_read_checkpoint_data, cp, f->port.ring);
}
static const object_life_t fdc_life = {.save = fdc_life_save, .load = fdc_life_load};
// Its scheduler now, for its events; the drive and Heathrow's channel once,
// in Heathrow's connect.
static void *fdc_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    gos_fdc_t *f = calloc(1, sizeof *f);
    if (!f)
        return NULL;
    f->chip.sched = cfg->scheduler;
    swim3_register_events(&f->chip);
    swim3_xfer_register_events(&f->chip);
    return f;
}
static void fdc_build_destroy(void *state, config_t *cfg) {
    scheduler_forget_source(cfg->scheduler, &((gos_fdc_t *)state)->chip);
    free(state);
}
static const object_build_ops_t fdc_build = {.construct = fdc_build_construct, .destroy = fdc_build_destroy};
static const class_desc_t gos_fdc_class = {
    .events = swim3_events,
    .build = &fdc_build,
    .life = &fdc_life,
    .name = "heathrow_swim3",
    .role = "floppy_fdc",
    .doc = "The SWIM3 floppy controller cell at Heathrow +$15000, on DBDMA channel 1",
};

// The SWIM3's interrupt (source $13).
static void fd_set_irq(void *ctx, bool level) {
    gos_set_source(ctx, GOS_INT_SWIM3, level);
}

// The Screamer cell (heathrow.sound): the DAVbus register block in its block.
static void screamer_part_save(void *obj, checkpoint_t *cp) {
    CP_FIELD(system_write_checkpoint_data, cp, ((gos_screamer_t *)obj)->regs);
}
static void screamer_part_load(void *obj, checkpoint_t *cp) {
    CP_FIELD(system_read_checkpoint_data, cp, ((gos_screamer_t *)obj)->regs);
}
static void *screamer_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    gos_screamer_t *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    davbus_host_t *h = &s->host;
    h->regs = &s->regs;
    h->sched = cfg->scheduler;
    h->out_chan = GOS_DMA_AUD_OUT;
    h->input = true; // the record channel runs (silence): see davbus.c
    h->in_chan = GOS_DMA_AUD_IN;
    h->cpu_hz = cfg->machine->freq;
    h->screamer = true;
    davbus_register_events(h);
    davbus_init(h);
    davbus_reset(h);
    return s;
}
static void screamer_build_destroy(void *state, config_t *cfg) {
    gos_screamer_t *s = state;
    scheduler_forget_source(cfg->scheduler, &s->host);
    davbus_teardown(&s->host); // the sound node with it
    free(s);
}
static const object_life_t screamer_life = {.save = screamer_part_save, .load = screamer_part_load};
static const object_build_ops_t gos_screamer_build = {
    .construct = screamer_build_construct, .destroy = screamer_build_destroy, .life = &screamer_life};

// MESH's interrupt (source $0C) and its DBDMA kicks (channel 0).
static void gos_mesh_irq(void *ctx, bool level) {
    gos_set_source(ctx, GOS_INT_MESH, level);
}
static void gos_mesh_dbdma_kick(void *ctx, uint32_t word) {
    (void)word;
    dbdma_kick(((gos_heathrow_t *)ctx)->dbdma, GOS_DMA_MESH);
}
// MESH's interrupt bits changed, and with them the channel's s-bits: a
// command held by a WAIT on them re-evaluates (as on Grand Central).
static void gos_mesh_dbdma_status(void *ctx, uint32_t word) {
    (void)word;
    gos_heathrow_t *hr = ctx;
    if (dbdma_waiting(hr->dbdma, GOS_DMA_MESH))
        dbdma_kick(hr->dbdma, GOS_DMA_MESH);
}

// ============================================================
// The object (machine_build.h)
// ============================================================

// Heathrow's block: its registers (the store is the nvram node's), and its
// PCI header.
static void hr_life_save(void *self, checkpoint_t *cp) {
    gos_heathrow_t *hr = self;
    system_write_checkpoint_data(cp, hr, offsetof(gos_heathrow_t, nvram));
    CP_FIELD(system_write_checkpoint_data, cp, hr->dev.cfg);
}
static void hr_life_load(void *self, checkpoint_t *cp) {
    gos_heathrow_t *hr = self;
    system_read_checkpoint_data(cp, hr, offsetof(gos_heathrow_t, nvram));
    CP_FIELD(system_read_checkpoint_data, cp, hr->dev.cfg);
}
static const object_life_t hr_life = {.save = hr_life_save, .load = hr_life_load};

#define GOS_HR "board.grackle.heathrow"

// Its cells, in the order they are built: the non-volatile store behind
// +$60000, the DBDMA engine, the I2C bus behind Cuda (Cuda is the core's;
// the root moves the bus under it), the SuperDrive and its SWIM3, the MESH
// bus, the Screamer cell, the ATA cells and the BMAC.
static void hr_build_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    // A new board's store holds what its own firmware formats (of_nvram.h): OF
    // 2.4's variables and the ROM's parameter RAM defaults.  The Rev A ROM's OF
    // 2.0f1 accepts it as it stands (its own format differs in one default,
    // diag-device).
    object_emit_child(e, "nvram", &nvram8k_class, &(nvram8k_params_t){.defaults = &of_nvram_defaults_g3});
    object_emit_with(e, "dma", &dbdma_class, &dma_build, 0, NULL);
    object_emit_with_at(e, GOS_HR ".cuda", "i2c", &i2c_bus_class, &gos_i2c_build_ops, 0, NULL);
    int drives = p->floppies;
    object_emit_with(e, "floppy", floppy_class_for(FLOPPY_TYPE_SWIM3), floppy_class_for(FLOPPY_TYPE_SWIM3)->build,
                     sizeof(floppy_params_t), &(floppy_params_t){.type = FLOPPY_TYPE_SWIM3, .n_drives = drives});
    object_emit_child_at(e, GOS_HR ".floppy", "fdc", &gos_fdc_class, NULL);
    object_emit_with(e, "scsi", &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                     &(machine_scsi_params_t){.mesh = true});
    object_emit_with(e, "sound", sound_class_named("davbus"), &gos_screamer_build, 0, NULL);
    object_emit_child(e, "ata", &gos_ata_class, NULL);
    object_emit_child(e, "ethernet", &gos_bmac_class, NULL);
}

// The chip at power-on over its store, the typed pointers to its cells, and
// its island decode (the VIA and SCC rows once the root hands them over).
static void *hr_build_construct(struct object *self, const void *params, config_t *cfg) {
    gos_heathrow_t *hr = calloc(1, sizeof *hr);
    if (!hr)
        return NULL;
    gos_heathrow_reset(hr);
    hr->cpu = cfg->ppc;
    hr->map = cfg->memory_map;
    hr->nvram = ((nvram8k_t *)machine_built_child(cfg, self, "nvram"))->bytes;
    // The configuration's records in the store it holds (non-volatile: a
    // load replaces them)
    gos_nvram_seed(hr->nvram, params);
    hr->dbdma = machine_built_child(cfg, self, "dma");
    hr->i2c = machine_built_child(cfg, self, "i2c");
    hr->floppy = machine_built_child(cfg, self, "floppy");
    hr->fdc = machine_built_child(cfg, self, "fdc");
    hr->scsi = machine_built_child(cfg, self, "scsi");
    hr->mesh = scsi_controller(hr->scsi);
    hr->screamer = machine_built_child(cfg, self, "sound");
    hr->ata = machine_built_child(cfg, self, "ata");
    hr->bmac = machine_built_child(cfg, self, "ethernet");
    hr_io_install(hr, cfg);
    object_set_label(self, "Heathrow");
    object_set_order(self, OBJ_ORDER_IO_CONTROLLER);
    return hr;
}

// Its cells' wiring: the DBDMA engine's memory port and interrupts, the
// SuperDrive on its SWIM3 and channel 1, the Screamer on channels 8/9 with
// the TDA7433 after it, MESH on channel 0, the ATA cells and the BMAC.
static void hr_build_connect(struct object *self, config_t *cfg) {
    gos_heathrow_t *hr = machine_built_state(cfg, self);
    *dbdma_mem(hr->dbdma) =
        (dma_mem_port_t){.read_block = gos_dbdma_mem_read, .write_block = gos_dbdma_mem_write, .ctx = hr};
    pulse_connect(dbdma_irq(hr->dbdma), gos_dbdma_irq, hr);

    swim3_dbdma_bind(&hr->fdc->port, &hr->fdc->chip, hr->floppy, cfg->scheduler);
    swim3_dbdma_init(&hr->fdc->port, hr->dbdma, GOS_DMA_SWIM3, fd_set_irq, hr);

    davbus_host_t *snd = &hr->screamer->host;
    snd->dbdma = hr->dbdma;
    snd->post_gains = gos_tda7433_gains;
    snd->post_ctx = hr->i2c->tda7433;
    davbus_connect(snd);

    line_connect(mesh_irq_line(hr->mesh), gos_mesh_irq, hr, NULL);
    pulse_connect(mesh_dbdma_kick(hr->mesh), gos_mesh_dbdma_kick, hr);
    pulse_connect(mesh_dbdma_status_kick(hr->mesh), gos_mesh_dbdma_status, hr);
    dbdma_port_t mesh_port = {
        .out = mesh_port_out,
        .in = mesh_port_in,
        .s_bits = mesh_dbdma_s_bits,
        .burst = MESH_DMA_BURST,
        .ctx = hr->mesh,
    };
    *dbdma_chan_port(hr->dbdma, GOS_DMA_MESH) = mesh_port;

    gos_ata_connect(hr);
    gos_bmac_connect(hr);
    consistency_add_check(cfg, gos_irq_consistent, hr, "Heathrow -> CPU external interrupt");
}

static void hr_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}

static const object_build_ops_t hr_build = {.children = hr_build_children,
                                            .construct = hr_build_construct,
                                            .connect = hr_build_connect,
                                            .destroy = hr_build_destroy};

const class_desc_t gos_heathrow_class = {
    .build = &hr_build,
    .life = &hr_life,
    .name = "heathrow",
    .role = "interrupt_router",
    .members = hr_members,
    .n_members = sizeof(hr_members) / sizeof(hr_members[0]),
};
