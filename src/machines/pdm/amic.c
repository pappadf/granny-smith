// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// amic.c
// AMIC ("Apple Memory-mapped I/O Controller") — the PDM I/O chip: all
// I/O-space decode, the classic-Mac interrupt model (pseudo-VIA1 as a real
// 6522 core instance, a pseudo-VIA2/RBV-style slot+device bank, and the
// top-level interrupt control register driving the 601's single INT line),
// the DMA-engine register file, and the VBL raster.  The sound block
// dispatches to awacs.c, video control and the Ariel CLUT to ariel.c.
//
// Register truth: Apple, "Power Macintosh Computers" Developer Note (1994)
// Fig 2-2 and pp. 15-23, the 8100 schematic set, and the shipping 1994-03
// ROM's hardware-init writes.  Behavioral notes cite the corresponding
// per-device model decisions (interrupt latch semantics, active-low slot
// reads, write-1-to-clear conventions).

#include "pdm.h"
#include "regfile.h"

#include "chip_classes.h"
#include "consistency.h"
#include "display_timing.h"
#include "floppy.h"
#include "irq_controller.h"
#include "log.h"
#include "machine.h"
#include "machine_build.h"
#include "machine_irq.h"
#include "object.h"
#include "object_order.h"
#include "ppc.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi.h"
#include "scsi_53c96.h"
#include "sound_surface.h"
#include "via.h"

#include "appletalk.h"
#include "mace.h"
#include "platform_hooks.h"

#include <stdlib.h>
#include <string.h>

LOG_CLASS(amic, .role = "interrupt_router");

// Island offsets (relative to $50F00000)
#define OFF_VIA1  0x00000u // ..$01FFF: 6522 map, reg n at n*$200
#define OFF_SCC   0x04000u
#define OFF_EPROM 0x08000u // Ethernet ID PROM
#define OFF_MACE  0x0A000u
#define OFF_SCSIA 0x10000u
#define OFF_SCSIB 0x11000u
#define OFF_SOUND 0x14000u // $20-byte AWACS/sound-DMA block
#define OFF_SWIM3 0x16000u
#define OFF_ARIEL 0x24000u // 4 byte regs
#define OFF_VIA2  0x26000u // slot/device interrupt + config bank
#define OFF_VIDEO 0x28000u // mode/depth/sense/test + beam counters
#define OFF_ICR   0x2A000u // +0 ICR, +8/+A DMA flags
#define OFF_DIAG  0x2C000u // bit 0 must read 1
#define OFF_DMA   0x31000u // DMA register file (through $322xx)

// DMA channel control bits (common vocabulary)
#define DMA_RST    0x01u
#define DMA_RUN    0x02u
#define DMA_CONT   0x04u // keep moving while IF is set (SCC receive)
#define DMA_IE     0x08u
#define DMA_PAUSE  0x10u
#define DMA_FROZEN 0x20u
#define DMA_RELOAD 0x40u // reload the count at terminal count (SCC receive)
#define DMA_IF     0x80u

static void pdm_scsi_pump_arm(pdm_amic_t *a); // SCSI DMA service loop (below)
static void pdm_scc_tx_arm(pdm_amic_t *a, int idx); // SCC transmit engine (below)
static void pdm_scc_rx_arm(pdm_amic_t *a, int idx); // SCC receive engine (below)
static void pdm_scc_rx_a_event(void *source, uint64_t data);
static void pdm_scc_rx_b_event(void *source, uint64_t data);
static void pdm_enet_kick(pdm_amic_t *a); // Ethernet DMA pacing (below)

// ============================================================
// Interrupt fabric
// ============================================================

// Aggregate the pseudo-VIA2 bank: device IFR bit 7 = OR of enabled bits
// 6..0.  Slot sources fold in through the ANY SLOT bit (device bit 1); the
// SCSI DRQ bits (0 = Curio, 2 = 53CF96) read the chips' DREQ outputs LIVE
// — the SCSI Manager's Ck4DREQ polls them, never latches or enables them.
// An inspection (`peek`) computes the same value without caching the levels.
static uint8_t via2_dev_ifr(pdm_amic_t *a, bool peek) {
    pdm_via2_t *v2 = &a->via2;
    // Slot flags: register reads active-low; internal any-slot aggregate
    // works on the asserted (low) bits -- the board's slot lines (the 9150's
    // FAT AMIC adds slot $A's at bit 1, "SLT4") and the bit-6 VBL -- gated
    // by the slot IER, which has an enable for each of those bits.
    uint8_t slot_asserted = (uint8_t)(~v2->slot_ifr & (a->slot_irq_bits | 0x40u));
    uint8_t levels = v2->dev_levels;
    if (slot_asserted & v2->slot_ier)
        levels |= 0x02u; // ANY SLOT
    else
        levels &= ~0x02u;
    if (!peek)
        v2->dev_levels = levels;
    uint8_t ifr = levels & 0x7Fu;
    if (a->scsi96[0] && scsi_53c96_dreq(a->scsi96[0]))
        ifr |= 0x01u; // SCSI-A DRQ
    if (a->scsi96[1] && scsi_53c96_dreq(a->scsi96[1]))
        ifr |= 0x04u; // SCSI-B DRQ
    if (ifr & v2->dev_ier & 0x7Fu)
        ifr |= 0x80u;
    return ifr;
}

// 53C9x INT pin levels (level-sensitive: the HAL declares the interrupt
// LEVEL and clears it only by reading the chip's Interrupt register, which
// drops the pin; writes of the "clear" values to the IFR are no-ops).
static void pdm_amic_set_scsi_irq(pdm_amic_t *a, int chip, bool level) {
    pdm_via2_t *v2 = &a->via2;
    uint8_t bit = chip ? 0x40u : 0x08u;
    if (level)
        v2->dev_levels |= bit;
    else
        v2->dev_levels &= (uint8_t)~bit;
    pdm_amic_recompute(a);
}

// SWIM3's own IRQ pin (SwimIntReq*): pseudo-VIA2 device bit 5, dispatched
// at 68k level 2.  Level-sensitive like the 53C9x INT lines — the chip
// drops it when the driver reads (and clears) its Interrupt register.
void pdm_amic_set_fdc_irq(pdm_amic_t *a, bool level) {
    pdm_via2_t *v2 = &a->via2;
    if (level)
        v2->dev_levels |= 0x20u;
    else
        v2->dev_levels &= (uint8_t)~0x20u;
    pdm_amic_recompute(a);
}

// NuBus slot /NMRQ levels.  Each connector's line runs from the slot to an
// AMIC pin (the bridge is not in the path), and the slot bank presents them
// ACTIVE LOW: slot $B is bit 2 ... slot $E bit 5, so an asserted line CLEARS
// its bit.  Level-sensitive — the card drops /NMRQ when its handler has
// serviced it; nothing here is write-1-to-clear.
void pdm_amic_set_slot_irq(pdm_amic_t *a, int slot, bool level) {
    pdm_via2_t *v2 = &a->via2;
    uint8_t bit = (uint8_t)(1u << (slot - 9));
    if (level)
        v2->slot_ifr &= (uint8_t)~bit;
    else
        v2->slot_ifr |= bit;
    pdm_amic_recompute(a);
}

static void pdm_amic_set_source(pdm_amic_t *a, int bit, bool level) {
    uint8_t old = a->icr_sources;
    if (level)
        a->icr_sources |= (uint8_t)(1u << bit);
    else
        a->icr_sources &= (uint8_t) ~(1u << bit);
    if (a->icr_sources != old)
        pdm_amic_recompute(a);
}

// The interrupt lines into the AMIC (their receivers' context the AMIC):
// VIA1's aggregate IRQ → ICR bit 0; the SCC chip INT (one line for both
// channels; channel discrimination is the guest's job via RR2B/RR3) → ICR
// bit 2, 68k level 4; the 53C9x INT pins → the pseudo-VIA2 device bank
// (level-sensitive).
void pdm_amic_via1_irq(void *amic, bool active) {
    pdm_amic_set_source(amic, PDM_ICR_VIA1, active);
}
void pdm_amic_scc_irq(void *amic, bool active) {
    pdm_amic_set_source(amic, PDM_ICR_SCC, active);
}
static void pdm_amic_scsi0_irq(void *amic, bool active) {
    pdm_amic_set_scsi_irq(amic, 0, active);
}
static void pdm_amic_scsi1_irq(void *amic, bool active) {
    pdm_amic_set_scsi_irq(amic, 1, active);
}

// The combinational DMA-channel half of the flags mirror ($50F2A008):
// channel IF & IE per selector (bits 0-6).
static uint8_t dma_irq_summary(pdm_amic_t *a) {
    return (uint8_t)(((a->scc[3].ctrl & DMA_IF) && (a->scc[3].ctrl & DMA_IE) ? 0x01u : 0) |
                     ((a->scc[2].ctrl & DMA_IF) && (a->scc[2].ctrl & DMA_IE) ? 0x02u : 0) |
                     ((a->scc[1].ctrl & DMA_IF) && (a->scc[1].ctrl & DMA_IE) ? 0x04u : 0) |
                     ((a->scc[0].ctrl & DMA_IF) && (a->scc[0].ctrl & DMA_IE) ? 0x08u : 0) |
                     amic_enet_irq_bits(&a->enet_dma) |
                     ((a->floppy.ctrl & DMA_IF) && (a->floppy.ctrl & DMA_IE) ? 0x40u : 0));
}

// Recompute the ICR picture and drive the 601 external-interrupt line.
// INTMODE=1 (the shipping state) is "interrupt on CHANGE": any change of
// the source picture — assertion OR deassertion — latches CPUINT until
// acked; a source that merely stays asserted does not re-latch after the
// ack.  Both halves are load-bearing:
//   - assertion-only latching (no level re-latch after ack) keeps the
//     machine out of a livelock while the early 68k boot runs at IPL 7
//     with a pending-but-unserviced VIA source;
//   - DEASSERTION latching is how the nanokernel learns a source went
//     away: it re-reads the flags, finds 0, and clears the 68k
//     emulator's posted interrupt level — without it the emulator
//     redelivers the stale level forever (the 68k dispatcher's "no
//     source" jump-table entry exists precisely for these change
//     interrupts).
// The CPU external-interrupt line the AMIC drives: in INTMODE 1 the change
// latch (which a deassertion sets too), in INTMODE 0 any ICR source.
static bool amic_line(const pdm_amic_t *a) {
    return a->icr_mode ? a->icr_latch != 0 : a->icr_sources != 0;
}

void pdm_amic_recompute(pdm_amic_t *a) {
    // Fold the pseudo-VIA2 aggregate into the source picture first
    uint8_t dev = via2_dev_ifr(a, false);
    if (dev & 0x80u)
        a->icr_sources |= 1u << PDM_ICR_VIA2;
    else
        a->icr_sources &= (uint8_t) ~(1u << PDM_ICR_VIA2);

    // ...and the DMA source: the per-engine flag registers, gated by their
    // own enables, summarize combinationally through the $50F2A008/$0A
    // mirror bytes into one ICR source (handlers ack in the engine
    // registers; the mirrors are never written).
    if (dma_irq_summary(a) | pdm_awacs_irq_summary(a))
        a->icr_sources |= 1u << PDM_ICR_DMA;
    else
        a->icr_sources &= (uint8_t) ~(1u << PDM_ICR_DMA);

    uint8_t changed = a->icr_sources ^ a->icr_seen;
    a->icr_seen = a->icr_sources;
    if (changed)
        a->icr_latch = 1;
    ppc_set_ext_irq(a->cpu, amic_line(a));
}

// The consistency pass's invariant: the CPU's latched external-interrupt
// level is the one the AMIC's saved sources and latch drive.
static bool pdm_amic_irq_consistent(void *ctx, char *why, size_t n) {
    const pdm_amic_t *a = ctx;
    bool want = amic_line(a);
    if (ppc_ext_irq(a->cpu) == want)
        return true;
    snprintf(why, n, "the AMIC drives %d, the CPU's input is %d", want, !want);
    return false;
}

// ============================================================
// Pseudo-VIA2 bank ($50F26000)
// ============================================================

// The VIA2 bank partial-decodes on the LOW FIVE address bits, mirroring the
// 32-byte register file across the whole $50F26000-$50F27FFF window.  This
// is load-bearing: the SCSI HAL addresses the bank compactly ($50F26003/
// $50F26013), while the generic level-2 interrupt dispatcher reads the same
// registers at classic-VIA stride ($50F26000+$1A03 for the IFR, +$1C13 for
// the IER — register $D/$E windows with the matching byte lane, whose low
// five bits alias to the compact offsets).  Without the mirror the
// dispatcher reads zeros, computes "no source", and never services the
// asserted SCSI level — an interrupt storm that starves the whole 68k.
static uint8_t via2_read(pdm_amic_t *a, uint32_t off, bool peek) {
    pdm_via2_t *v2 = &a->via2;
    off &= 0x1Fu;
    switch (off) {
    case 0x02:
        return v2->slot_ifr; // active-low levels, unused bits high
    case 0x03:
        return via2_dev_ifr(a, peek);
    case 0x12:
        return v2->slot_ier;
    case 0x13:
        return v2->dev_ier;
    default:
        return off < 0x08 ? v2->misc[off] : 0;
    }
}

static void via2_write(pdm_amic_t *a, uint32_t off, uint8_t value) {
    pdm_via2_t *v2 = &a->via2;
    off &= 0x1Fu; // low-five-bit partial decode (see via2_read)
    switch (off) {
    case 0x02:
        // Only the VBL latch is software-clearable: writing $40 deasserts
        // it (sets the bit back to 1 — the register reads active-low).
        // Slot bits are live levels owned by the cards.
        if (value & 0x40u)
            v2->slot_ifr |= 0x40u;
        break;
    case 0x03:
        // VIA-style flag write with bit 7 ignored; the SCSI/FDC/slot bits
        // are levels, so writes are no-ops for them (the HAL's $88/$82
        // clears are satisfied by the level model).
        break;
    case 0x12: // set/clear convention; one enable per slot line plus VBL
        // ($7C on the 6100/7100/8100, $7E with the 9150's slot-$A bit)
        v2->slot_ier = via_setclr(v2->slot_ier, value, (uint8_t)(a->slot_irq_bits | 0x40u));
        break;
    case 0x13: // writable mask $7B (bit 6 = SCSI-B enable, the HAL's $C8)
        v2->dev_ier = via_setclr(v2->dev_ier, value, 0x7Bu);
        break;
    default:
        if (off < 0x08)
            v2->misc[off] = value;
        break;
    }
    pdm_amic_recompute(a);
}

// ============================================================
// DMA register file ($50F31000 base)
// ============================================================

// Channel-control write with the common bit vocabulary: RST self-clears
// and stops the channel (SCSI keeps DIR and the bus-speed field), IF is
// write-1-to-clear, the rest stores.
static void dma_ctrl_write(pdm_amic_t *a, pdm_dma_ch_t *ch, uint8_t value, uint8_t keep_on_rst) {
    if (value & DMA_RST) {
        ch->ctrl &= keep_on_rst;
        ch->count = 0;
    } else {
        uint8_t w = value & (uint8_t) ~(DMA_RST | DMA_IF);
        ch->ctrl = (uint8_t)((ch->ctrl & DMA_IF & ~(value & DMA_IF)) | w);
    }
    pdm_amic_recompute(a);
}

// A SCSI DMA channel's control byte ($1008 chip 0, $1009 chip 1).  The bus
// speed bits 3:2 share the register and must stick (the ROM's AMIC-2
// probe); DIR survives RST; FLUSH self-clears.  Either chip's RUN arms the
// pump.
static void scsi_ctrl_write(pdm_amic_t *a, int chip, uint8_t value) {
    pdm_dma_ch_t *ch = &a->scsi[chip];
    if (value & DMA_RST) {
        ch->ctrl &= 0x4Cu; // keep DIR + speed bits
        return;
    }
    LOG(4, "scsi dma %c ctrl=$%02X addr=$%08X", chip ? 'B' : 'A', value, ch->addr);
    ch->ctrl = value & (uint8_t) ~(DMA_RST | 0x10u);
    if (value & DMA_RUN)
        pdm_scsi_pump_arm(a);
}

// The DMA window's physical base: bytes [31:24]/[23:16] at $50F31000/1,
// the low 18 bits ignored (the window is 256 KB aligned).  Every channel's
// buffer -- sound's included (awacs.c) -- lives inside this one window.
uint32_t pdm_dma_window_base(const pdm_amic_t *a) {
    return (((uint32_t)a->dma_base[0] << 24) | ((uint32_t)a->dma_base[1] << 16)) & 0xFFFC0000u;
}

// Byte lane helpers for the 32-bit address registers (MSB at +0)

static uint8_t dma_read(pdm_amic_t *a, uint32_t off, bool peek) {
    if (amic_enet_decodes(off))
        return amic_enet_read(&a->enet_dma, off, peek);
    switch (off) {
    case 0x0000:
    case 0x0001:
    case 0x0002:
    case 0x0003:
        return a->dma_base[off];
    case 0x1000:
    case 0x1001:
    case 0x1002:
    case 0x1003:
        return be_lane8(a->scsi[0].addr, off & 3);
    case 0x1004:
    case 0x1005:
    case 0x1006:
    case 0x1007:
        return be_lane8(a->scsi[1].addr, off & 3);
    case 0x1008:
        return a->scsi[0].ctrl;
    case 0x1009:
        return a->scsi[1].ctrl;
    case 0x1010:
    case 0x1011:
    case 0x1012:
    case 0x1013:
        return be_lane8(a->scsi[0].addr, off & 3); // the live address: the pump advances it
    case 0x1014:
    case 0x1015:
    case 0x1016:
    case 0x1017:
        return be_lane8(a->scsi[1].addr, off & 3);
    case 0x1060:
    case 0x1061:
    case 0x1062:
    case 0x1063:
        return be_lane8(a->floppy.addr, off & 3);
    case 0x1064:
        return (uint8_t)(a->floppy.count >> 8);
    case 0x1065:
        return (uint8_t)a->floppy.count;
    case 0x1068:
        return a->floppy.ctrl;
    case 0x1100:
        return (uint8_t)(a->dma_berr_en >> 8);
    case 0x1101:
        return (uint8_t)a->dma_berr_en;
    case 0x1102:
        return (uint8_t)(a->dma_berr_flag >> 8);
    case 0x1103:
        return (uint8_t)a->dma_berr_flag;
    default:
        // SCC channels: $1080/$1090/$10A0/$10B0 + {addr32, count16, ctrl}
        if (off >= 0x1080 && off < 0x10C0) {
            pdm_dma_ch_t *ch = &a->scc[(off - 0x1080) >> 4];
            uint32_t r = off & 0xFu;
            if (r < 4)
                // The address bytes read back as addr + internal offset —
                // the live ring pointer (MkLinux scc_amic.c reads the Rx
                // ring index exactly this way).
                return be_lane8(ch->addr + ch->xfer_off, r);
            if (r == 4)
                return (uint8_t)((ch->count >> 8) & 0x1Fu);
            if (r == 5)
                return (uint8_t)ch->count;
            if (r == 8)
                return ch->ctrl;
        }
        return 0;
    }
}

static void dma_write(pdm_amic_t *a, uint32_t off, uint8_t value) {
    if (amic_enet_decodes(off)) {
        amic_enet_write(&a->enet_dma, off, value);
        pdm_enet_kick(a);
        pdm_amic_recompute(a);
        return;
    }
    switch (off) {
    case 0x0000:
    case 0x0001:
    case 0x0002:
    case 0x0003:
        a->dma_base[off] = value;
        return;
    case 0x1000:
    case 0x1001:
    case 0x1002:
    case 0x1003:
        be_lane8_set(&a->scsi[0].addr, off & 3, value);
        return;
    case 0x1004:
    case 0x1005:
    case 0x1006:
    case 0x1007:
        be_lane8_set(&a->scsi[1].addr, off & 3, value);
        return;
    case 0x1008:
    case 0x1009:
        scsi_ctrl_write(a, (int)(off - 0x1008u), value);
        return;
    case 0x1060:
    case 0x1061:
    case 0x1062:
    case 0x1063:
        be_lane8_set(&a->floppy.addr, off & 3, value);
        return;
    case 0x1064:
        a->floppy.count = (uint16_t)((a->floppy.count & 0x00FFu) | (value << 8));
        return;
    case 0x1065:
        a->floppy.count = (uint16_t)((a->floppy.count & 0xFF00u) | value);
        return;
    case 0x1068:
        // DMARST re-points the channel at its default region: the floppy
        // channel is hard-wired into the window's SECOND 64 KB at offset
        // $15000.  The .Sony driver derives its whole track-cache pointer
        // from this readback minus the window base ($50F31000), so the
        // register must hold the full PHYSICAL address, not the offset —
        // the ROM programs a non-zero window base ($05780000 at HWInit).
        if (value & DMA_RST)
            a->floppy.addr = pdm_dma_window_base(a) + 0x15000u;
        dma_ctrl_write(a, &a->floppy, value, 0);
        LOG(4, "floppy dma ctrl=$%02X addr=$%08X count=%u", a->floppy.ctrl, a->floppy.addr, a->floppy.count);
        return;
    case 0x1100:
        a->dma_berr_en = (uint16_t)((a->dma_berr_en & 0x00FFu) | (value << 8));
        return;
    case 0x1101:
        a->dma_berr_en = (uint16_t)((a->dma_berr_en & 0xFF00u) | value);
        return;
    case 0x1102:
    case 0x1103:
        return; // flag register: inert
    default:
        if (off >= 0x1080 && off < 0x10C0) {
            pdm_dma_ch_t *ch = &a->scc[(off - 0x1080) >> 4];
            uint32_t r = off & 0xFu;
            LOG(4, "scc dma wr ch%u +%X = $%02X (addr=$%X cnt=%u ctrl=$%02X)", (unsigned)((off - 0x1080u) >> 4), r,
                value, ch->addr, ch->count, ch->ctrl);
            if (r < 4) {
                be_lane8_set(&ch->addr, r, value);
                ch->xfer_off = 0; // an address write clears the internal offset
            } else if (r == 4) {
                ch->count = (uint16_t)((ch->count & 0x00FFu) | ((value & 0x1Fu) << 8));
                ch->count_reload = ch->count;
            } else if (r == 5) {
                ch->count = (uint16_t)((ch->count & 0xFF00u) | value);
                ch->count_reload = ch->count;
            } else if (r == 8) {
                if (value & DMA_RST)
                    ch->xfer_off = 0; // RST rewinds the channel to its ring start
                dma_ctrl_write(a, ch, value, 0x70u); // keep RELOAD/FROZEN/PAUSE
                // PAUSE freezes the engine between quanta; nothing is ever in
                // flight mid-slot here, so FROZEN mirrors it immediately (the
                // pause protocol is "set PAUSE, poll until FROZEN reads 1").
                if (ch->ctrl & DMA_PAUSE)
                    ch->ctrl |= DMA_FROZEN;
                else
                    ch->ctrl &= (uint8_t)~DMA_FROZEN;
                int idx = (int)((off - 0x1080u) >> 4);
                if (idx == 0 || idx == 2)
                    pdm_scc_tx_arm(a, idx);
                else
                    pdm_scc_rx_arm(a, idx);
            }
        }
        return;
    }
}

// ============================================================
// SCSI: 53C9x register files + AMIC DMA datapath
// ============================================================
// Chip register files at island +$10000 (Curio) / +$11000 (53CF96, 8100),
// 16-byte stride, with the handshaked pseudo-DMA aperture at +$100 of
// each.  The AMIC SCSI DMA channels are single-shot and address-only —
// no count register, no ping-pong: transfer length is governed entirely
// by the 53C9x transfer counter, and AMIC just services DREQ from/to the
// advancing address while RUN is set.  The pump is the chip's shared
// bus-master pump (scsi_53c96_dma_pump) with the AMIC channel as its memory
// side; FLUSH self-clears immediately because nothing is staged (bytes move
// whole).

// Physical RAM byte access through the identity page table (the DMA buffer
// sits wherever the HMC mapped it; the 7100/8100 fixed bank windows are
// not host-identity).  Shared by the SCSI pump and the floppy movers.
// `write`: the side the transfer takes -- NULL for a page that cannot be
// written (ROM), which the DMA then drops.
uint8_t *pdm_dma_host_ptr(uint32_t phys, bool write) {
    const page_entry_t *pe = memory_phys_page(phys >> MEM_PAGE_SHIFT);
    uint8_t *host = pe ? (write ? pe->host_wr : pe->host_rd) : NULL;
    return host ? host + (phys & ((1u << MEM_PAGE_SHIFT) - 1u)) : NULL;
}

static uint8_t pdm_scsi_io_read(pdm_amic_t *a, int chip, uint32_t off, bool peek) {
    scsi_53c96_t *c = a->scsi96[chip];
    if (!c) {
        LOG(1, "read of absent SCSI chip %d at +$%03X", chip, off);
        return 0;
    }
    if (off < 0x100u)
        return peek ? scsi_53c96_peek(c, (off & 0xFFu) >> 4) : scsi_53c96_read(c, (off & 0xFFu) >> 4);
    if (off < 0x200u)
        return peek ? scsi_53c96_pdma_peek8(c) : scsi_53c96_pdma_read8(c); // handshaked aperture
    LOG(1, "read of undecoded SCSI space chip %d +$%03X", chip, off);
    return 0;
}

static void pdm_scsi_io_write(pdm_amic_t *a, int chip, uint32_t off, uint8_t value) {
    scsi_53c96_t *c = a->scsi96[chip];
    if (!c) {
        LOG(1, "write of absent SCSI chip %d at +$%03X = $%02X", chip, off, value);
        return;
    }
    if (off < 0x100u) {
        scsi_53c96_write(c, (off & 0xFFu) >> 4, value);
        pdm_amic_recompute(a); // INT/DREQ levels may have moved
        return;
    }
    if (off < 0x200u) {
        scsi_53c96_pdma_write8(c, value);
        return;
    }
    LOG(1, "write of undecoded SCSI space chip %d +$%03X", chip, off);
}

// The AMIC SCSI channel as the pump's memory side: RUN arms it, DIR is
// memory to device, and the address advances per byte
static int pdm_scsi_sink_dir(void *ctx) {
    const pdm_dma_ch_t *ch = ctx;
    if (!(ch->ctrl & DMA_RUN))
        return -EINVAL;
    return (ch->ctrl & 0x40u) ? 0 : 1; // DIR
}
// A window that points outside RAM (or at ROM) drops the request
static bool pdm_scsi_sink_ready(void *ctx) {
    const pdm_dma_ch_t *ch = ctx;
    return pdm_dma_host_ptr(ch->addr, pdm_scsi_sink_dir(ctx) == 1) != NULL;
}
static bool pdm_scsi_sink_put(void *ctx, uint8_t byte) {
    pdm_dma_ch_t *ch = ctx;
    uint8_t *host = pdm_dma_host_ptr(ch->addr++, true);
    memory_host_written(host, 1); // DMA byte over cached code
    *host = byte;
    return true;
}
static bool pdm_scsi_sink_get(void *ctx, uint8_t *byte) {
    pdm_dma_ch_t *ch = ctx;
    *byte = *pdm_dma_host_ptr(ch->addr++, false);
    return true;
}
static const scsi_53c96_dma_sink_t pdm_scsi_sink = {
    .dir = pdm_scsi_sink_dir, .ready = pdm_scsi_sink_ready, .put = pdm_scsi_sink_put, .get = pdm_scsi_sink_get};

// One pump pass on each running channel: 0 the Curio's 53C94, 1 the
// 8100/9150 fast 53CF96.  The event keeps itself alive while either channel
// has RUN set.
static void pdm_scsi_pump_event(void *source, uint64_t data) {
    (void)data;
    pdm_amic_t *a = source;
    bool running = false;
    for (int chip = 0; chip < 2; chip++) {
        pdm_dma_ch_t *ch = &a->scsi[chip];
        scsi_53c96_t *c96 = a->scsi96[chip];
        if (!c96 || !(ch->ctrl & DMA_RUN))
            continue;
        running = true;
        int moved = scsi_53c96_dma_pump(c96, &pdm_scsi_sink, ch);
        if (moved) {
            LOG(4, "pump %c moved %d, addr now $%08X dreq=%d", chip ? 'B' : 'A', moved, ch->addr, scsi_53c96_dreq(c96));
            pdm_amic_recompute(a);
        }
    }
    if (running)
        scheduler_new_cpu_event(a->sched, a->ev_scsi_pump, 0, 0, (uint64_t)SCSI_53C96_DMA_PUMP_NS);
}

// Arm the pump when a SCSI channel starts running (ctrl-write hook; the
// event keeps itself alive while a channel has RUN set).  Idempotent: an
// already-scheduled pump keeps its cadence, as on the AV board (av.c) --
// re-adding it would restart its phase on every RUN write.
static void pdm_scsi_pump_arm(pdm_amic_t *a) {
    if (has_event(a->sched, a->ev_scsi_pump))
        return;
    scheduler_new_cpu_event(a->sched, a->ev_scsi_pump, 0, 0, (uint64_t)SCSI_53C96_DMA_PUMP_NS);
}

// ============================================================
// SCC: the AMIC DMA transmit engine
// ============================================================
// One-shot transmit channels (register blocks $1080 / $10A0): the driver
// fills the channel's 8 KB ring inside the DMA window, writes the 13-bit
// count and sets RUN; the engine hands the bytes to the ESCC's write path
// (they assemble in its SDLC frame buffer exactly as CPU data writes
// would) and IF sets at terminal count.  Mac OS 8.1's SerialDMA HAL polls
// IF with no IE — before this engine existed nothing ever set it, and a
// LocalTalk transmit (the printing setup's NBP LaserWriter lookup) spun
// its full LLAP timeout (~130 ms) at IPL 1, starving VIA1 interrupt
// service and desynchronizing the Cuda/ADB byte stream.
//
// The whole frame is delivered in one slot after the wire time of `count`
// SDLC bytes at LocalTalk's 230.4 kbps.  The receive channels are the
// engine below (pdm_scc_rx_complete).
#define PDM_SCC_TX_BYTE_NS 35000.0 // one SDLC byte at 230.4 kbps

// Fixed 8 KB ring bases inside the DMA window, per register block
// ($1080/$1090/$10A0/$10B0).  Apple's equates name the blocks TxA RxA
// TxB RxB, but the ring pairing is crossed:
// the $10A0 block the guest drives for the printer port reads its frame
// from window+$20000 (measured live from the 8.1 SerialDMA HAL).
static const uint32_t pdm_scc_ring[4] = {0x24000u, 0x22000u, 0x20000u, 0x26000u};

// Deliver a completed transmit: feed `count` ring bytes to the ESCC, flush
// the SDLC frame (Tx underrun/EOM), and set IF at terminal count.
static void pdm_scc_tx_complete(pdm_amic_t *a, int idx) {
    pdm_dma_ch_t *ch = &a->scc[idx];
    if (!(ch->ctrl & DMA_RUN) || (ch->ctrl & DMA_IF))
        return; // stopped (or already complete) since the event was armed
    uint32_t ring = pdm_dma_window_base(a) + pdm_scc_ring[idx];
    uint16_t n = ch->count;
    for (uint16_t i = 0; i < n; i++) {
        uint8_t *host = pdm_dma_host_ptr(ring + ((ch->addr + ch->xfer_off + i) & 0x1FFFu), false);
        scc_reg_write(a->core.scc, idx == 0 ? 0u : 1u, true, host ? *host : 0xFFu); // aData / bData
    }
    scc_dma_tx_complete(a->core.scc, idx == 0 ? 0u : 1u);
    ch->xfer_off = (uint16_t)((ch->xfer_off + n) & 0x1FFFu); // live ring pointer advances
    ch->count = 0;
    ch->ctrl |= DMA_IF; // terminal count
    LOG(3, "scc tx dma ch%d delivered %u bytes", idx, n);
    pdm_amic_recompute(a);
}

// Per-channel event trampolines (distinct callbacks so each channel owns
// its own scheduler event identity).
static void pdm_scc_tx_a_event(void *source, uint64_t data) {
    (void)data;
    pdm_scc_tx_complete(source, 0);
}

static void pdm_scc_tx_b_event(void *source, uint64_t data) {
    (void)data;
    pdm_scc_tx_complete(source, 2);
}

// Ctrl-write hook: (re)arm a starting transmit's completion event, or
// cancel it when the channel is stopped or reset.
static void pdm_scc_tx_arm(pdm_amic_t *a, int idx) {
    pdm_dma_ch_t *ch = &a->scc[idx];
    sched_event_t ev = (idx == 0) ? a->ev_scc_tx_a : a->ev_scc_tx_b;
    remove_event(a->sched, ev);
    if ((ch->ctrl & DMA_RUN) && !(ch->ctrl & (DMA_IF | DMA_PAUSE)) && ch->count > 0)
        scheduler_new_cpu_event(a->sched, ev, 0, 0, (uint64_t)(ch->count * PDM_SCC_TX_BYTE_NS));
}

// Receive channels (register blocks $1090 / $10B0).  The PDM-era .MPP LAP
// code reads a frame's 5-byte header (LLAP + DDP length) through the ESCC
// by hand, then hands the REST to this engine: RST, the remaining byte
// count, RUN, and a poll of IF — its "ReadRest".  The engine drains that
// many bytes from the ESCC receive FIFO into the channel's ring and sets
// IF at terminal count; the frame's payload then sits at the ring start
// (RST rewound the offset) where the driver's buffer pointer expects it.
// Delivered after the wire time of `count` bytes, like the transmit side.
#define PDM_SCC_RX_POLL_NS 200000.0 // re-check cadence while the FIFO is still short
// Engine latency once every byte is already in the FIFO: a DMA burst, not
// wire time.
#define PDM_SCC_RX_READY_NS 10000.0

// Mac OS's serial driver arms receive with count $400 and RELOAD | CONT |
// RUN and never rewrites the count: at each terminal count the engine sets
// IF, reloads the count and keeps filling the ring (CONT: moving on while
// IF is set).  Without RELOAD a channel is one-shot (the LocalTalk
// "ReadRest" above, MkLinux).
static void pdm_scc_rx_complete(pdm_amic_t *a, int idx) {
    pdm_dma_ch_t *ch = &a->scc[idx];
    if (!(ch->ctrl & DMA_RUN) || ((ch->ctrl & DMA_IF) && !(ch->ctrl & DMA_CONT)))
        return; // stopped (or already complete) since the event was armed
    bool reloaded = false;
    uint32_t ring = pdm_dma_window_base(a) + pdm_scc_ring[idx];
    unsigned scc_ch = (idx == 1) ? 0u : 1u; // ESCC A / B
    unsigned moved = 0;
    while (ch->count) {
        uint8_t byte;
        if (scc_dma_rx(a->core.scc, scc_ch, &byte, 1) == 0)
            break; // FIFO empty: the rest has not arrived yet
        uint32_t phys = ring + ((ch->addr + ch->xfer_off) & 0x1FFFu);
        uint8_t *host = pdm_dma_host_ptr(phys, true);
        if (host) {
            memory_host_written(host, 1); // DMA byte over cached code
            *host = byte;
        }
        ch->xfer_off = (uint16_t)((ch->xfer_off + 1) & 0x1FFFu);
        ch->count--;
        moved++;
        if (ch->count == 0 && (ch->ctrl & DMA_RELOAD) && ch->count_reload) {
            ch->ctrl |= DMA_IF; // terminal count
            ch->count = ch->count_reload;
            reloaded = true;
            if (!(ch->ctrl & DMA_CONT))
                break;
        }
    }
    if (reloaded) {
        LOG(3, "scc rx dma ch%d reloaded after %u bytes", idx, moved);
        pdm_amic_recompute(a);
    }
    if (ch->count == 0) {
        ch->ctrl |= DMA_IF; // terminal count
        LOG(3, "scc rx dma ch%d delivered %u bytes", idx, moved);
        pdm_amic_recompute(a);
    } else if (!(ch->ctrl & DMA_IF) || (ch->ctrl & DMA_CONT)) {
        // Short of the count: look again once more bytes can have arrived.
        sched_event_t ev = (idx == 1) ? a->ev_scc_rx_a : a->ev_scc_rx_b;
        scheduler_new_cpu_event(a->sched, ev, 0, 0, (uint64_t)PDM_SCC_RX_POLL_NS);
    }
}

static void pdm_scc_rx_a_event(void *source, uint64_t data) {
    (void)data;
    pdm_scc_rx_complete(source, 1);
}

static void pdm_scc_rx_b_event(void *source, uint64_t data) {
    (void)data;
    pdm_scc_rx_complete(source, 3);
}

// Ctrl-write hook for the receive channels: (re)arm on RUN, cancel on stop.
//
// Only the bytes that have NOT arrived yet cost wire time.  The LLAP
// transport hands a frame to the ESCC whole and has already paced it onto
// the wire (appletalk.c holds the next RTS for 35 us/byte + IFG), so the
// driver arms "ReadRest" with the whole remainder already sitting in the
// receive FIFO.  Charging the frame's wire time a second time here stalls
// the engine for a full frame — and 8.1's LocalTalk driver polls DMAIF from
// its `CheckDMA` loop at IPL 1, so every one of those stalls is 20 ms with
// VIA1 interrupt service starved: Ticks stop, and an autopoll packet landing
// in the blackout desynchronizes the Cuda byte stream.
static void pdm_scc_rx_arm(pdm_amic_t *a, int idx) {
    pdm_dma_ch_t *ch = &a->scc[idx];
    sched_event_t ev = (idx == 1) ? a->ev_scc_rx_a : a->ev_scc_rx_b;
    remove_event(a->sched, ev);
    bool if_blocks = (ch->ctrl & DMA_IF) && !(ch->ctrl & DMA_CONT);
    if ((ch->ctrl & DMA_RUN) && !if_blocks && !(ch->ctrl & DMA_PAUSE) && ch->count > 0) {
        unsigned have = scc_channel_rx_pending(a->core.scc, (idx == 1) ? 0u : 1u);
        uint32_t missing = (ch->count > have) ? (uint32_t)(ch->count - have) : 0u;
        double ns = missing ? missing * PDM_SCC_TX_BYTE_NS : PDM_SCC_RX_READY_NS;
        LOG(4, "scc rx dma ch%d arm cnt=%u in fifo=%u, due in %.0f ns", idx, ch->count, have, ns);
        scheduler_new_cpu_event(a->sched, ev, 0, 0, (uint64_t)ns);
    }
}

// ============================================================
// Floppy: the AMIC DMA pump behind SWIM3
// ============================================================
// Unlike the SCSI channels there is no free-running service loop here.
// SWIM3 raises FDC_REQ only while a sector is under the head, and the
// transfer's length is the sector's — so the engine (swim3_xfer.c) moves
// its bytes inside one scheduler slot and calls these two movers, which
// are the AMIC half: window addressing, the 16-bit down-counter, and the
// DMA-complete interrupt the raw-read path terminates on.
//
// Addressing (docs/internals/machines/pdm/swim3.md, "AMIC DMA"): the channel is
// hard-wired into the window's second 64 KB, so only the LOW 16 bits of
// the address advance — a transfer that would run off the end wraps
// inside that 64 KB rather than walking into the next region.

// One step of the channel address + count after a byte has moved.  When
// the count reaches zero the channel stops and raises DMAIF, which is how
// raw/copy-protect reads terminate.
static void fd_dma_advance(pdm_amic_t *a, pdm_dma_ch_t *ch) {
    ch->addr = (ch->addr & 0xFFFF0000u) | ((ch->addr + 1u) & 0xFFFFu);
    if (ch->count > 0 && --ch->count == 0) {
        ch->ctrl = (uint8_t)((ch->ctrl & ~DMA_RUN) | DMA_IF);
        LOG(4, "floppy dma terminal count, IF set");
        pdm_amic_recompute(a);
    }
}

bool pdm_amic_fd_dma_running(pdm_amic_t *a) {
    return (a->floppy.ctrl & DMA_RUN) != 0;
}

// Memory -> SWIM3 (write / format streams).  False when the channel is
// stopped or its address is outside physical RAM.
bool pdm_amic_fd_dma_get(pdm_amic_t *a, uint8_t *out) {
    pdm_dma_ch_t *ch = &a->floppy;
    if (!(ch->ctrl & DMA_RUN))
        return false;
    uint8_t *host = pdm_dma_host_ptr(ch->addr, false);
    if (!host)
        return false;
    *out = *host;
    fd_dma_advance(a, ch);
    return true;
}

// SWIM3 -> memory (read streams).
bool pdm_amic_fd_dma_put(pdm_amic_t *a, uint8_t value) {
    pdm_dma_ch_t *ch = &a->floppy;
    if (!(ch->ctrl & DMA_RUN))
        return false;
    uint8_t *host = pdm_dma_host_ptr(ch->addr, true);
    if (!host)
        return false;
    memory_host_written(host, 1); // DMA byte over cached code
    *host = value;
    fd_dma_advance(a, ch);
    return true;
}

// ============================================================
// Ethernet: the MACE in Curio, the AMIC's Ethernet DMA, the ID PROM
// ============================================================
// The datapath is amic_enet.c; what the AMIC adds is the pacing (nothing
// completes inside the register write that started it), the MACE's INTR on
// ICR source 3 (68k level 3), the channels' flags in the DMA summary (level
// 4), and the AAUI port's cable to the emulator's AppleTalk network.
//
// Pacing: a transmit set moves PDM_ENET_TX_NS after it is armed, and the
// received frames reach the ring one per wire time (10 Mb/s plus the
// inter-frame gap), as on the AV boards.
#define PDM_ENET_TX_NS      20000u // arm-to-transfer delay of a transmit set
#define PDM_ENET_NS_PER_BYT 800u // 10 Mb/s
#define PDM_ENET_IFG_NS     9600u // inter-frame gap

// The station address PROM (32 x 8, one byte per 16-byte slot of
// $50F08000; the driver reads the bytes at $x1).  Bytes 0-5 are the station
// address, each bit-reversed (the driver's NormAddr undoes it), and the XOR
// of bytes 0-7 must be $FF or .ENET fails its open.  Locally administered
// 02:00:00:09:07:04 -> 40 00 00 90 E0 20; byte 6 zero; byte 7 closes the
// XOR: $10 ^ $EF = $FF.
static const uint8_t pdm_enet_prom[8] = {0x40, 0x00, 0x00, 0x90, 0xE0, 0x20, 0x00, 0xEF};

// Wire time of a `len`-byte frame
static uint64_t pdm_enet_wire_ns(int len) {
    return (uint64_t)len * PDM_ENET_NS_PER_BYT + PDM_ENET_IFG_NS;
}

// Arm whichever channel has work, unless its event is already pending (a
// pending transfer keeps its time).
static void pdm_enet_kick(pdm_amic_t *a) {
    if (!a->mace)
        return;
    if (amic_enet_rx_wanted(&a->enet_dma) && !has_event(a->sched, a->ev_enet_rx))
        scheduler_new_cpu_event(a->sched, a->ev_enet_rx, 0, 0, pdm_enet_wire_ns(mace_rx_pending(a->mace)));
    if (amic_enet_tx_wanted(&a->enet_dma) && !has_event(a->sched, a->ev_enet_tx))
        scheduler_new_cpu_event(a->sched, a->ev_enet_tx, 0, 0, PDM_ENET_TX_NS);
}

static void pdm_enet_rx_event(void *source, uint64_t data) {
    (void)data;
    pdm_amic_t *a = source;
    amic_enet_rx_step(&a->enet_dma, pdm_dma_window_base(a));
    pdm_amic_recompute(a); // a frame stored, or the ring overran
    pdm_enet_kick(a);
}

static void pdm_enet_tx_event(void *source, uint64_t data) {
    (void)data;
    pdm_amic_t *a = source;
    if (amic_enet_tx_step(&a->enet_dma, pdm_dma_window_base(a)))
        pdm_amic_recompute(a);
    pdm_enet_kick(a);
}

// The MACE's requests: a frame waits in its receive FIFO, or its transmitter
// takes another frame
static void pdm_enet_ready(void *ctx) {
    pdm_enet_kick(ctx);
}

// The MACE's INTR -> ICR source 3
static void pdm_amic_enet_irq(void *amic, bool active) {
    pdm_amic_set_source(amic, PDM_ICR_ENET, active);
}

// The DMA window as the Ethernet engine reaches it: physical DRAM through
// the page table, as the AMIC's other channels do
static void pdm_enet_mem_read(void *ctx, uint32_t phys, uint8_t *buf, uint32_t len) {
    (void)ctx;
    for (uint32_t i = 0; i < len; i++) {
        const uint8_t *host = pdm_dma_host_ptr(phys + i, false);
        buf[i] = host ? *host : 0;
    }
}
static void pdm_enet_mem_write(void *ctx, uint32_t phys, const uint8_t *buf, uint32_t len) {
    (void)ctx;
    for (uint32_t i = 0; i < len; i++) {
        uint8_t *host = pdm_dma_host_ptr(phys + i, true);
        if (host) {
            memory_host_written(host, 1); // DMA byte over cached code
            *host = buf[i];
        }
    }
}

// The MACE's registers, one per 16-byte slot (address bits 8:4 reach
// Curio; the whole slot answers)
static uint8_t amic_mace_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return mace_read(((pdm_amic_t *)owner)->mace, (win_off >> 4) & 0x1Fu);
}
static uint8_t amic_mace_peek(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return mace_peek(((pdm_amic_t *)owner)->mace, (win_off >> 4) & 0x1Fu);
}
static void amic_mace_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)addr;
    pdm_amic_t *a = owner;
    mace_write(a->mace, (win_off >> 4) & 0x1Fu, value);
    pdm_enet_kick(a);
}

// The ID PROM: address bits 8:4 reach its five address pins, so each byte
// answers its whole 16-byte slot and the 32 bytes repeat through the window
static uint8_t amic_prom_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)owner, (void)addr;
    unsigned n = (win_off >> 4) & 0x1Fu;
    return n < sizeof pdm_enet_prom ? pdm_enet_prom[n] : 0;
}
static void amic_prom_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)owner, (void)win_off;
    LOG(1, "write of the Ethernet ID PROM at island $%05X = $%02X ignored", addr, value);
}

// The MACE (a mace_class object, its data the core).  The AMIC wires it in
// its connect; the destroy unplugs the cable first, so the network never
// delivers into a freed core (the network is built before the machine).
static void *pdm_mace_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params, (void)cfg;
    object_set_label(self, "MACE Ethernet");
    object_set_order(self, OBJ_ORDER_ETHERNET);
    return mace_init();
}
static void pdm_mace_destroy(void *state, config_t *cfg) {
    (void)cfg;
    atalk_conn_t *atalk = state ? machine_find_role("appletalk", 0) : NULL;
    if (atalk)
        atalk_conn_attach_ether(atalk, NULL);
    mace_delete(state);
}
static const object_build_ops_t pdm_mace_build = {.construct = pdm_mace_construct, .destroy = pdm_mace_destroy};

// The MACE's host side, its interrupt and the AAUI port's cable: what the
// MACE transmits reaches the AppleTalk network's EtherTalk port, and the
// network's frames come in through the MACE's address filter.
static void pdm_enet_connect(pdm_amic_t *a) {
    static const mace_ops_t ops = {.rx_ready = pdm_enet_ready, .tx_ready = pdm_enet_ready};
    a->enet_dma = (amic_enet_t){
        .r = &a->enet,
        .mace = a->mace,
        .mem = {.read_block = pdm_enet_mem_read, .write_block = pdm_enet_mem_write},
    };
    mace_connect(a->mace, &ops, a);
    line_connect(mace_irq(a->mace), pdm_amic_enet_irq, a, NULL);
    atalk_conn_t *atalk = machine_find_role("appletalk", 0);
    if (atalk) {
        ether_link_t to_net = atalk_conn_ether_link(atalk), to_nic = mace_rx_link(a->mace);
        mace_attach_wire(a->mace, &to_net);
        atalk_conn_attach_ether(atalk, &to_nic);
    }
}

// ============================================================
// VBL — AMIC's video timing core
// ============================================================

// The frame period of the monitor strapped to the built-in port, from the
// shared sense-code table: 66⅔ Hz for the Hi-Res (the default; 3/200 s is an
// exact cycle count on every PDM clock), 75 Hz for the 15" Portrait, 60.15 Hz
// for the 12" RGB.  With nothing connected the raster keeps the Hi-Res rate.
static uint64_t vbl_period_cycles(const pdm_amic_t *a) {
    const display_timing_t *t = display_timing_for_sense(a->video ? a->video->sense : 0x6u);
    if (!t || t->refresh_mhz == 66670u)
        return (uint64_t)a->cpu_hz * 3u / 200u;
    return ((uint64_t)a->cpu_hz * 1000u + t->refresh_mhz / 2u) / t->refresh_mhz;
}

// Start of vertical blanking: assert the slot IFR VBL flag (bit 6,
// ACTIVE-LOW — the polarity is settled by the ROM itself: its
// SonoraWaitVSync clears the flag with a $40 write, then spins until bit
// 6 READS 0, so assertion drives the bit low).  Free-running raster; the
// enable bit only gates the interrupt, never the flag.
static void pdm_vbl_event(void *source, uint64_t data) {
    (void)data;
    pdm_amic_t *a = source;
    pdm_via2_t *v2 = &a->via2;
    v2->slot_ifr &= (uint8_t)~0x40u;
    pdm_amic_recompute(a);
    scheduler_new_cpu_event(a->sched, a->ev_vbl, 0, vbl_period_cycles(a), 0);
}

// Register the event types (at construction, so a checkpoint's queue can
// name them).
static void pdm_amic_register_events(pdm_amic_t *a) {
    a->ev_vbl = scheduler_new_event_type(a->sched, a, "vbl", pdm_vbl_event);
    a->ev_scsi_pump = scheduler_new_event_type(a->sched, a, "scsi_pump", pdm_scsi_pump_event);
    a->ev_scc_tx_a = scheduler_new_event_type(a->sched, a, "scc_tx_a", pdm_scc_tx_a_event);
    a->ev_scc_tx_b = scheduler_new_event_type(a->sched, a, "scc_tx_b", pdm_scc_tx_b_event);
    a->ev_scc_rx_a = scheduler_new_event_type(a->sched, a, "scc_rx_a", pdm_scc_rx_a_event);
    a->ev_scc_rx_b = scheduler_new_event_type(a->sched, a, "scc_rx_b", pdm_scc_rx_b_event);
    a->ev_enet_rx = scheduler_new_event_type(a->sched, a, "enet_rx", pdm_enet_rx_event);
    a->ev_enet_tx = scheduler_new_event_type(a->sched, a, "enet_tx", pdm_enet_tx_event);
}

// ============================================================
// ICR ($50F2A000)
// ============================================================

static uint8_t icr_read(pdm_amic_t *a, uint32_t off) {
    switch (off) {
    case 0x0:
        return (uint8_t)((a->icr_latch << 7) | (a->icr_mode << 6) | (a->icr_sources & 0x3Fu));
    case 0x8:
        // DMA flag mirror: channel IF & IE per selector (bits 0-6)
        return dma_irq_summary(a);
    case 0xA:
        // Sound in/out flags gated by their enables ($50F14014/18)
        return pdm_awacs_irq_summary(a);
    default:
        return 0;
    }
}

static void icr_write(pdm_amic_t *a, uint32_t off, uint8_t value) {
    if (off != 0)
        return; // the flag mirrors are read-only
    uint8_t new_mode = (value >> 6) & 1u;
    if (new_mode != a->icr_mode)
        a->icr_latch = 0; // toggling INTMODE clears the latch and drops INT
    a->icr_mode = new_mode;
    if (value & 0x80u) {
        // Ack: clear the latch; still-asserted sources re-latch only on
        // their next assertion edge (see pdm_amic_recompute).
        a->icr_latch = 0;
        LOG(4, "ICR ack (sources=$%02X)", a->icr_sources);
    }
    pdm_amic_recompute(a);
}

// === Object node: machine.board.amic ========================================
//
// A 6100/7100/8100 routes everything through the AMIC's six-bit ICR and its
// pseudo-VIA2 bank, and neither was reachable from the shell.  The AMIC has
// no per-source mask of its own -- the masking that matters happens one
// level down, in the pseudo-VIA2 slot and device IERs -- so those four
// registers are the chip-specific half, and `enabled` says all six ICR
// sources because that is the truth about this chip rather than a stand-in.

static uint32_t amic_obj_pending(void *ctx) {
    return ((const pdm_amic_t *)ctx)->icr_sources & 0x3Fu;
}
static uint32_t amic_obj_enabled(void *ctx) {
    (void)ctx;
    return 0x3Fu; // six sources, no ICR-level mask on this part
}
// INTMODE 0: the line follows the live source picture.  INTMODE 1: it
// follows the CPUINT latch, which an enabled source CHANGE sets and the
// driver clears -- so a quiet source picture can still hold the line up.
static uint32_t amic_obj_active(void *ctx) {
    const pdm_amic_t *a = ctx;
    if (a->icr_mode)
        return a->icr_latch ? (a->icr_sources & 0x3Fu) : 0u;
    return a->icr_sources & 0x3Fu;
}
static int amic_obj_ipl(void *ctx) {
    return amic_line(ctx) ? 1 : 0; // one PowerPC external-interrupt pin, as driven
}

static const irq_controller_ops_t amic_irq_ops = {
    .chip = "AMIC",
    .pending = amic_obj_pending,
    .enabled = amic_obj_enabled,
    .active = amic_obj_active,
    .ipl = amic_obj_ipl,
};

OBJ_BLOCK_GETTER(amic_attr_mode, pdm_amic_t, a, val_hex(1, a && a->icr_mode ? 1u : 0u))
OBJ_BLOCK_GETTER(amic_attr_latch, pdm_amic_t, a, val_hex(1, a && a->icr_latch ? 1u : 0u))

static const member_t amic_members[] = {
    IRQ_CONTROLLER_MEMBERS(&amic_irq_ops){
                                          .kind = MK_ATTR,
                                          .name = "mode",
                                          .doc = "INTMODE: 0 = line follows the sources, 1 = line follows the CPUINT latch",
                                          .attr = {.type = VK_UINT, .get = amic_attr_mode, .set = NULL}                                                   },
    {.kind = MK_ATTR,
                                          .name = "latch",
                                          .doc = "CPUINT latch (INTMODE 1 only)",
                                          .attr = {.type = VK_UINT, .get = amic_attr_latch, .set = NULL}                                                  },
    {.kind = MK_ATTR,
                                          .name = "slot_ifr",
                                          .doc = "Pseudo-VIA2 slot flags, ACTIVE LOW (a clear bit is an asserted /NMRQ)",
                                          .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U8_GET(pdm_amic_t, via2.slot_ifr), .set = NULL}  },
    {.kind = MK_ATTR,
                                          .name = "slot_ier",
                                          .doc = "Pseudo-VIA2 slot enables (one per slot line, plus VBL)",
                                          .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U8_GET(pdm_amic_t, via2.slot_ier), .set = NULL}  },
    {.kind = MK_ATTR,
                                          .name = "dev_levels",
                                          .doc = "Pseudo-VIA2 device sources, active-high internal view",
                                          .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U8_GET(pdm_amic_t, via2.dev_levels), .set = NULL}},
    {.kind = MK_ATTR,
                                          .name = "dev_ier",
                                          .doc = "Pseudo-VIA2 device enables (mask $3B)",
                                          .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U8_GET(pdm_amic_t, via2.dev_ier), .set = NULL}   },
};

// ============================================================
// Island decode ($50F00000-$50F3FFFF)
// ============================================================
// One row per register block, read / peek / write side by side, walked by the
// shared I/O engine (board_io.h).  The blocks decode on 4 KB granules; a
// block that spans two granules (the 6522 maps, SWIM3's $200-stride file,
// the DMA register file) is one row of 8 KB.

// The chip faces, as owner rows (their owner the AMIC).
BOARD_IO_AT_READ(amic_awacs_read, pdm_amic_t, pdm_awacs_read)
BOARD_IO_AT_WRITE(amic_awacs_write, pdm_amic_t, pdm_awacs_write)
BOARD_IO_AT_READ(amic_swim3_read, pdm_amic_t, pdm_swim3_read)
BOARD_IO_AT_READ(amic_swim3_peek, pdm_amic_t, pdm_swim3_peek)
BOARD_IO_AT_WRITE(amic_swim3_write, pdm_amic_t, pdm_swim3_write)
BOARD_IO_AT_READ(amic_ariel_read, pdm_amic_t, pdm_ariel_read)
BOARD_IO_AT_READ(amic_ariel_peek, pdm_amic_t, pdm_ariel_peek)
BOARD_IO_AT_WRITE(amic_ariel_write, pdm_amic_t, pdm_ariel_write)
BOARD_IO_AT_READ(amic_video_read, pdm_amic_t, pdm_video_ctl_read)
BOARD_IO_AT_WRITE(amic_video_write, pdm_amic_t, pdm_video_ctl_write)
BOARD_IO_AT_READ(amic_icr_read, pdm_amic_t, icr_read)
BOARD_IO_AT_WRITE(amic_icr_write, pdm_amic_t, icr_write)
static uint8_t amic_dma_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    pdm_amic_t *a = owner;
    uint8_t v = dma_read(a, win_off, false);
    if (win_off == AMIC_ENET_TX_CTRL)
        pdm_amic_recompute(a); // the read cleared the transmit flag
    return v;
}
static uint8_t amic_dma_peek(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return dma_read(owner, win_off, true);
}
BOARD_IO_AT_WRITE(amic_dma_write, pdm_amic_t, dma_write)
BOARD_IO_AT_WRITE(amic_via2_write, pdm_amic_t, via2_write)

// The Curio 53C94 (chip 0) and the 8100's 53CF96 (chip 1).
static uint8_t amic_scsia_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return pdm_scsi_io_read(owner, 0, win_off, false);
}
static uint8_t amic_scsia_peek(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return pdm_scsi_io_read(owner, 0, win_off, true);
}
static void amic_scsia_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)addr;
    pdm_scsi_io_write(owner, 0, win_off, value);
}
static uint8_t amic_scsib_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return pdm_scsi_io_read(owner, 1, win_off, false);
}
static uint8_t amic_scsib_peek(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return pdm_scsi_io_read(owner, 1, win_off, true);
}
static void amic_scsib_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)addr;
    pdm_scsi_io_write(owner, 1, win_off, value);
}

// The pseudo-VIA2 bank, with its classic-VIA-stride aliases (see via2_read).
static uint8_t amic_via2_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return via2_read(owner, win_off, false);
}
static uint8_t amic_via2_peek(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return via2_read(owner, win_off, true);
}

// The diagnostic port: bit 0 must read 1 or boot detours to the ROM monitor.
static uint8_t amic_diag_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)owner, (void)win_off, (void)addr;
    return 0x01u;
}

// Writes to the diagnostic port are acknowledged and dropped.
static void amic_diag_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)owner, (void)win_off, (void)addr, (void)value;
}

// AMIC's island map.  No bus penalty on any row (the island is untimed).  The
// ESCC in Curio is +0 bCtl / +2 aCtl / +4 bData / +6 aData: the low offset
// bits carry the chip's A/B and D/C pins directly, so the SCC row is a plain
// device route.
//
//   base       end                 device           pen xform        rd wr  read_fn  write_fn  name
static const board_io_range_t amic_io_ranges[] = {
    {OFF_VIA1, OFF_VIA1 + 0x2000, BOARD_DEV_VIA1, 0, BOARD_IO_REG, NULL, NULL, "via1", .reg_shift = 9, .reg_mask = 15,
     .lane_mask = 1, .lane_sel = 0, .lane_idle = 0},
    {OFF_SCC, OFF_SCC + 0x1000, BOARD_DEV_SCC, 0, BOARD_IO_REG, NULL, NULL, "scc", .reg_shift = 1, .reg_mask = 3},
    {OFF_EPROM, OFF_EPROM + 0x1000, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "eprom", .read_at = amic_prom_read,
     .write_at = amic_prom_write},
    {OFF_MACE, OFF_MACE + 0x1000, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "mace", .read_at = amic_mace_read,
     .write_at = amic_mace_write, .peek_at = amic_mace_peek},
    {OFF_SCSIA, OFF_SCSIA + 0x1000, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "scsi_a", .read_at = amic_scsia_read,
     .write_at = amic_scsia_write, .peek_at = amic_scsia_peek},
    {OFF_SCSIB, OFF_SCSIB + 0x1000, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "scsi_b", .read_at = amic_scsib_read,
     .write_at = amic_scsib_write, .peek_at = amic_scsib_peek},
    {OFF_SOUND, OFF_SOUND + 0x1000, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "sound", .read_at = amic_awacs_read,
     .write_at = amic_awacs_write},
    {OFF_SWIM3, OFF_SWIM3 + 0x2000, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "swim3", .read_at = amic_swim3_read,
     .write_at = amic_swim3_write, .peek_at = amic_swim3_peek},
    {OFF_ARIEL, OFF_ARIEL + 0x1000, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "ariel", .read_at = amic_ariel_read,
     .write_at = amic_ariel_write, .peek_at = amic_ariel_peek},
    {OFF_VIA2, OFF_VIA2 + 0x2000, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "via2", .read_at = amic_via2_read,
     .write_at = amic_via2_write, .peek_at = amic_via2_peek},
    {OFF_VIDEO, OFF_VIDEO + 0x1000, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "video", .read_at = amic_video_read,
     .write_at = amic_video_write},
    {OFF_ICR, OFF_ICR + 0x1000, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "icr", .read_at = amic_icr_read,
     .write_at = amic_icr_write},
    {OFF_DIAG, OFF_DIAG + 0x1000, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "diag", .read_at = amic_diag_read,
     .write_at = amic_diag_write},
    {OFF_DMA, OFF_DMA + 0x2000, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "dma", .read_at = amic_dma_read,
     .write_at = amic_dma_write, .peek_at = amic_dma_peek},
    {0}, // sentinel: end == 0
};

// The AMIC's block: its register file and the ICR sources.
static void amic_life_save(void *self, checkpoint_t *cp) {
    system_write_checkpoint_data(cp, self, PDM_AMIC_SAVED, "amic");
}
static void amic_life_load(void *self, checkpoint_t *cp) {
    pdm_amic_t *a = self;
    system_read_checkpoint_data(cp, a, PDM_AMIC_SAVED, "amic");
    pdm_video_mark_stale(a->video); // its scanout and Ariel's palette
}

// Power-on: the register file's power-on values,
// and the free-running VBL raster armed on its frame grid from the
// scheduler's time zero -- the raster is an oscillator that runs from the
// moment the machine exists, so a power cycle (machine.restart) keeps the
// phase it has had since the build, as the never-cancelled raster did.
static void amic_power_on(void *self) {
    pdm_amic_t *a = self;
    pdm_amic_reset(a);
    uint64_t period = vbl_period_cycles(a);
    uint64_t now = scheduler_cpu_cycles(a->sched);
    remove_event(a->sched, a->ev_vbl);
    scheduler_new_cpu_event(a->sched, a->ev_vbl, 0, period - now % period, 0);
}
static const object_life_t amic_life = {.save = amic_life_save, .load = amic_life_load, .power_on = amic_power_on};

// The cells the AMIC decodes, in the order they are built (machine_build.h):
// Ariel's scanout for the monitor strapped to the built-in port (a parameter
// of the build: the document's on a boot, the description's on a restore;
// PDM_SENSE_NONE is what lets a NuBus card be the only screen), the sound
// engine, the SuperDrive with its SWIM3, the Curio SCSI bus with its 53C94
// cell (20 MHz SCSI clock -- the divided "Ethernet" oscillator; a bus master,
// the AMIC's pump) and on the 8100 the fast 53CF96.  The PowerPC core's
// low-speed cells join it from the root (pdm_amic_take_core).
static void amic_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    const pdm_board_desc_t *bd = (const pdm_board_desc_t *)p->profile->board;
    object_emit_child(e, "display", &pdm_video_class, &p->slots->builtin_sense);
    object_emit_with(e, "sound", sound_class_named("amic_sound"), &pdm_awacs_build_ops, 0, NULL);
    object_emit_with(e, "ethernet", &mace_class, &pdm_mace_build, 0, NULL);
    // The internal SuperDrive behind SWIM3.  No memory map: PDM decodes the
    // controller through the AMIC island, not through a floppy region of its
    // own, so the shared module only carries the drive and media.
    int drives = p->floppies;
    object_emit_with(e, "floppy", floppy_class_for(FLOPPY_TYPE_SWIM3), floppy_class_for(FLOPPY_TYPE_SWIM3)->build,
                     sizeof(floppy_params_t), &(floppy_params_t){.type = FLOPPY_TYPE_SWIM3, .n_drives = drives});
    object_emit_child_at(e, "board.amic.floppy", "fdc", &pdm_swim3_class, NULL);
    // hd=/cd= media land on the Curio bus on all models
    object_emit_entry_with(e, "scsi", 0, &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                           &(machine_scsi_params_t){.ncr53c96_hz = 20000000, .bus_master = true});
    if (bd->has_fast_scsi)
        // The 8100's discrete 53CF96 (40 MHz) on the fast internal bus
        // (scsi[1]): the internal hard disk's (the profile's storage), a bus
        // master on the AMIC's channel B
        object_emit_entry_with(e, "scsi", 1, &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                               &(machine_scsi_params_t){.ncr53c96_hz = 40000000, .bus_master = true});
}

// Built by the engine (machine_build.h): the register file at its /RESET
// values, the typed pointers to its cells, its events and its island decode.
static void *amic_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    pdm_amic_t *a = calloc(1, sizeof *a);
    if (!a)
        return NULL;
    a->sched = cfg->scheduler;
    a->cpu = cfg->ppc;
    a->cpu_hz = cfg->machine->freq;
    a->slot_irq_bits = pdm_slot_irq_bits(pdm_board(cfg));
    pdm_amic_reset(a);
    a->video = machine_built_child(cfg, self, "display");
    a->awacs = machine_built_child(cfg, self, "sound");
    a->mace = machine_built_child(cfg, self, "ethernet");
    a->fd = machine_built_child(cfg, self, "floppy");
    a->swim3 = machine_built_child(cfg, self, "fdc");
    a->scsi_bus = machine_built_state(cfg, machine_indexed_entry(cfg, self, "scsi", 0));
    a->scsi96[0] = scsi_controller(a->scsi_bus);
    a->scsi96[1] = scsi_controller(machine_built_state(cfg, machine_indexed_entry(cfg, self, "scsi", 1)));
    pdm_amic_register_events(a);
    pdm_awacs_register_events(a);
    // The island decode: the table now, the VIA and SCC rows once the root
    // hands the cells over (pdm_amic_take_core).  Undecoded island space reads
    // 0.
    board_io_install_table(&a->io, cfg, amic_io_ranges, PDM_AMIC_ISLAND_SIZE - 1u, 0);
    board_io_set_owner(&a->io, a);
    board_io_mark_untimed(&a->io);
    object_set_order(self, OBJ_ORDER_IO_CONTROLLER);
    return a;
}

// Its cells' wiring: the 53C9x INT pins into the pseudo-VIA2 device bank,
// the SWIM3 on its drive and the floppy DMA, the scanout and the sound
// engine on the register file.
static void amic_build_connect(struct object *self, config_t *cfg) {
    pdm_amic_t *a = machine_built_state(cfg, self);
    line_connect(scsi_53c96_irq_line(a->scsi96[0]), pdm_amic_scsi0_irq, a, NULL);
    if (a->scsi96[1])
        line_connect(scsi_53c96_irq_line(a->scsi96[1]), pdm_amic_scsi1_irq, a, NULL);
    pdm_swim3_bind(a);
    pdm_enet_connect(a);
    a->video->amic = a;
    a->awacs->amic = a;
    consistency_add_check(cfg, pdm_amic_irq_consistent, a, "AMIC -> CPU external interrupt");
}

OBJECT_DESTROY_WITH(amic_build_destroy, void, free)
static const object_build_ops_t amic_build = {.children = amic_children,
                                              .construct = amic_build_construct,
                                              .connect = amic_build_connect,
                                              .destroy = amic_build_destroy};

// The DMA engines' pumps, the sound output and the VBL clock (each saved)
static const event_decl_t pdm_amic_events[] = {
    {"enet_rx",   true },
    {"enet_tx",   true },
    {"scc_rx_a",  true },
    {"scc_rx_b",  true },
    {"scc_tx_a",  true },
    {"scc_tx_b",  true },
    {"scsi_pump", true },
    {"sndin",     true },
    {"sndout",    true },
    {"vbl",       true },
    {NULL,        false}
};

const class_desc_t pdm_amic_class = {
    .events = pdm_amic_events,
    .build = &amic_build,
    .life = &amic_life,
    .name = "amic",
    .role = "interrupt_router",
    .doc = "AMIC, the Power Mac 6100/7100/8100 I/O controller: interrupt state",
    .members = amic_members,
    .n_members = sizeof(amic_members) / sizeof(amic_members[0]),
};

void pdm_amic_take_core(pdm_amic_t *a, const ppc_core_t *core, const char *model) {
    a->core = *core;
    board_io_bind_port(&a->io, BOARD_DEV_VIA1, core->via1, &via_reg_port);
    board_io_bind_port(&a->io, BOARD_DEV_SCC, core->scc, &scc_reg_port);
    board_io_validate(&a->io, model);
}

void pdm_amic_reset(pdm_amic_t *a) {
    // The register file goes back to power-on, so no DMA engine is running:
    // drop their pending events (the VBL raster keeps its cadence).
    remove_event(a->sched, a->ev_scsi_pump);
    remove_event(a->sched, a->ev_scc_tx_a);
    remove_event(a->sched, a->ev_scc_tx_b);
    remove_event(a->sched, a->ev_scc_rx_a);
    remove_event(a->sched, a->ev_scc_rx_b);
    remove_event(a->sched, a->ev_sndout);
    remove_event(a->sched, a->ev_sndin);
    remove_event(a->sched, a->ev_enet_rx);
    remove_event(a->sched, a->ev_enet_tx);
    if (a->snd[0x11] & 0x80u)
        platform_audio_in_state(false); // the guest's recording gate closed
    memset(a, 0, PDM_AMIC_SAVED);
    if (a->mace)
        mace_reset(a->mace); // Curio's reset pin
    a->via2.slot_ifr = 0x7Fu; // active-low: nothing asserted, unused bits high
    a->vid_mode = 0x9Fu; // blanked + invalid mode code
    a->floppy.addr = 0x15000u; // floppy DMA address reset value
}

uint8_t pdm_amic_read(pdm_amic_t *a, uint32_t offset) {
    return board_io_direct_read_uint8(&a->io, offset);
}

uint8_t pdm_amic_peek(pdm_amic_t *a, uint32_t offset) {
    return board_io_direct_peek_uint8(&a->io, offset);
}

void pdm_amic_write(pdm_amic_t *a, uint32_t offset, uint8_t value) {
    board_io_direct_write_uint8(&a->io, offset, value);
}
