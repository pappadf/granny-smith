// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// scsi.c
// Implements SCSI controller emulation for the NCR 5380

#define _CRT_SECURE_NO_WARNINGS 1

#include "scsi.h"
#include "media.h"
#include "out.h"

#include "checkpoint.h"
#include "gs_assert.h"
#include "image.h"
#include "log.h"
#include "machine_profile.h"
#include "memory.h"
#include "object.h"
#include "object_order.h"
#include "platform.h"
#include "scheduler.h"
#include "scsi_internal.h"
#include "shell.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"

// Forward declarations — class descriptors are at the bottom of the file but
// scsi_init / scsi_delete reference them.
extern const class_desc_t scsi_class;
static const class_desc_t ncr5380_class;
static const class_desc_t scsi_devices_collection_class;

// A restore's medium for a slot (image_node_ops_t.hold): the bus's block
// holds the rest.
static void scsi_node_hold(void *dev, unsigned slot, struct image *img) {
    scsi_t *scsi = dev;
    if (slot < 8)
        scsi->device_images[slot] = img;
}

static const image_node_ops_t scsi_image_ops = {.hold = scsi_node_hold};
const class_desc_t scsi_device_class;

#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// CSR as this chip reports it, built from the bus rather than stored.
//
// CSR bits 4:2 are MSG, C/D and I/O -- literal SCSI bus lines -- and bits 6:5
// are BSY and REQ, which are also wire state.  None of it is chip memory, so
// none of it is kept here: the bus owns the signals and this maps them into the
// 5380's layout.  The bus used to write this register directly on every phase
// change, which is how a bus ended up programming a chip.
//
// The remaining bits are SEL and RST.  This initiator is the only one on the
// bus that drives them, so they are the ICR's ASSERT SEL and ASSERT RST bits as
// they appear on the wire (S6.5).
//
// An inspection (`peek`) reports REQ as the bus would after its settle poll,
// without running the poll (which stores the settled state).
// CSR's SEL and RST bits, as the ICR drives them onto the bus.
static uint8_t icr_driven_csr(const scsi_t *scsi) {
    uint8_t icr = scsi_5380_of(scsi)->reg.icr;
    return (uint8_t)(((icr & ICR_SEL) ? CSR_SEL : 0) | ((icr & ICR_RST) ? CSR_RST : 0));
}

static uint8_t csr_from_bus(scsi_t *scsi, bool peek) {
    if (!scsi || !scsi_5380_of(scsi))
        return 0;
    uint8_t v = (uint8_t)(scsi_phase_wire_bits(scsi->bus.phase) << 2);
    bool req;
    if (peek)
        req = scsi->bus.req || (scsi->bus.data_out_pending &&
                                (!scsi->sched || scheduler_cpu_cycles(scsi->sched) >= scsi->bus.data_out_ready_cy));
    else
        req = scsi_bus_req(scsi);
    if (req)
        v |= CSR_REQ;
    if (scsi_bus_bsy(scsi))
        v |= CSR_BSY;
    return (uint8_t)(v | icr_driven_csr(scsi));
}
// Does the bus's actual phase match the one the initiator programmed into TCR?
//
// This lives with the 5380 because it is made entirely of 5380 registers: TCR
// is where THIS chip's driver declares the phase it expects, and BSR[PM] is
// where THIS chip reports the comparison.  The wire has no notion of a
// "phase mismatch" -- it just has a phase.  It spent a while in the bus's
// translation unit, which is how a bus ended up reading a chip's registers.
// Compute BSR phase-match bit: true when bus phase matches TCR.
static bool scsi_phase_match(scsi_t *scsi, bool peek) {
    // TCR bits 2:0 = MSG, C/D, I/O  (written by initiator)
    // CSR bits 4:2 = MSG, C/D, I/O  (actual bus signals)
    // In loopback mode, CSR is computed dynamically from ICR/TCR — use
    // the live bus signals rather than the stored csr register.
    uint8_t csr = csr_from_bus(scsi, peek);
    if (scsi->loopback && (scsi_5380_of(scsi)->reg.mr & MR_TARGET)) {
        if (scsi_5380_of(scsi)->reg.tcr & TCR_IO)
            csr |= CSR_IO;
        if (scsi_5380_of(scsi)->reg.tcr & TCR_CD)
            csr |= CSR_CD;
        if (scsi_5380_of(scsi)->reg.tcr & TCR_MSG)
            csr |= CSR_MSG;
    }
    return ((csr >> 2) & 7) == (scsi_5380_of(scsi)->reg.tcr & 7);
}

// ============================================================================
// Constants and Macros
// ============================================================================

LOG_USE_CLASS(scsi_bus);

// ============================================================================
// Static Helpers
// ============================================================================

// Compute the CDR value from the current loopback state.
// On the Apple Loopback Test Card, control signal pins are wired to specific
// data bus pins.  CDR also reflects ODR when the data bus driver is active.
static uint8_t compute_loopback_cdr(scsi_t *scsi) {
    uint8_t val = 0;
    // ODR driven onto data bus when DB asserted or in target mode
    if ((scsi_5380_of(scsi)->reg.icr & ICR_DB) || (scsi_5380_of(scsi)->reg.mr & MR_TARGET))
        val |= scsi_5380_of(scsi)->reg.odr;
    // Loopback card wiring: ICR control signal → data bus pin
    if (scsi_5380_of(scsi)->reg.icr & ICR_ATN)
        val |= 0x40; // ATN → DB6
    if (scsi_5380_of(scsi)->reg.icr & ICR_ACK)
        val |= 0x20; // ACK → DB5
    if (scsi_5380_of(scsi)->reg.icr & ICR_BSY)
        val |= 0x04; // BSY → DB2
    if (scsi_5380_of(scsi)->reg.icr & ICR_SEL)
        val |= 0x10; // SEL → DB4
    // Target mode: TCR signals → data bus pins
    if (scsi_5380_of(scsi)->reg.mr & MR_TARGET) {
        if (scsi_5380_of(scsi)->reg.tcr & TCR_IO)
            val |= 0x80; // I/O → DB7
        if (scsi_5380_of(scsi)->reg.tcr & TCR_CD)
            val |= 0x02; // C/D → DB1
        if (scsi_5380_of(scsi)->reg.tcr & TCR_MSG)
            val |= 0x08; // MSG → DB3
        if (scsi_5380_of(scsi)->reg.tcr & TCR_REQ)
            val |= 0x01; // REQ → DB0
    }
    return val;
}

// Drive VIA2 CB2 (SCSI /IRQ) based on current interrupt conditions.
//
// The design manual's S8 lists SIX interrupt conditions.  Three are modelled
// and three are not, and the ones that are not are named here rather than left
// to be inferred from what the code happens to do:
//
//   S8.2 End of Process (EOP)     -- modelled, gated on MR.DMA and on
//                                    MR.ENABLE EOP INTERRUPT (bit 3): the
//                                    EOP sets END OF DMA either way, and
//                                    "will optionally generate an interrupt
//                                    if ENABLE EOP INTERRUPT ... is true"
//   S8.5 Bus Phase Mismatch       -- modelled, gated on MR.DMA
//   S8.3 SCSI Bus Reset           -- modelled, and gated on NOTHING: "this
//                                    interrupt cannot be disabled"
//
//   S8.1 Selection/Reselection    -- NOT modelled.  The Select Enable register
//        is write-only-ignored (see the SER case in write_uint8): no target in
//        this emulator ever disconnects, so nothing can ever reselect.  This
//        is not a gap a guest currently notices -- measured on iix-aux3-boot,
//        A/UX arms SER=$80 5,009 times and disarms it 11,257 times, yet sends
//        ZERO IDENTIFY messages and asserts ATN zero times, so by X3.131 5.5
//        ("bit 6 ... indicates that the initiator has the ability to
//        accommodate disconnection and reconnection") it has never granted any
//        target permission to disconnect.
//   S8.4 Parity Error             -- NOT modelled; the bus carries no parity.
//   S8.6 Loss of BSY              -- NOT modelled; gated on MR.MONITOR BUSY,
//        which no guest in the corpus sets.
//
// /IRQ is a latch, not a level (S6.9).  The DMA-mode sources set it on an edge:
// a phase mismatch "when REQ (pin 20) transitions from false to true" (S8.5),
// and the end of DMA becoming true (S8.2).  Only the Reset Parity/Interrupt
// read and a chip reset clear it; clearing MR.DMA does not.  A REQ that is
// still high but now in a different phase counts as a new edge: the model
// holds REQ across a DMA data-in into STATUS, where on the wire REQ drops after
// each ACK and rises again for the status byte.
void scsi_update_irq(scsi_t *scsi) {
    // A bus with no 5380 attached -- a Quadra, an AV, a PowerMac, a Network
    // Server -- has nothing here to update.
    if (!scsi || !scsi_5380_of(scsi))
        return;
    scsi_5380_t *chip = scsi_5380_of(scsi);

    // Edges since the last evaluation
    bool req_rise = scsi->bus.req && (!chip->prev_req || scsi->bus.phase != (scsi_phase_t)chip->prev_phase);
    bool eop_rise = chip->end_of_dma && !chip->prev_eop;
    if (chip->reg.mr & MR_DMA) {
        if (req_rise && !scsi_phase_match(scsi, false))
            chip->irq_latch = true; // S8.5 phase mismatch on the REQ edge
        if (eop_rise && (chip->reg.mr & MR_EOP_INT))
            chip->irq_latch = true; // S8.2 end of DMA, when enabled
    }
    // S8.3, and deliberately outside the MR test: a bus reset clears the Mode
    // Register, so any source derived from MR is dead the moment it is needed.
    if (chip->rst_irq)
        chip->irq_latch = true;
    chip->prev_req = scsi->bus.req;
    chip->prev_phase = (uint8_t)scsi->bus.phase;
    chip->prev_eop = chip->end_of_dma;

    bool irq = chip->irq_latch;
    if (irq == scsi_5380_of(scsi)->irq_active)
        return;
    scsi_5380_of(scsi)->irq_active = irq;

    // Latch BSR bit 4 (BSR_INT, "Interrupt Request Active") on the
    // rising edge of /IRQ.  On real NCR 5380 hardware this bit
    // reflects the chip's IRQ pin and is cleared by reading the RESET
    // register ($70) — see read_uint8 case RESET.  A/UX's scsiirq
    // dispatch (retail kernel $1004A95E BTST #4,$50(A2)) reads BSR
    // and bails to the "bogus irq" path if BSR_INT is clear, so the
    // chip MUST raise this bit when it asserts /IRQ.  Mac OS uses
    // VIA2 CB2 for SCSI IRQs and doesn't observe BSR_INT, so adding
    // this is invisible to Mac OS.  Do NOT clear on falling edge —
    // real hardware latches until RESET-read.
    if (irq)
        scsi_5380_of(scsi)->reg.bsr |= BSR_INT;

    // The IRQ output line (its receiver the board: a VIA input, the RBV, the
    // IIfx's SCSI DMA wrapper)
    line_t *l = &scsi_5380_of(scsi)->irq_line;
    if (l->on_change)
        l->on_change(l->rx, irq);
}

// Drive VIA2 CA2 (SCSI /DRQ) based on DMA data readiness.
// Asserted when DMA mode is enabled and data is available for transfer.
void scsi_update_drq(scsi_t *scsi) {
    // A bus with no 5380 attached -- a Quadra, an AV, a PowerMac, a Network
    // Server -- has nothing here to update.
    if (!scsi || !scsi_5380_of(scsi))
        return;

    bool drq = (scsi_5380_of(scsi)->reg.bsr & BSR_DR) != 0;

    if (drq == scsi_5380_of(scsi)->drq_active)
        return;
    scsi_5380_of(scsi)->drq_active = drq;

    // The DRQ output line
    line_t *l = &scsi_5380_of(scsi)->drq_line;
    if (l->on_change)
        l->on_change(l->rx, drq);
}

// DRQ "data ready" wake delay, in CPU cycles.  Per the Guide to the Macintosh
// Family Hardware, the NCR 5380 raises a DRQ interrupt to VIA2 "when the first
// byte of a block of data is ready to be transferred" — used to drive
// interrupt-driven transfers under A/UX.  Our model fills the whole block buffer
// synchronously, so we re-assert DRQ (a fresh VIA2 CA2 edge) once, from a
// scheduler event, shortly after the host arms the transfer.  Running from the
// scheduler is the key: it wakes a STOP-halted A/UX kernel that has gone to
// sleep waiting for the block.  The delay is large enough that the host has
// reached its sleep before the wake lands.
#define SCSI_DRQ_PULSE_CYCLES 1024

static void scsi_schedule_drq_service(scsi_t *scsi);

// Raise a single DRQ "data ready" CA2 edge for a pending DMA data-in block so a
// sleeping host is woken to drain it.  Real hardware raises exactly ONE DRQ
// interrupt per block, so this is strictly one-shot: re-pulsing repeatedly
// floods an interrupt-driven host with CA2 edges it cannot service (A/UX panics
// "unserviceable slot interrupt").  The host drains the whole block off this one
// wake; the next block re-arms a fresh service from write_mr.
static void scsi_drq_service(void *source, uint64_t data) {
    scsi_t *scsi = (scsi_t *)source;
    (void)data;
    if (!(scsi_5380_of(scsi)->reg.mr & MR_DMA) || scsi->bus.phase != scsi_data_in || scsi->buf.size == 0)
        return; // transfer drained / DMA off / phase changed → nothing to wake for

    if (scsi->buf.size != scsi_5380_of(scsi)->drq_pulse_last_size)
        return; // host has already started draining the block → no wake needed

    // Create a single fresh CA2 edge: drop then re-assert DRQ (host reads pop
    // bytes regardless of the DRQ level, so the momentary drop is harmless).
    scsi_5380_of(scsi)->reg.bsr &= ~BSR_DR;
    scsi_update_drq(scsi);
    scsi_5380_of(scsi)->reg.bsr |= BSR_DR;
    scsi_update_drq(scsi); // false→true ⇒ active CA2 edge ⇒ VIA2 IFR ⇒ SCSI IRQ
}

static void scsi_schedule_drq_service(scsi_t *scsi) {
    scheduler_t *s = scsi->sched;
    if (!s)
        return; // no scheduler (unit tests): fall back to poll-driven behaviour
    scsi_5380_of(scsi)->drq_pulse_last_size = (uint32_t)scsi->buf.size;
    remove_event(s, scsi_5380_of(scsi)->ev_drq_service);
    scheduler_new_cpu_event(s, scsi_5380_of(scsi)->ev_drq_service, 0, SCSI_DRQ_PULSE_CYCLES, 0);
}

// The target's turnaround from the last DATA IN byte to STATUS phase.  On the
// hardware the 5380's phase-mismatch interrupt is asynchronous to the host: the
// target changes phase some microseconds after the final ACK, so a host that
// leaves DMA mode promptly never sees it, and a host that waits for it gets it.
// 1600 CPU cycles is 100 us at 16 MHz (IIx, IIcx, SE/30), 40 us at 40 MHz (IIfx):
// within a drive's command-completion time, and long after A/UX 3's pseudo-DMA
// loop has cleared MR.DMA (see scsi_5380_entered_status).
#define SCSI_STATUS_IRQ_CYCLES 1600

// Deferred interrupt evaluation for the DATA IN -> STATUS transition.  A host
// still in DMA mode when the target changes phase gets the Bus Phase Mismatch
// interrupt (S8.5) on its own: the end-of-DMA latch scsi_5380_entered_status
// set is A/UX 3's EOP decode for a host that has already left DMA mode, and the
// Mac drives no EOP on a data-in completion.  A/UX 1.1's sash decodes BSR|CSR
// against a table whose phase-mismatch row ($1060 under mask $B462) requires
// BSR_EDMA clear; with it set, no row matches and the driver spins at IPL 2.
// DRQ drops too: the 5380 raises it only for REQ in a matching phase, and the
// status-ready row ($1040 under $FDC2) requires it clear -- with DRQ still up
// from the data the table falls to its transitional row and sash reports
// "Protocol Error Processing SCSI request".
static void scsi_status_irq(void *source, uint64_t data) {
    scsi_t *scsi = (scsi_t *)source;
    (void)data;
    if (!scsi_5380_of(scsi))
        return;
    // Only a real mismatch: MR.DMA still set with TCR still describing the data
    // phase.  A host that has moved on -- cleared MR.DMA, or (A/UX 1.1's kernel)
    // set TCR to STATUS and armed a DMA receive for the status byte -- sees a
    // matching phase, gets no interrupt, and keeps its DRQ.  Dropping that DRQ
    // stalled the kernel until its watchdog fired, and the REQUEST SENSE
    // recovery that followed corrupted page-ins ("Illegal instruction",
    // "Memory fault" in the installer).
    if ((scsi_5380_of(scsi)->reg.mr & MR_DMA) && scsi->bus.phase == scsi_status && !scsi_phase_match(scsi, false)) {
        scsi_5380_of(scsi)->end_of_dma = false;
        if (scsi_5380_of(scsi)->reg.bsr & BSR_DR) {
            scsi_5380_of(scsi)->reg.bsr &= ~BSR_DR;
            scsi_update_drq(scsi);
        }
    }
    scsi_update_irq(scsi);
}

static void scsi_cancel_drq_service(scsi_t *scsi) {
    // A bus with no 5380 attached -- a Quadra, an AV, a PowerMac, a Network
    // Server -- has nothing here to update.
    if (!scsi || !scsi_5380_of(scsi))
        return;

    if (scsi->sched)
        remove_event(scsi->sched, scsi_5380_of(scsi)->ev_drq_service);
}

// Perform SCSI bus reset: release all bus signals and return to bus-free state.
// On real hardware, a RST pulse forces all devices to release the bus and
// return to their power-on state.  We reset the controller registers and
// bus phase so the next arbitration/selection cycle starts cleanly.
// Per the NCR 5380 Design Manual, RST clears all registers and logic
// *except* the IRQ interrupt latch and the ASSERT RST bit in ICR.
static void scsi_reset(scsi_t *scsi) {
    // The wire first: every target goes back to its power-on state, which is
    // the same thing the other three controllers now do.  Then this chip's own
    // registers, below.
    scsi_bus_reset(scsi, "ncr5380 RST");

    // A reset abandons any pseudo-DMA transfer in flight, so the DRQ pulse it
    // was waiting on must not land on the reset chip -- the same reasoning
    // scsi_phase_free already applies, and that sym53c8xx_chip_reset applies to its
    // own two events.
    scsi_cancel_drq_service(scsi);

    scsi->bus.phase = scsi_bus_free;
    scsi_5380_of(scsi)->reg.bsr = 0;
    scsi_5380_of(scsi)->reg.mr = 0;
    scsi_5380_of(scsi)->aip = false;
    scsi_5380_of(scsi)->reg.tcr = 0;
    scsi_5380_of(scsi)->reg.odr = 0;
    scsi->bus.data = 0;
    scsi->buf.size = 0;
    scsi_5380_of(scsi)->end_of_dma = false;
    scsi_5380_of(scsi)->dma_write_armed = false;
    // RST generates a non-maskable interrupt that survives the reset (S8.3).
    // The BSR bit alone used to be it, which meant the condition reached the
    // register and never the pin: scsi_update_irq derived /IRQ purely from
    // MR-gated sources, and MR had just been cleared two lines above.
    scsi_5380_of(scsi)->reg.bsr |= BSR_INT;
    scsi_5380_of(scsi)->rst_irq = true;
    // Flush the CDR pipeline so post-reset reads return $00
    scsi_5380_of(scsi)->cdr_pipeline[0] = scsi_5380_of(scsi)->cdr_pipeline[1] = scsi_5380_of(scsi)->cdr_pipeline[2] = 0;
    scsi_5380_of(scsi)->cdr_idx = 0;
    scsi_update_drq(scsi);
    scsi_update_irq(scsi);
}

// Chip /RESET: the 68k RESET instruction asserts the bus /RESET line, which
// resets the NCR 5380 to its power-on state (registers cleared, bus back to
// free).  Unlike a SCSI-bus RST *pulse* (write_icr ICR_RST) — which leaves the
// surviving bus-reset NMI latched — a chip reset clears the IRQ latch too, so
// the rebooting boot ROM sees a clean, idle controller.  Called from
// system_reset_devices (the modelled /RESET line).
// Chip /RESET for the 5380 specifically.  This used to be the ONLY bus-level
// reset the header exposed, so the 53C825 SCRIPTS engine called it to reset a
// bus on machines that have no 5380 at all -- writing a 5380 status register
// and running 5380 interrupt logic on a PCI Power Macintosh.  It is 5380-local
// again; controllers wanting the wire call scsi_bus_reset().
void scsi_reset_pin(scsi_t *scsi) {
    if (!scsi)
        return;
    // A warm restart calls this for every machine (system_reset_devices), and
    // most machines have no 5380: reset the wire, and stop.
    if (!scsi_5380_of(scsi)) {
        scsi_bus_reset(scsi, "machine reset");
        return;
    }
    scsi_reset(scsi);
    scsi_5380_of(scsi)->reg.bsr &= ~BSR_INT; // chip reset clears the IRQ latch (no bus-RST NMI)
    scsi_5380_of(scsi)->rst_irq = false;
    scsi_5380_of(scsi)->irq_latch = false;
    scsi_update_irq(scsi);
}

// ============================================================================
// What this chip makes of bus events
// ============================================================================
// The bus reports what happened on the wire (the 5380's controller
// operations, ncr5380_controller_ops below); these decide what a 5380 does
// about it, so the bus never reads this chip's registers.

// The bus has entered STATUS phase.  `from_data_in` says whether it came
// straight out of DATA IN.
static void ncr5380_entered_status(void *c, bool from_data_in) {
    scsi_t *scsi = ((scsi_5380_t *)c)->bus;
    if (scsi_5380_of(scsi)->reg.mr & MR_DMA)
        scsi_5380_of(scsi)->end_of_dma = true;

    // Coming out of data-in with DMA active, the interrupt is evaluated after
    // the target's turnaround, not now.  On the wire the target changes phase
    // and raises REQ for the status byte only some time after the final ACK,
    // so the phase-mismatch interrupt is asynchronous to the register read
    // that returned the last data byte.  Raising it at that read breaks
    // A/UX 3: its pseudo-DMA loop (scsiin) runs at IPL 0, would service the
    // IRQ immediately and nest a scsidintr that stamps SST_MORE.  It clears
    // MR_DMA (write_mr) well inside the turnaround, so the deferred evaluation
    // finds DMA off and raises nothing.  Dropping the interrupt altogether
    // breaks A/UX 1.1's stand-alone shell (sash): its driver reads the data
    // and then spins on BSR_INT for the phase change, timing out ("Disk c0d0s0
    // Error: SCSI timeout").  The turnaround is needed under the edge-latched
    // interrupt model too: without it A/UX 1.1 fails the same way.  Without a
    // scheduler (unit tests) the deferral degrades to no interrupt.
    if (from_data_in && (scsi_5380_of(scsi)->reg.mr & MR_DMA)) {
        if (scsi->sched) {
            remove_event(scsi->sched, scsi_5380_of(scsi)->ev_status_irq);
            scheduler_new_cpu_event(scsi->sched, scsi_5380_of(scsi)->ev_status_irq, 0, SCSI_STATUS_IRQ_CYCLES, 0);
        }
        return;
    }

    scsi_update_irq(scsi);
}

// Entering DATA OUT: a fresh payload, so the priming gates re-arm.
static void ncr5380_entered_data_out(void *c) {
    scsi_5380_t *chip = c;
    // New command: the bus-master engine has not yet supplied any payload, so
    // the next push will discard any iHSKEN primer first.
    chip->dma_out_engine_started = false;
}

// The bus went free; nothing is in flight for this chip any more.
static void ncr5380_bus_freed(void *c) {
    scsi_5380_t *chip = c;
    chip->end_of_dma = false;
    scsi_msg_reset(&chip->msg); // no message conversation survives a disconnect
    scsi_cancel_drq_service(chip->bus);
    scsi_update_drq(chip->bus);
    scsi_update_irq(chip->bus);
}

// The target changed phase: REQ and the phase lines feed the interrupt
static void ncr5380_phase_changed(void *c) {
    scsi_update_irq(((scsi_5380_t *)c)->bus);
}

// DMA mode (MR.DMA): a bus-master pump's DATA IN pop keeps REQ following the
// data that remains (scsi_pop_data_in_byte)
static bool ncr5380_dma_mode(void *c) {
    return (((scsi_5380_t *)c)->reg.mr & MR_DMA) != 0;
}

// One byte of a bus-master DATA OUT, through this chip's handshake model.
//
// Engine-supersedes-primer: the external SCSIDMA engine is the authoritative
// data source for a bus-master DATA OUT.  On its FIRST byte for this command,
// discard whatever is already in buf -- the A/UX scsiout glue writes a CLR.B
// "primer" ($00) to the blind port (iHSKEN, committed via
// scsi_hsken_data_out_byte) before arming the engine.  On real hardware that
// primer is absorbed by the chip before any target REQs, so it never lands on
// the bus.  Keeping it would shift the whole transfer one byte (scattered
// multi-block writes land misaligned -> "bad block").  Fires once per command
// (first segment only): subsequent SG segments see dma_out_engine_started=true
// and append normally.  Pure-iHSKEN writes never run the engine, so this never
// disturbs them.
//
// dma_write_armed is set so the "Start DMA Send" arm gate passes: the IIfx SDMA
// wrapper does not write the chip's $50 port -- it moves bytes with its own
// bus-master controller -- so the chip-side arm flag would otherwise never be
// set and every pushed byte would be absorbed silently.
static void scsi_odr_auto_handshake_byte(scsi_t *scsi, uint8_t value);
static void ncr5380_data_out_byte(void *c, uint8_t byte) {
    scsi_5380_t *chip = c;
    scsi_t *bus = chip->bus;
    if (bus->bus.phase == scsi_data_out && !chip->dma_out_engine_started) {
        chip->dma_out_engine_started = true;
        bus->buf.size = 0;
    }
    chip->dma_write_armed = true;
    scsi_odr_auto_handshake_byte(bus, byte);
}

// What the bus tells a 5380 (scsi_controller_ops_t).  It has no selection
// time-out of its own to report: its driver times a select out itself.
const scsi_controller_ops_t ncr5380_controller_ops = {
    .phase_changed = ncr5380_phase_changed,
    .entered_data_out = ncr5380_entered_data_out,
    .entered_status = ncr5380_entered_status,
    .bus_freed = ncr5380_bus_freed,
    .dma_mode = ncr5380_dma_mode,
    .data_out_byte = ncr5380_data_out_byte,
};

// ============================================================================
// Memory Interface
// ============================================================================

// What a 5380 can agree to in a negotiation: it has no synchronous mode at
// all (every transfer is REQ/ACK interlocked), so an SDTR is answered with
// offset 0, asynchronous, at whatever period was offered; and it is narrow.
static const scsi_msg_caps_t SCSI_5380_MSG_CAPS = {.min_period = 0, .max_offset = 0, .wide = false};

// The ACK ending a MESSAGE OUT byte's handshake: the target takes the byte
// from ODR into the message session (scsi_msgsession.c, the one MESH and the
// 53C8xx use).  While ATN stays asserted the initiator has more to send, so
// the target asks for the next byte; once ATN is dropped (before the last
// byte's ACK, SCSI-2 5.1.9) the message is over and the session parses it.
//
// This used to decode each byte on its own -- IDENTIFY, ABORT/BUS DEVICE
// RESET, "anything else completes with GOOD status" -- so the $01 that opens
// an extended message ended the command after its first byte.
static void message_out_ack(scsi_t *scsi) {
    scsi_5380_t *chip = scsi_5380_of(scsi);
    if (!scsi_msg_collect(&chip->msg, chip->reg.odr))
        LOG_OBJ(scsi->bus_object, 1, "scsi: MESSAGE OUT byte $%02X dropped (message too long)", chip->reg.odr);
    if (chip->reg.icr & ICR_ATN) {
        scsi->bus.req = true; // more to come
        return;
    }
    scsi_msg_result_t r;
    scsi_msg_complete(&chip->msg, &SCSI_5380_MSG_CAPS, &r);
    if (r.abort) {
        if (r.bdr)
            scsi_bus_device_reset(scsi, scsi->bus.target & 7); // BUS DEVICE RESET resets the target too
        scsi_phase_free(scsi); // ABORT / BUS DEVICE RESET: the target lets go of the bus
        return;
    }
    if (r.incomplete)
        LOG_OBJ(scsi->bus_object, 1, "scsi: MESSAGE OUT ended mid extended message (%u bytes) -- ignored",
                chip->msg.out_len);
    uint8_t reply;
    if (scsi_msg_next(&chip->msg, &reply)) {
        scsi_phase_message_in(scsi, reply); // the target answers (SDTR, WDTR, MESSAGE REJECT)
        return;
    }
    // Nothing to answer (an IDENTIFY, a NO OPERATION...): the target goes
    // back to the phase the message interrupted.
    scsi_msg_reset(&chip->msg);
    scsi_phase_resume(scsi);
}

// The ACK ending a MESSAGE IN byte: the next byte of a reply to MESSAGE OUT,
// back to the interrupted phase once the reply is out, or -- COMMAND COMPLETE
// accepted -- bus free.
static void message_in_ack(scsi_t *scsi) {
    scsi_5380_t *chip = scsi_5380_of(scsi);
    uint8_t next;
    if (scsi_msg_next(&chip->msg, &next)) {
        scsi_phase_message_in(scsi, next);
    } else if (chip->msg.in_n) {
        scsi_msg_reset(&chip->msg);
        scsi_phase_resume(scsi);
    } else {
        scsi_phase_free(scsi);
    }
}

// Write to the initiator command register
static void write_icr(scsi_t *scsi, uint8_t val) {
    // Bits 6 and 5 are TEST MODE and DIFF ENBL on a write and AIP and LA on a
    // read (S6.2): the written bits are not stored, and the read derives AIP and
    // LA from the arbitration state (ncr5380_reg_read).
    val &= (uint8_t) ~(ICR_AIP | ICR_LA);
    uint8_t bits_set = val & (val ^ scsi_5380_of(scsi)->reg.icr);
    uint8_t bits_cleared = ~val & (val ^ scsi_5380_of(scsi)->reg.icr);

    scsi_5380_of(scsi)->reg.icr = val;

    // In loopback mode (passive terminator), skip bus state-machine
    // transitions — the diagnostic is testing register I/O, not device
    // interaction.  RST still resets the chip.
    // Per the NCR 5380 Design Manual, asserting RST holds the chip in
    // continuous reset (all registers cleared except IRQ and the RST bit
    // itself).  When RST is deasserted the chip emerges from reset with
    // all registers cleared — including the ICR output latch.
    if (scsi->loopback) {
        if (bits_set & ICR_RST)
            scsi_reset(scsi);
        if (bits_cleared & ICR_RST) {
            // RST deassertion: final chip reset, ICR latch cleared
            scsi_reset(scsi);
            scsi_5380_of(scsi)->reg.icr = 0;
        }
        return;
    }

    if (bits_set & ICR_RST) {
        scsi_reset(scsi);
        return;
    }

    // if BSY is released in the selection phase, than it marks the end of selection
    if (bits_cleared & ICR_BSY && scsi_5380_of(scsi)->reg.icr & ICR_SEL) {

        // Only meaningful as the end of a selection.  A guest that re-drives
        // SEL/BSY from a later phase is usually a driver retrying a bus it
        // thinks is hung; decline the selection and leave the live transaction
        // alone rather than starting a second one on top of it.
        //
        // Declined by skipping this block, NOT by returning: one ICR write can
        // clear BSY and set ACK in the same store, and the ACK half is still a
        // legitimate request that the blocks below must see.  (This is also
        // what the shipping NDEBUG build already did, the assert having been
        // compiled out -- minus the selection work, which it wrongly ran.)
        if (scsi->bus.phase != scsi_selection) {
            LOG_OBJ(scsi->bus_object, 1, "scsi: BSY released with SEL set in phase %s -- not a selection, ignored",
                    scsi_phase_name(scsi->bus.phase));
        } else {

            // Non-arbitrated selection: A/UX's SCSI driver drives SEL without
            // first setting MR_ARBITRATE (the ROM SCSI Managers arbitrate), so
            // bus.initiator was never captured.  Mac hosts are wired to ID 7, so
            // default to 7 when arbitration was skipped.
            if (scsi->bus.initiator >= 8)
                scsi->bus.initiator = 7;

            // ODR will contain the "OR" of target and initiator ID.  With no
            // target bit at all nothing answers the selection: the bus goes
            // free, exactly as for an absent device.  (ntz32 of the empty mask
            // is 32, and `& 7` used to turn that into target 0, selecting
            // whatever was at ID 0.)
            uint32_t target_bits = scsi_5380_of(scsi)->reg.odr & ~(1u << scsi->bus.initiator) & 0xFFu;
            scsi->bus.target = target_bits ? ntz32(target_bits) : 7;

            // [6]: target will assert BSY - if no target, the bus will be free again.
            // A drive answers whether or not it holds a medium: an empty CD-ROM
            // drive is on the bus (as on the 53C96 and MESH front-ends), and the
            // command layer answers NOT READY for what needs a disc.  Testing for
            // an image here hid an empty drive from the ROM scan and from System
            // 7's CD driver, which then never saw a disc inserted later.
            if (!target_bits || !scsi_device_present(scsi, scsi->bus.target)) {
                if (target_bits)
                    scsi_bus_log_select_timeout(scsi, scsi->bus.target);
                scsi_phase_free(scsi);
            } else
                scsi_phase_command(scsi);
        }
    }

    // if ACK is reset
    if (bits_cleared & ICR_ACK) {

        if (scsi->bus.phase == scsi_command) {
            assert(scsi->buf.size <= scsi_cmd_size(scsi->buf.data[0]));
            if (scsi->buf.size == scsi_cmd_size(scsi->buf.data[0]))
                scsi_run_cmd(scsi);
            else
                scsi->bus.req = true;
        } else if (scsi->bus.phase == scsi_status)
            scsi_phase_message_in(scsi, MSG_CMD_COMPLETE);
        else if (scsi->bus.phase == scsi_message_in)
            message_in_ack(scsi);
        else if (scsi->bus.phase == scsi_message_out)
            message_out_ack(scsi);
        else if (scsi->bus.phase == scsi_data_in) {
            if (scsi->buf.size == 0)
                scsi_phase_status(scsi, STATUS_GOOD);
            else
                scsi->bus.req = true;
        } else if (scsi->bus.phase == scsi_data_out) {
            // programmed I/O: check if transfer complete
            if (scsi->buf.size == scsi->buf.max)
                scsi_command_complete(scsi);
            else
                scsi->bus.req = true;
        }
        // ACK cleared on bus_free is harmless (e.g. SCSI diagnostics)
    }

    // if ACK is asserted
    if (bits_set & ICR_ACK) {

        // if a command - save the next byte in the buffer
        if (scsi->bus.phase == scsi_command) {
            assert(scsi->buf.size < scsi->buf.max);
            scsi->buf.data[scsi->buf.size++] = scsi_5380_of(scsi)->reg.odr;
        } else if (scsi->bus.phase == scsi_status)
            ;
        else if (scsi->bus.phase == scsi_message_in)
            ;
        else if (scsi->bus.phase == scsi_message_out)
            ; // message byte already latched in ODR
        else if (scsi->bus.phase == scsi_data_in)
            ; // byte already read via IDR
        else if (scsi->bus.phase == scsi_data_out) {
            // programmed I/O: save ODR byte to buffer
            assert(scsi->buf.size < scsi->buf.max);
            scsi->buf.data[scsi->buf.size++] = scsi_5380_of(scsi)->reg.odr;
        }
        // ACK on bus_free is harmless (e.g. SCSI diagnostics)

        // clear REQ
        scsi->bus.req = false;
    }

    if (bits_set & ICR_SEL) {
        scsi_phase_selection(scsi);
    }

    // A selection the initiator abandons -- SEL and BSY both released before
    // any target answered -- leaves nothing driving the bus: it is free.  A
    // completed selection has already moved on to COMMAND (BSY release
    // above), so only a guest that toggles ICR bits without selecting gets
    // here, e.g. MacTest Pro's IIci "SCSI Controller" register walk.  Left in
    // SELECTION, the next arbitration was refused and the bus stayed busy.
    if (scsi->bus.phase == scsi_selection && !(val & (ICR_SEL | ICR_BSY)))
        scsi_phase_free(scsi);

    // ATN asserted: the initiator requests MESSAGE OUT phase.
    // On real hardware the target notices ATN during the next REQ/ACK
    // handshake and transitions at the first opportunity.  In the
    // emulator, if REQ is not currently asserted (data exhausted or
    // between handshakes) and the bus is in an information-transfer
    // phase, transition immediately — the target has no pending byte
    // to deliver first.
    if ((bits_set & ICR_ATN) && !(csr_from_bus(scsi, false) & CSR_REQ)) {
        if (scsi->bus.phase == scsi_data_in || scsi->bus.phase == scsi_data_out || scsi->bus.phase == scsi_status ||
            scsi->bus.phase == scsi_message_in) {
            scsi_phase_message_out(scsi);
        }
    }
}

// Write to the mode register
static void write_mr(scsi_t *scsi, uint8_t val) {
    // "BSY must be active in order to set the DMA Mode bit" (S6.3).  Loopback
    // stays free: the register tests write MR there with no bus partner.
    if ((val & MR_DMA) && !scsi->bus.bsy && !scsi->loopback)
        val &= (uint8_t)~MR_DMA;
    uint8_t bits_set = val & (val ^ scsi_5380_of(scsi)->reg.mr);
    uint8_t bits_cleared = ~val & (val ^ scsi_5380_of(scsi)->reg.mr);

    scsi_5380_of(scsi)->reg.mr = val;

    // Resetting ARBITRATE ends arbitration: AIP and LA drop (S6.2)
    if (bits_cleared & MR_ARBITRATE)
        scsi_5380_of(scsi)->aip = false;

    // In loopback mode, just store the register — no arbitration or DMA
    if (scsi->loopback)
        return;

    // The ARBITRATE bit is set to start the arbitration process
    if (bits_set & MR_ARBITRATE) {

        scsi_phase_arbitration(scsi);

        // [1]: The results of the arbitration phase may be determined by
        // reading the status bits LA and AIP.  AIP holds until ARBITRATE is
        // reset.  We always win arbitration, so LA is never set and our own ID
        // is always in the data register.
        scsi_5380_of(scsi)->aip = true;
        scsi->bus.data = scsi_5380_of(scsi)->reg.odr;
        scsi->bus.initiator = ntz32(scsi_5380_of(scsi)->reg.odr);

        // Assert BSY on the bus after winning arbitration.  The NCR 5380
        // drives BSY when it becomes bus master; the ROM polls CSR_BSY
        // to detect arbitration completion.
        scsi->bus.bsy = true;
    } else if ((bits_cleared & MR_ARBITRATE) && scsi->bus.phase == scsi_arbitration) {
        // ARBITRATE dropped before any selection began: the chip stops
        // driving BSY and its ID, and the bus is free again (NCR 5380 MR bit
        // 0: resetting it ends arbitration).  An initiator that won and went
        // on to select has already asserted SEL (ICR), which moved the phase
        // to selection, so this path never cuts a real selection short.
        // MacTest Pro's IIci "SCSI Controller" register test toggles the bit
        // on its own; leaving BSY latched hung every later CD access and the
        // app bombed.
        scsi_phase_free(scsi);
    }

    if (bits_cleared & MR_DMA) {
        scsi_5380_of(scsi)->reg.bsr &= ~BSR_DR;
        scsi_5380_of(scsi)->end_of_dma = false;
        scsi_5380_of(scsi)->dma_write_armed = false;
        // If data-in transfer completed (buffer drained) while DMA was
        // active, transition to status now.  The bus stayed in data_in
        // during DMA so the pseudo-DMA loop could see a clean BSR
        // (DRQ=0 / phase-mismatch=0 on read), but the actual phase
        // change is deferred until the host clears MR_DMA.  This
        // preserves Mac OS compatibility: Mac OS clears MR_DMA after
        // its byte-counting pseudo-DMA loop and expects the bus to
        // transition to status at that point (via TCR write or here).
        if (scsi->bus.phase == scsi_data_in && scsi->buf.size == 0)
            scsi_phase_status(scsi, STATUS_GOOD);
        // Bytes still to come: leaving DMA mode releases the ACK the chip
        // held for the last byte it latched, and the target answers with REQ
        // for the next one (NCR 5380 DMA mode: ACK stays asserted "until DACK
        // ... or the DMA MODE bit is reset").  The pseudo-DMA reads dropped
        // REQ per byte; without this, a host that moves a block per DMA arm
        // and the rest by PIO -- Linux's NCR5380 core, which ends every arm
        // with a PIO read of the last byte -- waits for a REQ that never
        // comes.
        else if (scsi->bus.phase == scsi_data_in && scsi->buf.size != 0 && !(scsi_5380_of(scsi)->reg.icr & ICR_ACK))
            scsi->bus.req = true;
        scsi_update_drq(scsi);
        scsi_update_irq(scsi);
    } else if (bits_set & MR_DMA) {
        // MR.DMA just set — disarm the BLIND-write primer gate.  The host
        // arms the gate later by writing "Start DMA Send" (port 5).  Until
        // then, any ODR-alias writes are primer/setup writes that real
        // hardware would not transmit to the SCSI bus.
        scsi_5380_of(scsi)->dma_write_armed = false;

        // DMA mode can be set during data_in/data_out (normal), during
        // status/message_in (a command that returned CHECK CONDITION before
        // the driver expected a data phase), or during command (A/UX's SCSI
        // driver uses pseudo-DMA to push command bytes).
        //
        // Anywhere else -- arbitration or selection with BSY held -- arming
        // DMA is a no-op on real silicon: there is no REQ/ACK partner, so
        // nothing transfers.  Record the mode bit but skip the DRQ wiring.
        // (With BSY false the bit was never set: see the S6.3 mask above.)
        if (scsi->bus.phase != scsi_command && scsi->bus.phase != scsi_data_in && scsi->bus.phase != scsi_data_out &&
            scsi->bus.phase != scsi_status && scsi->bus.phase != scsi_message_in) {
            LOG_OBJ(scsi->bus_object, 1, "scsi: MR.DMA set in phase %s -- no transfer partner, DRQ not armed",
                    scsi_phase_name(scsi->bus.phase));
            return;
        }

        // if we're reading in data, and there is more in the buffer - then assert request signal
        if (scsi->bus.phase == scsi_data_in && scsi->buf.size != 0) {
            scsi_5380_of(scsi)->reg.bsr |= BSR_DR;
            // Arm the autonomous DRQ "data ready" service so an interrupt-driven
            // host (A/UX) that sleeps waiting for the block is woken even when
            // the CPU is STOP-halted.  No effect on poll/byte-count hosts (Mac
            // OS), which read the block regardless of DRQ.
            scsi_schedule_drq_service(scsi);
        }

        // if we're writing out data (command bytes or data-out), and there is
        // room in the buffer, assert request signal
        if ((scsi->bus.phase == scsi_data_out || scsi->bus.phase == scsi_command) && scsi->buf.size < scsi->buf.max)
            scsi_5380_of(scsi)->reg.bsr |= BSR_DR;

        // Status byte ready: A/UX's SPH_STAT reads the status byte via
        // pseudo-DMA.  On real NCR 5380 hardware, DRQ only asserts when
        // bus phase matches TCR — so A/UX programs TCR=status (0x03)
        // before enabling DMA, and phase_match is true.  Mac OS, if it
        // enables DMA while the bus is already in status phase (e.g.
        // after a surprise CHECK CONDITION from a no-data command), has
        // TCR=data_in (0x01); phase_match is false and DRQ does not assert.
        // No phase-mismatch interrupt follows either: REQ is already true,
        // and the interrupt needs REQ to go true while DMA is set (S8.5).
        if (scsi->bus.phase == scsi_status && scsi_phase_match(scsi, false))
            scsi_5380_of(scsi)->reg.bsr |= BSR_DR;

        scsi_update_drq(scsi);
        scsi_update_irq(scsi);
    }
}

// A register read: the guest's, or an inspection's (`peek`).  A peek returns
// the same value but consumes no data-in byte, drops no REQ, makes no phase
// change (it reports the byte or CSR the drained-buffer STATUS transition
// would present) and leaves the RESET register's BSR/EOP/IRQ clears undone.
uint8_t ncr5380_reg_read(scsi_t *scsi, unsigned reg, bool peek) {
    // A2..A0: the chip's three register-select pins
    switch (reg & 7) {
    case NCR5380_CDR:
    case NCR5380_IDR: // unclear if we need to make a distinction between CDR/IDR
        // Loopback: the CDR exhibits a 2-write pipeline delay — it reads
        // the bus state from before the second-to-last register write.
        // This models the NCR 5380's internal propagation delay: bus
        // driver outputs update 2 register-write cycles after the write.
        if (scsi->loopback)
            return scsi_5380_of(scsi)->cdr_pipeline[(scsi_5380_of(scsi)->cdr_idx + 1) % 3];
        if (scsi->bus.phase == scsi_data_in && peek) {
            // The byte the read would latch: the next buffered one, or the
            // status byte scsi_phase_status would put on the bus.
            uint8_t next;
            return scsi_peek_data_in_byte(scsi, 0, &next) ? next : STATUS_GOOD;
        } else if (scsi->bus.phase == scsi_data_in) {
            if (scsi->buf.size != 0) {
                scsi->bus.data = scsi_next_byte(scsi);
                // In DMA mode, deassert REQ after each byte to simulate
                // the real NCR 5380 handshake gap between bytes
                if (scsi_5380_of(scsi)->reg.mr & MR_DMA) {
                    scsi->bus.req = false;
                }
            } else
                scsi_phase_status(scsi, STATUS_GOOD);
        } else if (!peek && scsi->bus.phase == scsi_status && (scsi_5380_of(scsi)->reg.mr & MR_DMA) &&
                   scsi_phase_match(scsi, false)) {
            // Status byte consumed via pseudo-DMA read.  Only valid when
            // DRQ is asserted (phase_match true) — on real hardware the
            // pseudo-DMA ACK handshake only fires when the chip has
            // raised DRQ, which requires phase_match.  The ACK then
            // advances the target to message_in with COMMAND COMPLETE.
            // A/UX's SPH_STAT reaches this branch; Mac OS uses ICR/ACK
            // for status reads (MR_DMA=0) and never hits it.  A Mac OS
            // DMA-mode read during a surprise status phase is blocked by
            // the phase_match gate so the driver can recover via the
            // phase-mismatch IRQ.
            uint8_t val = scsi->bus.data;
            scsi_phase_message_in(scsi, MSG_CMD_COMPLETE);
            return val;
        }
        return scsi->bus.data;

    case NCR5380_ICR:
        // AIP is derived from the arbitration state; LA is never set, since
        // this initiator always wins
        return (uint8_t)(scsi_5380_of(scsi)->reg.icr | (scsi_5380_of(scsi)->aip ? ICR_AIP : 0));

    case NCR5380_MR:
        return scsi_5380_of(scsi)->reg.mr;

    case NCR5380_TCR:
        return scsi_5380_of(scsi)->reg.tcr;

    case NCR5380_CSR: {
        // Deferred phase transition (CSR-side only).  A peek reports the CSR
        // that STATUS phase would present (phase lines, REQ and BSY asserted)
        // without making the transition.
        uint8_t val;
        // Not while the initiator still holds ACK on the last byte: the
        // target may change phase and raise the next REQ only once ACK is
        // false (ANSI X3.131-1986 S5.1.5.1, the REQ/ACK interlock).  Linux's
        // NCR5380 core asserts ACK and spins until REQ drops; switching to
        // STATUS here re-raised REQ under it and the loop never ended.  The
        // ACK release (write_icr) makes the transition instead.
        bool ack_held = (scsi_5380_of(scsi)->reg.icr & ICR_ACK) != 0;
        if (scsi->bus.phase == scsi_data_in && scsi->buf.size == 0 && ack_held)
            val = csr_from_bus(scsi, peek);
        else if (scsi->bus.phase == scsi_data_in && scsi->buf.size == 0 && peek)
            val = (uint8_t)((scsi_phase_wire_bits(scsi_status) << 2) | CSR_REQ | CSR_BSY | icr_driven_csr(scsi));
        else {
            if (scsi->bus.phase == scsi_data_in && scsi->buf.size == 0)
                scsi_phase_status(scsi, STATUS_GOOD);
            val = csr_from_bus(scsi, peek);
        }
        // Loopback: CSR reflects initiator-driven signals from ICR and
        // target-driven signals from TCR, as they appear on the bus
        if (scsi->loopback) {
            // ICR-driven BSY reflected on the bus (SEL and RST already are)
            if (scsi_5380_of(scsi)->reg.icr & ICR_BSY)
                val |= CSR_BSY;
            // Target mode: TCR drives I/O, C/D, MSG, REQ onto the bus
            if (scsi_5380_of(scsi)->reg.mr & MR_TARGET) {
                if (scsi_5380_of(scsi)->reg.tcr & TCR_IO)
                    val |= CSR_IO;
                if (scsi_5380_of(scsi)->reg.tcr & TCR_CD)
                    val |= CSR_CD;
                if (scsi_5380_of(scsi)->reg.tcr & TCR_MSG)
                    val |= CSR_MSG;
                if (scsi_5380_of(scsi)->reg.tcr & TCR_REQ)
                    val |= CSR_REQ;
            }
        }
        return val;
    }

    case NCR5380_BSR: {
        // Phase match is computed dynamically from CSR vs TCR.  BSR_EDMA
        // (bit 7, "End of DMA") reflects the chip's end_of_dma latch --
        // A/UX's scsiirq state-decode reads this bit to distinguish an
        // EOP IRQ ("DMA chunk done; more chunks expected if buf not yet
        // empty") from a phase-mismatch panic.  Bits 0 and 1 are the bus's
        // ACK and ATN, which this initiator drives from the ICR (S6.7).
        uint8_t val = scsi_5380_of(scsi)->reg.bsr;
        if (scsi_5380_of(scsi)->reg.icr & ICR_ACK)
            val |= BSR_ACK;
        if (scsi_5380_of(scsi)->reg.icr & ICR_ATN)
            val |= BSR_ATN;
        val |= (scsi_phase_match(scsi, peek) ? BSR_PM : 0);
        if (scsi_5380_of(scsi)->end_of_dma)
            val |= BSR_EDMA;
        return val;
    }

    case NCR5380_RESET:
        // Reading the Reset Parity/Interrupt register "resets the PARITY ERROR
        // bit (bit 5), the INTERRUPT REQUEST bit (bit 4) and the BUSY ERROR bit
        // (bit 2)" (S6.9), and with the interrupt bit the /IRQ latch.  It does
        // not touch END OF DMA: that bit "is reset when the DMA MODE bit is
        // reset (0) in the Mode Register" (S6.7), which write_mr does.  The
        // latch is set on edges (scsi_update_irq), so a set EDMA bit cannot
        // re-raise /IRQ after this read.
        if (peek)
            return 0xff;
        scsi_5380_of(scsi)->reg.bsr &= ~(BSR_BE | BSR_INT | BSR_PE);
        scsi_5380_of(scsi)->irq_latch = false;
        scsi_5380_of(scsi)->rst_irq = false; // S6.9 clears the IRQ latch, reset source included
        scsi_update_irq(scsi);
        return 0xff;
    }

    assert(0);
    return 0;
}

// A /DACK read cycle: the input-data latch.  The model does not tell the
// current-data register from the input-data latch (register 0), so this is
// register 0's read.
uint8_t ncr5380_dack_read(scsi_t *scsi, bool peek) {
    return ncr5380_reg_read(scsi, NCR5380_CDR, peek);
}

// ============================================================================
// scsi_odr_auto_handshake_byte() — shared body for "byte arrives at ODR
// with REQ/ACK auto-handshake"
// ============================================================================
//
// Called from two places:
//   1. A /DACK write cycle (ncr5380_dack_write), which the boards decode
//      from their pseudo-DMA windows (the Plus's A9 alias, the GLUE's and
//      MDU's DRQ and BLIND windows, the IIfx's DRQ write window).  This is
//      the port Mac OS and SE/30 A/UX both use for fast PIO data transfer.
//   2. The IIfx SCSI DMA wrapper's iHSKEN mode (src/machines/iifx.c
//      `iifx_scsidma_write_uint8` offset < 0x10 with SCSIDMA_HSKEN set
//      in sDCTRL).  This is the IIfx-specific glue that auto-handshakes
//      CPU writes onto the SCSI bus.
//
// On real hardware these two paths produce identical chip-side behavior:
// in both cases a byte lands in the NCR 5380's ODR latch with a successful
// REQ/ACK handshake during whatever bus phase is currently active.  The
// only difference is who drives the handshake — the chip itself (path 1)
// vs the IIfx wrapper (path 2).  The chip is unaware which is the case.
//
// What the chip actually does with the byte depends on the bus phase:
//
//   - COMMAND phase  → byte is a CDB byte.  After scsi_cmd_size() bytes are
//                       collected, scsi_run_cmd() executes the command.
//   - DATA_OUT phase → byte is a payload byte.  After buf.max bytes are
//                       collected, scsi_command_complete() finalizes.
//   - Other phases   → byte just latches in ODR; never goes to the bus
//                       (real chip silently absorbs it).
//
// FOUR GATES sit between "byte arrives" and "byte joins scsi->buf":
//
// GATE 1 — Phase gate (real hardware behavior, applies to both paths)
//   On a real 5380, a write to the ODR alias during a target-driven phase
//   (DATA_IN, STATUS, MESSAGE_IN) latches into ODR but never transfers —
//   the chip's bus drivers are tri-stated.  We model this by simply not
//   touching scsi->buf in those phases.
//
// GATE 2 — DMA-write-armed gate (real hardware behavior, applies to both paths)
//   NCR 5380 datasheet §6.8.1: in pseudo-DMA send mode (MR_DMA=1), bytes
//   written to the ODR alias are queued but do NOT transmit until the
//   host writes "Start DMA Send" (register 5).  Before that arming write,
//   the chip absorbs ODR writes without committing them to the bus.  We
//   model this as a one-bit gate `dma_write_armed` set in case DMA of
//   write_uint8 and cleared on MR_DMA rising edge.
//
// GATE 2b — Phase-match gate (real hardware behavior): in DMA mode a byte
//   moves only while the bus phase matches TCR.
//
// GATE 3 — REQ gate (real hardware behavior): no REQ from the target, no
//   transfer.  Both paths pass through every gate.
//
static void scsi_odr_auto_handshake_byte(scsi_t *scsi, uint8_t value) {
    scsi_bus_settle_poll(scsi);
    // A bus with no 5380 attached -- a Quadra, an AV, a PowerMac, a Network
    // Server -- has nothing here to update.
    if (!scsi || !scsi_5380_of(scsi))
        return;

    // ODR always latches the byte, regardless of phase.  This mirrors real
    // chip behavior — the ODR is just an 8-bit register.  Whether anything
    // happens NEXT depends on the gates below.
    scsi_5380_of(scsi)->reg.odr = value;

    // ── GATE 1: phase gate ──────────────────────────────────────────────
    // Only initiator-driven phases (the host writes data onto the bus)
    // care about the byte.  COMMAND = sending CDB; DATA_OUT = sending
    // payload bytes.  Any other phase, drop on the floor.  This matches
    // real hardware: in target-driven phases the chip's bus drivers are
    // tri-stated and ODR writes go nowhere.
    if (scsi->bus.phase != scsi_data_out && scsi->bus.phase != scsi_command)
        return;

    // ── GATE 2: DMA-write-armed gate ────────────────────────────────────
    // Per NCR 5380 §6.8.1: in pseudo-DMA send mode, the host must arm the
    // transfer by writing the "Start DMA Send" register (port 5, case DMA
    // in write_uint8) before bytes will actually transmit.  Pre-arm writes
    // are absorbed by the chip silently.  We honor that here.  When MR_DMA
    // is OFF entirely (Mac OS's PIO command-byte path uses ICR/ACK rather
    // than pseudo-DMA), this gate is bypassed — ICR.ACK assertion provides
    // the handshake instead.
    if ((scsi_5380_of(scsi)->reg.mr & MR_DMA) && !scsi_5380_of(scsi)->dma_write_armed)
        return;

    // ── GATE 2b: DMA transfers need a phase match ───────────────────────
    // In DMA mode the 5380 moves a byte only while the bus phase matches TCR
    // (BSR bit 3, "Phase Match"; design manual S6.4).  A/UX's blind primer
    // (below) is written with TCR still describing COMMAND while the target
    // has gone to DATA OUT, and the Start DMA Send of the CDB is still armed:
    // the real chip drops it on the mismatch.  The settle in GATE 3 catches
    // the primer only while it lands within SCSI_DATA_OUT_SETTLE_CYCLES of
    // the command; an interrupt between the CDB and the primer -- A/UX 1.1
    // takes clock ticks there -- pushed it past, and it went to disk as byte 0
    // of the payload, shifting a whole block ("EXCESSIVE BAD BLKS" from fsck,
    // a 1-byte shift in /bin/pr's indirect block).
    if ((scsi_5380_of(scsi)->reg.mr & MR_DMA) && !scsi_phase_match(scsi, false))
        return;

    // ── GATE 3: the target has to be asking ─────────────────────────────
    // No REQ, no transfer.  A byte the initiator puts on the bus is only
    // taken when the target is requesting one; the 5380 cannot complete a
    // handshake on its own.
    //
    // This is what makes A/UX's blind primer disappear.  Its scsiout glue
    // writes CLR.B $00 to the pseudo-DMA port the moment it issues the
    // command -- measured at 112 cycles after the last CDB byte -- and then
    // the real payload from a different loop 1196 cycles later.  A real disk
    // has not entered DATA OUT that early and is not asserting REQ, so the
    // primer goes nowhere.  Our target used to switch phase instantly, so it
    // landed as payload byte 0 and shifted the whole transfer; see
    // bus.data_out_pending in scsi_internal.h for the settle that fixes it.
    //
    // What used to be here instead was a gate that compared the CPU's program
    // counter across two writes to guess which byte was a primer.  A 5380
    // cannot see the program counter.
    if (!scsi->bus.req)
        return;

    // ── Commit the byte to the buffer ──────────────────────────────────
    // After all three gates have either passed or been bypassed, the
    // byte joins scsi->buf at the current buf.size index.  Once we have
    // the expected number of bytes for the active phase, dispatch to
    // scsi_run_cmd (CDB complete in COMMAND phase) or scsi_command_complete
    // (payload complete in DATA_OUT phase).
    assert(scsi->buf.size < scsi->buf.max);
    scsi->buf.data[scsi->buf.size++] = value;

    if (scsi->bus.phase == scsi_command) {
        if (scsi->buf.size == scsi_cmd_size(scsi->buf.data[0]))
            scsi_run_cmd(scsi);
    } else if (scsi->buf.size == scsi->buf.max) {
        scsi_command_complete(scsi);
    }
}

// Every write cycle -- a register write or a /DACK write -- advances the
// loopback CDR pipeline first.
static void write_cycle(scsi_t *scsi) {
    if (scsi->loopback) {
        // Advance CDR pipeline: capture current bus state BEFORE this write
        // takes effect.  The NCR 5380 bus drivers update 2 write-cycles
        // after the register write, so CDR reads lag by 2 writes.
        scsi_5380_of(scsi)->cdr_pipeline[scsi_5380_of(scsi)->cdr_idx] = compute_loopback_cdr(scsi);
        scsi_5380_of(scsi)->cdr_idx = (scsi_5380_of(scsi)->cdr_idx + 1) % 3;
    }
}

// A /DACK write cycle: the byte goes to the output-data register with the
// REQ/ACK handshake (scsi_odr_auto_handshake_byte) -- taken only if the
// target is asking for one, or, for an armed DMA send in DATA OUT, once the
// target has settled and asks.
void ncr5380_dack_write(scsi_t *scsi, uint8_t value) {
    write_cycle(scsi);
    // In DMA send mode the chip takes a /DACK byte into its output latch and
    // completes the handshake when the target asserts REQ (design manual
    // S6.8.1): a byte written while the target is still settling into DATA
    // OUT waits for it rather than being lost.  The wait is charged to the CPU
    // as bus time, as the 53C96 model does (scsi_53c96.c push_data_out).
    // Dropping it lost the first bytes of every blind pseudo-DMA write once
    // an accelerated CPU reached the transfer inside the settle window, and
    // the SCSI Manager padded the block with $EE and wrote it shifted.
    // Only a byte the chip would transfer -- armed, in a matching phase --
    // waits: A/UX's primer, written with TCR still on COMMAND, is dropped by
    // the phase-match gate in scsi_odr_auto_handshake_byte as before.
    if (scsi && scsi_5380_of(scsi) && (scsi_5380_of(scsi)->reg.mr & MR_DMA) && scsi_5380_of(scsi)->dma_write_armed &&
        scsi->bus.phase == scsi_data_out && scsi_phase_match(scsi, false)) {
        uint64_t wait = scsi_bus_await_data_out_req(scsi);
        if (wait)
            memory_io_penalty(wait > MEMORY_IO_PENALTY_MAX ? MEMORY_IO_PENALTY_MAX : (uint32_t)wait);
    }
    scsi_odr_auto_handshake_byte(scsi, value);
}

// A register write by the chip's three select pins.
void ncr5380_reg_write(scsi_t *scsi, unsigned reg, uint8_t value) {
    write_cycle(scsi);

    switch (reg & 7) {
    case NCR5380_ODR:
        scsi_5380_of(scsi)->reg.odr = value;
        break;

    case NCR5380_ICR:
        write_icr(scsi, value);
        break;

    case NCR5380_MR:
        write_mr(scsi, value);
        break;

    case NCR5380_TCR:
        // TCR is the phase the initiator expects; the target never sees it, so
        // a write leaves the bus phase alone.  A driver that wants STATUS
        // before the data phase is over drains the rest itself (SCSIComplete
        // bit-buckets it by programmed I/O).
        scsi_5380_of(scsi)->reg.tcr = value;
        // TCR change affects phase match, which may trigger/clear IRQ
        scsi_update_irq(scsi);
        break;

    case NCR5380_SER:
        // Select Enable.  Stored so a read-back sees what was written, and
        // otherwise IGNORED: it exists to arm the S8.1 select/reselect
        // interrupt, and nothing in this emulator can ever raise one.  A target
        // may only disconnect if the initiator granted permission in IDENTIFY
        // (X3.131 5.5, bit 6), our targets complete every command inline and
        // never disconnect, and no reselection can follow a disconnect that did
        // not happen.  See scsi_update_irq for the measurement.
        scsi_5380_of(scsi)->reg.ser = value;
        break;

    case NCR5380_DMA:
        // Start DMA Send (S6.8.1): "This register is written to initiate a DMA
        // send, from the DMA to the SCSI bus."  Arm the gate -- until this
        // write, ODR-alias writes are setup writes that do not transfer.
        scsi_5380_of(scsi)->dma_write_armed = true;

        // DRQ is "the data register is ready to be read or written" (pin 22).
        // For a SEND that means an initiator-out phase and room for the byte --
        // the same condition write_mr already applies when MR.DMA is set, which
        // is the whole point: these are the only two places that raise DRQ and
        // they used to disagree completely.  This one raised it unconditionally,
        // so a Start DMA Send issued with no send to do -- in STATUS phase, say
        // -- asserted DRQ and with it a VIA2 CA2 edge.
        //
        // Measured across iix-aux3-boot, suite-plus, suite-iici and
        // se30-format-hd-apple230, every one of the 6,321 Start DMA Sends is
        // already in COMMAND or DATA OUT, so this closes a hole rather than
        // changing anything observed.
        //
        // Two things deliberately NOT tested here.  A phase-match test: S6.7
        // bit 6 says "the DRQ signal does not reset when a phase mismatch
        // interrupt occurs", so DRQ is a latch with two clear conditions (DACK,
        // or MR.DMA cleared), not a signal recomputed from the phase.  And REQ:
        // the ODR is one byte deep, so the chip is ready to be WRITTEN as soon
        // as that byte is free -- it needs REQ to transmit, not to accept.
        if ((scsi->bus.phase == scsi_data_out || scsi->bus.phase == scsi_command) && scsi->buf.size < scsi->buf.max)
            scsi_5380_of(scsi)->reg.bsr |= BSR_DR;
        scsi_update_drq(scsi);
        break;

    case NCR5380_TDMA:
    case NCR5380_IDMA:
        break;

    default:
        assert(0);
        break;
    }
}

// ============================================================================
// Lifecycle: Constructor
// ============================================================================

// ============================================================================
// Attaching the NCR 5380 to a bus
// ============================================================================

// The 5380's IRQ and DRQ outputs (line.h), active high: computed from the
// chip's saved state, so a load restores them with the chip and calls no
// receiver.
static bool irq_level(void *drv) {
    return ((scsi_5380_t *)drv)->irq_active;
}
static bool drq_level(void *drv) {
    return ((scsi_5380_t *)drv)->drq_active;
}

// The checkpointed plain-data prefixes, up to the first host pointer
CHECKPOINT_PREFIX(scsi_5380_t, bus);
CHECKPOINT_PREFIX(scsi_t, buf);

// Give this bus a 5380, and hand back the chip.
//
// Where the chip answers in the address space is the MACHINE's business, not
// this file's: the boards decode it and call its register port
// (ncr5380_reg_port).  This function used to take a memory map and register
// $500000/$100000 in it -- a Macintosh Plus address hard-coded inside
// src/core, which every other 5380 machine already bypassed by doing its own
// decode (glue_io.c, mdu_io.c, iifx.c).
scsi_5380_t *scsi_5380_attach(scsi_t *bus) {
    if (!bus)
        return NULL;
    scsi_5380_t *chip = (scsi_5380_t *)calloc(1, sizeof(scsi_5380_t));
    // Every board's construction uses the chip unconditionally: fail here
    GS_ASSERTF(chip != NULL, "scsi_5380_attach: out of memory");
    chip->bus = bus;
    // The chip drives the bus: the bus reports its wire events to it
    scsi_set_controller(bus, chip, &ncr5380_controller_ops);
    // The node is the controller's now (machine.scsi on a 5380 board)
    object_set_class(bus->object, &ncr5380_class);
    chip->irq_line = (line_t){.compute = irq_level, .drv = chip};
    chip->drq_line = (line_t){.compute = drq_level, .drv = chip};

    // The DRQ service is this chip's event, so its type is registered as the
    // chip is attached -- before the event queue is restored, which may hold
    // one.
    if (bus->sched)
        chip->ev_drq_service = scheduler_new_event_type(bus->sched, bus, "drq_service", &scsi_drq_service);
    if (bus->sched)
        chip->ev_status_irq = scheduler_new_event_type(bus->sched, bus, "status_irq", &scsi_status_irq);

    return chip;
}

bool scsi_device_is_cd_drive(const scsi_t *scsi, unsigned which) {
    return scsi && which < 8 && scsi->devices[which].type == scsi_dev_cdrom;
}

void scsi_add_cd_drive(scsi_t *bus, int id, const scsi_cd_drive_t *drive) {
    if (!bus || !drive)
        return;
    GS_ASSERTF(id >= 0 && id < 7, "scsi_add_cd_drive: id %d is not a target slot", id);
    scsi_add_device(bus, id, drive->vendor, drive->product, drive->revision, NULL, scsi_dev_cdrom, drive->block_size,
                    true);
    bus->cd_drive[id] = drive; // the model itself, even one not in the catalogue
}

void scsi_declare_bay(scsi_t *bus, int id, bool cd, const char *label, const char *position) {
    if (!bus || id < 0 || id > 6)
        return;
    bus->bays[id].declared = true;
    bus->bays[id].cd = cd;
    snprintf(bus->bays[id].label, sizeof bus->bays[id].label, "%s", label ? label : "");
    snprintf(bus->bays[id].position, sizeof bus->bays[id].position, "%s", position ? position : "");
}

// A bus being built: its state, its own event, and nothing in the tree yet.
static scsi_t *scsi_new(struct scheduler *sched) {
    scsi_t *scsi = (scsi_t *)malloc(sizeof(scsi_t));
    if (scsi == NULL)
        return NULL;

    memset(scsi, 0, sizeof(scsi_t));

    // The bus's own event -- a controller's selection time-out -- is
    // registered as the bus is built: the event queue, restored after every
    // part, may hold one.
    scsi->sched = sched;
    scsi_bus_register_events(scsi);

    // A bus, and nothing else.  Machines that have an NCR 5380 attach one with
    // scsi_5380_attach(); the Quadras, the AVs, the PowerMacs and the Network
    // Servers do not, and no longer carry a register file they never touch.

    scsi->bus.phase = scsi_bus_free;
    scsi->log.pending_select = -1;
    scsi->log.signals = 0xFF;

    scsi->buf.data = malloc(BUF_LIMIT);
    GS_ASSERTF(scsi->buf.data != NULL, "scsi_init: failed to allocate %zu-byte transfer buffer", (size_t)BUF_LIMIT);
    scsi->buf.cap = BUF_LIMIT;
    scsi->buf.pos = 0;
    scsi->buf.max = MAX_CMD_SIZE;
    scsi->bus.initiator = INT_MAX;
    return scsi;
}

// The bus's device collection and per-target entries under its bus node:
// the device entries the indexed-child get() returns on demand.
static void scsi_bind_devices(scsi_t *scsi) {
    scsi->devices_object = object_new(&scsi_devices_collection_class, scsi, "device");
    if (scsi->devices_object) {
        object_set_label(scsi->devices_object, "Devices");
        // The targets are the bus's: <controller>.bus.device[n].
        object_attach(scsi->bus_object ? scsi->bus_object : scsi->object, scsi->devices_object);
    }
    for (int i = 0; i < 8; i++) {
        scsi->device_links[i].scsi = scsi;
        scsi->device_links[i].slot = i;
        scsi->device_objects[i] = object_new(&scsi_device_class, &scsi->device_links[i], NULL);
        // Callback-backed children: device[i] under the collection
        object_set_logical_parent(scsi->device_objects[i], scsi->devices_object, NULL, i, NULL);
        // Each device is a bay: its medium is its `image` child
        // (image_class.h), there while it holds one.
        scsi->image_nodes[i] = (image_node_t){.ops = &scsi_image_ops, .dev = scsi, .slot = (unsigned)i};
        image_bay_register(scsi->device_objects[i], &scsi->image_nodes[i]);
    }
}

scsi_t *scsi_init_named(struct object *node, struct scheduler *sched, const char *name) {
    scsi_t *scsi = scsi_new(sched);
    if (!scsi)
        return NULL;
    // Object-tree binding: the controller node (instance_data is the scsi
    // itself) with its bus and the bus's devices
    bool primary = (name == NULL) || strcmp(name, "scsi") == 0;
    scsi->object = object_claim(node, &scsi_class, scsi, primary ? "scsi" : name, machine_object());
    if (scsi->object) {
        object_set_label(scsi->object, primary ? "SCSI" : name);
        object_set_order(scsi->object, primary ? OBJ_ORDER_SCSI : OBJ_ORDER_SCSI_SECONDARY);
        scsi->bus_object = object_new(&scsi_bus_class, scsi, "bus");
        if (scsi->bus_object) {
            object_set_category(scsi->bus_object, M_CAT_ADVANCED);
            object_attach(scsi->object, scsi->bus_object);
        }
        scsi_bind_devices(scsi);
    }
    return scsi;
}

scsi_t *scsi_init_bus(struct object *node, struct scheduler *sched) {
    scsi_t *scsi = scsi_new(sched);
    if (!scsi)
        return NULL;
    // The bus is its own node, `<controller>.bus`, which it claims
    scsi->object = object_claim(node, &scsi_bus_class, scsi, "bus", machine_object());
    scsi->bus_object = scsi->object;
    if (scsi->object) {
        object_set_label(scsi->object, "SCSI bus");
        object_set_category(scsi->object, M_CAT_ADVANCED);
        scsi_bind_devices(scsi);
    }
    return scsi;
}

// Load a saved scsi over one as built (scsi_init_named without its checkpoint).
void scsi_load(scsi_t *scsi, checkpoint_t *checkpoint) {
    // One read, mirroring the single write in scsi_checkpoint: bus
    // signals, the command block, all eight device records (sense,
    // prevent_removal, default_block_size and all) and loopback.
    //
    // buf.data was allocated above and everything from buf onward is a
    // pointer, so the block stops there.
    checkpoint_load_prefix(checkpoint, scsi, scsi_t);

    // Nothing is back-filled or re-derived: the device records are as
    // saved, a CD-ROM drive's model is the one the description built
    // (scsi_add_cd_drive), and whether a medium is present is whether its
    // image is (scsi_device_medium_present) -- the one the restore handed
    // the slot (image_node_ops_t.hold).

    // Restore buffer contents (if any). The buf.data has been allocated above. Restore its max/size/pos first.
    uint64_t buf_meta[3] = {0, 0, 0}; // max, size, pos: fixed width (scsi_checkpoint)
    system_read_checkpoint_data(checkpoint, buf_meta, sizeof buf_meta);
    if (buf_meta[0] > INT_MAX || buf_meta[1] > INT_MAX || buf_meta[2] > INT_MAX) {
        LOG_OBJ(scsi->bus_object, 0, "SCSI restore: transfer buffer max=%llu size=%llu pos=%llu is not valid",
                (unsigned long long)buf_meta[0], (unsigned long long)buf_meta[1], (unsigned long long)buf_meta[2]);
        checkpoint_set_error(checkpoint);
        return;
    }
    scsi->buf.max = (size_t)buf_meta[0];
    scsi->buf.size = (size_t)buf_meta[1];
    scsi->buf.pos = (size_t)buf_meta[2];
    // The meaningful staged region is [0 .. pos + size): data-out fills
    // [0..size); data-in keeps undelivered bytes at [pos..pos+size).  Grow
    // the buffer first so transfers larger than BUF_LIMIT round-trip.
    //
    // max/size/pos are file content, and the staging writes index
    // data[size++] while size < max: the buffer must cover both the
    // staged region and max, or a crafted checkpoint is an OOB heap
    // write.  A phase never asks for more than INT_MAX (scsi_phase_data_in/out
    // take an int), so anything beyond that is corrupt, not big.
    size_t used = scsi->buf.pos + scsi->buf.size;
    size_t need = used > scsi->buf.max ? used : scsi->buf.max;
    if (used < scsi->buf.pos || scsi->buf.size > scsi->buf.max || need > INT_MAX || !scsi_buf_ensure(scsi, need)) {
        LOG_OBJ(scsi->bus_object, 0, "SCSI restore: transfer buffer max=%zu size=%zu pos=%zu is not valid",
                scsi->buf.max, scsi->buf.size, scsi->buf.pos);
        checkpoint_set_error(checkpoint);
        scsi->buf.max = MAX_CMD_SIZE;
        scsi->buf.size = scsi->buf.pos = 0;
    } else if (used && scsi->buf.data) {
        system_read_checkpoint_data(checkpoint, scsi->buf.data, used);
    }

    // The attached 5380, if there is one: its own plain-data block, which
    // scsi_checkpoint writes after the bus's.  It stops at the runtime
    // pointers (scsi_internal.h).  Its IRQ and DRQ lines are computed from
    // that block; no receiver is called.
    if (scsi_5380_of(scsi))
        checkpoint_load_prefix(checkpoint, scsi_5380_of(scsi), scsi_5380_t);
}

// ============================================================================
// Accessors
// ============================================================================

// The register port's entries (reg_port.h); the chip is reached through its
// bus, as every 5380 call is.
static uint8_t ncr5380_port_read(void *chip, unsigned reg, bool peek) {
    return ncr5380_reg_read((scsi_t *)chip, reg, peek);
}
static void ncr5380_port_write(void *chip, unsigned reg, uint8_t value) {
    ncr5380_reg_write((scsi_t *)chip, reg, value);
}
static uint8_t ncr5380_port_dack_read(void *chip, bool peek) {
    return ncr5380_dack_read((scsi_t *)chip, peek);
}
static void ncr5380_port_dack_write(void *chip, uint8_t value) {
    ncr5380_dack_write((scsi_t *)chip, value);
}
const reg_port8_t ncr5380_reg_port = {.read = ncr5380_port_read,
                                      .write = ncr5380_port_write,
                                      .dack_read = ncr5380_port_dack_read,
                                      .dack_write = ncr5380_port_dack_write};

line_t *ncr5380_irq_line(scsi_t *scsi) {
    return scsi && scsi_5380_of(scsi) ? &scsi_5380_of(scsi)->irq_line : NULL;
}

line_t *ncr5380_drq_line(scsi_t *scsi) {
    return scsi && scsi_5380_of(scsi) ? &scsi_5380_of(scsi)->drq_line : NULL;
}

// One byte from the IIfx DMA wrapper's iHSKEN auto-handshake.  From the
// chip's point of view it is indistinguishable from a pseudo-DMA alias write:
// a byte arrives at the ODR with a REQ/ACK handshake during whatever bus phase
// is active, so it takes the same path (scsi_odr_auto_handshake_byte),
// gates included.  scsi_command_complete runs when the buffer fills.
void scsi_hsken_data_out_byte(scsi_t *scsi, uint8_t byte) {
    scsi_odr_auto_handshake_byte(scsi, byte);
}

// ============================================================================
// External bus-master pseudo-DMA helpers (see scsi.h commentary)
// ============================================================================
//
// These mirror, at API level, the way real NCR 5380 hardware interacts with
// an external DMA controller (e.g. the IIfx's SCSI DMA wrapper).  On real
// hardware the chip exposes DRQ to request each byte transfer and accepts
// DACK from the external DMA on completion; an EOP pulse from the external
// DMA causes the chip to latch its "end of DMA" condition and assert /IRQ
// if MR_DMA and MR_EOP_INT are set.  We expose the same semantics here as
// discrete calls.

// ============================================================================
// External-initiator API (53C96-class front-ends) — see scsi.h
// ============================================================================

void scsi_signal_eop(scsi_t *scsi) {
    if (!scsi || !scsi_5380_of(scsi))
        return;
    // External DMA controllers (IIfx wrapper, etc.) drive the chip's EOP
    // input when their byte count reaches zero.  On real hardware the
    // chip latches end_of_dma and asserts /IRQ via the same path used
    // for phase-mismatch IRQs.  The EOP pulse is itself the interrupt's edge
    // (S8.2), so it sets the /IRQ latch in DMA mode even when END OF DMA is
    // already set from an earlier segment -- provided ENABLE EOP INTERRUPT
    // (MR bit 3) is set.  Every IIfx driver measured arms DMA with MR=$0A
    // (the SCSI DMA ERS's own sequence), so the gate costs them nothing.
    scsi_5380_of(scsi)->end_of_dma = true;
    if ((scsi_5380_of(scsi)->reg.mr & (MR_DMA | MR_EOP_INT)) == (MR_DMA | MR_EOP_INT))
        scsi_5380_of(scsi)->irq_latch = true;
    // Set TCR bit 7 (LBS — "Last Byte Sent/ACK'd") to indicate the chip
    // has fully drained its DMA path.  A/UX's dma_ackdrop at $1004A24E
    // reads `TCR & 0x80` to decide whether to subtract 1 from the
    // bytes-transferred count: if bit 7 is clear, it assumes the last
    // byte is still in flight (not yet ACK'd) and credits N-1 bytes to
    // task.data_sent.  Without this, an SDMA read for 4 KB credits only
    // 4095 bytes, the kernel sees data_sent < data_len, sets SST_MORE,
    // and re-issues for `lba+1 tl-1` — overwriting the just-completed
    // transfer's first block at the same RAM address.  Mac OS doesn't
    // exercise this code path (uses VIA2-based pseudo-DMA), so setting
    // TCR bit 7 is invisible to Mac OS.  The bit is cleared by the next
    // CPU write to TCR (write_uint8 case TCR replaces the register).
    scsi_5380_of(scsi)->reg.tcr |= TCR_LBS;
    // A wrapper EOP means the SCSIDMA engine finished the byte COUNT it was
    // armed with — i.e. ONE scatter-gather segment — NOT necessarily the whole
    // SCSI command.  A SCSI READ streams its full transfer length (tl*blk_sz)
    // across MULTIPLE DMA segments: the real A/UX driver is a state machine
    // (scsisched) that, on each end-of-DMA interrupt, RE-ARMS the next SG
    // segment and KEEPS the bus in data-in (SG_DMA -SI_EOP-> SG_EOP -SI_PHASE->
    // SG_RUN, re-programming chip[$100]=SG[sg_idx].b_addr per segment via
    // scsi_dmatype->scsi_vio->scsi_in).  Command completion (SI_DONE ->
    // SG_NOTIFY) is reached only from SG_RUN; SI_DONE arriving in SG_EOP is an
    // explicit SG_PANIC — i.e. the driver treats "command complete right after
    // a DMA segment" as a hardware fault.
    //
    // Therefore we must NOT fabricate a STATUS phase here on a per-segment EOP.
    // (The earlier code did, which asserted command-complete every segment;
    // that pushed the driver into re-issuing one overlapping READ_6 per segment
    // with sg_idx reset to 0, so every segment re-used SG[0] and the data only
    // landed correctly when the buffer happened to be physically contiguous —
    // the bug behind `bad dir ino 15360` / the $301a00 overrun, and the reason
    // the unfaithful kernel-credit "shim" appeared to be needed.)
    //
    // READ (data_in): the target releases data-in to STATUS only when its data
    // is exhausted, which scsi_pop_data_in_byte already does when buf.size hits
    // 0 (the final segment).  So on a mid-transfer READ segment we leave the
    // bus in data-in; the end_of_dma latch set above makes scsi_update_irq
    // raise the end-of-DMA interrupt (BSR bit 7 + task[$38] bit 5 armed =
    // SI_EOP) that drives the driver to re-arm the next SG segment.  This is
    // the fix that makes the kernel program chip[$100]=SG[sg_idx] per segment
    // itself (faithful scatter-gather), resolving the `bad dir ino 15360` /
    // $301a00 overrun without any CDB-decoding shim on the read path.
    //
    // WRITE (data_out): symmetric to the READ path.  A bus-master write
    // streams its full transfer (tl*blk_sz) into the chip across multiple SG
    // segments; the chip's ODR auto-handshake path accumulates the bytes and
    // self-completes (scsi_command_complete → STATUS, writing buf to disk) only
    // when the buffer is full (buf.size == buf.max, scsi.c ~L1411).  So on a
    // mid-transfer write segment EOP we must NOT force STATUS here: doing so
    // discarded the segment's bytes (buf.size = 0) and made the driver
    // re-issue one overlapping WRITE_6 per SG segment with sg_idx reset — the
    // write-side twin of the old read bug.  The kernel-credit shim then tried
    // to "fix" each re-issue's source address with a contiguous offset, which
    // is WRONG for a scattered source buffer: it read the next segment from
    // (latch + Δlba*blk_sz) instead of the real scattered page and wrote
    // GARBAGE to disk (e.g. WR lba=188800 sourced from $2e4200 instead of the
    // true SG page → the inode block read back as garbage → "bad block").
    //
    // Leaving the bus in data_out (REQ stays asserted in the bus-master path,
    // set by scsi_phase_data_out and never cleared per-byte) lets the driver re-arm
    // each scattered SG segment itself, exactly as the READ path now does.
    // scsi_command_complete fires once, when the last segment fills buf, writing
    // the correctly-sourced bytes to disk.  This removes the write path's
    // dependence on the kernel-credit shim.
    scsi_update_irq(scsi);
}

// Is this chip in pseudo-DMA mode?  The bus paces REQ differently when it is:
// leaving REQ asserted while the buffer still holds data is what keeps A/UX's
// multi-segment reads from stalling after the first segment.
bool scsi_get_mr_dma(const scsi_t *scsi) {
    return scsi && scsi_5380_of(scsi) && (scsi_5380_of(scsi)->reg.mr & MR_DMA) != 0;
}

bool scsi_get_irq_active(const scsi_t *scsi) {
    return scsi && scsi_5380_of(scsi) && scsi_5380_of(scsi)->irq_active;
}

// Enable or disable loopback mode (passive SCSI terminator / test card)
void scsi_set_loopback(scsi_t *scsi, bool enable) {
    scsi->loopback = enable;
}

// Query whether loopback mode is active
bool scsi_get_loopback(scsi_t *scsi) {
    return scsi->loopback;
}

// === Read-only views for the object model ===================================

int scsi_device_type(const scsi_t *scsi, unsigned which) {
    if (!scsi || which > 7)
        return 0;
    return (int)scsi->devices[which].type;
}
bool scsi_device_read_only(const scsi_t *scsi, unsigned which) {
    if (!scsi || which > 7)
        return false;
    return scsi->devices[which].read_only;
}
uint16_t scsi_device_block_size(const scsi_t *scsi, unsigned which) {
    if (!scsi || which > 7)
        return 0;
    return scsi->devices[which].block_size;
}
const char *scsi_device_vendor(const scsi_t *scsi, unsigned which) {
    if (!scsi || which > 7 || scsi->devices[which].type == scsi_dev_none)
        return NULL;
    return (const char *)scsi->devices[which].vendor_id;
}
const char *scsi_device_product(const scsi_t *scsi, unsigned which) {
    if (!scsi || which > 7 || scsi->devices[which].type == scsi_dev_none)
        return NULL;
    return (const char *)scsi->devices[which].product_id;
}
const char *scsi_device_revision(const scsi_t *scsi, unsigned which) {
    if (!scsi || which > 7 || scsi->devices[which].type == scsi_dev_none)
        return NULL;
    return (const char *)scsi->devices[which].revision;
}

// ============================================================================
// Lifecycle: Destructor
// ============================================================================

// Free resources associated with SCSI controller
void scsi_delete(scsi_t *scsi) {
    if (!scsi)
        return;

    // Drop the queued DRQ service event BEFORE anything else.  Its `source` is
    // this scsi_t, and every machine deletes SCSI before the scheduler
    // (the build engine destroys it before the scheduler), so a queued pulse outlives
    // the free below and fires into released memory on the next tick.  The
    // 53C96 destructor has always done this; this one never did.
    scsi_cancel_drq_service(scsi);
    // ...and then everything else the scheduler holds for this bus.  Note the
    // division: scsi_cancel_drq_service is called from LIVE paths too, so it
    // must stay a per-callback remove_event -- scheduler_forget_source also
    // drops the event-type registrations, and a live device that schedules
    // again afterwards trips scheduler_new_cpu_event's "event type not
    // registered" assert.  The primitive is for destructors only.
    if (scsi->sched)
        scheduler_forget_source(scsi->sched, scsi);
    // Tear down per-slot entry objects (never attached to the tree),
    // then the named children, then the top-level node.
    for (int i = 0; i < 8; i++) {
        // Medium nodes first (children of the entry objects), then the
        // entries. Neither is attached to the tree, so cascade does not reach
        // them — free them explicitly here.
        image_bay_unregister(scsi->device_objects[i]);
        if (scsi->device_objects[i]) {
            object_delete(scsi->device_objects[i]);
            scsi->device_objects[i] = NULL;
        }
    }
    object_destroy(&scsi->devices_object);
    if (scsi->bus_object == scsi->object)
        scsi->bus_object = NULL; // a bus that is its own node (scsi_init_bus)
    object_destroy(&scsi->bus_object);
    object_destroy(&scsi->object);
    if (scsi->buf.data) {
        free(scsi->buf.data);
        scsi->buf.data = NULL;
    }
    scsi_5380_t *chip = scsi_5380_of(scsi);
    if (chip) {
        scsi_set_controller(scsi, NULL, NULL);
        free(chip);
    }
    free(scsi);
}

// ============================================================================
// Lifecycle: Checkpointing
// ============================================================================

// Save SCSI controller state to checkpoint
void scsi_checkpoint(scsi_t *restrict scsi, checkpoint_t *checkpoint) {
    if (!scsi || !checkpoint)
        return;

    // One write for the whole plain-data region, the way via_t, scc_t and
    // rtc_t do it: bus signals, the command block, all eight device records
    // and the loopback flag.  Everything below `buf` in struct scsi is a
    // pointer or wiring, set when the machine is built.
    //
    // This used to stop at `devices` and hand-copy eight fields per slot,
    // because an image_t* sat in the middle of the device record.  Moving
    // those pointers out to device_images[] is what lets the block be whole --
    // and what stops fields being forgotten: sense, prevent_removal and
    // default_block_size were all silently dropped by the old loop, so a
    // checkpoint taken between a CHECK CONDITION and the driver's REQUEST
    // SENSE restored as NO SENSE.
    checkpoint_save_prefix(checkpoint, scsi, scsi_t);

    // The medium in each slot is its image node's block, and the
    // description's (a restore hands it back to the slot before this loads).

    // buf is its own case: the metadata is plain data but `data` is a pointer
    // to a variable-length region.  Persist the full staged span
    // [0 .. pos + size) and the read cursor so an in-flight transfer (possibly
    // larger than BUF_LIMIT) round-trips exactly.
    // Fixed width, so a wasm32 file and an x86-64 file agree.
    uint64_t buf_meta[3] = {scsi->buf.max, scsi->buf.size, scsi->buf.pos};
    system_write_checkpoint_data(checkpoint, buf_meta, sizeof buf_meta);
    size_t used = scsi->buf.pos + scsi->buf.size;
    if (used && scsi->buf.data)
        system_write_checkpoint_data(checkpoint, scsi->buf.data, used);

    // The attached 5380, if there is one: its own plain-data block, same shape.
    // Streamed last, as scsi_load reads it.  A machine either has a
    // 5380 or does not, deterministically per model, so the two always agree.
    if (scsi_5380_of(scsi))
        checkpoint_save_prefix(checkpoint, scsi_5380_of(scsi), scsi_5380_t);
}

// === Object-model class descriptors =========================================
//
// `scsi` exposes:
//   - `loopback` (R/W bool) — wraps scsi_get/set_loopback
//   - `bus` named child with `phase` (VK_ENUM), `target`, `initiator`
//   - `devices` indexed children — sparse stable indices = SCSI ID 0..7;
//     each device exposes id, type and other attributes, an `image` child,
//     and eject() / insert()
//
// Empty SCSI IDs are holes in the indexed collection: `count()`
// returns the number of populated slots, `next()` skips empties.
//
// instance_data on the top-level scsi node, the bus child, and the
// devices collection is the scsi_t* itself. Per-device entry objects
// carry a pointer into scsi->device_links[slot] so accessors can
// recover (scsi, slot) in one indirection.

static scsi_t *scsi_self_from(struct object *self) {
    return (scsi_t *)object_data(self);
}

// --- Per-device entry class ------------------------------------------------

static scsi_t *scsi_dev_scsi(struct object *self, unsigned *slot_out) {
    // instance_data is a pointer into scsi->device_links[i]; recover
    // both the controller and the slot index from it.
    scsi_device_link_t *link = (scsi_device_link_t *)object_data(self);
    if (!link) {
        *slot_out = 0;
        return NULL;
    }
    *slot_out = (unsigned)link->slot;
    return link->scsi;
}

static DEF_GETTER(scsi_dev_attr_unit) {
    unsigned slot = 0;
    (void)scsi_dev_scsi(self, &slot);
    return val_int((int)slot);
}

static const char *const SCSI_DEV_TYPE_NAMES[] = {"none", "hd", "cd"};

// What the target is, or for a declared bay with no device in it, what the
// bay takes.
static DEF_GETTER(scsi_dev_attr_type) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    int t = scsi_device_type(scsi, slot);
    if (scsi && slot < 8 && !scsi_device_present(scsi, slot) && scsi->bays[slot].declared)
        t = scsi->bays[slot].cd ? scsi_dev_cdrom : scsi_dev_hd;
    if (t < 0 || t > 2)
        t = 0;
    return val_enum(t, SCSI_DEV_TYPE_NAMES, 3);
}

// The bay's name on its bus, and with the bus's ("" for a target no bay of
// the configuration declares)
static DEF_GETTER(scsi_dev_attr_label) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    return val_str(scsi && slot < 8 ? scsi->bays[slot].label : "");
}
static DEF_GETTER(scsi_dev_attr_position) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    return val_str(scsi && slot < 8 ? scsi->bays[slot].position : "");
}

// A CD-ROM drive's model: its configuration id and Apple's name ("" for
// another device)
static DEF_GETTER(scsi_dev_attr_model) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    const scsi_cd_drive_t *d = scsi && slot < 8 ? scsi->cd_drive[slot] : NULL;
    return val_str(d && d->id ? d->id : "");
}
static DEF_GETTER(scsi_dev_attr_model_name) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    const scsi_cd_drive_t *d = scsi && slot < 8 ? scsi->cd_drive[slot] : NULL;
    return val_str(d && d->name ? d->name : "");
}

static DEF_GETTER(scsi_dev_attr_vendor) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    const char *s = scsi_device_vendor(scsi, slot);
    return val_str(s ? s : "");
}
static DEF_GETTER(scsi_dev_attr_product) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    const char *s = scsi_device_product(scsi, slot);
    return val_str(s ? s : "");
}
static DEF_GETTER(scsi_dev_attr_revision) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    const char *s = scsi_device_revision(scsi, slot);
    return val_str(s ? s : "");
}
static DEF_GETTER(scsi_dev_attr_block_size) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    return val_uint(2, scsi_device_block_size(scsi, slot));
}
static DEF_GETTER(scsi_dev_attr_read_only) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    return val_bool(scsi_device_read_only(scsi, slot));
}
static DEF_GETTER(scsi_dev_attr_present) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    return val_bool(scsi_device_medium_present(scsi, slot));
}

// `eject()` — eject the medium from this device.
// eject(force): `force` pulls a hard disk the guest may be using, as pulling
// its cable would (scripts that test exactly that); the UI never passes it.
static const arg_decl_t scsi_dev_eject_args[] = {
    {.name = "force",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Eject a hard disk even though the machine has started (the guest may crash)",
     .default_doc = "false: a hard disk is not ejected once the machine has started"},
};

static DEF_METHOD(scsi_dev_method_eject) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    if (!scsi)
        return val_err("device[N].eject: scsi controller not available");
    bool force = (argc >= 1 && argv[0].kind == VK_BOOL && argv[0].b);
    const char *busy = !force && scsi_device_medium_present(scsi, slot) && scsi_device_type(scsi, slot) == scsi_dev_hd
                           ? system_hd_eject_refusal()
                           : NULL;
    if (busy)
        return val_err("device[%u].eject: %s", slot, busy);
    int rc = scsi_eject_device(scsi, (int)slot);
    if (rc == -EINVAL)
        return val_err("device[N].eject: invalid SCSI ID %u", slot);
    // The guest has locked the door.  A real eject button would not work
    // either, so neither does this one -- say so rather than lying about
    // having ejected.
    if (rc == -EBUSY)
        return val_err("device[%u].eject: the guest has locked the drive (PREVENT MEDIUM REMOVAL)", slot);
    if (rc == 0)
        out_printf("device[%u].eject: no medium present\n", slot);
    else
        out_printf("device[%u].eject: ejected\n", slot);
    return val_bool(rc != 0);
}

// `insert(path)` — mount an image into this slot, as the kind of device the
// slot already is.
//
// This used to call system_attach_scsi_cdrom() whatever was in the slot, so inserting
// into a hard disk turned it into a read-only SONY CDU-8002 with 2048-byte
// blocks -- a running machine's boot disk, mid-session.
//
// eject() is deliberately type-agnostic (it doubles as "detach this disk", see
// scsi_eject_device), which made the asymmetry easy to hit: eject a hard disk,
// insert the same file back, and it returned as a CD-ROM.  The slot's type
// survives an eject -- scsi_eject_device clears medium_present and the image
// pointer and never the type -- so it is still here to be asked.
static DEF_METHOD(scsi_dev_method_insert) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    if (!scsi)
        return val_err("device[N].insert: scsi controller not available");
    config_t *cfg = system_config();
    if (!cfg)
        return val_err("device[N].insert: emulator not initialised");
    // Slot 7 is the initiator and scsi_add_device asserts against it.  No node
    // for it can exist today -- scsi_devices_get hands out an entry only for a
    // slot that is present, and nothing can populate 7 -- so this is a guard
    // against a future path, not a reachable one, and it costs a comparison.
    if (slot > 6)
        return val_err("device[%u].insert: %u is the initiator slot, expected 0..6", slot, slot);

    // The attach's own result (it used to answer true whatever happened).
    if (scsi_device_type(scsi, slot) == scsi_dev_cdrom)
        return val_bool(system_attach_scsi_cdrom(cfg, scsi, argv[0].s, (int)slot));
    return val_bool(system_hd_attach_on(scsi, argv[0].s, (int)slot) == 0);
}

// `info()` — human-readable summary of the device contents.
static DEF_METHOD(scsi_dev_method_info) {
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    if (!scsi)
        return val_err("device[N].info: scsi controller not available");
    if (!scsi_device_present(scsi, slot)) {
        out_printf("device[%u]: no device present\n", slot);
        return val_bool(false);
    }
    image_t *img = scsi_device_image(scsi, slot);
    if (!img) {
        out_printf("device[%u]: device present, no medium\n", slot);
        return val_bool(true);
    }
    const char *fname = image_get_filename(img);
    uint64_t sz = disk_size(img);
    double size_mb = (double)sz / (1024.0 * 1024.0);
    out_printf("device[%u]: %.1f MB — %s\n", slot, size_mb, fname ? fname : "(unknown)");
    return val_bool(true);
}

static const arg_decl_t scsi_dev_insert_args[] = {
    {.name = "path",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .doc = "Host path or storage URI of the image to mount"},
};

struct object *scsi_device_object(scsi_t *bus, unsigned unit) {
    return bus && unit < 8 ? bus->device_objects[unit] : NULL;
}

// `image` child lookup — return this device's medium node, but only when a
// medium is actually loaded (so device[N].image resolves to nothing on an
// empty/absent device, matching the "no medium" state).
static struct object *scsi_dev_image_lookup(struct object *self, const char *name) {
    (void)name;
    unsigned slot = 0;
    scsi_t *scsi = scsi_dev_scsi(self, &slot);
    if (!scsi || !scsi_device_medium_present(scsi, slot))
        return NULL;
    if (slot >= 8)
        return NULL;
    return image_object_in(self);
}

static const member_t scsi_device_members[] = {
    {.kind = MK_ATTR,
     .name = "unit",
     .doc = "SCSI ID 0-6 this device answers on (7 is the initiator, the Mac itself)",
     .attr = {.type = VK_INT, .get = scsi_dev_attr_unit, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "label",
     .doc = "The bay's name on its bus, as the configuration has it (\"ID 0 · Internal hard disk bay\")",
     .attr = {.type = VK_STRING, .get = scsi_dev_attr_label, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "position",
     .doc = "The bay's name with its bus's (\"Internal SCSI · ID 0 · Internal hard disk bay\")",
     .attr = {.type = VK_STRING, .get = scsi_dev_attr_position, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "type",
     .doc = "What the bay takes, or the target is: \"hd\" or \"cd\" (\"none\" for a target of no bay)",
     .attr = {.type = VK_ENUM, .get = scsi_dev_attr_type, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "model",
     .doc = "A CD-ROM drive's model, as the configuration names it (\"applecd600i\"); \"\" for another device",
     .attr = {.type = VK_STRING, .get = scsi_dev_attr_model, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "model_name",
     .doc = "A CD-ROM drive's product name (\"AppleCD 600i\"); \"\" for another device",
     .attr = {.type = VK_STRING, .get = scsi_dev_attr_model_name, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "vendor",
     .doc = "Vendor field of the INQUIRY response, as the guest's driver sees it",
     .attr = {.type = VK_STRING, .get = scsi_dev_attr_vendor, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "product",
     .doc = "Product field of the INQUIRY response; Apple's drivers match on this to decide what they will mount",
     .attr = {.type = VK_STRING, .get = scsi_dev_attr_product, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "revision",
     .doc = "Revision field of the INQUIRY response",
     .attr = {.type = VK_STRING, .get = scsi_dev_attr_revision, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "block_size",
     .doc = "Bytes per logical block — 512 for a hard disk, 2048 for a CD-ROM",
     .attr = {.type = VK_UINT, .get = scsi_dev_attr_block_size, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "read_only",
     .doc = "True when the device rejects writes (always so for a CD-ROM)",
     .attr = {.type = VK_BOOL, .get = scsi_dev_attr_read_only, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "present",
     .doc = "True when an image is loaded; a CD-ROM slot stays attached with this false after `eject`",
     .attr = {.type = VK_BOOL, .get = scsi_dev_attr_present, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "eject",
     .doc = "Eject the medium; the drive stays on the bus, empty (a CD-ROM or a hard disk alike)",
     .method = {.args = scsi_dev_eject_args, .nargs = 1, .result = VK_BOOL, .fn = scsi_dev_method_eject}},
    {.kind = MK_METHOD,
     .name = "insert",
     .doc = "Put an image in this bay: a hard disk's, or a disc in a CD-ROM drive",
     .method = {.args = scsi_dev_insert_args, .nargs = 1, .result = VK_BOOL, .fn = scsi_dev_method_insert}},
    {.kind = MK_METHOD,
     .name = "info",
     .doc = "Print a human-readable summary of the device contents",
     .method = {.args = NULL, .nargs = 0, .result = VK_BOOL, .fn = scsi_dev_method_info}},
    {.kind = MK_CHILD,
     .name = "image",
     .doc = "The image in this device (present only when loaded)",
     .label = "Image",
     .child = {.cls = &image_class, .lookup = scsi_dev_image_lookup}},
};

const class_desc_t scsi_device_class = {
    .name = "scsi_device",
    .role = "scsi_device",
    .members = scsi_device_members,
    .n_members = sizeof(scsi_device_members) / sizeof(scsi_device_members[0]),
};

// --- bus child class -------------------------------------------------------

static DEF_GETTER(scsi_bus_attr_phase) {
    int p = scsi_get_bus_phase((scsi_t *)object_data(self));
    if (p < 0 || p > 9)
        p = 0;
    return val_enum(p, SCSI_PHASE_NAMES, 10);
}
static DEF_GETTER(scsi_bus_attr_target) {
    return val_int(scsi_get_bus_target((scsi_t *)object_data(self)));
}
static DEF_GETTER(scsi_bus_attr_initiator) {
    return val_int(scsi_get_bus_initiator((scsi_t *)object_data(self)));
}

#define SCSI_BUS_SIGNAL_MEMBERS                                                                                        \
    {                                                                                                                  \
        .kind = MK_ATTR,                                                                                               \
        .name = "phase",                                                                                               \
        .flags = M_CAT_ADVANCED,                                                                                       \
        .doc = "Current bus phase: bus_free, arbitration, selection, reselection, command, data_in, data_out, "        \
               "status, message_in, or message_out",                                                                   \
        .attr = {.type = VK_ENUM, .get = scsi_bus_attr_phase, .set = NULL} \
},                                           \
        {.kind = MK_ATTR,                                                                                              \
         .name = "target",                                                                                             \
         .flags = M_CAT_ADVANCED,                                                                                      \
         .doc = "SCSI ID the current transaction is addressing, or -1 when the bus is free",                           \
         .attr = {.type = VK_INT, .get = scsi_bus_attr_target, .set = NULL}},                                          \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = "initiator", .flags = M_CAT_ADVANCED,                                                 \
        .doc = "SCSI ID that won arbitration, normally 7 (the Mac), or -1 when the bus is free", .attr = {             \
            .type = VK_INT,                                                                                            \
            .get = scsi_bus_attr_initiator,                                                                            \
            .set = NULL                                                                                                \
        }                                                                                                              \
    }

// --- devices collection: indexed children -----------------------------------
//
// Empty SCSI IDs are holes in the indexed collection: `count()`
// returns the number of populated slots, `next()` skips empties.
// Per-entry objects live on the scsi_t (scsi->device_objects[]) and
// are created/destroyed alongside the controller.

static struct object *scsi_devices_get(struct object *self, int index) {
    scsi_t *scsi = (scsi_t *)object_data(self);
    if (!scsi || index < 0 || index > 7)
        return NULL;
    // A target, or a bay of the configuration with nothing in it
    if (!scsi_device_present(scsi, (unsigned)index) && !scsi->bays[index].declared)
        return NULL;
    return scsi->device_objects[index];
}

static const collection_desc_t scsi_devices_collection_entries = {
    .entry = &scsi_device_class, .by_index = {.get = scsi_devices_get, .slots = 8}
};

static const member_t scsi_devices_collection_members[] = {
    OBJ_ENTRIES(&scsi_devices_collection_entries, NULL),
};
static const class_desc_t scsi_devices_collection_class = {
    .name = "scsi_devices",
    .doc = "SCSI devices, by bus ID",
    .members = scsi_devices_collection_members,
    .n_members = 1,
};

// --- top-level scsi class ---------------------------------------------------

static DEF_GETTER(scsi_attr_loopback_get) {
    return val_bool(scsi_get_loopback(scsi_self_from(self)));
}
static DEF_SETTER(scsi_attr_loopback_set) {
    scsi_t *scsi = scsi_self_from(self);
    if (!scsi)
        return val_err("scsi not available");
    scsi_set_loopback(scsi, in.b);
    return val_none();
}

// A bus's attach_hd / attach_cdrom configured a device at `id`: its bay
// (bus.device[id]) joins the description (system_storage_add_bay) and the
// bus's bays, so it stays, empty, when the medium is ejected, and a
// checkpoint rebuilds it.
// Weak: a unit suite of the SCSI layer links no machine, and so no
// description to add a bay to.
bool system_storage_add_bay(struct config *cfg, const char *bay, unsigned type) __attribute__((weak));
void machine_bay_label(const char *bay, char *label, size_t label_len, char *position, size_t position_len)
    __attribute__((weak));

static void scsi_attach_adds_bay(scsi_t *bus, int id, bool cd) {
    if (!bus->bus_object || !system_storage_add_bay || !machine_bay_label)
        return;
    char path[OBJ_PATH_MAX], bay[OBJ_PATH_MAX + 16];
    object_compute_path(bus->bus_object, path, sizeof path);
    snprintf(bay, sizeof bay, "%s.device[%d]", path, id);
    if (!system_storage_add_bay(system_config(), bay, cd ? STORAGE_DEV_CD : STORAGE_DEV_HD) || bus->bays[id].declared)
        return;
    char label[64], position[112];
    machine_bay_label(bay, label, sizeof label, position, sizeof position);
    scsi_declare_bay(bus, id, cd, label, position);
}

// `scsi.attach_hd(path, id)` — attach a hard-disk image at the given SCSI id.
static DEF_METHOD(scsi_method_attach_hd) {
    int64_t id = argv[1].i;
    if (id < 0 || id > 6)
        return val_err("scsi.attach_hd: id must be 0..6");
    // On THIS bus.  `pci_bridge[0].scsi[1].bus.attach_hd` has to reach the
    // second fast/wide channel of an Apple Network Server, not the first one.
    scsi_t *bus = (scsi_t *)object_data(self);
    bool ok = system_hd_attach_on(bus, argv[0].s, (int)id) == 0;
    if (ok && bus)
        scsi_attach_adds_bay(bus, (int)id, false);
    return val_bool(ok);
}

// `scsi.attach_cdrom(path, id)` — attach a CD-ROM image at the given SCSI id.
static DEF_METHOD(scsi_method_attach_cdrom) {
    int64_t id = argv[1].i;
    if (id < 0 || id > 6)
        return val_err("scsi.attach_cdrom: id must be 0..6");
    config_t *cfg = system_config();
    if (!cfg)
        return val_err("scsi.attach_cdrom: emulator not initialised");
    scsi_t *bus = (scsi_t *)object_data(self);
    bool ok = system_attach_scsi_cdrom(cfg, bus, argv[0].s, (int)id);
    if (ok && bus)
        scsi_attach_adds_bay(bus, (int)id, true);
    return val_bool(ok);
}

static const arg_decl_t scsi_attach_args[] = {
    {.name = "path", .kind = VK_STRING, .presentation_flags = VFLAG_PATH, .doc = "Image file path"},
    {.name = "id", .kind = VK_INT, .doc = "SCSI bus index 0..6"},
};

#define SCSI_ATTACH_MEMBERS                                                                                            \
    {                                                                                                                  \
        .kind = MK_ATTR,                                                                                               \
        .name = "loopback",                                                                                            \
        .doc = "Loopback test card / passive terminator",                                                              \
        .flags = 0,                                                                                                    \
        .attr = {.type = VK_BOOL, .get = scsi_attr_loopback_get, .set = scsi_attr_loopback_set} \
},                      \
        {.kind = MK_METHOD,                                                                                            \
         .name = "attach_hd",                                                                                          \
         .examples = EXAMPLES("machine.scsi.bus.attach_hd \"/opfs/images/hd/data.img\" 1"),                            \
         .doc = "Attach a hard-disk image at the given SCSI id",                                                       \
         .method = {.args = scsi_attach_args, .nargs = 2, .result = VK_BOOL, .fn = scsi_method_attach_hd}},            \
    {                                                                                                                  \
        .kind = MK_METHOD, .name = "attach_cdrom",                                                                     \
        .examples = EXAMPLES("machine.scsi.bus.attach_cdrom \"/opfs/images/cd/install.iso\" 3"),                       \
        .doc = "Attach a CD-ROM image at the given SCSI id", .method = {                                               \
            .args = scsi_attach_args,                                                                                  \
            .nargs = 2,                                                                                                \
            .result = VK_BOOL,                                                                                         \
            .fn = scsi_method_attach_cdrom                                                                             \
        }                                                                                                              \
    }

static const member_t scsi_members[] = {SCSI_ATTACH_MEMBERS};

// The SCSI bus's lifecycle: its block, saved and loaded over it as built.
static void scsi_class_life_save(void *self, checkpoint_t *cp) {
    scsi_checkpoint((scsi_t *)self, cp);
}
static void scsi_class_life_load(void *self, checkpoint_t *cp) {
    scsi_load((scsi_t *)self, cp);
}
// The board's /RESET net reaches it (object_life_t.reset)
static void scsi_class_life_reset(void *self) {
    scsi_reset_pin((scsi_t *)self);
}
static const object_life_t scsi_class_life = {
    .save = scsi_class_life_save, .load = scsi_class_life_load, .reset = scsi_class_life_reset};

// The controller's DRQ service, status interrupt and DMA pump, and the
// selection time-out of the bus a single-bus controller is (each saved)
static const event_decl_t scsi_events[] = {
    {"dma_pump",       true },
    {"drq_service",    true },
    {"select_timeout", true },
    {"status_irq",     true },
    {NULL,             false}
};

const class_desc_t scsi_class = {
    .events = scsi_events,
    .life = &scsi_class_life,
    .name = "scsi",
    .members = scsi_members,
    .n_members = sizeof(scsi_members) / sizeof(scsi_members[0]),
    .doc = "SCSI bus controller and its devices",
};

// The NCR 5380's node: the controller, with its bus under it (the disks
// and the verbs that attach them are the bus's).
static const class_desc_t ncr5380_class = {
    .life = &scsi_class_life,
    .name = "ncr5380",
    .role = "scsi_controller",
    .doc = "The NCR 5380 SCSI controller and the bus it drives",
};

// The bus's own node (see the header).
void scsi_set_controller(scsi_t *bus, void *chip, const scsi_controller_ops_t *ops) {
    if (bus) {
        bus->controller = chip;
        bus->controller_ops = ops;
    }
}

void *scsi_controller(const scsi_t *bus) {
    return bus ? bus->controller : NULL;
}

struct object *scsi_bus_object(scsi_t *bus) {
    return bus ? bus->bus_object : NULL;
}

// The bus's members: its signals, the terminator, and the verbs that put a
// disk or a CD-ROM on it.
static const member_t scsi_bus_all_members[] = {SCSI_BUS_SIGNAL_MEMBERS, SCSI_ATTACH_MEMBERS};

// A bus that is its own node (scsi_init_bus: a card's, the card its
// controller) carries the bus's block and takes the board's /RESET; under a
// controller node the bus node presents the controller's data, and the
// controller carries them.
static bool scsi_bus_life_has_block(void *self) {
    const scsi_t *scsi = self;
    return scsi && scsi->object == scsi->bus_object;
}
static void scsi_bus_life_reset(void *self) {
    if (scsi_bus_life_has_block(self))
        scsi_reset_pin((scsi_t *)self);
}
static const object_life_t scsi_bus_life = {.save = scsi_class_life_save,
                                            .load = scsi_class_life_load,
                                            .reset = scsi_bus_life_reset,
                                            .has_block = scsi_bus_life_has_block};

// The selection time-out (saved)
static const event_decl_t scsi_bus_events[] = {
    {"select_timeout", true },
    {NULL,             false}
};

const class_desc_t scsi_bus_class = {
    .events = scsi_bus_events,
    .name = "scsi_bus",
    .role = "scsi_bus",
    .doc = "A SCSI bus: its signals and the targets on it, by ID",
    .members = scsi_bus_all_members,
    .n_members = sizeof(scsi_bus_all_members) / sizeof(scsi_bus_all_members[0]),
    .life = &scsi_bus_life,
};

// The node in the machine's tree (see the header).
struct object *scsi_object(scsi_t *self) {
    return self ? self->object : NULL;
}
