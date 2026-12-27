// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iifx_scsi_dma.c
// The Macintosh IIfx's SCSI DMA controller (Apple 343S0064-A): the wrapper
// around the embedded 53C80 cell (the 5380 model, scsi.c) that adds
// bus-master DMA, a FIFO byte-router, a watchdog and auto-arbitration.
// A device of its own (machine.scsi_dma): a register port the IIfx's I/O
// island decodes, the 5380's /IRQ and DRQ as inputs, and a gated /INT
// output the board routes to the OSS.

#include "iifx_scsi_dma.h"

#include "checkpoint.h"
#include "cpu.h"
#include "log.h"
#include "machine_build.h"
#include "memory.h"
#include "object.h"
#include "regfile.h"
#include "scsi.h"
#include "system.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

LOG_CLASS(iifx_scsi_dma);

// IIfx SCSI DMA controller — Apple 343S0064-A "IIfx Custom SCSI DMA
// Controller, QFP-100".
//
// Register offsets are spaced by $10 and decoded from A[8:4]; the
// embedded NCR 53C80 cell occupies $000..$070 (one byte each on
// D[31:24]), and Apple's wrapper registers occupy $080..$1FF (32-bit).
#define SCSIDMA_DCTRL 0x080 // DMA control / status
#define SCSIDMA_DCNT  0x0c0 // DMA byte count
#define SCSIDMA_DADDR 0x100 // DMA address
#define SCSIDMA_DTIME 0x140 // Watchdog timer reload
#define SCSIDMA_FIFO  0x180 // FIFO register
// $080 bits (spec §4). Bit 4 is asymmetric: write=RESET_53C80 strobe,
// read=FIFO_BYTES_LEFT status. Bits 6/7/8/13 are read-only latches.
#define SCSIDMA_DMAEN   0x0001 // bit 0 (R/W): Apple bus-master DMA enable
#define SCSIDMA_INTREN  0x0002 // bit 1 (R/W): SCSI/DMA interrupt enable
#define SCSIDMA_TIMEEN  0x0004 // bit 2 (R/W): watchdog interrupt enable
#define SCSIDMA_HSKEN   0x0008 // bit 3 (R/W): HW-handshake / pseudo-DMA mode
#define SCSIDMA_RESET   0x0010 // bit 4 (W):  reset embedded 53C80 (strobe)
#define SCSIDMA_FIFONE  0x0010 // bit 4 (R):  FIFO not empty
#define SCSIDMA_TEST    0x0020 // bit 5 (R/W): FIFO loopback test mode
#define SCSIDMA_SCSIP   0x0040 // bit 6 (R):  53C80 IRQ or Apple DMA done
#define SCSIDMA_TIMEP   0x0080 // bit 7 (R):  watchdog timeout pending
#define SCSIDMA_DMABERR 0x0100 // bit 8 (R):  DMA halted by /BERR
#define SCSIDMA_ID0     0x0200 // bit 9 (R/W): auto-arb SCSI ID bit 0
#define SCSIDMA_ID1     0x0400 // bit 10 (R/W): auto-arb SCSI ID bit 1
#define SCSIDMA_ID2     0x0800 // bit 11 (R/W): auto-arb SCSI ID bit 2
#define SCSIDMA_ID_MASK 0x0E00 // bits 9..11
#define SCSIDMA_ARBEN   0x1000 // bit 12 (R/W): auto-arbitration enable
#define SCSIDMA_WONARB  0x2000 // bit 13 (R):  auto-arbitration won

// Mask of bits the kernel can store via writes to $080.
#define SCSIDMA_CTRL_WRITABLE                                                                                          \
    (SCSIDMA_DMAEN | SCSIDMA_INTREN | SCSIDMA_TIMEEN | SCSIDMA_HSKEN | SCSIDMA_TEST | SCSIDMA_ID_MASK | SCSIDMA_ARBEN)

// The SCSI DMA wrapper around the 5380 (machine.scsi_dma): its address
// counter, FIFO, watchdog and latches (the saved registers, the field list
// below), then its wiring.
struct iifx_scsi_dma {
    uint32_t ctrl;
    uint32_t count;
    uint32_t addr; // internal DMA Address Counter
    uint32_t addr_latch; // $100 CPU latch
    bool prev_mr_dma; // last-observed MR_DMA, for edge detect
    uint32_t watchdog_reload;
    uint32_t fifo_word;
    bool fifo_valid[4];
    unsigned fifo_count;
    bool active;
    bool done_latch;
    bool bus_error_latch;
    bool watchdog_irq_latch;
    bool wonarb_latch;
    bool tri_state_test;
    bool fifo_loopback_test;

    // ---- wiring, not saved ------------------------------------------------
    struct scsi *scsi; // the 53C80 cell's bus (iifx_scsi_dma_attach)
    line_t irq; // the gated /INT output (to the OSS)
    config_t *cfg; // the machine (the register trace reads its CPU's PC)
    struct object *object; // machine.scsi_dma
};

// ── IIfx SCSI DMA controller state (Apple 343S0064-A spec) ──────
//
// Register-visible state ($080 / $0C0 / $100 / $140 / $180):
//   ctrl              — sticky writable bits of $080
//   count             — $0C0 byte count, auto-decrements per
//                       SCSI-side byte (spec §5.1, §15.1)
//   addr              — $100 current byte address, auto-increments
//                       per SCSI-side byte (spec §5.2)
//   watchdog_reload   — $140 stored reload value (spec §5.3)
//   fifo_word         — $180 FIFO byte-router word (spec §13)
//
// FIFO byte-router: one 32-bit word + per-lane validity. Bytes
// cross between the 53C80 data register and main memory through
// these four lanes. dma_addr's two low bits select the active
// lane on each side; refills/flushes align to longword
// boundaries (spec §15, §16).
//
// Read-side latches (composed into $080 reads):
//   done_latch         — bit 6: Apple DMA completed successfully
//                        (OR'd with chip /IRQ for SCSIP)
//   bus_error_latch    — bit 8: DMA halted by /BERR
//   watchdog_irq_latch — bit 7: watchdog timeout pending
//   wonarb_latch       — bit 13: auto-arb won
//   tri_state_test     — $010 bit 6 stored (manufacturing mode)
//   fifo_loopback_test — $080 bit 5 cached for fast checks
//
// Latch / counter split (ERS §6.1.1.1, §6.2.3.3, §6.5.1):
//
//   The chip has two physically distinct objects for the DMA
//   address: an "initial-value-holding register" exposed at
//   $100 (CPU latch, scsi_dma_addr_latch) AND an internal DMA
//   Address Counter (scsi_dma_addr) that advances per byte
//   transferred.  CPU reads of $100 return the live counter
//   through the Address Readback Buffer.
//
//   The counter is reloaded from the latch on the rising edge
//   (0 → 1) of MR_DMA — bit 1 of the 53C80 cell's Mode Register
//   at offset $020 — **and only when the wrapper is actually
//   in bus-master mode** ($080.DMAEN = 1).  Mac OS uses pseudo-
//   DMA / iHSKEN: it also sets MR_DMA on the 53C80 (it's the
//   same physical bit) but never touches the bus-master DMA
//   registers ($100 / $0C0 / $080.DMAEN stays 0), so the
//   counter-load semantics don't apply to its transfers.
//   The DMAEN gate naturally restricts the chip-internal cur_addr
//   behaviour to A/UX-driven bus-master transfers.
//
//   A 2026-05-26 byte-level trace audit observed that A/UX
//   writes $100 = $2EBA00 byte-identically before every arm of
//   the 10-arm exec-load, with no chip-bus signal (no $080 bit 4
//   reset, no ARBEN cycling, no different $020 sequence)
//   distinguishing arm 1 (must overwrite) from arms 2..10 (must
//   advance), and concluded that this chip-faithful model alone
//   cannot load libc1_s — that a "credit offset" derived from
//   the CDB's LBA field was needed.  That conclusion was WRONG:
//   the 343S0064-A engine cannot decode CDBs, and none is
//   needed.  The distinguishing state lives on the 53C80 side
//   of the wrapper, in scsi.c: the faithful scatter-gather READ
//   (scsi_pop_data_in_byte keeps /REQ asserted so the driver
//   re-arms a fresh $100 per SG segment) and the WRITE path
//   (the bus-master engine supersedes the iHSKEN primer instead
//   of force-completing data_out per segment).  With both in
//   place, the driver programs a new $100 per segment and the
//   chip simply loads it on the MR_DMA edge — libc1_s loads
//   with no CDB inspection.  The temporary shim the audit
//   spawned was verified inert and removed; see the note above
//   iifx_scsidma_pump().

// ============================================================================
// IIfx SCSI DMA controller — Apple 343S0064-A spec-compliant model
// ============================================================================
//
// The IIfx ships a custom QFP-100 SCSI controller built around an
// enhanced NCR 53C80 cell. Apple's wrapper adds bus-master DMA, a
// 32-bit FIFO byte-router, a watchdog, and auto-arbitration.
//
// Register layout (spec §2):
//   $000..$070  embedded 53C80 (8-bit on D[31:24]), passed through
//   $080        DMA control / status (32-bit)
//   $0C0        DMA byte count    (32-bit, auto-decrements per byte)
//   $100        DMA address       (32-bit, auto-increments per byte)
//   $140        Watchdog reload   (32-bit)
//   $180        FIFO              (32-bit, R/W only in loopback test)
//
// Three byte-transport modes coexist (spec §8):
//
//   (1) Slave / PIO. CPU pokes 5380 registers via $000..$070; chip
//       drives REQ/ACK and runs SCSI protocol directly.
//
//   (2) Hardware-handshake / pseudo-DMA. $080.HW_HANDSHAKE=1 + chip
//       MR_DMA=1 + Start-DMA-Send/Recv. CPU writes/reads $000 or
//       $060; wrapper blocks the bus cycle until the SCSI byte
//       handshake completes. No bus mastering.
//
//   (3) Apple direct DMA (bus-master). $080.DMAEN=1 + chip MR_DMA=1
//       + Start-DMA-Send/Recv. Wrapper transfers bytes between main
//       memory and the 53C80's data register through the FIFO
//       byte-router. dma_addr and dma_count advance per SCSI-side
//       byte, not per memory bus cycle (spec §15.1 "important").
//
// Bus-master byte-router (spec §13, §15, §16):
//
//   mem -> SCSI ("DMA Read"):
//     refill: read 1..4 bytes from RAM[dma_addr..] into FIFO lanes,
//             aligned to longword boundary (spec §15.1)
//     drain : pop FIFO[lane = dma_addr & 3], hand to chip via auto-
//             handshake; dma_addr++, dma_count--
//
//   SCSI -> mem ("DMA Write"):
//     accept: byte from chip lands in FIFO[lane = dma_addr & 3];
//             dma_addr++, dma_count--
//     flush : write back when FIFO full or count exhausted, at
//             address (dma_addr - fifo_count) (spec §16.2 / Apple
//             write example)
//
// On completion (dma_count == 0 and FIFO drained):
//   - done_latch <- true (composes into $080 bit 6)
//   - signal EOP to chip (chip latches end_of_dma -> /IRQ)
//   - /INT asserts if $080.SCSI_INT_EN
//
// Direction is inferred from the chip's bus phase: data_in implies
// the kernel armed Start-DMA-Initiator-Receive ($070), data_out
// implies Start-DMA-Send ($050). The kernel sets the chip's phase
// expectation via $030/$010 before writing the Start-DMA register
// (spec §11.2, §11.3).
//
// Pump trigger points:
//   - DRQ assertion from chip (chip has/wants a byte)
//   - Writes to ctrl/count/addr (post-arm state change)
//
// Memory access bypasses the CPU MMU: the chip is a bus master that
// drives the physical address bus directly. A/UX converts virtual
// buffer pointers via realvtop before programming sDADDR, so the
// value stored there is a physical address.

// Forward declarations.
static void iifx_scsidma_pump(iifx_scsi_dma_t *d);
static void iifx_scsidma_update_int(iifx_scsi_dma_t *d);

// (Removed: the A/UX "kernel-credit shim".  It decoded the SCSI READ/WRITE
// CDB LBA — which the real 343S0064-A DMA engine cannot see — to add a credit
// offset to the $100 latch, working around a missing chip behaviour.  With the
// faithful scatter-gather READ (scsi.c scsi_pop_data_in_byte keeps /REQ
// asserted so the driver re-arms each SG segment) and WRITE (scsi_signal_eop
// no longer force-completes data_out per segment; the bus-master engine
// supersedes the iHSKEN primer) paths in place, the driver programs a fresh
// $100 per segment and the chip simply loads it on the MR_DMA edge — no CDB
// inspection.  The shim was verified inert (0 credits applied across a full
// boot) before removal.)

// MR_DMA edge-load (ERS §6.5.1, §6.6.4): the DMA Address Counter is loaded
// from the $100 register on the rising edge of 53C80 MR_DMA (bit 1 of $020
// going 0 → 1) — i.e. the chip starts a DMA from the address the driver
// programmed.  We sample MR_DMA after every 53C80 register access.  Gated on
// DMAEN: Mac OS pseudo-DMA / iHSKEN also sets MR_DMA on the chip but doesn't
// arm the wrapper's bus-master engine, so the counter-load doesn't apply.
// The driver re-arms each scatter-gather segment by writing a fresh $100 and
// toggling MR_DMA, so each segment loads its own (possibly non-contiguous)
// address here — no CDB inspection needed.
static inline void iifx_scsidma_observe_mr_dma(iifx_scsi_dma_t *d, scsi_t *scsi) {
    bool now = scsi_get_mr_dma(scsi);
    if (now && !d->prev_mr_dma && (d->ctrl & SCSIDMA_DMAEN))
        d->addr = d->addr_latch;
    d->prev_mr_dma = now;
}

// ── FIFO state (spec §13) ──────────────────────────────────────────
static void scsidma_fifo_clear(iifx_scsi_dma_t *d) {
    d->fifo_count = 0;
    for (int i = 0; i < 4; i++)
        d->fifo_valid[i] = false;
}

// ── Reset & completion ────────────────────────────────────────────
// Spec §6.2: "$080 bit 4 = 1" resets the embedded 53C80 cell only.
// Apple DMA registers (addr, count, watchdog, FIFO) are NOT touched
// by this strobe per spec, but in practice we also drop any pending
// engine state — the kernel's reset path issues this before re-arming
// from scratch, and not clearing the engine state would leave a
// stale active flag and FIFO content.
static void iifx_scsidma_reset_chip_only(iifx_scsi_dma_t *d) {
    d->active = false;
    d->done_latch = false;
    d->bus_error_latch = false;
    scsidma_fifo_clear(d);
}

// The SCSI DMA wrapper as construction leaves it: no transfer, no latches,
// every register zero: a power cycle's half.
static void iifx_scsidma_power_on(iifx_scsi_dma_t *d) {
    iifx_scsidma_reset_chip_only(d);
    d->ctrl = 0;
    d->count = 0;
    d->addr = 0;
    d->addr_latch = 0;
    d->prev_mr_dma = false;
    d->watchdog_reload = 0;
    d->watchdog_irq_latch = false;
    d->wonarb_latch = false;
    d->tri_state_test = false;
    d->fifo_loopback_test = false;
    line_restore(&d->irq, false); // every enable clear: /INT idle, no receiver called
}

// Successful Apple DMA completion (spec §17).
static void iifx_scsidma_finish_success(iifx_scsi_dma_t *d) {
    d->active = false;
    d->done_latch = true;
    scsi_signal_eop(d->scsi);
    iifx_scsidma_update_int(d);
}

// ── $080 read composition (spec §4.1) ─────────────────────────────
// Compose the read-side value of $080 from the sticky writable bits
// plus the read-only status latches and live status bits.
static uint32_t iifx_scsidma_read_ctrl_status(const iifx_scsi_dma_t *d, scsi_t *scsi) {
    uint32_t v = d->ctrl & SCSIDMA_CTRL_WRITABLE;
    if (d->fifo_count != 0)
        v |= SCSIDMA_FIFONE;
    if (d->done_latch || scsi_get_irq_active(scsi))
        v |= SCSIDMA_SCSIP;
    if (d->watchdog_irq_latch)
        v |= SCSIDMA_TIMEP;
    if (d->bus_error_latch)
        v |= SCSIDMA_DMABERR;
    if (d->wonarb_latch)
        v |= SCSIDMA_WONARB;
    return v;
}

// ── $080 write (spec §4.2) ────────────────────────────────────────
// Store writable bits; if bit 4 strobed, reset embedded 53C80 only;
// if DMAEN cleared, abort active DMA; if ARBEN cleared, clear
// WONARB latch.
static void iifx_scsidma_write_ctrl(iifx_scsi_dma_t *d, uint32_t data) {
    if (data & SCSIDMA_RESET)
        iifx_scsidma_reset_chip_only(d);

    d->ctrl = data & SCSIDMA_CTRL_WRITABLE;
    d->fifo_loopback_test = (d->ctrl & SCSIDMA_TEST) != 0;

    if (!(d->ctrl & SCSIDMA_DMAEN)) {
        d->active = false;
        d->done_latch = false;
        d->bus_error_latch = false;
    }
    if (!(d->ctrl & SCSIDMA_ARBEN))
        d->wonarb_latch = false;

    // Auto-arbitration model (spec §21): the embedded 53C80 already
    // handles bus-free / BSY / ID-assertion mechanics under software
    // control. When ARBEN is set, treat the wrapper as having won
    // immediately — this matches the kernel's expectation of
    // "ARBEN=1 -> WONARB will be true on next read" without requiring
    // a separate state machine.
    if (d->ctrl & SCSIDMA_ARBEN)
        d->wonarb_latch = true;

    // INTREN rising edge with chip /IRQ already asserted: the wrapper's
    // IRQ output is level-sensitive through the enable gate, so the
    // recompute below propagates it.
    // (A/UX arms SDMA with INTREN=0, waits for chip EOP, then enables
    //  INTREN once the request is fully recorded.)
    iifx_scsidma_update_int(d);
    iifx_scsidma_pump(d);
}

// ── IRQ aggregation (spec §20, A/UX-compatible) ───────────────────
//
// Spec §20 composes /INT from:
//   (SCSI_INT_EN && (53C80 /IRQ || dma_done || dma_bus_err || wonarb))
//     || (WD_INT_EN && watchdog_timeout)
//
// But A/UX's scsiirq cleanup only reads $070 to ack the chip's /IRQ;
// it does NOT clear DMAEN between consecutive transfers (scsi_in just
// reasserts DMAEN+TIMEEN on the next arm). Per the spec's recommended
// `write_dma_control`, the wrapper's done/bus_err latches only clear
// when DMAEN is dropped — so including them in the live /INT gate
// would keep /INT asserted forever after the first completion,
// causing infinite scsiirq re-entry.
//
// Resolution: the latches still compose into $080 reads (so polling
// software can observe them), but the gated /INT output is driven by
// the chip's level-sensitive /IRQ line only. A/UX clears /IRQ via the
// $070 read in scsiirq — that's what releases the wrapper's gate.
// The result is functionally what the kernel expects and what the
// pre-rewrite heuristic model already did; the latches give the spec
// model its register-visible behaviour without driving a redundant
// IRQ source.
static bool iifx_scsidma_int_level(const iifx_scsi_dma_t *d) {
    bool scsi_side = scsi_get_irq_active(d->scsi);
    bool wd_side = d->watchdog_irq_latch;
    return ((d->ctrl & SCSIDMA_INTREN) && scsi_side) || ((d->ctrl & SCSIDMA_TIMEEN) && wd_side);
}

// Drives /INT on every evaluation (its receiver, the OSS source, is
// idempotent)
static void iifx_scsidma_update_int(iifx_scsi_dma_t *d) {
    line_drive(&d->irq, iifx_scsidma_int_level(d));
}

// ── Register access ───────────────────────────────────────────────
//
// Reads one SCSI DMA register byte. Offsets $000..$070 forward to
// the embedded 53C80; $080..$1FF are wrapper-local.  An inspection (`peek`)
// reads the same value and clears no latch.
static uint8_t iifx_scsidma_read_uint8(iifx_scsi_dma_t *d, uint32_t offset, bool peek) {
    uint32_t off = offset & 0x1fff;

    if (off < 0x80) {
        uint8_t v = ncr5380_reg_read(d->scsi, off >> 4, peek);
        // Reading $070 clears the 53C80 IRQ latch (spec §6.4 / §20).
        // Re-evaluate the wrapper's gated /INT output.
        if ((off & 0xf0) == 0x70 && !peek)
            iifx_scsidma_update_int(d);
        return v;
    }
    if (off >= SCSIDMA_DCTRL && off < SCSIDMA_DCTRL + 4) {
        uint32_t v = iifx_scsidma_read_ctrl_status(d, d->scsi);
        return be_lane8(v, off);
    }
    if (off >= SCSIDMA_DCNT && off < SCSIDMA_DCNT + 4)
        return be_lane8(d->count, off);
    if (off >= SCSIDMA_DADDR && off < SCSIDMA_DADDR + 4)
        return be_lane8(d->addr, off);
    if (off >= SCSIDMA_DTIME && off < SCSIDMA_DTIME + 4) {
        // Reading $140 clears the watchdog IRQ latch (spec §19.3).
        uint8_t v = be_lane8(d->watchdog_reload, off);
        if ((off & 3) == 3 && d->watchdog_irq_latch && !peek) {
            d->watchdog_irq_latch = false;
            iifx_scsidma_update_int(d);
        }
        return v;
    }
    if (off >= SCSIDMA_FIFO && off < SCSIDMA_FIFO + 4)
        return be_lane8(d->fifo_word, off);
    return 0;
}

// Writes one SCSI DMA register byte.
static void iifx_scsidma_write_uint8(iifx_scsi_dma_t *d, uint32_t offset, uint8_t value) {
    config_t *cfg = d->cfg;
    uint32_t off = offset & 0x1fff;

    // Per-register PC trace for the SCSI-DMA discriminator investigation.
    // One line per interesting wrapper-register write, with the CPU PC at
    // issue time.  $0C0/$100 emit only on the final byte so the assembled
    // 32-bit value appears; $020/$050/$070 are byte-wide registers.
    //
    // Gated on the `iifx_scsi_dma` class at level 4, not on GS_IIFX_SHIM_TRACE.
    // `log.set class=iifx_scsi_dma level=4` turns it on, `file=` can redirect it, and it is
    // visible in the object model -- none of which an env var offered.  Unlike
    // the other env-var overrides this replaced, this one only ever produced
    // output and never changed emulated behaviour.
    if (LOG_GATE_ENABLED(&log_gate_iifx_scsi_dma, 4)) {
        unsigned long long ic = (unsigned long long)cpu_instr_count();
        if (off == 0x020 || off == 0x050 || off == 0x070) {
            LOG_OBJ(d->object, 4, "REG W i=%llu $%03x = $%02x  pc=$%08x  ctrl=$%08x cur=$%08x", ic, off, value,
                    cpu_get_pc(cfg->cpu), d->ctrl, d->addr);
        } else if ((off & 0xff0) == SCSIDMA_DCTRL && (off & 3) == 3) {
            uint32_t composed = d->ctrl;
            be_lane8_set(&composed, off, value);
            LOG_OBJ(d->object, 4, "REG W i=%llu $080 = $%08x  pc=$%08x", ic, composed, cpu_get_pc(cfg->cpu));
        } else if ((off & 0xff0) == SCSIDMA_DCNT && (off & 3) == 3) {
            uint32_t composed = d->count;
            be_lane8_set(&composed, off, value);
            LOG_OBJ(d->object, 4, "REG W i=%llu $0c0 = $%08x  pc=$%08x", ic, composed, cpu_get_pc(cfg->cpu));
        } else if ((off & 0xff0) == SCSIDMA_DADDR && (off & 3) == 3) {
            uint32_t composed = d->addr_latch;
            be_lane8_set(&composed, off, value);
            LOG_OBJ(d->object, 4, "REG W i=%llu $100 = $%08x  pc=$%08x", ic, composed, cpu_get_pc(cfg->cpu));
        }
    }

    if (off < 0x80) {
        // Hardware-handshake write path: when HW_HANDSHAKE=1, byte
        // writes to the chip's ODR ($000..$00F) auto-handshake onto
        // the SCSI bus. Bypass the chip's pseudo-DMA primer-slot
        // gate (which is an A/UX-driver heuristic that would drop a
        // leading $00 byte). 5380 decodes (addr >> 4) & 7, so $00..$0F
        // all map to ODR; MOVE.L (A2)+,(scsi_data) decomposes into
        // four byte writes at offsets 0..3.
        if (off < 0x10 && (d->ctrl & SCSIDMA_HSKEN)) {
            scsi_hsken_data_out_byte(d->scsi, value);
            return;
        }
        // Track $010 bit 6 (TRI_STATE_TEST, spec §3.2 / §7.2).
        if ((off & 0xf0) == 0x10)
            d->tri_state_test = (value & 0x40) != 0;
        // MR_DMA edge-load (ERS §6.5.1 / §6.7.2.3) MUST happen BEFORE
        // the write reaches scsi.c.  Reason: scsi.c's write_mr fires
        // a DRQ callback (via scsi_update_drq) when MR_DMA goes 0→1,
        // and that callback re-enters our pump (iifx_scsi_dma_chip_changed).  If
        // the counter hasn't yet been reloaded from $100, the pump
        // drains bytes to whatever stale cur_addr is left over from
        // the previous arm.  Predict the new MR_DMA value from the
        // write target + value before forwarding.
        if ((off & 0xf0) == 0x20) {
            bool prev = scsi_get_mr_dma(d->scsi);
            bool now = (value & 0x02) != 0;
            if (now && !prev && (d->ctrl & SCSIDMA_DMAEN))
                d->addr = d->addr_latch;
            d->prev_mr_dma = now;
        }
        ncr5380_reg_write(d->scsi, off >> 4, value);
        // Writing $050 / $070 (Start DMA Send / Initiator Receive)
        // arms the chip's DMA mode; if Apple bus-master DMA is also
        // enabled, mark the engine active so the pump can run.
        if (((off & 0xf0) == 0x50 || (off & 0xf0) == 0x70) && (d->ctrl & SCSIDMA_DMAEN))
            d->active = true;
        // Re-sample MR_DMA for non-MR writes (e.g. RESET via $010
        // can clear MR_DMA chip-side).
        if ((off & 0xf0) != 0x20)
            iifx_scsidma_observe_mr_dma(d, d->scsi);
        // Re-evaluate /INT (reset bit may have raised chip IRQ;
        // mode/start writes can also change chip state) and pump
        // any pending bytes.
        iifx_scsidma_update_int(d);
        iifx_scsidma_pump(d);
        return;
    }
    if (off >= SCSIDMA_DCTRL && off < SCSIDMA_DCTRL + 4) {
        // Compose the new 32-bit value over the STORED writable bits
        // (not the read-side status composition: FIFONE at bit 4
        // would collide with the RESET strobe semantics on write).
        // The kernel typically does a full MOVE.L; byte decomposition
        // is an artifact of our I/O dispatch, so we treat the cumulative
        // byte writes as overlays on the stored value.
        uint32_t composed = d->ctrl;
        be_lane8_set(&composed, off, value);
        iifx_scsidma_write_ctrl(d, composed);
        return;
    }
    if (off >= SCSIDMA_DCNT && off < SCSIDMA_DCNT + 4) {
        // sDCNT — direct-access counter (ERS §6.6.3): CPU writes
        // load the counter, per-byte transfer decrements it.
        be_lane8_set(&d->count, off, value);
        if ((off & 3) == 3) {
            scsidma_fifo_clear(d);
            if (d->count != 0 && (d->ctrl & SCSIDMA_DMAEN))
                d->active = true;
        }
        iifx_scsidma_pump(d);
        return;
    }
    if (off >= SCSIDMA_DADDR && off < SCSIDMA_DADDR + 4) {
        // sDADDR — DMA Address Register (ERS §6.6.4): holds the DMA address.
        // The CPU programs it here; the counter loads it when DMA starts (the
        // MR_DMA 0→1 edge, iifx_scsidma_observe_mr_dma) and auto-increments per
        // byte during the transfer.  Reads of $100 return the live counter
        // (scsi_dma_addr).  The driver writes a fresh address per scatter-
        // gather segment, so each segment loads its own destination.
        be_lane8_set(&d->addr_latch, off, value);
        if ((off & 3) == 3)
            scsidma_fifo_clear(d);
        iifx_scsidma_pump(d);
        return;
    }
    if (off >= SCSIDMA_DTIME && off < SCSIDMA_DTIME + 4) {
        be_lane8_set(&d->watchdog_reload, off, value);
        // Writing $140 loads the watchdog counter and clears its IRQ
        // latch (spec §19.3). We don't actively tick the counter
        // (DMA bytes complete synchronously here, so the watchdog
        // would only matter across a true stall), but the latch
        // semantics matter for the kernel.
        if ((off & 3) == 3 && d->watchdog_irq_latch) {
            d->watchdog_irq_latch = false;
            iifx_scsidma_update_int(d);
        }
        return;
    }
    if (off >= SCSIDMA_FIFO && off < SCSIDMA_FIFO + 4) {
        // $180 writes are ignored unless FIFO loopback test mode is
        // active (spec §5.4 / §7.3).
        if (d->fifo_loopback_test)
            be_lane8_set(&d->fifo_word, off, value);
        return;
    }
}

// ── Bus-master pump (spec §15, §16) ───────────────────────────────
// The bus address the engine drives is its address counter: a DMA master
// cannot see the CPU's translation control.  Mac OS never enables the bus
// master (it moves SCSI data by pseudo-DMA); A/UX does, in 32-bit mode.
static inline uint32_t iifx_scsidma_bus_addr(uint32_t addr) {
    return addr;
}

//
// Walks the FIFO byte-router in whichever direction the chip phase
// implies. Refill/drain (mem -> SCSI) or accept/flush (SCSI -> mem).
// Bytes are moved one at a time through the FIFO lane addressed by
// (dma_addr & 3); dma_addr and dma_count advance per byte.
//
// Idempotent: if not armed, MR_DMA not set, count=0, or phase has no
// work, returns immediately. The chip-side helpers (push/pop) drive
// REQ/ACK / EOP / phase transitions internally; we re-check phase
// on each iteration so a phase change mid-burst cleanly exits.
static void iifx_scsidma_pump(iifx_scsi_dma_t *d) {
    scsi_t *scsi = d->scsi;

    // Engine runs whenever:
    //   - Apple DMA is enabled in $080
    //   - There are bytes left to move (count > 0 or FIFO not empty)
    //   - The 53C80 is in pseudo-DMA mode (MR_DMA set)
    // The kernel may write the register set in different orders;
    // the spec doesn't require a strict "Start-DMA" trigger to arm
    // the byte-router beyond these preconditions.
    if (!(d->ctrl & SCSIDMA_DMAEN))
        return;
    if (d->count == 0 && d->fifo_count == 0)
        return;
    if (!scsi_get_mr_dma(scsi))
        return;
    // ERS §6.7.2.3: the chip starts DMA only after one of the
    // Start-DMA registers is written ($050 = Start DMA Send, $070
    // = Start DMA Initiator Receive).  Without this gate the pump
    // would drain bytes the moment MR_DMA is written — before the
    // kernel has finished the rest of its setup sequence — and the
    // resulting early EOP IRQ would race the kernel's sleep,
    // dropping the wakeup.  scsi_dma_active is set when $050/$070
    // is written with DMAEN already enabled (see SCSI register
    // write path) and cleared on RESET, DMAEN-clear, or EOP
    // completion.
    if (!d->active)
        return;

    int phase = scsi_get_bus_phase(scsi);

    if (phase == scsi_data_in) {
        // SCSI -> mem. Direct byte-at-a-time transfer between chip
        // and RAM. The spec describes a 4-byte FIFO byte-router that
        // assembles longword bus cycles; its only externally visible
        // side effects are $080 bit 4 (FIFONE) and $180 (FIFO word),
        // both of which are zero / unread under A/UX's driver
        // pattern (transfers complete before the kernel inspects
        // them). The byte-router is therefore behaviourally
        // equivalent to a direct byte path for this caller.
        uint8_t byte;
        while (d->count > 0 && scsi_pop_data_in_byte(scsi, &byte)) {
            memory_phys_write8(iifx_scsidma_bus_addr(d->addr), byte);
            d->addr++;
            d->count--;
        }
    } else if (phase == scsi_data_out) {
        // mem -> SCSI. Direct byte path, same reasoning as data-in.
        while (d->count > 0) {
            uint8_t byte = memory_phys_read8(iifx_scsidma_bus_addr(d->addr));
            scsi_push_data_out_byte(scsi, byte);
            d->addr++;
            d->count--;
            if (scsi_get_bus_phase(scsi) != scsi_data_out)
                break;
        }
    } else {
        // Any other phase: the chip wouldn't be driving DRQ on real
        // hardware. Nothing to do.
        return;
    }

    // Completion: count exhausted and FIFO drained. Signal EOP and
    // latch the done bit.
    if (d->count == 0 && d->fifo_count == 0)
        iifx_scsidma_finish_success(d);
}

// The 5380's /IRQ and DRQ outputs, the wrapper's two inputs.
//
//   /IRQ → composed into the wrapper's gated /INT (spec §20), which also
//          folds in the wrapper's own latches (done/bus-err/wonarb/watchdog).
//
//   /DRQ → drives the bus-master pump. On real hardware each DRQ pulse
//          handshakes one byte; we model that by calling the pump on
//          DRQ assertion, which drains as many bytes as it can in a
//          single pass (the chip-side emulator delivers buffer
//          contents in bulk, not one byte per REQ).
void iifx_scsi_dma_chip_changed(void *dma, bool level) {
    (void)level;
    iifx_scsi_dma_t *d = dma;
    iifx_scsidma_update_int(d);
    if (line_get(ncr5380_drq_line(d->scsi)))
        iifx_scsidma_pump(d);
}

void iifx_scsi_dma_attach(iifx_scsi_dma_t *d, struct scsi *scsi) {
    d->scsi = scsi;
}

line_t *iifx_scsi_dma_irq(iifx_scsi_dma_t *d) {
    return &d->irq;
}

// ── Register port ─────────────────────────────────────────────────
// The register number is the byte offset in the wrapper's window.
static uint8_t port_read(void *chip, unsigned reg, bool peek) {
    return iifx_scsidma_read_uint8(chip, reg, peek);
}
static void port_write(void *chip, unsigned reg, uint8_t value) {
    iifx_scsidma_write_uint8(chip, reg, value);
}
const reg_port8_t iifx_scsi_dma_reg_port = {.read = port_read, .write = port_write};

// The wrapper's registers: one list for the save and the restore (checkpoint.h, "Field lists").
#define IIFX_SCSI_DMA_CP_FIELDS(OP, cp, st)                                                                            \
    CP_FIELD(OP, cp, (st)->ctrl);                                                                                      \
    CP_FIELD(OP, cp, (st)->count);                                                                                     \
    CP_FIELD(OP, cp, (st)->addr);                                                                                      \
    CP_FIELD(OP, cp, (st)->watchdog_reload);                                                                           \
    CP_FIELD(OP, cp, (st)->fifo_word);                                                                                 \
    CP_FIELD(OP, cp, (st)->addr_latch);                                                                                \
    CP_FIELD(OP, cp, (st)->prev_mr_dma);                                                                               \
    CP_ARRAY(OP, cp, (st)->fifo_valid);                                                                                \
    CP_FIELD(OP, cp, (st)->fifo_count);                                                                                \
    CP_FIELD(OP, cp, (st)->active);                                                                                    \
    CP_FIELD(OP, cp, (st)->done_latch);                                                                                \
    CP_FIELD(OP, cp, (st)->bus_error_latch);                                                                           \
    CP_FIELD(OP, cp, (st)->watchdog_irq_latch);                                                                        \
    CP_FIELD(OP, cp, (st)->wonarb_latch);                                                                              \
    CP_FIELD(OP, cp, (st)->tri_state_test);                                                                            \
    CP_FIELD(OP, cp, (st)->fifo_loopback_test)

// Save the SCSI DMA engine's registers.
static void part_save_scsi_dma(void *obj, checkpoint_t *cp) {
    iifx_scsi_dma_t *st = obj;
    IIFX_SCSI_DMA_CP_FIELDS(system_write_checkpoint_data, cp, st);
}

// Load the SCSI DMA engine's registers.
static void part_load_scsi_dma(void *obj, checkpoint_t *cp) {
    iifx_scsi_dma_t *st = obj;
    IIFX_SCSI_DMA_CP_FIELDS(system_read_checkpoint_data, cp, st);
    line_restore(&st->irq, iifx_scsidma_int_level(st));
}

// The wrapper as construction leaves it, a power cycle's half.
static void part_power_on_scsi_dma(void *obj) {
    iifx_scsidma_power_on(obj);
}

static const object_life_t iifx_scsi_dma_life = {
    .save = part_save_scsi_dma, .load = part_load_scsi_dma, .power_on = part_power_on_scsi_dma};

// Built by the engine (machine_build.h): the wrapper's registers at reset.
static void *iifx_scsi_dma_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    iifx_scsi_dma_t *d = calloc(1, sizeof(iifx_scsi_dma_t));
    if (!d)
        return NULL;
    d->cfg = cfg;
    d->object = self;
    return d;
}
static void iifx_scsi_dma_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}
static const object_build_ops_t iifx_scsi_dma_build = {.construct = iifx_scsi_dma_construct,
                                                       .destroy = iifx_scsi_dma_destroy};

const class_desc_t iifx_scsi_dma_class = {
    .build = &iifx_scsi_dma_build,
    .name = "iifx_scsi_dma",
    .doc = "The IIfx's SCSI DMA wrapper around the 5380: the address counter, the FIFO and the watchdog",
    .life = &iifx_scsi_dma_life,
};
