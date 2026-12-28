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
// That is exactly the TNT scheme, and the controller is the one the two chips
// share (ppc/macio.h): the $80000000 Clear is a mode acknowledge that drops
// the bank's output latch, the latch is set by any change of an enabled
// source (both edges) or an enabled event edge, and DBDMA completions are
// held levels until their Clear bit is written.  Before the first mode
// acknowledge (Mac OS X, Linux, the BSDs) the line is the bank's latched
// events of enabled sources: a live level is not a term, because unmasking
// a source whose level is already up requests nothing (Linux and Apple's
// drivers both say so and re-trigger such a source in software).  Mac OS X's
// driver dispatches (Events & ~$1FF00000) | (Levels & Mask & $1FF00000) --
// its own classification of which sources to read from Levels -- and
// clears with $1FF00000 | events.  Events latch whatever the mask says, and
// writes to Events change nothing (macio.h).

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
#include "machine_irq.h"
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

// The shared mac-io core is the chip's first member (macio.h).
_Static_assert(offsetof(gos_heathrow_t, mio) == 0, "the mac-io core must come first");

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

// What gos_dbdma_source returns when no DBDMA channel serves the source.
#define DBDMA_SOURCE_NONE (-1)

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
        return DBDMA_SOURCE_NONE; // channel 10: no owner, no interrupt
    }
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
        scc_reset(hr->mio.core.scc);
    gos_ata_fcr_changed(hr->ata, old, fcr); // the ATA cells' enables and RESET- lines
    gos_bmac_fcr_changed(hr->bmac, old, fcr); // the Ethernet cell's enable and reset pulse
    if (old != fcr)
        LOG(2, "FCR $%08X -> $%08X (pc=$%08X)", old, fcr, ppc_get_pc(hr->mio.cpu));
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
// (ppc/escc_dbdma.c); Heathrow puts channel A's on GOS_DMA_SCCA_TX/RX
// and B's two above each.

// The legacy SCC aperture, gated like the ESCC one.
static uint8_t hr_scc_leg_read(void *chip, unsigned reg, bool peek) {
    gos_heathrow_t *hr = chip;
    return hr_cell_live(hr, HR_CELL_SCC) ? scc_reg_port.read(hr->mio.core.scc, reg, peek) : 0;
}
static void hr_scc_leg_write(void *chip, unsigned reg, uint8_t value) {
    gos_heathrow_t *hr = chip;
    if (hr_cell_live(hr, HR_CELL_SCC))
        scc_reg_port.write(hr->mio.core.scc, reg, value);
}
static const reg_port8_t hr_scc_leg_port = {.read = hr_scc_leg_read, .write = hr_scc_leg_write};

void gos_heathrow_take_core(gos_heathrow_t *hr, const ppc_core_t *core, const char *model) {
    macio_take_core(&hr->mio, core, &hr_scc_leg_port, hr, model);
}

// The interrupt lines into Heathrow (macio_via1_irq, macio_scc_irq): VIA1's
// (source $12), and the SCC's, split per channel (sources $0F/$10).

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
    return le_lane8(macio_pic_read(&hr->mio, b, (off - base) & 0xCu), off);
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
    uint32_t cur = (reg == MACIO_INT_MASK) ? hr->mio.pic[b].mask : 0;
    le_lane8_set(&cur, off, value);
    macio_pic_write(&hr->mio, b, reg, cur, (off & 3u) == 3u);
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

// The ESCC aperture, gated by the FCR (the shared rows: macio.c).
static uint8_t hr_escc_read(void *owner, uint32_t win_off, uint32_t addr) {
    return hr_cell_live(owner, HR_CELL_SCC) ? macio_escc_read(owner, win_off, addr) : 0;
}
static uint8_t hr_escc_peek(void *owner, uint32_t win_off, uint32_t addr) {
    return hr_cell_live(owner, HR_CELL_SCC) ? macio_escc_peek(owner, win_off, addr) : 0;
}
static void hr_escc_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    if (hr_cell_live(owner, HR_CELL_SCC))
        macio_escc_write(owner, win_off, addr, value);
}

// Byte k of a DAVbus (Screamer) little-endian register; the block answers
// byte stores only as longwords (hr_write32).
static uint8_t hr_davbus_read8(void *owner, uint32_t win_off, uint32_t addr) {
    gos_heathrow_t *hr = owner;
    (void)addr;
    uint32_t v = davbus_read32(&hr->mio.snd->host, win_off & ~3u);
    return le_lane8(v, win_off);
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
    {HR_DBDMA, HR_DBDMA_END, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "dbdma", .read_at = macio_dbdma_read8,
     .write_at = hr_open_write},
    {HR_MESH, HR_MESH + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "mesh", .read_at = macio_mesh_read,
     .write_at = macio_mesh_write, .peek_at = macio_mesh_peek},
    {HR_BMAC, HR_BMAC + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "bmac", .read_at = hr_bmac_read,
     .write_at = hr_bmac_write, .peek_at = hr_bmac_peek},
    {HR_SCCLEG, HR_SCCLEG + 0x1000u, BOARD_DEV_SCC, 0, BOARD_IO_REG, NULL, NULL, "scc_legacy", .reg_shift = 1,
     .reg_mask = 3},
    {HR_ESCC, HR_ESCC + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "escc", .read_at = hr_escc_read,
     .write_at = hr_escc_write, .peek_at = hr_escc_peek},
    {HR_DAVBUS, HR_DAVBUS + 0x1000u, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "davbus", .read_at = hr_davbus_read8,
     .write_at = hr_open_write},
    {HR_SWIM3, HR_SWIM3 + 0x1000u, 0, 0, BOARD_IO_STRIDE_16, NULL, NULL, "swim3", .read_at = macio_swim3_read,
     .write_at = macio_swim3_write, .peek_at = macio_swim3_peek},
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
    board_io_t *io = &hr->mio.io;
    // Undecoded island space reads 0, as it always has here.
    board_io_install_table(io, cfg, hr_io_ranges, GOS_HEATHROW_SIZE - 1u, 0);
    board_io_set_owner(io, hr);
    board_io_mark_untimed(io);
}

// One island byte: the guest's read, or an inspection (`peek`) routed to each
// chip's side-effect-free peek.
static uint8_t hr_access8(void *ctx, uint32_t off, bool peek) {
    board_io_t *io = &((gos_heathrow_t *)ctx)->mio.io;
    return peek ? board_io_direct_peek_uint8(io, off) : board_io_direct_read_uint8(io, off);
}

static uint8_t hr_read8(void *ctx, uint32_t off) {
    return hr_access8(ctx, off, false);
}
static uint8_t hr_peek8(void *ctx, uint32_t off) {
    return hr_access8(ctx, off, true);
}

static void hr_write8(void *ctx, uint32_t off, uint8_t value) {
    board_io_direct_write_uint8(&((gos_heathrow_t *)ctx)->mio.io, off, value);
}

// 32-bit access: the little-endian register blocks.  `value` at this edge
// is the big-endian bus view; GOS_LE32 recovers the register value the
// guest composed with stwbrx.
static uint32_t hr_access32(void *ctx, uint32_t off, bool peek) {
    gos_heathrow_t *hr = ctx;
    if (off >= HR_INTS2 && off < HR_CTRL) {
        int b = (off < HR_INTS1) ? 1 : 0;
        return GOS_LE32(macio_pic_read(&hr->mio, b, (off - (b ? HR_INTS2 : HR_INTS1)) & 0xCu));
    }
    if (off >= HR_CTRL && off < 0x40u)
        return GOS_LE32(ctrl_read32le(hr, off & 0x3Cu));
    if (off >= HR_DBDMA && off < HR_DBDMA_END) {
        int chan = (int)((off - HR_DBDMA) >> 8);
        return GOS_LE32(dbdma_reg_read(hr->mio.dbdma, chan, off & 0xFFu));
    }
    if ((off & 0xFF000u) == HR_DAVBUS)
        return GOS_LE32(davbus_read32(&hr->mio.snd->host, off - HR_DAVBUS));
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
        macio_pic_write(&hr->mio, b, (off - (b ? HR_INTS2 : HR_INTS1)) & 0xCu, GOS_LE32(value), true);
        return;
    }
    if (off >= HR_CTRL && off < 0x40u) {
        ctrl_write32le(hr, off & 0x3Cu, GOS_LE32(value));
        return;
    }
    if (off >= HR_DBDMA && off < HR_DBDMA_END) {
        int chan = (int)((off - HR_DBDMA) >> 8);
        dbdma_reg_write(hr->mio.dbdma, chan, off & 0xFFu, GOS_LE32(value));
        return;
    }
    if ((off & 0xFF000u) == HR_DAVBUS) {
        davbus_write32(&hr->mio.snd->host, off - HR_DAVBUS, GOS_LE32(value));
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
    macio_pic_reset(&hr->mio);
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

static const irq_controller_ops_t hr_irq_ops = MACIO_IRQ_OPS("Heathrow");

#define HR_U32_ATTR(NAME, EXPR)                                                                                        \
    static value_t hr_attr_##NAME(struct object *self, const member_t *m) {                                            \
        (void)m;                                                                                                       \
        const gos_heathrow_t *hr = object_data(self);                                                                  \
        value_t v = val_uint(4, (EXPR));                                                                               \
        v.flags |= VFLAG_HEX;                                                                                          \
        return v;                                                                                                      \
    }

HR_U32_ATTR(fcr, hr->fcr)
HR_U32_ATTR(mbcr, hr->mbcr)

static const member_t hr_members[] = {
    MACIO_PIC_MEMBERS(&hr_irq_ops)
        MACIO_PIC_BANK2_MEMBERS MACIO_RO_ATTR("fcr", hr_attr_fcr, VFLAG_HEX, "Feature Control Register (+$38)")
            MACIO_RO_ATTR("mbcr", hr_attr_mbcr, VFLAG_HEX, "Media-bay control / ID register (+$34)")};

// ============================================================
// Its cells (machine_build.h)
// ============================================================

// (The DBDMA engine and its view of memory, the SWIM3 cell, the Screamer
// cell and MESH's wiring are the shared mac-io core's: ppc/macio.c.)

// ============================================================
// The object (machine_build.h)
// ============================================================

// Heathrow's block: its registers (the store is the nvram node's), and its
// PCI header.
#define HR_REGS_FIRST brightness
#define HR_REGS_BYTES (offsetof(gos_heathrow_t, nvram) - offsetof(gos_heathrow_t, HR_REGS_FIRST))
static void hr_life_save(void *self, checkpoint_t *cp) {
    gos_heathrow_t *hr = self;
    macio_pic_save(&hr->mio, cp);
    system_write_checkpoint_data(cp, &hr->HR_REGS_FIRST, HR_REGS_BYTES);
    CP_FIELD(system_write_checkpoint_data, cp, hr->dev.cfg);
}
static void hr_life_load(void *self, checkpoint_t *cp) {
    gos_heathrow_t *hr = self;
    macio_pic_load(&hr->mio, cp);
    system_read_checkpoint_data(cp, &hr->HR_REGS_FIRST, HR_REGS_BYTES);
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
    object_emit_with(e, "dma", &dbdma_class, &macio_dbdma_build, sizeof(int), &(int){DBDMA_CHANNELS_HEATHROW});
    object_emit_with_at(e, GOS_HR ".cuda", "i2c", &i2c_bus_class, &gos_i2c_build_ops, 0, NULL);
    int drives = p->floppies;
    object_emit_with(e, "floppy", floppy_class_for(FLOPPY_TYPE_SWIM3), floppy_class_for(FLOPPY_TYPE_SWIM3)->build,
                     sizeof(floppy_params_t), &(floppy_params_t){.type = FLOPPY_TYPE_SWIM3, .n_drives = drives});
    object_emit_child_at(e, GOS_HR ".floppy", "fdc", &macio_fdc_class, NULL);
    object_emit_with(e, "scsi", &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                     &(machine_scsi_params_t){.mesh = true});
    object_emit_with(e, "sound", sound_class_named("davbus"), &macio_sound_build, sizeof(macio_sound_params_t),
                     &(macio_sound_params_t){.out_chan = GOS_DMA_AUD_OUT, .in_chan = GOS_DMA_AUD_IN, .screamer = true});
    object_emit_child(e, "ata", &gos_ata_class, NULL);
    object_emit_child(e, "ethernet", &gos_bmac_class, NULL);
}

// The chip at power-on over its store, the typed pointers to its cells, and
// its island decode (the VIA and SCC rows once the root hands them over).
static void *hr_build_construct(struct object *self, const void *params, config_t *cfg) {
    gos_heathrow_t *hr = calloc(1, sizeof *hr);
    if (!hr)
        return NULL;
    // The shared mac-io core: two banks, the DBDMA channels' sources by table
    macio_t *m = &hr->mio;
    macio_init(m, "Heathrow", 2, cfg->ppc, DBDMA_CHANNELS_HEATHROW, gos_dbdma_source);
    m->log = &log_gate_heathrow;
    m->src = (macio_sources_t){.via1 = GOS_INT_VIA,
                               .scca = GOS_INT_SCCA,
                               .sccb = GOS_INT_SCCB,
                               .swim3 = GOS_INT_SWIM3,
                               .mesh = GOS_INT_MESH,
                               .nmi = GOS_INT_NMI};
    m->chan = (macio_channels_t){
        .swim3 = GOS_DMA_SWIM3, .mesh = GOS_DMA_MESH, .scca_tx = GOS_DMA_SCCA_TX, .scca_rx = GOS_DMA_SCCA_RX};
    gos_heathrow_reset(hr);
    hr->map = cfg->memory_map;
    hr->nvram = ((nvram8k_t *)machine_built_child(cfg, self, "nvram"))->bytes;
    // The configuration's records in the store it holds (non-volatile: a
    // load replaces them)
    gos_nvram_seed(hr->nvram, params);
    m->dbdma = machine_built_child(cfg, self, "dma");
    hr->i2c = machine_built_child(cfg, self, "i2c");
    m->floppy = machine_built_child(cfg, self, "floppy");
    m->fdc = machine_built_child(cfg, self, "fdc");
    hr->scsi = machine_built_child(cfg, self, "scsi");
    m->mesh = scsi_controller(hr->scsi);
    m->snd = machine_built_child(cfg, self, "sound");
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
    // The Screamer's output stage is the TDA7433 behind Cuda's I2C
    davbus_host_t *snd = &hr->mio.snd->host;
    snd->post_gains = gos_tda7433_gains;
    snd->post_ctx = hr->i2c->tda7433;
    macio_connect(&hr->mio, cfg);
    gos_ata_connect(hr);
    gos_bmac_connect(hr);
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
