// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// scripts53c8xx.c
// The SCRIPTS instruction engine of the Symbios/LSI 53C8xx I/O processors,
// and the chip lifecycle and interrupt discipline it shares with the
// register file next door.  See sym53c8xx.h for why this is a separate
// translation unit and sym53c825.c for the chip itself.
//
// Reference: Symbios Logic, "PCI-SCSI I/O Processors Programming Guide",
// v2.1, Chapter 6 ("Instruction Set of the I/O Processor").
//
// THE INTERRUPT DISCIPLINE, which is the part a driver spins on.  Three
// registers, and each has a different law:
//
//   ISTAT  is a SUMMARY.  Its DIP and SIP bits are live views of "does
//          DSTAT hold anything" and "does SIST0/SIST1 hold anything", never
//          stored state.  It is the only register a driver may touch while
//          SCRIPTS run, which is exactly why polled drivers read it.
//   DSTAT / SIST0 / SIST1 are CAUSES, and they are READ TO CLEAR.  Leave a
//          bit standing and the driver re-interrupts forever; clear it a
//          moment too early and the cause is lost.
//   IRQ/   follows (causes AND enables).  A MASKED fatal condition still
//          halts SCRIPTS and still sets its status bit — "the SCRIPTS still
//          stop … but the IRQ/ pin is not asserted."  Masking an interrupt
//          on this part does not mean ignoring the event.
//
// And the rule that the DBDMA work paid for once already: STATUS MUST
// CHANGE SYNCHRONOUSLY WITH THE CONTROL WRITE.  A driver writes DSP (or
// DCNTL's START DMA) and immediately polls; if the engine's effect on
// ISTAT/DSTAT lands later, the driver's first `while (running)` loop spins
// forever with nothing to diagnose.

#include "sym53c8xx.h"

#include "checkpoint.h"
#include "config_space.h"
#include "gs_assert.h"
#include "log.h"
#include "memory.h"
#include "pci.h"
#include "scheduler.h"
#include "scsi.h"
#include "system.h"
#include "system_internal.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(sym53c825);

// A SCRIPTS run, from the start to the interrupt that halts it (yields in
// between are part of it): the parent of the bus commands it starts
LOG_EVENT_EX(sym_ev_run, sym53c825, 3, "run", LOG_BEGIN, (.doc = "SCRIPTS run from its start until it halts"),
             "SCRIPTS run ch{channel} from DSP={dsp}", F_U8(channel), F_X32(dsp))
LOG_EVENT_EX(sym_ev_halt, sym53c825, 3, "halt", LOG_END, (.doc = "The interrupt that halted a SCRIPTS run"),
             "halt dstat={dstat} sist0={sist0} sist1={sist1} DSP={dsp}", F_X8(dstat), F_X8(sist0), F_X8(sist1),
             F_X32(dsp))

// Closes the SCRIPTS run's span when the engine has halted
static void log_run_halted(sym53c8xx_t *s);

// ============================================================
// Host-memory access as a bus master
// ============================================================
// The engine fetches instructions and moves data through the host's
// physical address space.  RAM goes through the backing store directly;
// anything else (a table-indirect descriptor pointing at a device register,
// say) takes the bus's slow path.  The CPU MMU is deliberately NOT in the
// path — the same rule DBDMA follows.

//
// And the bridge in between: when the host bridge this chip sits behind is
// reversing its byte lanes for a little-endian client (pci.h), PCI byte n
// of a bus-master transfer is host byte n^7 — the XOR never leaves the
// aligned 8-byte group, so a block inside RAM stays inside RAM.

// Is the bridge in front of this chip reversing its lanes?
static bool lanes_reversed(const sym53c8xx_t *s) {
    return s->dev && s->dev->bus && pci_bus_lane_reverse(s->dev->bus);
}

void sym53c8xx_read_block(sym53c8xx_t *s, uint32_t phys, uint8_t *buf, uint32_t len) {
    config_t *cfg = s->cfg;
    bool rev = lanes_reversed(s);
    if (cfg && cfg->memory_map && phys < memory_ram_size(cfg->memory_map) &&
        len <= memory_ram_size(cfg->memory_map) - phys) {
        const uint8_t *ram = ram_native_pointer(cfg->memory_map, 0);
        if (!rev)
            memcpy(buf, ram + phys, len);
        else
            for (uint32_t i = 0; i < len; i++)
                buf[i] = ram[(phys + i) ^ 7u];
        return;
    }
    for (uint32_t i = 0; i < len; i++)
        buf[i] = memory_read_uint8_slow(rev ? ((phys + i) ^ 7u) : (phys + i));
}

void sym53c8xx_write_block(sym53c8xx_t *s, uint32_t phys, const uint8_t *buf, uint32_t len) {
    config_t *cfg = s->cfg;
    bool rev = lanes_reversed(s);
    if (cfg && cfg->memory_map && phys < memory_ram_size(cfg->memory_map) &&
        len <= memory_ram_size(cfg->memory_map) - phys) {
        uint8_t *ram = ram_native_pointer(cfg->memory_map, 0);
        if (!rev) {
            memory_host_written(ram + phys, len); // bus-master DMA over cached code
            memcpy(ram + phys, buf, len);
        } else {
            // Reversed lanes keep each byte within its aligned doubleword.
            uint32_t lo = phys & ~7u;
            memory_host_written(ram + lo, ((phys + len + 7u) & ~7u) - lo);
            for (uint32_t i = 0; i < len; i++)
                ram[(phys + i) ^ 7u] = buf[i];
        }
        return;
    }
    for (uint32_t i = 0; i < len; i++)
        memory_write_uint8_slow(rev ? ((phys + i) ^ 7u) : (phys + i), buf[i]);
}

// ============================================================
// Interrupts
// ============================================================

void sym53c8xx_update_irq(sym53c8xx_t *s) {
    if (!s)
        return;
    // Enables gate only the PIN, never the latch (see the header comment).
    bool dma = (s->reg[SYM825_DSTAT] & s->reg[SYM825_DIEN]) != 0;
    bool scsi = ((s->reg[SYM825_SIST0] & s->reg[SYM825_SIEN0]) | (s->reg[SYM825_SIST1] & s->reg[SYM825_SIEN1])) != 0;
    // Interrupt-on-the-fly drives the pin too, and it has no enable bit to
    // gate it: the whole point of the instruction is to tell the driver a
    // command finished WITHOUT stopping SCRIPTS, so a model that only
    // latches INTF leaves the driver waiting on an interrupt that a
    // perfectly healthy script already sent.
    bool fly = (s->reg[SYM825_ISTAT] & SYM825_ISTAT_INTF) != 0;
    bool want = (dma || scsi || fly) && !(s->reg[SYM825_DCNTL] & SYM825_DCNTL_IRQD);
    if (want == s->irq)
        return;
    s->irq = want;
    if (!s->dev)
        return;
    if (want)
        pci_assert_irq(s->dev);
    else
        pci_deassert_irq(s->dev);
}

// Which latched causes hold the engine halted.
//
// LSI53C825A TM v3.1 S2.4.13.3: "All DMA interrupts (indicated by the DIP bit in
// Interrupt Status (ISTAT) and one or more bits in DMA Status (DSTAT) being set)
// are fatal."  Every DSTAT bit, single-step included -- DCNTL's SSM description
// spells that case out: "To restart the LSI53C825A after it generates a SCRIPTS
// Step interrupt, read the ISTAT and DSTAT registers to recognize and clear the
// interrupt.  Then set the START DMA bit."
//
// "When the LSI53C825A is operating in Initiator mode, only the Function
// Complete (CMP), Selected (SEL), Reselected (RSL), General Purpose Timer
// Expired (GEN), and Handshake-to-Handshake Timer Expired (HTH) interrupts are
// nonfatal."  Those five latch without stopping SCRIPTS, so they must not hold
// a restart either.
//
// DFE is not a cause at all -- it is a live condition the DSTAT accessor mixes
// in at read time and never stores, so it cannot appear here.
#define SYM825_SIST0_NONFATAL (SYM825_SIST0_CMP | SYM825_SIST0_SEL | SYM825_SIST0_RSL)
#define SYM825_SIST1_NONFATAL (SYM825_SIST1_GEN | SYM825_SIST1_HTH)

static bool fatal_cause_latched(const sym53c8xx_t *s) {
    return s->reg[SYM825_DSTAT] != 0 || (s->reg[SYM825_SIST0] & (uint8_t)~SYM825_SIST0_NONFATAL) != 0 ||
           (s->reg[SYM825_SIST1] & (uint8_t)~SYM825_SIST1_NONFATAL) != 0;
}

void sym53c8xx_raise_dma(sym53c8xx_t *s, uint8_t dstat_bits) {
    s->reg[SYM825_DSTAT] |= dstat_bits;
    // Every DMA cause is fatal (S2.4.13.3), single-step included -- the
    // single-step path stops the engine itself before raising SSI, so this
    // covers the rest.
    s->running = false;
    log_run_halted(s);
    sym53c8xx_update_irq(s);
}

void sym53c8xx_raise_scsi(sym53c8xx_t *s, uint8_t sist0_bits, uint8_t sist1_bits) {
    s->reg[SYM825_SIST0] |= sist0_bits;
    s->reg[SYM825_SIST1] |= sist1_bits;
    // "When the LSI53C825A is operating in Initiator mode, only the Function
    // Complete (CMP), Selected (SEL), Reselected (RSL), General Purpose
    // Timer Expired (GEN), and Handshake-to-Handshake Timer Expired (HTH)
    // interrupts are nonfatal."  Everything else stops SCRIPTS.
    if ((sist0_bits & (uint8_t)~SYM825_SIST0_NONFATAL) || (sist1_bits & (uint8_t)~SYM825_SIST1_NONFATAL))
        s->running = false;
    if (!s->running)
        log_run_halted(s);
    sym53c8xx_update_irq(s);
}

// ============================================================
// Register-file helpers
// ============================================================
// Multi-byte registers are LITTLE-endian within the chip: a register's low
// byte lives at its low offset.  That is a property of the part, not of the
// host bus — the BIG_LIT/ strap governs how DATA lanes are routed on
// transfers, not how the register file is numbered.

static uint32_t reg32(sym53c8xx_t *s, uint32_t off) {
    return RD_LE32(&s->reg[off]);
}

static void set_reg32(sym53c8xx_t *s, uint32_t off, uint32_t v) {
    s->reg[off] = (uint8_t)v;
    s->reg[off + 1] = (uint8_t)(v >> 8);
    s->reg[off + 2] = (uint8_t)(v >> 16);
    s->reg[off + 3] = (uint8_t)(v >> 24);
}

// The 24-bit DMA Byte Counter shares its dword with DCMD, which occupies
// the top byte, so it can only be written through its own mask.
static void set_dbc(sym53c8xx_t *s, uint32_t v) {
    set_reg32(s, SYM825_DBC, (reg32(s, SYM825_DBC) & 0xFF000000u) | (v & 0x00FFFFFFu));
}

// Sign-extend a 24-bit relative displacement.  Used by every relative
// addressing mode in the instruction set, all of which are 24-bit signed.
static int32_t sext24(uint32_t v) {
    return (int32_t)((v & 0x00800000u) ? (v | 0xFF000000u) : (v & 0x00FFFFFFu));
}

// One instruction dword out of host memory.  The chip fetches its program
// in the HOST's byte order, which the BIG_LIT/ strap selects — big-endian
// on the Apple Network Server, little-endian on a PC.  Data payloads need
// no such treatment: a SCSI byte stream lands lowest-address-first either
// way, so Block Move data is a straight byte copy.
static uint32_t fetch32(sym53c8xx_t *s, uint32_t phys) {
    uint8_t b[4];
    sym53c8xx_read_block(s, phys, b, 4);
    if (s->big_endian)
        return RD_BE32(b);
    return RD_LE32(b);
}

// ============================================================
// The message conversation
// ============================================================
// Everything in this block exists because our shared bus/target model
// (scsi.c) answers an external initiator with COMMAND phase the moment
// selection succeeds — it has no MESSAGE OUT for the IDENTIFY, and no
// notion of a negotiation.  MESH solved the identical problem the identical
// way (mesh.c "Sync negotiation"), and doing anything else here would mean
// teaching the shared model about a conversation only two chips have.

// The SYM53C825A's SXFER register (data manual, register 05) tops out at
// offset 16 in its MO4-MO0 table, and the part does Fast SCSI, so 100 ns --
// SDTR period 25 -- is its floor.  Wide part.
//
// This used to echo whatever the initiator offered, unclamped.  AIX asks for
// period 25 / offset 16, exactly the maximum, so the echo happened to be
// right; an initiator asking for more would have been told yes.
static const scsi_msg_caps_t SYM_MSG_CAPS = {.min_period = 25, .max_offset = 16, .wide = true};

static bool msgin_pending(const sym53c8xx_t *s) {
    return scsi_msg_pending(&s->msg);
}

static void msg_session_reset(sym53c8xx_t *s) {
    scsi_msg_reset(&s->msg);
    s->msgin_taken = 0;
    s->msgout_pending = 0;
}

// The script finished its MESSAGE OUT: parse what it said.  Both negotiations
// are ANSWERED rather than rejected, because a fast/wide channel is expected to
// negotiate and a chip that always rejected would be lying about the part.  The
// emulated bus has no timing, so what is modelled is the agreement, not the
// rate it implies.
static void msgout_complete(sym53c8xx_t *s) {
    scsi_msg_result_t r;
    scsi_msg_complete(&s->msg, &SYM_MSG_CAPS, &r);
    if (r.incomplete)
        return; // still arriving; more bytes are coming
    if (r.sdtr) {
        s->sync_period = r.period;
        s->sync_offset = r.offset;
        LOG_OBJ(s->dev->object, 2, "ch%d: SDTR agreed, period=%u offset=%u", s->channel, s->sync_period,
                s->sync_offset);
    }
    if (r.wdtr) {
        s->wide = r.wide ? 1u : 0u;
        LOG_OBJ(s->dev->object, 2, "ch%d: WDTR agreed, %s transfers", s->channel, s->wide ? "16-bit" : "8-bit");
    }
    if (r.rejected)
        LOG_OBJ(s->dev->object, 3, "ch%d: MESSAGE REJECT from initiator", s->channel);
    s->msgout_pending = 0;
}

// The SCSI phase as the INITIATOR sees it, in the chip's own 3-bit
// encoding: the two virtual overlays first, then the shared bus model.
_Static_assert(SYM825_PHASE_DATA_OUT == 0u && SYM825_PHASE_DATA_IN == 1u && SYM825_PHASE_COMMAND == 2u &&
                   SYM825_PHASE_STATUS == 3u && SYM825_PHASE_MSG_OUT == 6u && SYM825_PHASE_MSG_IN == 7u,
               "SYM825_PHASE_* must stay the X3.131 wire encoding that scsi_phase_wire_bits() returns");

static uint8_t chip_phase(sym53c8xx_t *s) {
    if (s->msgout_pending)
        return SYM825_PHASE_MSG_OUT;
    if (msgin_pending(s))
        return SYM825_PHASE_MSG_IN;
    // Below the overlays it is just the wire.  SSTAT1 and SBCL report the
    // MSG/C-D/I-O lines unlatched -- SBCL (register 0B): "these bits are not
    // latched; they are a true representation of what is on the SCSI bus at the
    // time the register is read" -- and the SYM825_PHASE_* codes ARE the wire
    // encoding, so there is nothing to translate.
    return scsi_phase_wire_bits(scsi_get_bus_phase(s->bus));
}

// Publish the live phase where a driver expects to read it: SSTAT1's low
// three bits are the latched phase lines, and SBCL mirrors them.
static void publish_phase(sym53c8xx_t *s) {
    uint8_t p = s->connected ? chip_phase(s) : 0u;
    s->phase = p;
    s->reg[SYM825_SSTAT1] = (uint8_t)((s->reg[SYM825_SSTAT1] & 0xF8u) | p);
    s->reg[SYM825_SBCL] = (uint8_t)((s->reg[SYM825_SBCL] & 0xF8u) | p);
    if (s->connected)
        s->reg[SYM825_ISTAT] |= SYM825_ISTAT_CON;
    else
        s->reg[SYM825_ISTAT] &= (uint8_t)~SYM825_ISTAT_CON;
}

static void disconnect(sym53c8xx_t *s) {
    if (s->connected && s->bus)
        scsi_external_release(s->bus);
    s->connected = false;
    msg_session_reset(s);
    s->sync_period = 0;
    s->sync_offset = 0;
    s->wide = 0;
    // A disconnect the script ASKED for is not unexpected.  The deferred
    // UDC exists for scripts that never wait (Open Firmware's does not, and
    // ends on it — see disconnect_deferred); a script whose Wait Disconnect
    // consumes the same bus-free condition must not also be told the target
    // vanished, or a driver that logs and recovers from UDC treats every
    // successful command as a failure.
    s->disconnect_pending = 0;
    publish_phase(s);
}

// The target let go of the bus on its own.  THIS is how a completed command
// ends, and the shape of it is not obvious from the instruction set at all
// — it is the ROM's own driver that says so.  Its command loop is:
//
//     begin
//       istat 2 and while/if                          \ a SCSI-type cause
//         sist@ to sist
//         sist 400 and if … true eexit then           \ selection time-out
//         sist 4 and if  dcmd@ 98 <> eexit  then      \ UNEXPECTED DISCONNECT
//         …
//       istat 1 and while/if dstat@ to dstat then     \ a DMA-type cause
//     again
//
// There is no exit on the SCRIPTS INT at all.  Every command ends on
// UNEXPECTED DISCONNECT, and success versus failure is decided by WHERE it
// landed: `dcmd@ 98 <>` is false — no error — only when the last opcode
// fetched was $98, the Transfer Control INT that ends the script.  So the
// disconnect must be reported AFTER the script has run to its INT, never at
// the moment the bus goes free; report it early and DCMD still holds the
// Clear-ACK opcode, the driver calls the command failed, and it resets the
// bus and retries forever.
static void disconnect_deferred(sym53c8xx_t *s) {
    if (s->connected && s->bus)
        scsi_external_release(s->bus);
    s->connected = false;
    msg_session_reset(s);
    publish_phase(s);
    s->disconnect_pending = 1;
}

// ============================================================
// Block Move
// ============================================================
// The instruction the whole part exists for.  In initiator mode it waits
// for an unserviced phase, compares the phase the script asked for against
// what the target is presenting, and either moves the bytes or raises a
// PHASE MISMATCH and stops.  That comparison is the single most
// load-bearing behaviour in the instruction set: a driver drives the whole
// transaction by moving one phase at a time and branching on the mismatch.

// Move `count` bytes for `phase`, returning how many actually moved.  A
// short count means the target changed phase mid-transfer, which the
// caller turns into a mismatch.
static uint32_t block_move_bytes(sym53c8xx_t *s, uint8_t phase, uint32_t addr, uint32_t count, bool *sfbr_set) {
    uint8_t buf[512];
    uint32_t moved = 0;
    while (moved < count) {
        uint32_t chunk = count - moved;
        if (chunk > sizeof(buf))
            chunk = sizeof(buf);
        switch (phase) {
        case SYM825_PHASE_COMMAND:
        case SYM825_PHASE_DATA_OUT: {
            sym53c8xx_read_block(s, addr + moved, buf, chunk);
            for (uint32_t i = 0; i < chunk; i++) {
                if (scsi_get_bus_phase(s->bus) != (phase == SYM825_PHASE_COMMAND ? scsi_command : scsi_data_out))
                    return moved + i;
                scsi_push_data_out_byte(s->bus, buf[i]);
            }
            moved += chunk;
            break;
        }
        case SYM825_PHASE_MSG_OUT: {
            // Collected here rather than pushed at the bus: the target
            // side of this conversation is ours (see msgout_complete).
            sym53c8xx_read_block(s, addr + moved, buf, chunk);
            for (uint32_t i = 0; i < chunk; i++) {
                if (!scsi_msg_collect(&s->msg, buf[i]))
                    LOG_OBJ(s->dev->object, 1, "ch%d: message-out overflow (byte $%02X dropped)", s->channel, buf[i]);
            }
            moved += chunk;
            break;
        }
        case SYM825_PHASE_DATA_IN: {
            for (uint32_t i = 0; i < chunk; i++) {
                uint8_t b;
                if (!scsi_pop_data_in_byte(s->bus, &b)) {
                    // The target ran out: a short DATA IN is a phase
                    // change, and the bus model needs telling that the
                    // phase is over before it will advance to STATUS.
                    // The bytes that DID arrive still have to land — a
                    // short transfer is not a discarded one, and the
                    // driver reads the residual count to find out how far
                    // it got.
                    if (i > 0)
                        sym53c8xx_write_block(s, addr + moved, buf, i);
                    scsi_external_data_in_complete(s->bus);
                    return moved + i;
                }
                buf[i] = b;
                if (!*sfbr_set) {
                    s->reg[SYM825_SFBR] = b;
                    *sfbr_set = true;
                }
            }
            sym53c8xx_write_block(s, addr + moved, buf, chunk);
            moved += chunk;
            break;
        }
        case SYM825_PHASE_STATUS: {
            for (uint32_t i = 0; i < chunk; i++) {
                int st = scsi_external_status_byte(s->bus);
                if (st < 0) {
                    if (i > 0)
                        sym53c8xx_write_block(s, addr + moved, buf, i);
                    return moved + i;
                }
                buf[i] = (uint8_t)st;
                if (!*sfbr_set) {
                    s->reg[SYM825_SFBR] = (uint8_t)st;
                    *sfbr_set = true;
                }
            }
            sym53c8xx_write_block(s, addr + moved, buf, chunk);
            moved += chunk;
            break;
        }
        case SYM825_PHASE_MSG_IN: {
            for (uint32_t i = 0; i < chunk; i++) {
                int msg;
                uint8_t queued;
                if (scsi_msg_next(&s->msg, &queued)) {
                    msg = queued;
                } else {
                    msg = scsi_external_message_byte(s->bus);
                    if (msg < 0) {
                        if (i > 0)
                            sym53c8xx_write_block(s, addr + moved, buf, i);
                        return moved + i;
                    }
                    // MESSAGE IN lingers in the bus model until it is
                    // released; once the byte is delivered the target REQs
                    // nothing more, and only a Wait Disconnect (or a Clear
                    // ACK followed by one) ends the connection.
                    s->msgin_taken = 1;
                }
                buf[i] = (uint8_t)msg;
                if (!*sfbr_set) {
                    s->reg[SYM825_SFBR] = (uint8_t)msg;
                    *sfbr_set = true;
                }
            }
            sym53c8xx_write_block(s, addr + moved, buf, chunk);
            moved += chunk;
            break;
        }
        default:
            return moved;
        }
    }
    return moved;
}

static void script_start_event(void *source, uint64_t data);

static void exec_block_move(sym53c8xx_t *s, uint32_t insn, uint32_t dsps) {
    uint8_t want = (uint8_t)((insn >> 24) & 7u);
    uint32_t count = insn & 0x00FFFFFFu;
    uint32_t addr = dsps;

    // Table indirect: both the byte count and the buffer address are
    // fetched from a structure at DSA + a 24-bit signed offset.  This is
    // what lets SCRIPTS execute an operating system's own I/O structures.
    if (insn & (1u << 28)) {
        uint32_t table = reg32(s, SYM825_DSA) + (uint32_t)sext24(dsps);
        count = fetch32(s, table) & 0x00FFFFFFu;
        addr = fetch32(s, table + 4);
    } else if (insn & (1u << 29)) {
        // Indirect: the instruction's address field points at the address.
        addr = fetch32(s, addr);
    }

    if (!s->connected || !s->bus) {
        LOG_OBJ(s->dev->object, 1, "ch%d: Block Move with no connection", s->channel);
        sym53c8xx_raise_dma(s, SYM825_DSTAT_IID);
        return;
    }

    publish_phase(s);
    if (want != s->phase) {
        // PHASE MISMATCH.  The instruction does NOT execute, and DSP is
        // left pointing AT it so the driver can resume after servicing —
        // which is why DSP is rewound here rather than advanced.
        set_dbc(s, count);
        set_reg32(s, SYM825_DNAD, addr);
        set_reg32(s, SYM825_DSP, reg32(s, SYM825_DSP) - 8u);
        LOG_OBJ(s->dev->object, 4, "ch%d: phase mismatch — script wants %u, target presents %u", s->channel, want,
                s->phase);
        sym53c8xx_raise_scsi(s, SYM825_SIST0_MA, 0);
        return;
    }

    // The phase is right but the target may not be asking yet.  X3.131 5.1.5.1,
    // DATA OUT: "the target shall request information by asserting REQ.  The
    // initiator shall drive DB(7-0,P) ... and assert ACK."  REQ leads; an
    // initiator that drives data before it is not handshaking, and a real
    // SCRIPTS processor simply stalls on the handshake until the target asks.
    //
    // This is NOT a phase mismatch -- the script wants what the target is
    // presenting -- so no interrupt is raised.  DSP is rewound to this
    // instruction and the engine yields, exactly as it does after a full
    // instruction quantum, and resumes when guest time has moved on.
    if (want == SYM825_PHASE_DATA_OUT && !scsi_bus_req(s->bus)) {
        set_reg32(s, SYM825_DSP, reg32(s, SYM825_DSP) - 8u);
        s->running = false;
        struct scheduler *sched = s->cfg ? s->cfg->scheduler : NULL;
        if (sched && !s->start_pending) {
            s->start_pending = true;
            scheduler_new_cpu_event(sched, s->ev_script_start, 0, 0, SYM825_YIELD_NS);
        }
        LOG_OBJ(s->dev->object, 4, "ch%d: DATA OUT armed but target not yet asking — waiting for REQ", s->channel);
        return;
    }

    // Level 2 names the host memory each transfer touches.  A bus master that
    // delivers a payload to the wrong page corrupts whatever else lives there,
    // and the only way to see that is to have the address of every move.
    LOG_OBJ(s->dev->object, 4, "ch%d: move phase %u addr $%08X count %u", s->channel, want, addr, count);

    bool sfbr_set = false;
    uint32_t moved = block_move_bytes(s, want, addr, count, &sfbr_set);
    set_dbc(s, count - moved);
    set_reg32(s, SYM825_DNAD, addr + moved);

    if (want == SYM825_PHASE_MSG_OUT && s->msgout_pending)
        msgout_complete(s);
    // A completed DATA IN has to tell the bus model the phase is over, or
    // the target never advances to STATUS.
    if (want == SYM825_PHASE_DATA_IN && moved == count && scsi_get_bus_phase(s->bus) == scsi_data_in)
        scsi_external_data_in_complete(s->bus);
    publish_phase(s);

    if (moved != count) {
        LOG_OBJ(s->dev->object, 4, "ch%d: short Block Move (%u of %u bytes in phase %u)", s->channel, moved, count,
                want);
        sym53c8xx_raise_scsi(s, SYM825_SIST0_MA, 0);
    }
}

// STIME0's low nibble selects the selection/reselection time-out from a
// fixed table: 0 disables it, and 1..15 double from 100 microseconds to
// 1.6 seconds (LSI53C825A TM v3.1, STIME0).  AIX programs $0C — 204.8 ms.
static uint64_t select_timeout_ns(const sym53c8xx_t *s) {
    unsigned sel = s->reg[SYM825_STIME0] & 0x0Fu;
    if (sel == 0)
        return 0;
    return 100000ull << (sel - 1u);
}

// The time-out lands: the cause latches, the pin follows it, and the engine
// HALTS where it stands.  The alternate address is not this instruction's
// error exit; it belongs to the one other thing that can end an arbitration,
// and taking it here runs a handler written for a different accident.
static void select_timeout_event(void *source, uint64_t data) {
    (void)data;
    sym53c8xx_t *s = (sym53c8xx_t *)source;
    if (!s->select_timeout_armed)
        return;
    s->select_timeout_armed = false;
    LOG_OBJ(s->dev->object, 4, "ch%d: select timed out (target %u)", s->channel, s->reg[SYM825_SDID] & 0x0Fu);
    s->connected = false;
    publish_phase(s);
    s->running = false;
    // TWO causes, and the ORDER is what a driver's recovery hangs off.  The
    // time-out is the event and lands first; the disconnect that ends the
    // arbitration is its consequence and is STACKED behind it, surfacing as
    // a fresh interrupt once the first level has been read clear — "it may
    // occur before, at the same time, or stacked after the STO interrupt"
    // (LSI53C825A TM v3.1, SIST0 UDC bit).  AIX's driver only works with
    // this order: the STO handler is the one that fails the probe with "no
    // device", and the trailing UDC handler is the one that resets the bus
    // and resynchronises the SCRIPTS command ring.
    s->reg[SYM825_SIST1] |= SYM825_SIST1_STO;
    s->sist0_stacked |= SYM825_SIST0_UDC;
    sym53c8xx_update_irq(s);
}

// Start the wait.  With no scheduler underneath (the unit suite drives the
// engine directly) there is no time to pass, so the time-out is immediate.
static void sym53c8xx_arm_select_timeout(sym53c8xx_t *s) {
    uint64_t ns = select_timeout_ns(s);
    struct scheduler *sched = s->cfg ? s->cfg->scheduler : NULL;
    if (!sched || ns == 0) {
        select_timeout_event(s, 0);
        return;
    }
    scheduler_new_cpu_event(sched, s->ev_select_timeout, 0, 0, ns);
}

// ============================================================
// I/O instructions
// ============================================================

static void exec_io(sym53c8xx_t *s, uint32_t insn, uint32_t dsps) {
    unsigned opc = (insn >> 27) & 7u;
    uint32_t alt = dsps;
    if (insn & (1u << 26)) // relative alternate address
        alt = reg32(s, SYM825_DSP) + (uint32_t)sext24(dsps);

    switch (opc) {
    case 0: { // Select (initiator mode)
        int target = (int)((insn >> 16) & 0x0Fu);
        // Table indirect: the SCNTL3 configuration, the destination ID and
        // the synchronous offset/period all come from a four-byte entry at
        // DSA + a signed offset, ordered `Config | ID | Offset/period | 00`.
        if (insn & (1u << 25)) {
            uint32_t e = fetch32(s, reg32(s, SYM825_DSA) + (uint32_t)sext24(insn));
            s->reg[SYM825_SCNTL3] = (uint8_t)(e >> 24);
            target = (int)((e >> 16) & 0x0Fu);
            s->reg[SYM825_SXFER] = (uint8_t)(e >> 8);
        }
        s->reg[SYM825_SDID] = (uint8_t)target;
        if (s->connected)
            disconnect(s);
        msg_session_reset(s);
        if (!s->bus || !scsi_external_select(s->bus, target)) {
            // Nobody home.  The chip WAITS — STIME0's programmed period, a
            // fifth of a second as this driver sets it — and only then
            // reports, halting where it stands.
            //
            // It does NOT go to the alternate address.  That field is the
            // script's handler for the other way an arbitration can end:
            // another target — possibly the very one being selected —
            // reselecting the chip first, which leaves a command that was
            // never issued and must be re-queued.  A time-out leaves a
            // command that WAS issued to a target that is not there, and a
            // driver tells the two apart by which interrupt arrives.  Send a
            // time-out to that handler and the driver is told a device it
            // has never seen reselected the bus.
            //
            // The wait is what keeps the retry honest.  Reported instantly,
            // the whole select-fail-report-retry cycle completes INSIDE the
            // driver's own doorbell write — its interrupt handler sees the
            // result of a command it has not finished issuing — and the
            // storm of interrupts that follows never lets the clock tick,
            // so the driver's own timers never expire and nothing ever
            // gives up.  A quarter of a million retries per second is not a
            // slow machine; it is a machine that has stopped.
            //
            // But the engine itself does not stop here.  "Once the SYM53C825A
            // has won arbitration, it fetches the next instruction from the
            // address pointed to by the DSP register.  Therefore, the
            // scripts can move to the next instruction before the selection
            // has completed.  It will continue executing SCRIPTS until a
            // SCRIPT that requires a response from the target is
            // encountered" (SYM53C825A Data Manual v3.0, Select
            // Instruction).  step() parks at that instruction
            // (needs_target).  IBM's OS/2 PowerPC NCR script disables the
            // target's scheduler slot with a Memory Move straight after its
            // SELECT, and relies on it: a model that halted at the SELECT
            // left every absent target's slot armed, so each later doorbell
            // re-selected a dead target ahead of the real command, and the
            // boot deadlocked waiting for a read that was never sent.
            LOG_OBJ(s->dev->object, 4, "ch%d: select %d — arbitrating, no answer yet", s->channel, target);
            s->select_timeout_armed = true;
            sym53c8xx_arm_select_timeout(s);
            return;
        }
        s->connected = true;
        s->target = (uint8_t)target;
        // Select WITH ATN/: the target enters MESSAGE OUT to collect the
        // IDENTIFY.  The shared bus model is already in COMMAND, so the
        // chip presents a virtual MESSAGE OUT until the script delivers it.
        s->msgout_pending = (insn & (1u << 24)) ? 1u : 0u;
        publish_phase(s);
        LOG_OBJ(s->dev->object, 4, "ch%d: selected target %d%s", s->channel, target,
                s->msgout_pending ? " with ATN" : "");
        return;
    }
    case 1: // Wait Disconnect
        disconnect(s);
        return;
    case 2: // Wait Reselect
        // The driver's doorbell decides this instruction: "If the CPU sets
        // the SIGP bit in the ISTAT register, the SYM53C825A will abort the
        // Wait Reselect instruction and fetch the next instruction from" the
        // alternate address.  The jump does NOT clear SIGP: "The instructions
        // at the alternate jump address should check the status of SIGP to
        // determine the cause of the jump", and SIGP is "polled and reset via
        // CTEST2" (SYM53C825A Data Manual v3.0, ISTAT and Wait Reselect).
        // IBM's OS/2 PowerPC NCR script does exactly that -- MOVE CTEST2 TO
        // SFBR, JUMP IF 0x40 -- and took its "unexpected interrupt" exit
        // when the jump had already eaten the bit.
        if (s->reg[SYM825_ISTAT] & SYM825_ISTAT_SIGP) {
            set_reg32(s, SYM825_DSP, alt);
            return;
        }
        // With SIGP clear the part WAITS, and on this bus it waits
        // forever: there are no disconnecting targets to reselect it.  So
        // the engine parks exactly as the chip does — DSP rewound to point
        // AT the instruction, no interrupt, nothing running — and the next
        // write of SIGP re-executes it.
        //
        // Parking is not a detail.  A driver's idle script is a short ring
        // that ends in Wait Reselect and jumps back to its own start; an
        // engine that takes the alternate address unconditionally runs that
        // ring at the speed of the host until the watchdog stops it, and the
        // driver waiting on the interrupt never gets one.
        LOG_OBJ(s->dev->object, 4, "ch%d: Wait Reselect — parked (no SIGP)", s->channel);
        set_reg32(s, SYM825_DSP, reg32(s, SYM825_DSP) - 8u);
        s->waiting_reselect = true;
        s->running = false;
        return;
    case 3: // Set
    case 4: { // Clear
        bool set = (opc == 3);
        if (insn & (1u << 10)) // carry
            s->reg[SYM825_SCNTL1] = (uint8_t)(set ? (s->reg[SYM825_SCNTL1] | 0x04u) : (s->reg[SYM825_SCNTL1] & ~0x04u));
        if (insn & (1u << 9)) // target mode
            s->reg[SYM825_SCNTL0] = (uint8_t)(set ? (s->reg[SYM825_SCNTL0] | SYM825_SCNTL0_TRG)
                                                  : (s->reg[SYM825_SCNTL0] & ~SYM825_SCNTL0_TRG));
        if (insn & (1u << 6)) { // SACK/
            s->reg[SYM825_SOCL] = (uint8_t)(set ? (s->reg[SYM825_SOCL] | 0x40u) : (s->reg[SYM825_SOCL] & ~0x40u));
            // Clearing ACK after the last MESSAGE IN byte is what releases
            // the target: the chip deliberately holds ACK asserted on that
            // final handshake, and the script must clear it explicitly.
            if (!set && s->msgin_taken && !msgin_pending(s))
                disconnect_deferred(s);
        }
        if (insn & (1u << 3)) // SATN/
            s->reg[SYM825_SOCL] = (uint8_t)(set ? (s->reg[SYM825_SOCL] | 0x08u) : (s->reg[SYM825_SOCL] & ~0x08u));
        return;
    }
    default:
        LOG_OBJ(s->dev->object, 1, "ch%d: unimplemented I/O opcode %u", s->channel, opc);
        sym53c8xx_raise_dma(s, SYM825_DSTAT_IID);
        return;
    }
}

// ============================================================
// Read/Write — the register ALU
// ============================================================

static void exec_read_write(sym53c8xx_t *s, uint32_t insn) {
    unsigned opc = (insn >> 27) & 7u; // 5 = move from SFBR, 6 = to SFBR, 7 = RMW
    unsigned op = (insn >> 24) & 7u;
    bool use_sfbr = (insn & (1u << 23)) != 0;
    uint32_t ra = (insn >> 16) & 0x7Fu;
    uint8_t imm = (uint8_t)((insn >> 8) & 0xFFu);
    if (ra >= SYM825_REGS) {
        sym53c8xx_raise_dma(s, SYM825_DSTAT_IID);
        return;
    }
    // The two operands: for opcode 101 the accumulator is SFBR, otherwise
    // it is the addressed register; the second operand is the immediate,
    // or SFBR when the D8 bit says so (which is how two registers are
    // combined without a temporary).
    //
    // Both operands come through the register accessor, so a SCRIPTS read sees
    // exactly what a host read sees.  That is what makes CTEST2 work -- bit 6
    // mirrors ISTAT's SIGP and the read CLEARS it (LSI53C825A TM v3.1), which
    // the programming guide's own abort example relies on (`MOVE CTEST2 TO
    // SFBR ; clear sig_p bit`), and which the AIX and Mac OS dispatchers spend
    // as `MOVE CTEST2 | 0x00 TO CTEST2`.  That one register used to be
    // hand-copied here; every other side effect was simply absent, because the
    // engine indexed s->reg[] straight.
    //
    // SFBR is read raw: it is plain storage with no accessor case, and reading
    // it through one would be a no-op with an extra branch.
    uint8_t acc = (opc == 5) ? s->reg[SYM825_SFBR] : sym53c8xx_reg_read(s, ra);
    uint8_t data = use_sfbr ? s->reg[SYM825_SFBR] : imm;
    bool carry_in = (s->reg[SYM825_SCNTL1] & 0x04u) != 0;
    uint8_t result = acc;
    bool carry_out = carry_in;
    switch (op) {
    case 0: // move data
        result = data;
        break;
    case 1: // shift left through carry
        result = (uint8_t)((acc << 1) | (carry_in ? 1u : 0u));
        carry_out = (acc & 0x80u) != 0;
        break;
    case 2:
        result = (uint8_t)(acc | data);
        break;
    case 3:
        result = (uint8_t)(acc ^ data);
        break;
    case 4:
        result = (uint8_t)(acc & data);
        break;
    case 5: // shift right through carry
        result = (uint8_t)((acc >> 1) | (carry_in ? 0x80u : 0u));
        carry_out = (acc & 0x01u) != 0;
        break;
    case 6: { // add without carry
        unsigned sum = (unsigned)acc + data;
        result = (uint8_t)sum;
        carry_out = sum > 0xFFu;
        break;
    }
    case 7: { // add with carry
        unsigned sum = (unsigned)acc + data + (carry_in ? 1u : 0u);
        result = (uint8_t)sum;
        carry_out = sum > 0xFFu;
        break;
    }
    default:
        break;
    }
    s->reg[SYM825_SCNTL1] = (uint8_t)(carry_out ? (s->reg[SYM825_SCNTL1] | 0x04u) : (s->reg[SYM825_SCNTL1] & ~0x04u));
    // Where the result lands: opcode 110 writes SFBR, 101 and 111 write
    // the addressed register.  SFBR is not writable by the host, but it IS
    // writable from here — which is the documented way to load it.
    if (opc == 6)
        s->reg[SYM825_SFBR] = result;
    else
        sym53c8xx_reg_write(s, ra, result, true);
}

// ============================================================
// Transfer Control
// ============================================================

static void exec_transfer(sym53c8xx_t *s, uint32_t insn, uint32_t dsps) {
    unsigned opc = (insn >> 27) & 7u; // 0 Jump, 1 Call, 2 Return, 3 Interrupt
    uint8_t want = (uint8_t)((insn >> 24) & 7u);
    bool relative = (insn & (1u << 23)) != 0;
    bool carry_test = (insn & (1u << 21)) != 0;
    bool on_the_fly = (insn & (1u << 20)) != 0;
    bool jump_if_true = (insn & (1u << 19)) != 0;
    bool cmp_data = (insn & (1u << 18)) != 0;
    bool cmp_phase = (insn & (1u << 17)) != 0;
    uint8_t mask = (uint8_t)((insn >> 8) & 0xFFu);
    uint8_t value = (uint8_t)(insn & 0xFFu);

    // Bit 19 picks the sense: "If both the Phase Compare and Data Compare
    // bits are set, then both compares must be true to branch on a true
    // condition.  Both compares must be false to branch on a false
    // condition" (SYM53C825A Data Manual v3.0, Transfer Control).  With no
    // compare and no carry test the result is true, so the transfer goes
    // only when bit 19 is set: 0x80080000 is JUMP and 0x80000000 is the NO
    // OP drivers patch in and out (IBM's OS/2 PowerPC NCR script has one
    // right after its doorbell handler).
    bool take;
    if (carry_test) {
        bool carry = (s->reg[SYM825_SCNTL1] & 0x04u) != 0;
        take = (carry == jump_if_true);
    } else if (!cmp_phase && !cmp_data) {
        take = jump_if_true;
    } else {
        bool phase_ok = true, data_ok = true;
        if (cmp_phase) {
            publish_phase(s);
            phase_ok = (s->phase == want);
        }
        if (cmp_data)
            data_ok = (((s->reg[SYM825_SFBR] ^ value) & (uint8_t)~mask) == 0);
        if (jump_if_true)
            take = phase_ok && data_ok;
        else
            take = (!cmp_phase || !phase_ok) && (!cmp_data || !data_ok);
    }

    if (opc == 3) { // Interrupt
        if (!take)
            return;
        set_reg32(s, SYM825_DSPS, dsps);
        if (on_the_fly) {
            // Interrupt-on-the-fly does NOT halt the processor; it sets
            // its own ISTAT bit and execution continues.
            s->reg[SYM825_ISTAT] |= SYM825_ISTAT_INTF;
            sym53c8xx_update_irq(s);
            LOG_OBJ(s->dev->object, 4, "ch%d: INTFLY vector $%08X", s->channel, dsps);
            return;
        }
        LOG_OBJ(s->dev->object, 4, "ch%d: INT vector $%08X", s->channel, dsps);
        sym53c8xx_raise_dma(s, SYM825_DSTAT_SIR);
        return;
    }
    if (opc == 2) { // Return
        if (take)
            set_reg32(s, SYM825_DSP, reg32(s, SYM825_TEMP));
        return;
    }
    if (!take)
        return;
    uint32_t dest = relative ? reg32(s, SYM825_DSP) + (uint32_t)sext24(dsps) : dsps;
    if (opc == 1) // Call: TEMP is the link register, and it is not a stack
        set_reg32(s, SYM825_TEMP, reg32(s, SYM825_DSP));
    set_reg32(s, SYM825_DSP, dest);
}

// ============================================================
// Memory Move, and Load/Store
// ============================================================

// An I/O-space Memory Move.  The one I/O target a script reaches in practice
// is the chip itself, through its own I/O BAR: that is how a script written
// for the 53C810 -- which has no LOAD/STORE -- sets DSA from a per-target
// table (IBM's OS/2 PowerPC NCR driver does it for every queued target).
// Each byte is an ordinary register access, side effects included.  An I/O
// cycle to anything else is not modelled: it reads all ones and writes go
// nowhere, as on a bus where nobody claims the cycle.
static int own_io_register(sym53c8xx_t *s, uint32_t addr) {
    if (!s->dev || !pci_cfg_bar_enabled(s->dev, 0))
        return -1;
    uint32_t base = pci_cfg_bar_base(s->dev, 0);
    uint32_t off = addr - base;
    return off < SYM825_REGS ? (int)off : -1;
}

static void io_read_block(sym53c8xx_t *s, uint32_t addr, uint8_t *buf, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) {
        int r = own_io_register(s, addr + i);
        if (r < 0) {
            LOG_OBJ(s->dev->object, 1, "ch%d: Memory Move from unclaimed I/O $%08X", s->channel, addr + i);
            buf[i] = 0xFF;
        } else {
            buf[i] = sym53c8xx_reg_read(s, (uint32_t)r);
        }
    }
}

static void io_write_block(sym53c8xx_t *s, uint32_t addr, const uint8_t *buf, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) {
        int r = own_io_register(s, addr + i);
        if (r < 0)
            LOG_OBJ(s->dev->object, 1, "ch%d: Memory Move to unclaimed I/O $%08X", s->channel, addr + i);
        else
            sym53c8xx_reg_write(s, (uint32_t)r, buf[i], true);
    }
}

static void exec_memory_move(sym53c8xx_t *s, uint32_t insn, uint32_t src, uint32_t dst) {
    uint32_t count = insn & 0x00FFFFFFu;
    // "Both the source and destination addresses must start with the same
    // address alignment A[1:0].  If the source and destination are not
    // aligned, then an illegal instruction interrupt occurs."
    if ((src & 3u) != (dst & 3u)) {
        LOG_OBJ(s->dev->object, 1, "ch%d: Memory Move alignment mismatch ($%08X -> $%08X)", s->channel, src, dst);
        sym53c8xx_raise_dma(s, SYM825_DSTAT_IID);
        return;
    }
    // DMODE's SIOM/DIOM put the source/destination in PCI I/O space:
    // "This bit is defined as an I/O Memory Enable bit for the source [the
    // destination] address of a Memory Move or Block Move Command"
    // (SYM53C825A Data Manual v3.0, DMODE bits 5 and 4).
    bool src_io = (s->reg[SYM825_DMODE] & 0x20u) != 0;
    bool dst_io = (s->reg[SYM825_DMODE] & 0x10u) != 0;
    uint8_t buf[512];
    while (count) {
        uint32_t chunk = count > sizeof(buf) ? (uint32_t)sizeof(buf) : count;
        if (src_io)
            io_read_block(s, src, buf, chunk);
        else
            sym53c8xx_read_block(s, src, buf, chunk);
        if (dst_io)
            io_write_block(s, dst, buf, chunk);
        else
            sym53c8xx_write_block(s, dst, buf, chunk);
        src += chunk;
        dst += chunk;
        count -= chunk;
    }
}

static void exec_load_store(sym53c8xx_t *s, uint32_t insn, uint32_t dsps) {
    bool load = (insn & (1u << 24)) != 0;
    uint32_t ra = (insn >> 16) & 0x7Fu;
    uint32_t n = insn & 7u;
    uint32_t addr = (insn & (1u << 28)) ? reg32(s, SYM825_DSA) + (uint32_t)sext24(dsps) : dsps;
    // "A maximum of 4 bytes may be moved… the register address and memory
    // address must have the same byte alignment, and the count set such
    // that it does not cross Dword boundaries."
    if (n == 0 || n > 4 || ra + n > SYM825_REGS || (ra & 3u) != (addr & 3u)) {
        LOG_OBJ(s->dev->object, 1, "ch%d: illegal Load/Store (reg $%02X, addr $%08X, %u bytes)", s->channel, ra, addr,
                n);
        sym53c8xx_raise_dma(s, SYM825_DSTAT_IID);
        return;
    }
    // Byte-wise through the accessors rather than a memcpy over s->reg[].  The
    // instruction moves up to four bytes, and each one is an ordinary register
    // access on the part: a LOAD into a register with a write side effect
    // triggers it, and a STORE of DSTAT or SIST0 out to memory reads them
    // read-to-clear, which is the whole point of those registers.  A memcpy
    // over the array had neither.
    uint8_t buf[4];
    if (load) {
        sym53c8xx_read_block(s, addr, buf, n);
        for (uint32_t i = 0; i < n; i++)
            sym53c8xx_reg_write(s, ra + i, buf[i], true);
    } else {
        for (uint32_t i = 0; i < n; i++)
            buf[i] = sym53c8xx_reg_read(s, ra + i);
        sym53c8xx_write_block(s, addr, buf, n);
    }
}

// ============================================================
// The instruction engine
// ============================================================

// Does this instruction need an answer from the target?  While a selection
// is still unanswered (select_timeout_armed) the engine runs everything else
// and waits at the first instruction that does (see the Select case of
// exec_io): a block move, a transfer that compares the phase, or a bus I/O
// instruction other than Set/Clear.
static bool needs_target(uint32_t insn) {
    switch ((insn >> 30) & 3u) {
    case 0: // Block Move
        return true;
    case 1: // I/O (opcode <= 4) or Read/Write
        return ((insn >> 27) & 7u) <= 2u; // Select, Wait Disconnect, Wait Reselect
    case 2: // Transfer Control
        return (insn & (1u << 17)) != 0; // compare phase
    default: // Memory Move, Load/Store
        return false;
    }
}

// Fetch and execute one instruction.  Returns false when the engine
// stopped (an interrupt, a mismatch, an illegal instruction).
static bool step(sym53c8xx_t *s) {
    uint32_t pc = reg32(s, SYM825_DSP);
    uint32_t insn = fetch32(s, pc);
    uint32_t dsps = fetch32(s, pc + 4);
    unsigned type3 = (insn >> 29) & 7u;
    unsigned type2 = (insn >> 30) & 3u;

    // DCMD and DBC hold the instruction's own first dword while it runs —
    // a driver reading them after a halt sees what stopped it.
    set_reg32(s, SYM825_DBC, insn);
    set_reg32(s, SYM825_DSPS, dsps);
    // Memory Move is the one three-dword instruction.
    uint32_t third = (type3 == 6) ? fetch32(s, pc + 8) : 0;
    set_reg32(s, SYM825_DSP, pc + ((type3 == 6) ? 12u : 8u));
    s->insn_count++;
    LOG_OBJ(s->dev->object, 5, "ch%d: $%08X: %08X %08X", s->channel, pc, insn, dsps);

    // A selection nobody has answered yet: this instruction waits for the
    // target, so the engine waits here -- fetched, DSP past it, as the part
    // leaves it -- until the time-out reports.
    if (s->select_timeout_armed && needs_target(insn)) {
        LOG_OBJ(s->dev->object, 4, "ch%d: waiting on the selection at $%08X", s->channel, pc);
        s->running = false;
        return false;
    }

    switch (type2) {
    case 0:
        exec_block_move(s, insn, dsps);
        break;
    case 1:
        if (((insn >> 27) & 7u) <= 4u)
            exec_io(s, insn, dsps);
        else
            exec_read_write(s, insn);
        break;
    case 2:
        exec_transfer(s, insn, dsps);
        break;
    default:
        if (type3 == 6) {
            // TEMP is NOT touched here.  It is the Call/Return link
            // register, and the Network Server's own AIX driver calls a
            // subroutine that patches its own instruction stream with a
            // four-byte Memory Move and then returns: writing the
            // destination address into TEMP sends that Return into the
            // middle of the instruction the move had just patched.  The
            // three-Dword form carries both addresses in the instruction,
            // so it has no need of the register.
            exec_memory_move(s, insn, dsps, third);
        } else {
            exec_load_store(s, insn, dsps);
        }
        break;
    }

    // Single-step mode: one instruction per START, with its own cause.
    if (s->running && (s->reg[SYM825_DCNTL] & SYM825_DCNTL_SSM)) {
        s->running = false;
        sym53c8xx_raise_dma(s, SYM825_DSTAT_SSI);
        return false;
    }
    return s->running;
}

// The engine start/resume event (defined below); the yield path schedules it.

// Run the engine until the script stops it.  Called from the scheduler a
// short time after the driver asks for it — never inside the store that
// asked (see sym53c8xx_start).
static void log_run_halted(sym53c8xx_t *s) {
    if (!s->op_span)
        return;
    log_event_end(&sym_ev_halt, s->dev ? s->dev->object : NULL, s->op_span, (unsigned)s->reg[SYM825_DSTAT],
                  (unsigned)s->reg[SYM825_SIST0], (unsigned)s->reg[SYM825_SIST1],
                  (unsigned)RD_LE32(&s->reg[SYM825_DSP]));
    s->op_span = 0;
    scsi_bus_set_op_span(s->bus, 0);
}

static void sym53c8xx_run(sym53c8xx_t *s) {
    if (!s)
        return;
    if (!s->op_span && log_event_on(&sym_ev_run)) {
        s->op_span = log_event(&sym_ev_run, s->dev ? s->dev->object : NULL, (unsigned)s->channel,
                               (unsigned)RD_LE32(&s->reg[SYM825_DSP]));
        scsi_bus_set_op_span(s->bus, s->op_span);
    }
    s->running = true;
    s->waiting_reselect = false;
    uint32_t budget = SYM825_INSN_BUDGET;
    while (s->running && budget--) {
        if (!step(s))
            break;
    }
    // The target's disconnect, owed since the script cleared ACK on the last
    // MESSAGE IN byte and reported now that DCMD holds the opcode the
    // script stopped on (see disconnect_deferred).
    if (s->disconnect_pending) {
        s->disconnect_pending = 0;
        sym53c8xx_raise_scsi(s, SYM825_SIST0_UDC, 0);
    }
    if (s->running) {
        struct scheduler *sched = s->cfg ? s->cfg->scheduler : NULL;
        if (sched) {
            // Still running after a full quantum.  Not a runaway: the
            // SCRIPTS processor and the host CPU are concurrent on the real
            // part, and AIX's script POLLS its completion mailbox in a
            // LOAD / test / jump-back loop until the CPU's interrupt
            // handler consumes it — which can only happen if guest time
            // passes.  Yield and resume from the same DSP a little later;
            // the start_pending guard coalesces this with any DSP write
            // the driver makes meanwhile, and an ABRT cancels it.
            LOG_OBJ(s->dev->object, 4, "ch%d: SCRIPTS yielding after %u instructions (DSP $%08X)", s->channel,
                    SYM825_INSN_BUDGET, reg32(s, SYM825_DSP));
            s->running = false;
            if (!s->start_pending) {
                s->start_pending = true;
                scheduler_new_cpu_event(sched, s->ev_script_start, 0, 0, SYM825_YIELD_NS);
            }
            return;
        }
        // No scheduler under the engine (the unit suite drives it
        // directly), so there is no time to yield into: a program that
        // never stops gets the chip's own watchdog cause — far better than
        // taking the emulator down with the guest.
        LOG_OBJ(s->dev->object, 0, "ch%d: SCRIPTS ran %u instructions without halting; stopping (DSP $%08X)",
                s->channel, SYM825_INSN_BUDGET, reg32(s, SYM825_DSP));
        s->running = false;
        sym53c8xx_raise_dma(s, SYM825_DSTAT_WTD);
    }
}

// The engine start event: the latency between the driver asking and the
// chip having done it.
static void script_start_event(void *source, uint64_t data) {
    (void)data;
    sym53c8xx_t *s = (sym53c8xx_t *)source;
    s->start_pending = false;
    sym53c8xx_run(s);
}

// A driver asks the engine to run by writing DSP's high byte, by strobing
// DCNTL's START bit, or by ringing SIGP at a parked script.  The chip then
// arbitrates, selects, moves the command out, moves the data, takes status
// and interrupts — all of which takes time, and NONE of which happens
// inside the store that asked for it.
//
// Modelling that as instantaneous is not a harmless simplification, and
// AIX is where it stops being one.  Its driver queues a command under a
// lock and writes DSP; run the whole transaction inside that store and the
// completion interrupt arrives while the lock is still held, so the
// interrupt handler tries to take a lock its own caller owns.  The kernel
// checks for exactly that — `twi 4,r4,0` against the held bit — and the
// machine panics with LED 888 / 102 / 700, a program interrupt.  Open
// Firmware never noticed because it polls with interrupts masked and holds
// no locks.
//
// So the start is a scheduler event a few microseconds out: long enough
// that the caller has left its critical section, short enough to be
// invisible to a polled driver, which simply spins one more time.
void sym53c8xx_start(sym53c8xx_t *s) {
    if (!s)
        return;
    // Clear the START bit: it is a strobe, not a mode.
    s->reg[SYM825_DCNTL] &= (uint8_t)~SYM825_DCNTL_STD;
    struct scheduler *sched = s->cfg ? s->cfg->scheduler : NULL;
    // A chip that is arbitrating is BUSY, and it stays busy for the whole
    // of STIME0's period whatever the driver does.  A start arriving in
    // that window is not a second command running alongside the first —
    // it is ignored, and the driver hears about the selection when the
    // time-out lands.  SIGP is a level and stays set, so a script that
    // parks on Wait Reselect afterwards still sees the doorbell.
    //
    // Running it would be worse than useless: the command in flight and
    // the command just started would share one chip, and the time-out
    // would eventually be reported against whichever NEXUS the driver had
    // most recently written down.
    if (s->select_timeout_armed)
        return;
    // A cause the driver has not read yet holds the engine where it stopped.
    // LSI53C825A TM v3.1, SCSI SCRIPTS mode: "Once an interrupt is generated,
    // the LSI53C825A halts all operations until the interrupt is serviced.
    // Then, the start address of the next SCRIPTS instruction may be written to
    // the DMA SCRIPTS Pointer (DSP) register to restart the automatic fetching
    // and execution of instructions."  Serviced means read: DSTAT/SIST0/SIST1
    // are read-to-clear, and the sample ISR does exactly that before restarting.
    //
    // Without this, a DSP or DCNTL[STD] write arriving before the driver reads
    // the status resumed from whatever DSP held, cause still latched -- the
    // engine ran on past an error nobody had looked at.
    //
    // Only FATAL causes hold it.  The five non-fatal SCSI interrupts latch
    // without stopping SCRIPTS in the first place, so blocking a restart on
    // them would stall a chip that never halted.
    //
    // The budget-yield path does not come through here: it schedules
    // script_start_event directly, because a yield is the same execution
    // continuing rather than the driver restarting after an interrupt.
    if (fatal_cause_latched(s)) {
        LOG_OBJ(s->dev->object, 4, "ch%d: start ignored -- DSTAT $%02X SIST0 $%02X SIST1 $%02X not serviced yet",
                s->channel, s->reg[SYM825_DSTAT], s->reg[SYM825_SIST0], s->reg[SYM825_SIST1]);
        return;
    }
    if (!sched) {
        sym53c8xx_run(s); // no time to pass (the unit suite drives it directly)
        return;
    }
    if (s->start_pending)
        return;
    s->start_pending = true;
    scheduler_new_cpu_event(sched, s->ev_script_start, 0, 0, SYM825_START_LATENCY_NS);
}

// ============================================================
// Lifecycle
// ============================================================

// ISTAT's ABRT bit: the driver has abandoned whatever the chip is doing.
// Any selection still arbitrating is dropped, the engine stops wherever it
// is, and the cause is reported so the driver's recovery has something to
// act on.  The bus is left alone — an abort is not a reset.
void sym53c8xx_abort(sym53c8xx_t *s) {
    if (!s)
        return;
    s->select_timeout_armed = false;
    s->start_pending = false;
    s->waiting_reselect = false;
    s->running = false;
    s->sist0_stacked = 0;
    s->sist1_stacked = 0;
    if (s->cfg && s->cfg->scheduler) {
        remove_event(s->cfg->scheduler, s->ev_select_timeout);
        remove_event(s->cfg->scheduler, s->ev_script_start);
    }
    sym53c8xx_raise_dma(s, SYM825_DSTAT_ABRT);
}

// The driver drove RST/.  Everything in flight on this channel is over:
// the connection, the message conversation, the negotiated transfer
// agreement (a reset target comes back asynchronous and narrow), and any
// selection the chip was still arbitrating for.  The devices on the bus go
// back to their power-on state, and the chip reports what it saw.
void sym53c8xx_bus_reset(sym53c8xx_t *s) {
    if (!s)
        return;
    if (s->bus) {
        if (s->connected)
            scsi_external_release(s->bus);
        // Was scsi_reset_pin(), which reset a 5380 register file -- on a
        // machine that has no 5380.  The wire is all this card can reset.
        scsi_bus_reset(s->bus, "sym53c825 SCRST");
    }
    s->connected = false;
    s->disconnect_pending = 0;
    s->sync_period = 0;
    s->sync_offset = 0;
    s->wide = 0;
    msg_session_reset(s);
    s->select_timeout_armed = false;
    s->start_pending = false;
    s->running = false;
    s->waiting_reselect = false;
    s->sist0_stacked = 0;
    s->sist1_stacked = 0;
    if (s->cfg && s->cfg->scheduler) {
        remove_event(s->cfg->scheduler, s->ev_select_timeout);
        remove_event(s->cfg->scheduler, s->ev_script_start);
    }
    sym53c8xx_raise_scsi(s, SYM825_SIST0_RST, 0);
}

void sym53c8xx_chip_reset(sym53c8xx_t *s) {
    if (!s)
        return;
    // Power-on / SRST.  The SCRIPTS RAM is host memory and survives, as it
    // does on the part; everything else returns to its reset value.
    memset(s->reg, 0, sizeof(s->reg)); // DSTAT/SIST0/SIST1 included
    memset(s->dfifo_n, 0, sizeof(s->dfifo_n));
    memset(s->dfifo_rd, 0, sizeof(s->dfifo_rd));
    // The stacked causes are a second level the part really has -- extra
    // registers behind SIST0/SIST1 with no address of their own -- so they are
    // separate state rather than a duplicate of anything, and clear here.
    s->sist0_stacked = 0;
    s->sist1_stacked = 0;
    s->running = false;
    s->waiting_reselect = false;
    s->connected = false;
    s->target = 0;
    s->phase = SYM825_PHASE_MSG_OUT;
    s->insn_count = 0;
    // A reset abandons an arbitration in progress; the time-out it was
    // waiting for must not land on the reset chip.
    s->select_timeout_armed = false;
    s->start_pending = false;
    if (s->cfg && s->cfg->scheduler) {
        remove_event(s->cfg->scheduler, s->ev_select_timeout);
        remove_event(s->cfg->scheduler, s->ev_script_start);
    }
    // The chip's own SCSI ID.  7 is the initiator convention on every SCSI
    // bus this repository models, and on this board it is what leaves ids
    // 0-6 for the drive bays the backplane wires.
    s->reg[SYM825_SCID] = 7u;
    s->irq = true; // force update_irq to drive the line down
    sym53c8xx_update_irq(s);
}

sym53c8xx_t *sym53c8xx_new(config_t *cfg, int channel) {
    sym53c8xx_t *s = (sym53c8xx_t *)calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->cfg = cfg;
    s->channel = channel;
    // The Apple Network Server straps BIG_LIT/ big-endian (Apple, Network
    // Server Hardware Developer Notes, 1996, §2.9).  A socketed 53C8xx card
    // on some other machine would pass false here.
    // The Apple Network Server does NOT assert BIG_LIT/ — see the endianness
    // note in sym53c825.c, which the ROM settles three separate ways.
    s->big_endian = false;
    // GPIO0 pulled high: the Network Server's presence strap for a fitted
    // fast/wide channel (see sym53c8xx.h).  Discovered by decompiling the
    // ROM's own `check-disabled` at the Open Firmware prompt, after the
    // node came up `status "disabled"` with the chip otherwise perfect.
    s->gpio_strap = 0x01u;
    // The selection time-out is a scheduled event: a checkpoint names it by
    // the chip's object and the event's name.
    if (cfg && cfg->scheduler) {
        s->ev_select_timeout = scheduler_new_event_type(cfg->scheduler, s, "select-timeout", select_timeout_event);
        s->ev_script_start = scheduler_new_event_type(cfg->scheduler, s, "script-start", script_start_event);
    }
    sym53c8xx_chip_reset(s);
    return s;
}

void sym53c8xx_delete(sym53c8xx_t *s) {
    if (!s)
        return;
    // Both events carry `s` as their source, and the card is freed before the
    // scheduler, so either one still queued outlives this free and fires into
    // released memory.  One call drops them whatever their callback, so
    // adding a third event cannot silently reintroduce the leak.
    if (s->cfg)
        scheduler_forget_source(s->cfg->scheduler, s);
    free(s);
}

void sym53c8xx_attach_bus(sym53c8xx_t *s, struct scsi *bus) {
    if (s)
        s->bus = bus;
}

// The consistency pass's invariants over the chip and the scheduler's queue
// (consistency.h): start_pending holds exactly when
// one script-start event is queued, select_timeout_armed exactly when one
// select-timeout event is.  All blocks are one snapshot, so these hold after
// every load if no load tidies.
bool sym53c8xx_queue_consistent(void *ctx, char *why, size_t n) {
    const sym53c8xx_t *s = ctx;
    if (!s || !s->cfg || !s->cfg->scheduler)
        return true;
    int starts = scheduler_count_events(s->cfg->scheduler, s->ev_script_start);
    int timeouts = scheduler_count_events(s->cfg->scheduler, s->ev_select_timeout);
    if (starts == (s->start_pending ? 1 : 0) && timeouts == (s->select_timeout_armed ? 1 : 0))
        return true;
    snprintf(why, n, "%s: start_pending %d with %d script-start events, select_timeout_armed %d with %d select-timeout",
             s->label, s->start_pending, starts, s->select_timeout_armed, timeouts);
    return false;
}

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(sym53c8xx_t, running);

void sym53c8xx_checkpoint_save(sym53c8xx_t *s, checkpoint_t *cp) {
    if (!s || !cp)
        return;
    // One write for the whole plain-data region -- registers, SCRIPTS RAM, the
    // stacked interrupt causes, the message session, the sync/wide agreement,
    // the DMA FIFO lanes and the parked-on-reselect flag.
    //
    // This used to name six members by hand and lost everything else.  See
    // sym53c8xx.h for what sits below the line and why.
    GS_ASSERTF(!s->running, "53C8xx saved with a SCRIPT running");
    checkpoint_save_prefix(cp, s, sym53c8xx_t);
}

bool sym53c8xx_checkpoint_check(checkpoint_t *cp, const char *path, check_facts_t *facts) {
    uint64_t size = 0;
    if (!checkpoint_peek_record_size(cp, &size) || size != (uint64_t)sym53c8xx_t_cp_prefix)
        return false;
    sym53c8xx_t *s = calloc(1, sizeof *s);
    if (!s)
        return false;
    checkpoint_load_prefix(cp, s, sym53c8xx_t);
    bool ok = !checkpoint_has_error(cp);
    check_fact_set(facts, path, "53c8xx.start_pending", s->start_pending ? 1 : 0);
    check_fact_set(facts, path, "53c8xx.select_timeout_armed", s->select_timeout_armed ? 1 : 0);
    free(s);
    return ok;
}

bool sym53c8xx_queue_invariant(const check_facts_t *facts, char *why, size_t why_size) {
    for (int i = 0; i < check_facts_count(facts); i++) {
        const char *name = check_fact_name_at(facts, i);
        const char *path = check_fact_path_at(facts, i);
        const char *event = strcmp(name, "53c8xx.start_pending") == 0          ? "event:script-start"
                            : strcmp(name, "53c8xx.select_timeout_armed") == 0 ? "event:select-timeout"
                                                                               : NULL;
        if (!event)
            continue;
        int64_t want = check_fact_value_at(facts, i);
        int64_t have = check_fact_get(facts, path, event);
        if (have != want) {
            snprintf(why, why_size, "%s: %s %lld with %lld %s event(s) queued", path, name + 7, (long long)want,
                     (long long)have, event + 6);
            return false;
        }
    }
    return true;
}

// Read the block, nothing else: a start pending and a select time-out armed
// come back with their events, which the scheduler's block restores.
void sym53c8xx_checkpoint_restore(sym53c8xx_t *s, checkpoint_t *cp) {
    if (!s || !cp)
        return;
    checkpoint_load_prefix(cp, s, sym53c8xx_t);
}
