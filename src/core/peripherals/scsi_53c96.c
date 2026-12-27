// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// scsi_53c96.c
// NCR 53C96 chip model — see scsi_53c96.h.  Register semantics follow the
// NCR 53C94/95/96 Data Manual ch. 4 (register file) and ch. 5 (command set);
// section references below are to that manual.

#include "scsi_53c96.h"

#include "byte_fifo.h"
#include "checkpoint.h"
#include "log.h"
#include "memory.h"
#include "scheduler.h"
#include "scsi.h"
#include "system.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(ncr53c96, .role = "scsi_controller");

// A sequence command, from its issue to the interrupt that reports it: the
// parent of the bus command it starts
static const char *const ncr96_op_names[] = {"select",        "select_atn", "select_atn_stop", "select_atn3",
                                             "transfer_info", "iccs",       "msg_accepted",    NULL};
LOG_EVENT_EX(ncr96_ev_op, ncr53c96, 3, "op", LOG_BEGIN, (.doc = "A sequence command runs until its interrupt"),
             "{op} dest={dest} dma={dma}", F_ENUM(op, ncr96_op_names), F_U8(dest), F_BOOL(dma))
LOG_EVENT_EX(ncr96_ev_op_end, ncr53c96, 3, "op_end", LOG_END, (.doc = "The interrupt that ended a sequence command"),
             "intr={intr} step={step}", F_X8(intr), F_U8(step))

// Register addresses (A3..A0)
#define R_XFER_LO   0x0 // r: transfer counter / w: transfer count
#define R_XFER_HI   0x1
#define R_FIFO      0x2
#define R_COMMAND   0x3
#define R_STATUS    0x4 // r; w: destination ID
#define R_INTERRUPT 0x5 // r; w: select/reselect time-out
#define R_SEQSTEP   0x6 // r; w: synchronous transfer period
#define R_FIFOFLAGS 0x7 // r; w: synchronous offset
#define R_CONFIG1   0x8
#define R_CLOCKCONV 0x9 // w
#define R_TEST      0xA // w (test mode)
#define R_CONFIG2   0xB
#define R_CONFIG3   0xC
// 0xD and 0xE are NOT registers on this part, and 0xF is one we do not model.
//
// The NCR 53C94/95/96 Data Manual's Appendix A register summary lists the whole
// file: Status 04, Interrupt 05, Sequence Step 06, Config 1 08, Test 0A,
// Config 2 0B, Config 3 0C, and write register 0F.  The AMD Am53C94/96
// datasheet (the second source for the same part) agrees -- its map runs 00-0C
// then jumps to 0F.  There is no Configuration 4 and no transfer-count
// extension: the counter is flatly two bytes, "Writing a zero to this register
// sets a maximum transfer count of 65536 bytes".
//
// Config 4 ($0D) and the counter-high / chip-ID register ($0E) exist only on
// the fast variant, the NCR 53CF96-2, which is the Power Macintosh 8100's
// fast internal-bus controller; the plain NCR 53C96 (the Quadras' "two NCR
// 53C96 ICs") and the AMD Am53C96 inside Curio have no registers there.  This
// model is the plain part on every board, the 8100's fast bus included, so it
// answers $0E with 0 -- right for the plain parts, and what makes Apple's
// driver, which detects the CF96-2 by its chip ID, treat the 8100's fast
// controller as one of them.
//
// 0x0F is real and unmodelled: NCR calls it "Reserve FIFO byte (refer to
// Config 2 Bit 7)", the AMD datasheet calls the same register DALREG, the Data
// Alignment Register, gated by CR2 bit 7 (DAE).  It only matters for initiator
// synchronous data-in landing on a misaligned boundary.  No guest touches it --
// instrumented reads and writes across suite-quadra, q900-checkpoint,
// suite-tnt's pm7500-76-hd and ans-scsi saw 0x0F neither read nor written, and 0x0D neither
// read nor written either.  0x0E IS read (11 times in suite-quadra, once in
// pm7500-76-hd, at raw address 0x0E rather than through decode aliasing); it
// returns 0 from the default case, which is what it did before and what the
// manual tells software to expect of a reserved address.

// Status register bits (Figure 4-2)
#define ST_INT   0x80
#define ST_GE    0x40
#define ST_PE    0x20
#define ST_TC    0x10
#define ST_VGC   0x08
#define ST_PHASE 0x07

// Interrupt register bits (Figure 4-3)
#define IR_SCSI_RST      0x80
#define IR_ILL_CMD       0x40
#define IR_DISCONNECT    0x20
#define IR_BUS_SERVICE   0x10
#define IR_FUNC_COMPLETE 0x08
#define IR_RESELECTED    0x04
#define IR_SEL_ATN       0x02
#define IR_SELECTED      0x01

#define FIFO_DEPTH 16

struct scsi_53c96 {
    // Programmer-visible register file
    uint16_t xfer_count; // write side (reload value)
    uint16_t xfer_counter; // read side (live counter)
    BYTE_FIFO(FIFO_DEPTH) fifo;
    uint8_t command; // last executed command
    uint8_t status;
    uint8_t dest_id;
    uint8_t intr;
    uint8_t timeout; // select/reselect time-out register
    uint8_t seq_step;
    uint8_t sync_period;
    uint8_t sync_offset;
    uint8_t config1;
    uint8_t config2;
    uint8_t config3;
    uint8_t clock_conv;

    bool int_line; // INT output level
    bool sel_enabled; // enable selection/reselection latch

    // Active DMA transfer through the pseudo-DMA aperture
    uint8_t xfer_mode; // XFER_* below
    uint32_t counter_live; // live byte counter (0 write = 65536)
    uint32_t xfer_residual; // bytes held back in the FIFO at INT time (odd = 1)
    uint8_t xfer_int_done; // completion INT already posted for this transfer
    uint8_t msg_skip; // ATN message bytes of a DMA select still to come through the aperture
    // Locked after a hard reset or Reset Chip until a NOP is written: the
    // reset command still sits at the top of the command FIFO (ch. 2, "Chip
    // Reset"), and other commands are not executed
    bool locked;

    // ---- not saved: construction parameters and wiring ----
    struct scheduler *sched;
    uint32_t clock_hz; // chip clock (time-out scaling), the board's
    bool bus_master; // a DMA engine, not the CPU, drains the aperture (no FIFO residual)
    struct scsi *bus; // bus/target model (NULL until attached)
    line_t irq; // the INT output (a computed line: int_line), its receiver the board
    line_t dreq; // DREQ (a computed line: scsi_53c96_dreq), pulled by a DMA engine
    uint32_t op_span; // the sequence command running, for the log (0: none)
};

// Pseudo-DMA transfer modes
#define XFER_IDLE         0
#define XFER_CMD_OUT      1 // CDB continues via the aperture (DMA select)
#define XFER_DATA_IN      2
#define XFER_DATA_OUT     3
#define XFER_DATA_IN_TAIL 4 // a short read's last bytes, in the FIFO; the target has moved on

// Refresh the status-register phase field from the live bus.
//
// STATREG bits 2:0 ARE the MSG/C-D/I-O lines (Figure 4-2), unlatched unless
// Config 2 bit 6 says otherwise, so this is a straight copy of the wire -- no
// 53C96-specific encoding to apply and no table of its own to keep.
//
// `peek` (an inspection) reads the phase without the bus's lazy settle poll;
// status_live computes the register, refresh_phase stores it.
static uint8_t status_live(scsi_53c96_t *c, bool peek) {
    if (!c->bus)
        return c->status;
    int phase = peek ? scsi_get_bus_phase_peek(c->bus) : scsi_get_bus_phase(c->bus);
    return (uint8_t)((c->status & ~ST_PHASE) | scsi_phase_wire_bits(phase));
}

static void refresh_phase(scsi_53c96_t *c) {
    c->status = status_live(c, false);
}

// The SCSI side of an armed DMA data-in, ahead of the drain.
//
// In asynchronous initiator data-in the transfer counter decrements on the
// chip's own ACK, as each byte comes off the SCSI bus into the FIFO, not on
// DACK as the byte leaves it (NCR data manual, "Transfer Counter"; Am53C96
// data sheet, CTCREG); only synchronous data-in counts on DACK.  The target
// is never slower than the 16-byte FIFO lets it be, so the chip runs up to a
// FIFO's worth ahead of whoever drains the DMA side -- the CPU through the
// aperture or a DMA engine alike.  The model keeps the bytes in the target's
// buffer until they are drained; this is how many of them the chip would
// already hold: the counted bytes still to drain, capped by the FIFO depth
// and by what the target has to send.  (No guest in the corpus negotiates
// synchronous transfer on this chip.)
static uint32_t data_in_lead(const scsi_53c96_t *c) {
    if (c->xfer_mode != XFER_DATA_IN || !c->bus)
        return 0;
    uint32_t want = c->counter_live < FIFO_DEPTH ? c->counter_live : FIFO_DEPTH;
    uint32_t n = 0;
    uint8_t b;
    while (n < want && scsi_peek_data_in_byte(c->bus, n, &b))
        n++;
    return n;
}

// The transfer counter as the chip has it: during a DMA data-in, the bytes not
// yet taken off the bus (the drain's count less the FIFO lead).
static uint32_t counter_now(const scsi_53c96_t *c) {
    if (c->xfer_mode != XFER_DATA_IN)
        return c->xfer_counter;
    return c->counter_live - data_in_lead(c);
}

// Status with Terminal Count as the chip has it.  TC is set when the counter
// decrements to zero (Status bit 4) -- during a DMA data-in, when the last
// counted byte has come into the FIFO, which can be up to a FIFO's worth of
// bytes before the drain has moved them.  The PDM ROM's polled pseudo-DMA
// read loop (the 5200/6200 and 9150 ROMs carry it too) depends on it:
// it moves 16 or 8 bytes whenever the FIFO flags say they are there, and
// leaves the loop for its tail drain on INT, on TC, or on a phase change --
// with 1 to 7 bytes left and the counter still running, it would spin.
static uint8_t status_with_tc(const scsi_53c96_t *c, uint8_t status) {
    if (c->xfer_mode == XFER_DATA_IN && counter_now(c) == 0)
        status |= ST_TC;
    return status;
}

// A short DMA read whose remainder fits the FIFO: the target has fewer bytes
// left than the counter, and the chip has taken all of them (data_in_lead).
// On the chip the target has then changed phase (to STATUS), with those bytes
// in the FIFO and the counter at the shortfall.  Make it so: move them into
// the FIFO and let the bus advance, so a driver polling the phase -- the
// ROM's read loop leaves on a phase change -- sees it, then drains the FIFO.
// DREQ stays up while the FIFO holds bytes and the completion interrupt is
// posted when it is empty (tail_drained), as for every read: the model's
// interrupt waits for the drain.
static void post_interrupt(scsi_53c96_t *c, uint8_t bits);
static void fifo_push(scsi_53c96_t *c, uint8_t v);
static uint8_t fifo_pop(scsi_53c96_t *c);
static void data_in_short_tail(scsi_53c96_t *c) {
    if (c->xfer_mode != XFER_DATA_IN || !c->bus)
        return;
    uint32_t left = 0;
    uint8_t b;
    while (left <= FIFO_DEPTH && scsi_peek_data_in_byte(c->bus, left, &b))
        left++;
    if (left == 0 || left > FIFO_DEPTH || left >= c->counter_live)
        return;
    LOG_OBJ(scsi_bus_controller_object(c->bus), 4, "dma-in short tail: %u bytes into the FIFO (counter=%u)", left,
            c->counter_live);
    for (uint32_t i = 0; i < left && scsi_pop_data_in_byte(c->bus, &b); i++)
        fifo_push(c, b);
    c->counter_live -= left;
    c->xfer_counter = (uint16_t)c->counter_live;
    scsi_external_data_in_complete(c->bus);
    refresh_phase(c);
    c->xfer_mode = XFER_DATA_IN_TAIL;
}

// The tail of a short read has been drained (or flushed): the transfer ends
// with the phase-change interrupt.
static void tail_drained(scsi_53c96_t *c) {
    if (c->xfer_mode != XFER_DATA_IN_TAIL || byte_fifo_count(&c->fifo) > 0)
        return;
    c->xfer_mode = XFER_IDLE;
    refresh_phase(c);
    post_interrupt(c, IR_BUS_SERVICE);
}

static void pdma_out_byte(scsi_53c96_t *c, uint8_t value);
static void push_data_out(scsi_53c96_t *c, uint8_t value);
static uint8_t pdma_in_byte(scsi_53c96_t *c);
static uint8_t pdma_in_peek(const scsi_53c96_t *c, unsigned n);
static void pdma_finish(scsi_53c96_t *c);

// Drive the INT output (and Status bit 7 mirror).
static void set_int(scsi_53c96_t *c, bool active) {
    if (active)
        c->status |= ST_INT;
    else
        c->status &= (uint8_t)~ST_INT;
    if (c->int_line != active) {
        c->int_line = active;
        if (c->irq.on_change)
            c->irq.on_change(c->irq.rx, active);
    }
}

// Post an interrupt cause: latch the bits and raise INT.
static void post_interrupt(scsi_53c96_t *c, uint8_t bits) {
    c->intr |= bits;
    if (c->op_span) {
        log_event_end(&ncr96_ev_op_end, scsi_bus_controller_object(c->bus), c->op_span, (unsigned)c->intr,
                      (unsigned)c->seq_step);
        c->op_span = 0;
        scsi_bus_set_op_span(c->bus, 0);
    }
    LOG_OBJ(scsi_bus_controller_object(c->bus), 4, "post int $%02X (intr=$%02X)", bits, c->intr);
    set_int(c, true);
}

// Selection time-out: no target responded to a select sequence.  The bus
// calls this, its parent's class operation, when its select_timeout event
// fires (scsi_bus_arm_select_timeout).  The chip disconnects and raises the
// Disconnect interrupt (ch. 5, select sequences: "if the target does not
// respond within the time-out period").  The select it ends is the one the
// chip's own `command` register names.
static void select_timed_out(void *chip) {
    scsi_53c96_t *c = (scsi_53c96_t *)chip;
    LOG_OBJ(scsi_bus_controller_object(c->bus), 4, "select timeout fires (dest=%u)", c->dest_id);
    c->seq_step = 0; // no progress through the selection algorithm
    post_interrupt(c, IR_DISCONNECT);
}

static const scsi_controller_ops_t ncr53c96_controller_ops = {.select_timed_out = select_timed_out};

// Wait out the selection period, then report.
//
// The wait belongs to the bus -- every controller needs the same one, and
// reporting synchronously inside the driver's own register write is a
// defect.  The period and the reporting stay here, because those are this
// chip's.  Every chip has a bus, an empty one where nothing is cabled (the
// Network Servers' 53C94, the 8100's fast 53CF96), so every select of an
// absent target times out the same way.
static uint64_t select_timeout_ns(scsi_53c96_t *c);

static void arm_select_timeout(scsi_53c96_t *c) {
    scsi_bus_arm_select_timeout(c->bus, select_timeout_ns(c));
}

// Selection time-out in nanoseconds: RV * 8192 * clock-conversion / clock
// (write address 05).  A clock-conversion register value of 0 means 8.
//
// MAY RETURN ZERO, and the caller must handle that: with the timeout register
// still at its reset value the formula is exactly zero, and zero is not a
// legal scheduler delay.  It is left as zero here rather than clamped because
// zero is what the register says, and the decision about what to do with a
// guest that asked for no timeout belongs at the call site.
static uint64_t select_timeout_ns(scsi_53c96_t *c) {
    uint32_t ccf = c->clock_conv & 7 ? (c->clock_conv & 7) : 8;
    uint64_t ticks = (uint64_t)c->timeout * 8192ull * ccf;
    if (c->clock_hz == 0)
        return 250000000ull; // defensive: ANSI-standard 250 ms
    return ticks * 1000000000ull / c->clock_hz;
}

// The ring itself is byte_fifo.h's; what is 53C96-specific is what happens at
// the ends, and both ends are specified.  Manual ch. 4, FIFO Register
// (read/write address 02): "The bottom FIFO element and the FIFO flags are
// initialized to zero during hardware reset, software reset chip and the
// beginning of bus initiated selection or reselection.  The contents of the
// rest of the FIFO are not changed by any reset, but when the flags are zero,
// successive FIFO reads will access the bottom register."
static void fifo_flush(scsi_53c96_t *c) {
    byte_fifo_clear(&c->fifo);
    c->fifo.buf[0] = 0; // the bottom element, zeroed with the flags
}

static void fifo_push(scsi_53c96_t *c, uint8_t v) {
    if (!byte_fifo_push(&c->fifo, v))
        c->status |= ST_GE; // top of FIFO overwritten (gross error)
}

static uint8_t fifo_pop(scsi_53c96_t *c) {
    uint8_t v;
    if (!byte_fifo_pop(&c->fifo, &v))
        return c->fifo.buf[c->fifo.rd]; // flags zero: reads access the bottom register
    return v;
}

// Chip reset: same effect as hardware reset (ch. 2 "Chip Reset", ch. 4).
// Config 1's mode bits, Config 2 and Config 3 clear; Config 1's My Bus ID
// (bits 2-0) "is not changed by any reset" (Config 1 register description,
// data manual p. 33); the clock conversion factor returns to 2, the
// synchronous period to 5; time-out, transfer count and destination ID
// survive.  The chip then stays locked until a NOP is written.
static void chip_reset(scsi_53c96_t *c) {
    fifo_flush(c);
    c->status = 0;
    c->intr = 0;
    c->seq_step = 0;
    c->sync_period = 5; // defaults to 5 after reset (write addr 06)
    c->sync_offset = 0; // cleared by reset (write addr 07)
    c->config1 &= 0x07; // My Bus ID survives every reset; the mode bits clear
    c->config2 = 0;
    c->config3 = 0;
    c->clock_conv = 2; // reset value of the clock conversion factor
    c->locked = true; // until a NOP
    c->sel_enabled = false;
    c->xfer_mode = XFER_IDLE;
    if (c->bus)
        scsi_external_release(c->bus);
    set_int(c, false);
    scsi_bus_cancel_select_timeout(c->bus);
}

void scsi_53c96_reset(scsi_53c96_t *c) {
    if (!c)
        return;
    chip_reset(c);
}

// Execute a command that fell to the bottom of the command register.
static void execute_command(scsi_53c96_t *c, uint8_t cmd) {
    uint8_t code = cmd & 0x7F;
    bool dma = (cmd & 0x80) != 0;
    LOG_OBJ(scsi_bus_controller_object(c->bus), 4, "53C96 command $%02X (dest=%u)", cmd, c->dest_id);
    if (log_event_on(&ncr96_ev_op)) {
        int op = code == 0x41   ? 0
                 : code == 0x42 ? 1
                 : code == 0x43 ? 2
                 : code == 0x46 ? 3
                 : code == 0x10 ? 4
                 : code == 0x11 ? 5
                 : code == 0x12 ? 6
                                : -1;
        if (op >= 0) {
            c->op_span = log_event(&ncr96_ev_op, scsi_bus_controller_object(c->bus), (unsigned)op, (unsigned)c->dest_id,
                                   (int)dma);
            scsi_bus_set_op_span(c->bus, c->op_span);
        }
    }

    // After a reset the chip executes nothing but a NOP (which unlocks it) and
    // another Reset Chip
    if (c->locked && code != 0x00 && code != 0x02) {
        LOG_OBJ(scsi_bus_controller_object(c->bus), 1, "53C96 command $%02X ignored: chip locked until a NOP", cmd);
        return;
    }

    switch (code) {
    case 0x00: // NOP
        c->locked = false;
        if (dma) {
            c->xfer_counter = c->xfer_count; // DMA NOP loads the counter
            c->status &= (uint8_t)~ST_TC; // loading clears terminal count
        }
        break;
    case 0x01: // Flush FIFO
        // Clears the FIFO only: "initializes the FIFO to the empty condition
        // by resetting the FIFO flags" (ch. 5, Flush FIFO). [D]  It must NOT
        // abandon a paused DMA-select sequence: the System 7.1 HD driver
        // flushes the FIFO between the DMA select and pushing the CDB through
        // the pseudo-DMA aperture; clearing xfer_mode here dropped those CDB
        // bytes, the target never left COMMAND phase, and every SCSI Manager
        // READ(10) timed out (ioErr) after the "Welcome" splash.
        fifo_flush(c);
        tail_drained(c);
        break;
    case 0x02: // Reset chip
        chip_reset(c);
        break;
    case 0x03: // Reset SCSI bus
        c->xfer_mode = XFER_IDLE;
        if (c->bus) {
            scsi_external_release(c->bus);
            // Every target on the wire goes back to its power-on state; this
            // chip's own state is the two lines around it.
            scsi_bus_reset(c->bus, "ncr53c96 reset command");
        }
        // Interrupt only when reset reporting is enabled (Config 1 bit 6 = 0).
        if (!(c->config1 & 0x40))
            post_interrupt(c, IR_SCSI_RST);
        break;
    case 0x41: // Select without ATN
    case 0x42: // Select with ATN
    case 0x43: // Select with ATN and stop
    case 0x46: // Select with ATN3
    {
        if (!c->bus || !scsi_external_select(c->bus, c->dest_id)) {
            // No device at the destination ID: wait out the period the driver
            // programmed, then report.  The wait itself is the bus's (every
            // controller needs the same one); the period and what gets
            // reported are this chip's.  The zero-period case -- MkLinux DR3
            // selects before programming address 05 -- is handled there.
            arm_select_timeout(c);
            break;
        }
        // A target answered; nothing is owed.
        scsi_bus_cancel_select_timeout(c->bus);
        // Message byte(s) first for the ATN variants (IDENTIFY etc.) —
        // informational to the target model; consumed from the FIFO.
        int msg_bytes = (code == 0x41) ? 0 : (code == 0x46) ? 3 : 1;
        int i = 0;
        for (; i < msg_bytes && byte_fifo_count(&c->fifo) > 0; i++)
            (void)fifo_pop(c);
        // A DMA select takes its message byte(s) through the DMA channel
        // too, ahead of the CDB: Linux's esp_scsi loads IDENTIFY + CDB into
        // its DMA buffer and issues Select with ATN | DMA with an empty
        // FIFO.  The bytes still owed are message-out, not command.
        c->msg_skip = (uint8_t)(msg_bytes - i);
        if (code == 0x43) {
            // Select-with-ATN-and-stop: halt after the message byte.
            c->seq_step = 1;
            refresh_phase(c);
            post_interrupt(c, IR_FUNC_COMPLETE | IR_BUS_SERVICE);
            break;
        }
        // CDB from the FIFO; scsi_run_cmd dispatches on the full CDB and moves
        // the bus out of COMMAND phase.
        while (byte_fifo_count(&c->fifo) > 0 && scsi_get_bus_phase(c->bus) == scsi_command)
            scsi_push_data_out_byte(c->bus, fifo_pop(c));
        if (scsi_get_bus_phase(c->bus) != scsi_command) {
            c->seq_step = 4; // completed the whole select sequence
            if (dma) {
                c->counter_live = c->xfer_count ? c->xfer_count : 65536u;
                c->xfer_counter = (uint16_t)c->counter_live;
                c->status &= (uint8_t)~ST_TC;
            }
            refresh_phase(c);
            post_interrupt(c, IR_FUNC_COMPLETE | IR_BUS_SERVICE);
        } else {
            // Target selected, now in command phase, but the CDB has not
            // been supplied yet (the boot ROM flushes the FIFO before the
            // DMA select and feeds the CDB through the FIFO register /
            // pseudo-DMA port afterward).  Arm the command aperture at
            // sequence step 2.
            c->seq_step = 2;
            c->xfer_mode = XFER_CMD_OUT;
            refresh_phase(c);
            // A DMA select is still *executing* here: the chip has won the
            // bus and the target has entered the phase the sequence expects,
            // so it raises DREQ for the remaining command bytes and stays
            // silent.  An interrupt at this point means "selected, but the
            // target went somewhere unexpected", and SCSI Manager 4.3's
            // DoSelect reacts by clearing its NeedCmdSent flag — after which
            // DoCommand refuses to send the CDB at all (HALc96.a DoSelect
            // @waitLoop / @doneWithSel).  Non-DMA selects have no DREQ to
            // wait on, so they still get the interrupt.
            if (!dma)
                post_interrupt(c, IR_FUNC_COMPLETE | IR_BUS_SERVICE);
        }
        break;
    }
    case 0x40: // Reselect sequence (target role — not modeled)
        post_interrupt(c, IR_ILL_CMD);
        break;
    case 0x10: // Transfer information
    case 0x11: // Initiator command complete sequence
    case 0x12: // Message accepted
        // An initiator command needs a connected target: issued while the
        // chip is disconnected (bus free -- always so on an empty bus) it is
        // an illegal command, which is what a driver probing an empty chain
        // sees.
        if (!c->bus || scsi_get_bus_phase(c->bus) == scsi_bus_free) {
            post_interrupt(c, IR_ILL_CMD);
            break;
        }
        if (code == 0x10) {
            int ph = scsi_get_bus_phase(c->bus);
            if (dma) {
                c->counter_live = c->xfer_count ? c->xfer_count : 65536u;
                c->xfer_counter = (uint16_t)c->counter_live;
                c->status &= (uint8_t)~ST_TC;
            }
            if (ph == scsi_data_in) {
                if (dma) {
                    // DMA read: arm the transfer and let the drain (the CPU
                    // through the aperture, or a DMA engine) pull the counted
                    // bytes.  DRQ is asserted.  Terminal Count is not set
                    // here: it follows the chip's counter, which runs ahead
                    // of the drain by the bytes already in the FIFO
                    // (data_in_lead, status_with_tc), so a transfer of up to
                    // 16 bytes reports it at once and a longer one when its
                    // last 16 are in the FIFO.  The completion interrupt is
                    // posted from pdma_in_byte when the counter reaches the
                    // FIFO residual: the 53C96 reserves the trailing odd byte
                    // in its FIFO, so for an odd-length transfer the completion
                    // interrupt fires once the CPU has drained (count-1) bytes
                    // through the aperture, and the driver then reads that last
                    // byte from the FIFO register.  For an even count the
                    // residual is 0 and the interrupt fires when the whole
                    // count has drained.  BOTH ROM drain shapes rely on this:
                    // the fixed 8-word chunk loop uses even counts, while the
                    // Duff's-device blind drain reads (count-1) words then waits
                    // for this interrupt before pulling the odd byte.
                    c->xfer_mode = XFER_DATA_IN;
                    // A DMA engine moves every byte through DREQ/DACK; only a
                    // CPU draining words leaves an odd byte for the FIFO.
                    c->xfer_residual = c->bus_master ? 0 : (c->counter_live & 1u);
                    c->xfer_int_done = 0;
                    data_in_short_tail(c);
                } else {
                    uint8_t b;
                    if (scsi_pop_data_in_byte(c->bus, &b))
                        fifo_push(c, b);
                    scsi_external_data_in_complete(c->bus);
                    refresh_phase(c);
                    post_interrupt(c, IR_BUS_SERVICE);
                }
            } else if (ph == scsi_data_out) {
                if (dma) {
                    c->xfer_mode = XFER_DATA_OUT; // aperture writes push the payload
                    // Anything the driver preloaded into the FIFO belongs to
                    // THIS transfer and goes out first.  The FIFO is the
                    // chip's datapath, not a side buffer.  It is NOT counted
                    // against the transfer counter: the driver already took
                    // it off the count before writing it.
                    while (byte_fifo_count(&c->fifo) > 0 && scsi_get_bus_phase(c->bus) == scsi_data_out)
                        push_data_out(c, fifo_pop(c));
                    // A preload that was the whole payload ends the transfer
                    // here: no aperture write will come to finish it
                    if (scsi_get_bus_phase(c->bus) != scsi_data_out)
                        pdma_finish(c);
                } else {
                    while (byte_fifo_count(&c->fifo) > 0 && scsi_get_bus_phase(c->bus) == scsi_data_out)
                        push_data_out(c, fifo_pop(c));
                    refresh_phase(c);
                    post_interrupt(c, IR_BUS_SERVICE);
                }
            } else if (ph == scsi_status) {
                int st = scsi_external_status_byte(c->bus);
                if (st >= 0)
                    fifo_push(c, (uint8_t)st);
                refresh_phase(c);
                post_interrupt(c, IR_BUS_SERVICE);
            } else if (ph == scsi_message_in) {
                int msg = scsi_external_message_byte(c->bus);
                if (msg >= 0)
                    fifo_push(c, (uint8_t)msg);
                refresh_phase(c);
                post_interrupt(c, IR_FUNC_COMPLETE);
            } else if (ph == scsi_command) {
                // The System's SCSI Manager selects without ATN/CDB and then
                // issues a separate Transfer Information to feed the command
                // block.  In DMA mode the CDB streams through the aperture; in
                // non-DMA mode the driver pre-loads the CDB into the FIFO, so
                // drain it to the target here and report completion once the
                // target advances out of command phase.
                if (dma) {
                    c->xfer_mode = XFER_CMD_OUT;
                } else {
                    while (byte_fifo_count(&c->fifo) > 0 && scsi_get_bus_phase(c->bus) == scsi_command)
                        scsi_push_data_out_byte(c->bus, fifo_pop(c));
                    refresh_phase(c);
                    post_interrupt(c, IR_FUNC_COMPLETE | IR_BUS_SERVICE);
                }
            } else {
                LOG_OBJ(scsi_bus_controller_object(c->bus), 2, "53C96 transfer info in unhandled phase %d", ph);
                post_interrupt(c, IR_ILL_CMD);
            }
        } else if (code == 0x11) {
            // ICCS: status byte then COMMAND COMPLETE message into the FIFO.
            int st = scsi_external_status_byte(c->bus);
            int msg = (st >= 0) ? scsi_external_message_byte(c->bus) : -1;
            if (st >= 0)
                fifo_push(c, (uint8_t)st);
            if (msg >= 0)
                fifo_push(c, (uint8_t)msg);
            refresh_phase(c);
            post_interrupt(c, IR_FUNC_COMPLETE);
        } else { // 0x12: message accepted → target disconnects
            scsi_external_release(c->bus);
            refresh_phase(c);
            post_interrupt(c, IR_DISCONNECT);
        }
        break;
    case 0x44: // Enable selection/reselection
        c->sel_enabled = true;
        break;
    case 0x45: // Disable selection/reselection
        c->sel_enabled = false;
        post_interrupt(c, IR_FUNC_COMPLETE);
        break;
    case 0x1A: // Set ATN
    case 0x1B: // Reset ATN
        break; // wire-level; no observable effect without a bus
    default:
        // Commands from a mode group the chip is not in raise the
        // illegal-command interrupt.
        post_interrupt(c, IR_ILL_CMD);
        LOG_OBJ(scsi_bus_controller_object(c->bus), 2, "53C96 illegal/unimplemented command $%02X", cmd);
        break;
    }
}

// Register-read body (traced by the public wrapper below): the guest's read,
// or an inspection's (`peek`), which returns the same value but pops no FIFO
// or pseudo-DMA byte, stores no refreshed phase and leaves the interrupt
// register's INT/latch/sequence-step clears undone.
static uint8_t reg_read_body(scsi_53c96_t *c, uint32_t reg, bool peek) {
    switch (reg & 0xF) {
    case R_XFER_LO:
        return (uint8_t)counter_now(c);
    case R_XFER_HI:
        return (uint8_t)(counter_now(c) >> 8);
    case R_FIFO:
        // During an active pseudo-DMA read the chip's FIFO holds the transfer
        // data, so a FIFO-register read pulls the next payload byte (and
        // advances the DMA counter).  Once the counted part has drained, the
        // trailing odd byte of an odd-length transfer is in the FIFO proper
        // (pdma_in_byte moves it there with the completion interrupt), and
        // the ROM's read of it here takes the FIFO path below.
        if (c->xfer_mode == XFER_DATA_IN)
            return peek ? pdma_in_peek(c, 0) : pdma_in_byte(c);
        // A pop with the flags zero reads the bottom register, the same
        // element a successful pop returns.
        if (peek)
            return c->fifo.buf[c->fifo.rd];
        {
            uint8_t v = fifo_pop(c);
            tail_drained(c);
            return v;
        }
    case R_COMMAND:
        return c->command;
    case R_STATUS:
        // The status register's low three bits are combinational from the live
        // bus phase lines (/MSG //C/D /I/O), so a driver that polls status in a
        // tight loop — as the System's SCSI Manager does while waiting for the
        // target to enter COMMAND phase after a select — sees the phase change
        // without issuing another chip command.  Refresh from the bus on read.
        if (peek)
            return status_with_tc(c, status_live(c, true));
        refresh_phase(c);
        c->status = status_with_tc(c, c->status);
        return c->status;
    case R_INTERRUPT: {
        // Reading the interrupt register releases INT and clears the
        // status latches + sequence step (ch. 4, interrupt register).
        uint8_t v = c->intr;
        if (c->int_line && !peek) {
            c->intr = 0;
            c->seq_step = 0;
            c->status &= (uint8_t) ~(ST_GE | ST_PE | ST_VGC);
            set_int(c, false);
        }
        return v;
    }
    case R_SEQSTEP:
        return (uint8_t)(c->seq_step | 0x08); // SOM idle (active-low, not at max)
    case R_FIFOFLAGS: {
        // Bytes in the FIFO: while a DMA read is armed, the bytes the chip
        // has taken off the bus ahead of the drain (data_in_lead), else the
        // command/status FIFO count.  Upper 3 bits duplicate seq step.
        uint32_t avail = (c->xfer_mode == XFER_DATA_IN) ? data_in_lead(c) : byte_fifo_count(&c->fifo);
        return (uint8_t)(((c->seq_step & 7) << 5) | (avail & 0x1F));
    }
    case R_CONFIG1:
        return c->config1;
    case R_CONFIG2:
        return c->config2;
    case R_CONFIG3:
        return c->config3;
    default:
        return 0;
    }
}

uint8_t scsi_53c96_read(scsi_53c96_t *c, uint32_t reg) {
    if (!c)
        return 0;
    uint8_t v = reg_read_body(c, reg, false);
    LOG_OBJ(scsi_bus_controller_object(c->bus), 5, "rd reg %X -> %02X", reg & 0xF, v);
    return v;
}

uint8_t scsi_53c96_peek(scsi_53c96_t *c, uint32_t reg) {
    return c ? reg_read_body(c, reg, true) : 0;
}

void scsi_53c96_write(scsi_53c96_t *c, uint32_t reg, uint8_t value) {
    if (!c)
        return;
    LOG_OBJ(scsi_bus_controller_object(c->bus), 5, "wr reg %X = %02X", reg & 0xF, value);
    switch (reg & 0xF) {
    case R_XFER_LO:
        c->xfer_count = (uint16_t)((c->xfer_count & 0xFF00) | value);
        break;
    case R_XFER_HI:
        c->xfer_count = (uint16_t)((c->xfer_count & 0x00FF) | ((uint16_t)value << 8));
        break;
    case R_FIFO:
        if (c->xfer_mode == XFER_CMD_OUT && c->bus) {
            // A select sequence is paused awaiting CDB bytes: FIFO writes
            // feed the command phase directly (the ROM pushes the CDB
            // prefix here, then the tail via the pseudo-DMA port).
            pdma_out_byte(c, value);
            break;
        }
        fifo_push(c, value);
        break;
    case R_COMMAND:
        // Two-deep in hardware; immediate execution suffices while every
        // implemented command completes synchronously or via one event.
        c->command = value;
        execute_command(c, value);
        break;
    case R_STATUS: // write: destination ID
        c->dest_id = value & 0x07;
        break;
    case R_INTERRUPT: // write: select/reselect time-out
        c->timeout = value;
        break;
    case R_SEQSTEP: // write: synchronous transfer period
        c->sync_period = value & 0x1F;
        break;
    case R_FIFOFLAGS: // write: synchronous offset
        c->sync_offset = value & 0x0F;
        break;
    case R_CONFIG1:
        c->config1 = value;
        break;
    case R_CLOCKCONV:
        c->clock_conv = value & 0x07;
        break;
    case R_TEST:
        LOG_OBJ(scsi_bus_controller_object(c->bus), 2, "53C96 test-mode write $%02X ignored", value);
        break;
    case R_CONFIG2:
        c->config2 = value;
        break;
    case R_CONFIG3:
        c->config3 = value;
        break;
    default:
        break;
    }
}

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(scsi_53c96_t, sched);

scsi_53c96_t *scsi_53c96_init(struct scheduler *sched, uint32_t clock_hz) {
    scsi_53c96_t *c = (scsi_53c96_t *)calloc(1, sizeof(scsi_53c96_t));
    if (!c)
        return NULL;
    c->sched = sched;
    chip_reset(c);
    c->clock_hz = clock_hz;
    // The selection time-out is the bus's event (scsi_bus_arm_select_timeout)
    return c;
}

// Read straight into the chip: the block stops before `sched`, so the
// pointers and the board's parameters (the clock, bus_master) stay as built.
// Nothing is normalised: a transfer in flight resumes at the next aperture
// access or pump step, from xfer_mode, counter_live, the FIFO and the bus's
// buffer.
void scsi_53c96_load(scsi_53c96_t *c, checkpoint_t *cp) {
    checkpoint_load_prefix(cp, c, scsi_53c96_t);
}

void scsi_53c96_delete(scsi_53c96_t *c) {
    if (!c)
        return;
    // Drop everything the scheduler still holds for this object before any
    // of it is torn down (a unit-test chip has no scheduler).
    if (c->sched)
        scheduler_forget_source(c->sched, c);
    // Any time-out this chip armed is queued on the BUS now, so it must be
    // cancelled through the bus: an event outliving its source is the class of
    // bug this destructor exists to avoid.
    scsi_bus_cancel_select_timeout(c->bus);
    free(c);
}

void scsi_53c96_checkpoint(scsi_53c96_t *c, checkpoint_t *cp) {
    if (!c || !cp)
        return;
    // The plain-data block only, bounded by the first pointer -- the same shape
    // via_t, scc_t, rtc_t and struct scsi use.
    //
    // This used to be sizeof(*c), which put `sched`, `bus` and the interrupt
    // callback into the file: 32 of 88 bytes were host addresses, measured.
    // The restore overwrote them on the way back in, so it was never unsafe --
    // but it made checkpoints depend on ASLR, so the same machine saved twice
    // produced different files and "save, save again, diff" could not be used
    // to verify anything.  The struct was already ordered for this; only the
    // bound was wrong.
    checkpoint_save_prefix(cp, c, scsi_53c96_t);
}

// The INT output's level: the chip's saved int_line.
static bool int_level(void *drv) {
    return ((scsi_53c96_t *)drv)->int_line;
}

static bool dreq_level(void *drv) {
    return scsi_53c96_dreq((scsi_53c96_t *)drv);
}

const line_t *scsi_53c96_dreq_line(scsi_53c96_t *c) {
    c->dreq = (line_t){.compute = dreq_level, .drv = c};
    return &c->dreq;
}

line_t *scsi_53c96_irq_line(scsi_53c96_t *c) {
    if (!c)
        return NULL;
    c->irq.compute = int_level;
    c->irq.drv = c;
    return &c->irq;
}

struct scsi *scsi_53c96_bus(const scsi_53c96_t *c) {
    return c ? c->bus : NULL;
}

void scsi_53c96_attach_bus(scsi_53c96_t *c, struct scsi *bus) {
    if (!c)
        return;
    c->bus = bus;
    scsi_set_controller(bus, c, &ncr53c96_controller_ops); // the bus's parent
}

// ============================================================================
// TurboSCSI pseudo-DMA aperture
// ============================================================================
// The CPU moves the payload for an armed DMA Transfer Information command.
// A finished transfer (counter exhausted, or the target changed phase)
// terminates the command: Terminal Count when the counter reached zero,
// then a Bus Service interrupt for the phase change.

// Terminate the active data-out transfer with the phase-change interrupt.
static void pdma_finish(scsi_53c96_t *c) {
    if (c->xfer_mode == XFER_IDLE)
        return;
    if (c->counter_live == 0)
        c->status |= ST_TC;
    c->xfer_mode = XFER_IDLE;
    refresh_phase(c);
    post_interrupt(c, IR_BUS_SERVICE);
}

// One payload byte through the aperture, read side — pulls straight from
// the target as the CPU reads, decrementing the transfer counter (one DACK
// per byte).  When the counter reaches zero, or the target runs out first,
// the transfer completes: advance the target to STATUS if its buffer is now
// empty (so the driver's completion read sees the phase change) and post the
// Bus Service interrupt the ROM's drain loop waits for.
static uint8_t pdma_in_byte(scsi_53c96_t *c) {
    uint8_t b = 0;
    if (c && c->xfer_mode == XFER_DATA_IN_TAIL) {
        // DACK on the FIFO holding a short read's last bytes
        b = fifo_pop(c);
        tail_drained(c);
        return b;
    }
    if (!c || !c->bus || c->xfer_mode != XFER_DATA_IN)
        return 0;
    if (!scsi_pop_data_in_byte(c->bus, &b)) {
        // Target ran out before the count — short transfer.
        LOG_OBJ(scsi_bus_controller_object(c->bus), 4, "pdma-in short transfer (counter=%u)", c->counter_live);
        scsi_external_data_in_complete(c->bus);
        refresh_phase(c);
        c->xfer_mode = XFER_IDLE;
        post_interrupt(c, IR_BUS_SERVICE);
        return 0;
    }
    if (c->counter_live > 0)
        c->counter_live--;
    c->xfer_counter = (uint16_t)c->counter_live;
    if (!c->xfer_int_done && c->counter_live == c->xfer_residual) {
        // The counted transfer has moved all but the FIFO residual.  On the
        // chip the residual byte(s) are already off the bus -- the target
        // handed them over before the counter ran out -- and sit in the FIFO
        // for the driver's FIFO-register read; the target has meanwhile
        // moved on (to STATUS, when this was its last data).  So drain the
        // residual into the FIFO and let the bus advance BEFORE posting the
        // interrupt: a driver that records the phase at the interrupt (the
        // System 7.5 SCSI Manager does) must see the new one, or it waits
        // for a second interrupt that never comes.
        c->xfer_int_done = 1;
        LOG_OBJ(scsi_bus_controller_object(c->bus), 4, "pdma-in count done (residual=%u)", c->xfer_residual);
        for (uint32_t r = c->xfer_residual; r > 0; r--) {
            uint8_t rb = 0;
            if (!scsi_pop_data_in_byte(c->bus, &rb))
                break;
            fifo_push(c, rb);
        }
        c->counter_live = 0;
        c->xfer_counter = 0;
        c->status |= ST_TC; // the counter has reached zero
        scsi_external_data_in_complete(c->bus);
        refresh_phase(c);
        c->xfer_mode = XFER_IDLE;
        post_interrupt(c, IR_BUS_SERVICE);
    } else {
        data_in_short_tail(c);
    }
    return b;
}

// What the (n+1)-th pdma_in_byte from now would return, changing nothing: the
// target's buffered byte, or 0 where an earlier byte would have ended the
// transfer (pdma_in_byte's completion cases, replayed on a copy of the
// counter and the completion latch) or the target has run out.
static uint8_t pdma_in_peek(const scsi_53c96_t *c, unsigned n) {
    if (c && c->xfer_mode == XFER_DATA_IN_TAIL)
        return byte_fifo_peek(&c->fifo, n);
    if (!c || !c->bus || c->xfer_mode != XFER_DATA_IN)
        return 0;
    uint32_t counter = c->counter_live;
    bool int_done = c->xfer_int_done != 0;
    for (unsigned i = 0;; i++) {
        uint8_t b;
        if (!scsi_peek_data_in_byte(c->bus, i, &b))
            return 0;
        if (i == n)
            return b;
        if (counter > 0)
            counter--;
        if (!int_done && counter == c->xfer_residual)
            return 0; // the transfer ends here; any residual moved to the FIFO
    }
}

// Hand the target one DATA OUT byte from the chip.  The 53C96 never offers a
// byte the target is not asking for: it holds it in the FIFO until REQ, and a
// pseudo-DMA write waits on DREQ meanwhile, so the wait is charged to the CPU
// as bus time rather than the byte being dropped.  (Dropping it lost the first
// bytes of a block whenever a fast CPU reached the transfer inside the
// target's settle window, and System 7.1's SCSI Manager then retried every
// write.)
static void push_data_out(scsi_53c96_t *c, uint8_t value) {
    uint64_t wait = scsi_bus_await_data_out_req(c->bus);
    if (wait)
        memory_io_penalty(wait > MEMORY_IO_PENALTY_MAX ? MEMORY_IO_PENALTY_MAX : (uint32_t)wait);
    scsi_push_data_out_byte(c->bus, value);
}

// One payload byte through the aperture, write side (data-out or the CDB
// tail of a DMA select).
static void pdma_out_byte(scsi_53c96_t *c, uint8_t value) {
    if (!c->bus)
        return;
    if (c->xfer_mode == XFER_CMD_OUT) {
        if (c->msg_skip) {
            c->msg_skip--; // the select's message-out byte (IDENTIFY ...)
            return;
        }
        scsi_push_data_out_byte(c->bus, value);
        if (scsi_get_bus_phase(c->bus) != scsi_command) {
            // Full CDB dispatched: the select sequence completes.
            c->xfer_mode = XFER_IDLE;
            c->seq_step = 4;
            refresh_phase(c);
            post_interrupt(c, IR_FUNC_COMPLETE | IR_BUS_SERVICE);
        }
        return;
    }
    if (c->xfer_mode != XFER_DATA_OUT)
        return;
    push_data_out(c, value);
    if (c->counter_live > 0)
        c->counter_live--;
    c->xfer_counter = (uint16_t)c->counter_live;
    if (c->counter_live == 0 || scsi_get_bus_phase(c->bus) != scsi_data_out)
        pdma_finish(c);
}

uint16_t scsi_53c96_pdma_read16(scsi_53c96_t *c) {
    if (!c)
        return 0;
    uint16_t hi = pdma_in_byte(c);
    uint16_t lo = pdma_in_byte(c);
    return (uint16_t)((hi << 8) | lo);
}

uint8_t scsi_53c96_pdma_read8(scsi_53c96_t *c) {
    return c ? pdma_in_byte(c) : 0;
}

uint16_t scsi_53c96_pdma_peek16(scsi_53c96_t *c) {
    if (!c)
        return 0;
    return (uint16_t)((pdma_in_peek(c, 0) << 8) | pdma_in_peek(c, 1));
}

uint8_t scsi_53c96_pdma_peek8(scsi_53c96_t *c) {
    return pdma_in_peek(c, 0);
}

void scsi_53c96_pdma_write8(scsi_53c96_t *c, uint8_t value) {
    if (c)
        pdma_out_byte(c, value);
}

void scsi_53c96_set_bus_master(scsi_53c96_t *c, bool bus_master) {
    if (c)
        c->bus_master = bus_master;
}

bool scsi_53c96_dma_read_tail(const scsi_53c96_t *c) {
    return c && c->xfer_mode == XFER_DATA_IN_TAIL;
}

bool scsi_53c96_dreq(scsi_53c96_t *c) {
    if (!c)
        return false;
    return c->xfer_mode != XFER_IDLE; // a transfer is armed and the FIFO is ready
}

// End an armed DMA read that the target has already walked away from.
//
// pdma_in_byte() has the same short-transfer branch, but it only runs when
// something asks the chip for one more byte.  A CPU draining the aperture
// always does; a bus-master pump does not -- it gates on the bus phase, so
// when the target advances to MESSAGE IN having sent less than the initiator
// asked for, the pump stops one byte early and nobody tells the chip.  DREQ
// then stays asserted and the driver waits for a completion interrupt that
// cannot arrive.  A short transfer is legal -- SCSI-2 S8.2.10 has the target
// send the lesser of the allocation length and the data it holds -- so the
// pump tells the chip, which posts the phase-change interrupt and the
// initiator finishes with a residual.
//
// Gated on having moved at least one byte and on the read direction, so it can
// only ever end a data-in transfer that genuinely ran out, never a selection
// still streaming its CDB.  Measured with Drive Setup 2.0d5c2 on a Power
// Macintosh 7100: its MODE SENSE(6) asks for 16 bytes, the drive has 12, and
// without this the initialize hung at "Setting drive options...".
void scsi_53c96_dma_end_if_short(scsi_53c96_t *c, int moved, bool mem_to_scsi, bool phase_ok) {
    if (moved > 0 && !mem_to_scsi && !phase_ok && scsi_53c96_dreq(c))
        scsi_53c96_dma_short_transfer(c);
}

void scsi_53c96_dma_short_transfer(scsi_53c96_t *c) {
    if (!c || !c->bus || c->xfer_mode != XFER_DATA_IN)
        return;
    LOG_OBJ(scsi_bus_controller_object(c->bus), 4, "dma short transfer: target left the data phase (counter=%u)",
            c->counter_live);
    scsi_external_data_in_complete(c->bus);
    refresh_phase(c);
    c->xfer_mode = XFER_IDLE;
    post_interrupt(c, IR_BUS_SERVICE);
}

// True while the bus is in a phase whose payload the DMA engine carries
static bool dma_payload_phase(scsi_53c96_t *c) {
    int ph = scsi_get_bus_phase(c->bus);
    return ph == scsi_data_in || ph == scsi_data_out || ph == scsi_command;
}

int scsi_53c96_dma_pump(scsi_53c96_t *c, const scsi_53c96_dma_sink_t *sink, void *ctx) {
    if (!c || !c->bus)
        return 0; // no bus behind the chip: DREQ never asserts
    int dir = sink->dir(ctx);
    bool mem_to_scsi = dir == 0;
    int moved = 0;
    // A short read's tail is still payload after the target has moved on
    while (dir >= 0 && moved < SCSI_53C96_DMA_PUMP_MAX && (dma_payload_phase(c) || scsi_53c96_dma_read_tail(c)) &&
           scsi_53c96_dreq(c)) {
        if (!sink->ready(ctx))
            break; // the channel cannot take or give a byte: it stays in the FIFO
        uint8_t byte;
        if (dir == 1) { // device to memory
            byte = scsi_53c96_pdma_read8(c);
            if (!sink->put(ctx, byte))
                break;
        } else { // memory to device
            if (!sink->get(ctx, &byte))
                break;
            scsi_53c96_pdma_write8(c, byte);
        }
        moved++;
        dir = sink->dir(ctx);
    }
    // Did the loop stop because the TARGET ran out?
    scsi_53c96_dma_end_if_short(c, moved, mem_to_scsi, dma_payload_phase(c));
    return moved;
}

// ============================================================
// Register port (reg_port.h)
// ============================================================

// The register file by its four select pins; a /DACK cycle is the
// pseudo-DMA port.
static uint8_t port_read(void *chip, unsigned reg, bool peek) {
    scsi_53c96_t *c = (scsi_53c96_t *)chip;
    return peek ? scsi_53c96_peek(c, reg & 0x0Fu) : scsi_53c96_read(c, reg & 0x0Fu);
}
static void port_write(void *chip, unsigned reg, uint8_t value) {
    scsi_53c96_write((scsi_53c96_t *)chip, reg & 0x0Fu, value);
}
static uint8_t port_dack_read(void *chip, bool peek) {
    scsi_53c96_t *c = (scsi_53c96_t *)chip;
    return peek ? scsi_53c96_pdma_peek8(c) : scsi_53c96_pdma_read8(c);
}
static void port_dack_write(void *chip, uint8_t value) {
    scsi_53c96_pdma_write8((scsi_53c96_t *)chip, value);
}
const reg_port8_t scsi_53c96_reg_port = {
    .read = port_read, .write = port_write, .dack_read = port_dack_read, .dack_write = port_dack_write};
