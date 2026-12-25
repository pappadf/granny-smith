// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// sym53c825.c
// The Symbios Logic 53C825A PCI-to-SCSI I/O processor — the fast/wide SCSI
// controller the Apple Network Server carries two of, in place of the
// Macintosh boards' MESH.
//
// > "The network servers implement two fast/wide SCSI channels (up to 40
// >  Mbytes/sec) using the Symbios Logi 53C825A.  These devices use SCRIPTS
// >  based DMA for high performance with low overhead."
// >  (Apple, "Network Server Hardware Developer Notes", 1996, §2.9.)
//
// This file is the CHIP: PCI identity, the 128-byte operating register
// file, the interrupt/status discipline and the SCSI front end.  The
// instruction engine that makes the part useful lives next door in
// scripts53c8xx.c, deliberately in its own translation unit with a narrow
// interface, so it is testable against a mock bus the way dbdma is.
//
// Register truth: Symbios Logic, "PCI-SCSI I/O Processors Programming
// Guide", v2.1, and LSI Logic, "LSI53C825A/825AE PCI to SCSI I/O Processor
// Technical Manual", v3.1 (2001), Chapters 4 and 5.
//
// === Three facts that are load-bearing, and easy to get wrong ==============
//
// IDENTITY IS MACHINE IDENTITY.  The ANS ROM detects these two devices,
// sets its `?esb` flag, publishes root `compatible` as `AAPL,ShinerESB` +
// `MacRISC`, drops `mesh` from the device tree and takes the Network Server
// paths.  Nothing about the machine behaves correctly until config space at
// devices 17 and 18 answers correctly — even with SCRIPTS entirely absent.
//
// THE REVISION ID GATES THAT.  The "A" is a die revision, not a separate
// device ID, so the part cannot be identified by vendor/device alone and
// the ROM carries a dedicated probe:
//
//     : 825a?  fwscsi#  8 +  config-l@   10 and  ;   \ bit 4 of Revision ID
//
// Both vendor manuals state the mechanism — "The devices are uniquely
// identified in the upper nibble of the Revision ID register" — and the LSI
// edition prints the values as a per-part bit table: the 825AE is 0x26 and
// the plain 825A, which is what this board carries, is **0x14**.  Upper
// nibble 1 = the part (bit 4 SET, so the ROM's test passes and `?esb-evt2`
// arms); lower nibble 4 = the revision level, which CTEST3's V[3:0] field
// must mirror.  An emulated 825A whose bit 4 is clear is not an ANS.
//
// ENDIANNESS IS A PIN, AND THIS BOARD DOES NOT ASSERT IT.  The chip's
// `BIG_LIT/` pin selects byte ordering, and Apple's developer note
// describes what the big-endian setting does ("the first byte of an aligned
// SCSI-to-PCI transfer routes to lane three and subsequent bytes to
// descending lanes"), which reads like a statement about this board.  The
// ROM says otherwise, three times over:
//
//   * its register accessors FLIP.  `see dsp!` at the Open Firmware prompt
//     gives `: dsp!  regs >dsp rl!-flip ;` — a byte-reversed longword
//     store, which is exactly what a big-endian host needs in order to
//     write a LITTLE-endian chip register;
//   * its byte offsets are NOT repositioned.  In big-endian mode the chip
//     moves a byte register's address to `N ^ 3`; the ROM writes SCNTL1 at
//     +$01, SCNTL3 at +$03, SCID at +$04, CTEST3 at +$1B and STIME0 at
//     +$48 — every one of them the natural register number;
//   * its SCRIPTS are stored byte-reversed in memory.  The buffer the
//     driver hands DSP holds `00000240 00000000 06000002 …`, which is
//     `40020000 00000000 02000006 …` read little-endian — a Select of
//     target 2 followed by a six-byte Command block move.
//
// So the strap is LITTLE-endian here, and it stays a construction
// parameter rather than a constant because it is a wiring fact: the
// `SYM53C825AJ` variant is little-endian ONLY (its BIG_LIT pin is a JTAG
// signal), and a socketed 53C8xx on some other board may be strapped the
// other way.
//
// One consequence lands in this file rather than the engine: the operating
// register file is byte-addressed with the register's LOW byte at its LOW
// offset, while the host bus is big-endian and delivers a 32-bit store MSB
// first.  So a wide access decomposes in BUS order and the register
// reassembles in CHIP order — which is precisely the swap the ROM's
// `-flip` words are compensating for, seen from the other side.

#include "checkpoint.h"
#include "consistency.h"
#include "log.h"
#include "pci.h"
#include "sym53c8xx.h"
#include "system_internal.h"

#include <stdlib.h>
#include <string.h>

LOG_CLASS(sym53c825, .role = "scsi_controller");

// === PCI identity ===========================================================
// Vendor/device are attested three ways: Apple's Software Developer Notes
// print `pci1000,3 for the 825A SCSI adapter` as the Open Firmware node
// name; AIX 4.1.5 ships the driver fileset `devices.pci.pci1000+3`
// ("High Performance 53c825 SCSI Software"); and stock AIX 4.1.3's own
// signature table defines P825_SIGNATURE as 0x00031000.
#define SYM825_VENDOR_ID 0x1000u // Symbios Logic
#define SYM825_DEVICE_ID 0x0003u // 53C825 / 53C825A (see the Revision ID note)
#define SYM825_REVISION  0x14u // the plain 53C825A (LSI TM v3.1, register 0x08)
#define SYM825_CLASS     0x010000u // mass storage / SCSI / no programming interface

// BAR geometry (LSI TM v3.1, Table 4.1).  Base Address Zero maps the
// operating registers into I/O space and Base Address One maps the same
// registers into memory space; Base Address Two is the 4 KB SCRIPTS RAM,
// which "powers up enabled and can be disabled by pull-down resistors on
// the MAD5 pin".  The expansion-ROM BAR exists only "if expansion memory is
// enabled through pull-down resistors on the MAD[7:0] bus" — this board
// fits no BIOS ROM (Open Firmware builds the node itself), so it reads
// zero and Open Firmware never tries to size it.
#define SYM825_BAR_IO   0
#define SYM825_BAR_MEM  1
#define SYM825_BAR_RAM  2
#define SYM825_REG_SPAN 0x100u // 256 bytes decoded; 128 registers implemented

static const pci_config_decl_t sym825_decl = {
    .vendor_id = SYM825_VENDOR_ID,
    .device_id = SYM825_DEVICE_ID,
    .revision = SYM825_REVISION,
    .class_code = SYM825_CLASS,
    .header_type = 0x00u,
    .interrupt_pin = 1u, // INTA; the board straps it to Grand Central EXT2/EXT6
    .command_writable = PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE | PCI_CMD_MASTER,
    // DEVSEL medium: "In the LSI53C825A, 0b01 is supported" (TM v3.1, Status).
    .status_reset = 0x0200u,
    // "The LSI53C825A sets [Min_Gnt] to 0x11" / "...sets [Max_Lat] to 0x40".
    .min_gnt = 0x11u,
    .max_lat = 0x40u,
    .bar =
        {
              [SYM825_BAR_IO] = {.size = SYM825_REG_SPAN, .kind = PCI_BAR_IO},
              [SYM825_BAR_MEM] = {.size = SYM825_REG_SPAN, .kind = PCI_BAR_MEM},
              [SYM825_BAR_RAM] = {.size = SYM825_SCRIPTS_RAM, .kind = PCI_BAR_MEM},
              },
};

// ============================================================
// The operating register file
// ============================================================
// 128 byte-wide registers, most of them plain store-and-readback.  What is
// NOT plain is called out here; everything else falls through to the array.
//
// The registers a driver spins on are the ones worth getting exactly right,
// because the failure mode is a silent hang rather than a wrong answer.
// ISTAT is the interrupt summary a polling driver reads; DSTAT and SIST0/1
// are its two cause registers and they are READ-TO-CLEAR, which means a
// model that leaves the bits standing re-interrupts forever, and one that
// clears them too eagerly loses the cause.

// A held cause becomes the live one once the first level has been read
// clear -- "When the first level of interrupts are cleared, all the
// interrupts that came in afterward will move into the SIST0, SIST1, and
// DSTAT" (LSI53C825A TM v3.1, Stacked Interrupts).
static void sym825_unstack_sist(sym53c8xx_t *s) {
    // Both lanes of a wider access are captured together, so the held cause
    // must NOT move in between the byte reads of one 16-bit access — the
    // driver reads SIST0/SIST1 as one 16-bit word and would see the first
    // cause and the stacked one merged, which no real transaction can return.
    if (s->reg_access_depth)
        return;
    if (s->reg[SYM825_SIST0] || s->reg[SYM825_SIST1] || !(s->sist0_stacked | s->sist1_stacked))
        return;
    // "After the first interrupt is cleared by reading the appropriate
    // register, the IRQ/ pin will be deasserted for a minimum of three CLKs;
    // the stacked interrupt(s) will move into the SIST0, SIST1, or DSTAT; and
    // the IRQ/ pin will be asserted once again" (SYM53C825A Data Manual v3.0,
    // Stacked Interrupts).  The pulse is what an edge-triggered controller
    // sees: OS/2 PowerPC's NCR driver sits on an edge-triggered 8259 input,
    // and a pin held high straight through lost the UDC stacked behind a
    // selection time-out.
    sym53c8xx_update_irq(s);
    s->reg[SYM825_SIST0] = s->sist0_stacked;
    s->reg[SYM825_SIST1] = s->sist1_stacked;
    s->sist0_stacked = 0;
    s->sist1_stacked = 0;
}

// --- The DMA FIFO test path (CTEST1 / CTEST4 / CTEST6) ----------------------
//
// "Writing to [CTEST6] writes data to the appropriate byte lane of the DMA
// FIFO as determined by the FBL bits in CTEST4.  Reading this register
// unloads data from the appropriate byte lane ... Data written to the FIFO
// is loaded into the top of the FIFO.  Data read out of the FIFO is taken
// from the bottom" (LSI53C825A TM v3.1, CTEST6).  CTEST4's FBL2 enables the
// lane steering and FBL[1:0] names the lane; CTEST1 reports, per lane, the
// bottom byte empty (FMT[3:0]) and the top byte full (FFL[3:0]); CTEST3's
// CLF empties the whole FIFO.  The Network Server Diagnostic Utility fills
// all four lanes to the brim, expects CTEST1 = $0F, drains them and expects
// every byte back -- twice, with $AA and $55.

static bool dfifo_all_empty(const sym53c8xx_t *s) {
    return !(s->dfifo_n[0] | s->dfifo_n[1] | s->dfifo_n[2] | s->dfifo_n[3]);
}

static void dfifo_clear(sym53c8xx_t *s) {
    memset(s->dfifo_n, 0, sizeof(s->dfifo_n));
    memset(s->dfifo_rd, 0, sizeof(s->dfifo_rd));
}

static unsigned dfifo_lane(const sym53c8xx_t *s) {
    return s->reg[SYM825_CTEST4] & 0x03u;
}

static uint8_t dfifo_ctest1(const sym53c8xx_t *s) {
    uint8_t v = 0;
    for (unsigned lane = 0; lane < 4; lane++) {
        if (s->dfifo_n[lane] == 0)
            v |= (uint8_t)(0x10u << lane); // FMT: bottom byte empty
        if (s->dfifo_n[lane] >= SYM825_DFIFO_DEPTH)
            v |= (uint8_t)(0x01u << lane); // FFL: top byte full
    }
    return v;
}

static void dfifo_push(sym53c8xx_t *s, uint8_t value) {
    unsigned lane = dfifo_lane(s);
    if (s->dfifo_n[lane] >= SYM825_DFIFO_DEPTH) {
        LOG_OBJ(s->dev->object, 1, "ch%d: CTEST6 write $%02X with lane %u full -- dropped", s->channel, value, lane);
        return;
    }
    s->dfifo[lane][(s->dfifo_rd[lane] + s->dfifo_n[lane]) % SYM825_DFIFO_DEPTH] = value;
    s->dfifo_n[lane]++;
}

// The bottom byte of the selected lane; the guest's read (`peek` false)
// unloads it, an inspection leaves it there.
static uint8_t dfifo_pop(sym53c8xx_t *s, bool peek) {
    unsigned lane = dfifo_lane(s);
    if (s->dfifo_n[lane] == 0) {
        if (!peek)
            LOG_OBJ(s->dev->object, 1, "ch%d: CTEST6 read with lane %u empty", s->channel, lane);
        return 0;
    }
    uint8_t v = s->dfifo[lane][s->dfifo_rd[lane]];
    if (peek)
        return v;
    s->dfifo_rd[lane] = (uint8_t)((s->dfifo_rd[lane] + 1) % SYM825_DFIFO_DEPTH);
    s->dfifo_n[lane]--;
    return v;
}

// One register read: the guest's or the SCRIPTS engine's (`peek` false), or
// an inspection's (memory_interface_t.peek_*), which returns the same byte
// and leaves the DMA FIFO, the read-to-clear causes (DSTAT, SIST0/1 and the
// stacked ones behind them), ISTAT's SIGP and the interrupt line alone.
static uint8_t reg_read(sym53c8xx_t *s, uint32_t reg, bool peek) {
    switch (reg) {
    case SYM825_CTEST1:
        return dfifo_ctest1(s);
    case SYM825_CTEST6:
        return dfifo_pop(s, peek);
    case SYM825_ISTAT:
        // The summary register: DIP and SIP are live views of whether the
        // DMA and SCSI cause registers hold anything, never stored state.
        return (uint8_t)((s->reg[SYM825_ISTAT] & ~(SYM825_ISTAT_DIP | SYM825_ISTAT_SIP)) |
                         (s->reg[SYM825_DSTAT] ? SYM825_ISTAT_DIP : 0u) |
                         ((s->reg[SYM825_SIST0] | s->reg[SYM825_SIST1]) ? SYM825_ISTAT_SIP : 0u));
    case SYM825_DSTAT: {
        // Read-to-clear.  DFE (DMA FIFO empty) is a live condition and is
        // not part of the latched cause, so it survives the read.
        uint8_t v = (uint8_t)(s->reg[SYM825_DSTAT] | (dfifo_all_empty(s) ? SYM825_DSTAT_DFE : 0u));
        if (peek)
            return v;
        s->reg[SYM825_DSTAT] = 0;
        sym53c8xx_update_irq(s);
        return v;
    }
    case SYM825_SIST0: {
        uint8_t v = s->reg[SYM825_SIST0];
        if (peek)
            return v;
        s->reg[SYM825_SIST0] = 0;
        sym825_unstack_sist(s);
        sym53c8xx_update_irq(s);
        return v;
    }
    case SYM825_SIST1: {
        uint8_t v = s->reg[SYM825_SIST1];
        if (peek)
            return v;
        s->reg[SYM825_SIST1] = 0;
        sym825_unstack_sist(s);
        sym53c8xx_update_irq(s);
        return v;
    }
    case SYM825_GPREG:
        // A GPCNTL bit SET makes its pin an input (LSI53C825A TM v3.1,
        // GPCNTL: "These bits power-up set, causing the GPIO1 and GPIO0 pins
        // to become inputs"; reset value $0F): an input reads what the board
        // drives onto the pin, an output reads back the latch.  GPIO[4:0].
        return (uint8_t)(((s->reg[SYM825_GPREG] & (uint8_t)~s->reg[SYM825_GPCNTL]) |
                          (s->gpio_strap & s->reg[SYM825_GPCNTL])) &
                         0x1Fu);
    case SYM825_CTEST2:
        // Bit 6 mirrors ISTAT's SIGP, and reading the register CLEARS it —
        // "Reading this register clears the SIGP bit in the ISTAT register"
        // (LSI53C825A TM v3.1, CTEST2).  The dispatcher's own
        // `MOVE CTEST2 | 0x00 TO CTEST2` consumes the doorbell this way.
        {
            uint8_t v =
                (uint8_t)((s->reg[SYM825_CTEST2] & ~0x40u) | ((s->reg[SYM825_ISTAT] & SYM825_ISTAT_SIGP) ? 0x40u : 0u));
            if (!peek)
                s->reg[SYM825_ISTAT] &= (uint8_t)~SYM825_ISTAT_SIGP;
            return v;
        }
    case SYM825_CTEST3:
        // V[3:0], the chip revision level, "should have the same value as
        // the lower nibble of the PCI Revision ID register" — 4 here.
        return (uint8_t)((SYM825_REVISION & 0x0Fu) << 4 | (s->reg[SYM825_CTEST3] & 0x0Fu));
    default:
        return s->reg[reg];
    }
}

uint8_t sym53c8xx_reg_read(sym53c8xx_t *s, uint32_t reg) {
    return reg_read(s, reg, false);
}

// SCNTL1's RST bit drives the SCSI RST/ line.  The driver pulses it — set,
// wait, clear — and every device on the bus goes back to its power-on
// state, which is how a driver recovers a bus it has lost track of.  The
// chip sees its own RST/ like any other initiator would and reports it, so
// the assertion raises SIST0[RST]; AIX's driver has a handler named for
// exactly that (`bsc_scsi_reset_received`).
#define SYM825_SCNTL1_RST 0x08u

static void sym825_scntl1_write(sym53c8xx_t *s, uint8_t value) {
    bool was = (s->reg[SYM825_SCNTL1] & SYM825_SCNTL1_RST) != 0;
    bool now = (value & SYM825_SCNTL1_RST) != 0;
    s->reg[SYM825_SCNTL1] = value;
    if (now == was)
        return;
    if (!now) {
        LOG_OBJ(s->dev->object, 2, "ch%d: SCSI RST/ released", s->channel);
        return;
    }
    LOG_OBJ(s->dev->object, 2, "ch%d: SCSI RST/ asserted — resetting the bus", s->channel);
    sym53c8xx_bus_reset(s);
}

void sym53c8xx_reg_write(sym53c8xx_t *s, uint32_t reg, uint8_t value, bool from_script) {
    switch (reg) {
    case SYM825_CTEST3:
        // CLF (bit 2) empties the DMA FIFO; the bit is a strobe and reads
        // back clear.  The rest of the low nibble latches (FM, WRIE, ...).
        if (value & 0x04u) {
            LOG_OBJ(s->dev->object, 4, "ch%d: CTEST3 CLF -- DMA FIFO cleared", s->channel);
            dfifo_clear(s);
        }
        s->reg[reg] = (uint8_t)(value & (uint8_t)~0x04u);
        return;
    case SYM825_CTEST6:
        dfifo_push(s, value);
        return;
    case SYM825_SCNTL1:
        sym825_scntl1_write(s, value);
        return;
    case SYM825_ISTAT: {
        // SRST and ABRT below re-enter chip_reset/abort, and the engine-start
        // strobes further down re-enter sym53c8xx_start.  All three are
        // reachable from exec_read_write/exec_load_store, i.e. from INSIDE
        // sym53c8xx_run's dispatch loop, where restarting or resetting the
        // engine underneath itself is not something the part does -- it is
        // already running.  A script-side write records the bits and stops
        // there; the host keeps the side effects.

        // INTF is write-ONE-to-clear, and it is the one bit here a driver
        // acknowledges rather than sets: a plain store of the value it just
        // read would re-arm the very interrupt it is dismissing.
        // Only ABRT, SRST, SIGP and SEM are writable; CON, SIP and DIP are
        // the chip's to report, and CON in particular is held by the model
        // (publish_phase) -- a doorbell write must not disconnect it.
        uint8_t intf = (uint8_t)(s->reg[SYM825_ISTAT] & SYM825_ISTAT_INTF);
        if (value & SYM825_ISTAT_INTF)
            intf = 0;
        const uint8_t writable = SYM825_ISTAT_ABRT | SYM825_ISTAT_SRST | SYM825_ISTAT_SIGP | SYM825_ISTAT_SEM;
        const uint8_t chip = SYM825_ISTAT_CON | SYM825_ISTAT_SIP | SYM825_ISTAT_DIP;
        s->reg[reg] = (uint8_t)((value & writable) | (s->reg[reg] & chip) | intf);
        // A software reset clears the chip but not the PCI header (that is
        // RST#'s job).  SRST is not self-clearing (TM v3.1, ISTAT: "it must
        // be cleared to clear the reset condition"): the chip is held reset,
        // and the engine will not start, until the driver clears it.
        if ((value & SYM825_ISTAT_SRST) && !from_script) {
            LOG_OBJ(s->dev->object, 2, "software reset (ISTAT SRST)");
            sym53c8xx_chip_reset(s);
            s->reg[SYM825_ISTAT] |= SYM825_ISTAT_SRST;
            return;
        }
        // ABRT is the driver's escape from an operation that is not going
        // to finish on its own — the one thing it can do to a chip that is
        // arbitrating for a target which will never answer.  The operation
        // is abandoned and the cause reported; without it the driver's
        // recovery has nothing to act on, and whatever the chip was doing
        // lands later, against a command the driver has already given up
        // on and freed.
        if ((value & SYM825_ISTAT_ABRT) && !from_script) {
            LOG_OBJ(s->dev->object, 2, "ch%d: ABRT — the driver is abandoning the current operation", s->channel);
            sym53c8xx_abort(s);
            return;
        }
        sym53c8xx_update_irq(s);
        // SIGP is the driver's doorbell on a script parked at Wait
        // Reselect: setting it is how the CPU tells an idle engine it has
        // work.  The instruction is re-executed, sees the bit, clears it
        // and takes its alternate address — the whole point of parking.
        if ((value & SYM825_ISTAT_SIGP) && s->waiting_reselect && !from_script)
            sym53c8xx_start(s);
        return;
    }
    case SYM825_DSTAT:
    case SYM825_SIST0:
    case SYM825_SIST1:
        LOG_OBJ(s->dev->object, 1, "write to read-only status register $%02X = $%02X ignored", reg, value);
        return;
    case SYM825_DCNTL:
        s->reg[reg] = value;
        // START DMA: the driver has written DSP and wants the engine to
        // fetch.  The status MUST change synchronously with this write —
        // the DBDMA lesson, transplanted: a driver's first `while (running)`
        // loop hangs with no diagnostic otherwise.
        if ((value & SYM825_DCNTL_STD) && !from_script)
            sym53c8xx_start(s);
        return;
    case SYM825_DSP + 3:
        // Writing the HIGH byte of DSP begins execution (LSI TM v3.1: "When
        // writing this register eight bits at a time, writing the upper
        // eight bits begins execution of SCSI SCRIPTS").  The register file
        // is little-endian within the chip, so byte 3 is the top.  Not in
        // manual-start mode (DMODE.MAN): then only DCNTL.STD starts it.
        s->reg[reg] = value;
        if (!from_script && !(s->reg[SYM825_DMODE] & SYM825_DMODE_MAN))
            sym53c8xx_start(s);
        return;
    case SYM825_MACNTL:
        // TYP[7:4] is the chip type, read only.
        s->reg[reg] = (uint8_t)((s->reg[reg] & 0xF0u) | (value & 0x0Fu));
        return;
    default:
        s->reg[reg] = value;
        return;
    }
}

// ============================================================
// BAR windows
// ============================================================
// The same 128 registers answer through the I/O BAR and the memory BAR;
// which one a driver uses is its business.  The register file is BYTE
// addressed and byte-wide, and wider accesses decompose — little-endian
// within the chip, because that is what the chip is, regardless of how the
// host bus is strapped (the BIG_LIT strap governs DATA lanes on transfers,
// not the register file's own numbering).

// `peek`: an inspection (memory_interface_t.peek_*), reading what the guest
// would without its read side effects (reg_read).
// The operating registers answer in both 128-byte halves of the 256-byte
// space (TM v3.1 §2: "available in both the upper and lower 128-byte
// portions"), which is why every register heading reads "0x39 (0xB9)".
static uint8_t regs_rd8(sym53c8xx_t *s, uint32_t offset, bool peek) {
    offset &= SYM825_REGS - 1u;
    uint8_t v = reg_read(s, offset, peek);
    if (!peek)
        LOG_OBJ(s->dev->object, 4, "ch%d read +$%02X -> $%02X", s->channel, offset, v);
    return v;
}

static void regs_write8(void *ctx, uint32_t offset, uint8_t value) {
    sym53c8xx_t *s = (sym53c8xx_t *)ctx;
    offset &= SYM825_REGS - 1u; // both halves of the space (regs_rd8)
    LOG_OBJ(s->dev->object, 4, "ch%d write +$%02X = $%02X", s->channel, offset, value);
    sym53c8xx_reg_write(s, offset, value, false);
}

// Wider accesses decompose in BUS order — big-endian, MSB at the lowest
// address — because that is what the processor bus delivers.  The register
// file then reassembles them in CHIP order (low byte at the low offset),
// which is the byte swap the ROM's `rl!-flip` performs from its side.
// A peek's bytes are each read without side effects, so the stacked-cause
// bookkeeping below (reg_access_depth, the unstack at the end of the
// transaction) is the guest's alone.
static uint16_t regs_rd16(sym53c8xx_t *s, uint32_t offset, bool peek) {
    if (peek)
        return (uint16_t)(((uint16_t)regs_rd8(s, offset, true) << 8) | regs_rd8(s, offset + 1, true));
    s->reg_access_depth++;
    uint16_t v = (uint16_t)(((uint16_t)regs_rd8(s, offset, false) << 8) | regs_rd8(s, offset + 1, false));
    s->reg_access_depth--;
    // The transaction is over: a cause held behind a just-cleared first
    // level may surface now, re-asserting the pin as a NEW interrupt.
    if (!s->reg_access_depth) {
        sym825_unstack_sist(s);
        sym53c8xx_update_irq(s);
    }
    return v;
}

static void regs_write16(void *ctx, uint32_t offset, uint16_t value) {
    regs_write8(ctx, offset, (uint8_t)(value >> 8));
    regs_write8(ctx, offset + 1, (uint8_t)value);
}

static uint32_t regs_rd32(sym53c8xx_t *s, uint32_t offset, bool peek) {
    if (peek)
        return ((uint32_t)regs_rd16(s, offset, true) << 16) | regs_rd16(s, offset + 2, true);
    s->reg_access_depth++;
    uint32_t v = ((uint32_t)regs_rd16(s, offset, false) << 16) | regs_rd16(s, offset + 2, false);
    s->reg_access_depth--;
    if (!s->reg_access_depth) {
        sym825_unstack_sist(s);
        sym53c8xx_update_irq(s);
    }
    return v;
}

static uint8_t regs_read8(void *ctx, uint32_t offset) {
    return regs_rd8(ctx, offset, false);
}
static uint16_t regs_read16(void *ctx, uint32_t offset) {
    return regs_rd16(ctx, offset, false);
}
static uint32_t regs_read32(void *ctx, uint32_t offset) {
    return regs_rd32(ctx, offset, false);
}
static uint8_t regs_peek8(void *ctx, uint32_t offset) {
    return regs_rd8(ctx, offset, true);
}
static uint16_t regs_peek16(void *ctx, uint32_t offset) {
    return regs_rd16(ctx, offset, true);
}
static uint32_t regs_peek32(void *ctx, uint32_t offset) {
    return regs_rd32(ctx, offset, true);
}

static void regs_write32(void *ctx, uint32_t offset, uint32_t value) {
    regs_write16(ctx, offset, (uint16_t)(value >> 16));
    regs_write16(ctx, offset + 2, (uint16_t)value);
}

// The 4 KB SCRIPTS RAM: ordinary host-visible memory the engine can also
// fetch from, "byte accessible from the PCI bus and visible to any bus
// mastering device on the bus".
static uint8_t ram_read8(void *ctx, uint32_t offset) {
    sym53c8xx_t *s = (sym53c8xx_t *)ctx;
    return s->script_ram[offset & (SYM825_SCRIPTS_RAM - 1u)];
}

static void ram_write8(void *ctx, uint32_t offset, uint8_t value) {
    sym53c8xx_t *s = (sym53c8xx_t *)ctx;
    s->script_ram[offset & (SYM825_SCRIPTS_RAM - 1u)] = value;
}

static uint16_t ram_read16(void *ctx, uint32_t offset) {
    return (uint16_t)((ram_read8(ctx, offset) << 8) | ram_read8(ctx, offset + 1));
}

static void ram_write16(void *ctx, uint32_t offset, uint16_t value) {
    ram_write8(ctx, offset, (uint8_t)(value >> 8));
    ram_write8(ctx, offset + 1, (uint8_t)value);
}

static uint32_t ram_read32(void *ctx, uint32_t offset) {
    return ((uint32_t)ram_read16(ctx, offset) << 16) | ram_read16(ctx, offset + 2);
}

static void ram_write32(void *ctx, uint32_t offset, uint32_t value) {
    ram_write16(ctx, offset, (uint16_t)(value >> 16));
    ram_write16(ctx, offset + 2, (uint16_t)value);
}

// ============================================================
// Device lifecycle
// ============================================================

static const char *sym825_name(const pci_device_t *dev) {
    sym53c8xx_t *s = (sym53c8xx_t *)dev->priv;
    return s ? s->label : "53C825A";
}

static void sym825_pci_reset(pci_device_t *dev, config_t *cfg) {
    (void)cfg;
    sym53c8xx_chip_reset((sym53c8xx_t *)dev->priv);
}

static void sym825_teardown(pci_device_t *dev, config_t *cfg) {
    (void)cfg;
    sym53c8xx_delete((sym53c8xx_t *)dev->priv);
    dev->priv = NULL;
}

static void sym825_checkpoint_save(pci_device_t *dev, checkpoint_t *cp) {
    sym53c8xx_checkpoint_save((sym53c8xx_t *)dev->priv, cp);
}

static void sym825_checkpoint_restore(pci_device_t *dev, checkpoint_t *cp) {
    sym53c8xx_checkpoint_restore((sym53c8xx_t *)dev->priv, cp);
}

static const pci_device_ops_t sym825_ops = {
    .reset = sym825_pci_reset,
    .teardown = sym825_teardown,
    .checkpoint_save = sym825_checkpoint_save,
    .checkpoint_restore = sym825_checkpoint_restore,
    .checkpoint_check = sym53c8xx_checkpoint_check,
    .name = sym825_name,
};

// Identify one of ours among the machine's seated devices: the config
// declaration is the card's identity and no other device shares it.
sym53c8xx_t *sym53c8xx_from_device(pci_device_t *dev) {
    return (dev && dev->decl == &sym825_decl) ? (sym53c8xx_t *)dev->priv : NULL;
}

// Which channel a seated instance is.  The machine's slot table names the
// same card kind twice, at IDSEL 17 and 18, so each kind's hook passes its
// channel rather than counting instances globally — restarts and checkpoint
// restores then reproduce the same assignment.  The engine allocates its own
// state (priv_size 0), so this sets `priv`.
static int sym825_init_for(pci_device_t *dev, config_t *cfg, int channel) {
    int slot_index = dev->slot_index;
    sym53c8xx_t *s = sym53c8xx_new(cfg, channel);
    if (!s)
        return -1;
    dev->priv = s;
    s->dev = dev;
    // What the device is called: the board's channel, or the slot a card is in.
    if (channel < 0)
        snprintf(s->label, sizeof s->label, "53C825A (slot %d)", slot_index);
    else
        snprintf(s->label, sizeof s->label, "53C825A #%d", channel);

    s->regs_if.read_uint8 = regs_read8;
    s->regs_if.read_uint16 = regs_read16;
    s->regs_if.read_uint32 = regs_read32;
    s->regs_if.write_uint8 = regs_write8;
    s->regs_if.write_uint16 = regs_write16;
    s->regs_if.write_uint32 = regs_write32;
    s->regs_if.peek_uint8 = regs_peek8;
    s->regs_if.peek_uint16 = regs_peek16;
    s->regs_if.peek_uint32 = regs_peek32;
    s->ram_if.read_uint8 = ram_read8;
    s->ram_if.read_uint16 = ram_read16;
    s->ram_if.read_uint32 = ram_read32;
    s->ram_if.write_uint8 = ram_write8;
    s->ram_if.write_uint16 = ram_write16;
    s->ram_if.write_uint32 = ram_write32;

    pci_bar_backing_iface(dev, SYM825_BAR_IO, &s->regs_if, s);
    pci_bar_backing_iface(dev, SYM825_BAR_MEM, &s->regs_if, s);
    pci_bar_backing_iface(dev, SYM825_BAR_RAM, &s->ram_if, s);

    LOG(2, "seated in slot %d as fast/wide channel %d (revision $%02X, little-endian strapping)", slot_index, channel,
        SYM825_REVISION);
    return 0;
}

static int sym825_ch0_init(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts) {
    (void)opts;
    (void)rom;
    return sym825_init_for(dev, cfg, 0);
}

static int sym825_ch1_init(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts) {
    (void)opts;
    (void)rom;
    return sym825_init_for(dev, cfg, 1);
}

// The chip's bus is the card object's child (`<card>.bus`): the card's
// connect hands it over.  The start and select-timeout flags are checked
// against the queue at every load.
static void sym825_connect_scsi_bus(pci_device_t *dev, struct scsi *bus, config_t *cfg) {
    sym53c8xx_t *s = sym53c8xx_from_device(dev);
    if (!s)
        return;
    sym53c8xx_attach_bus(s, bus);
    consistency_add_check(cfg, sym53c8xx_queue_consistent, s, "53C825A start/select-timeout vs the queue");
}

// Two kinds rather than one, because a card kind's init takes no channel
// argument and the two controllers are genuinely distinct devices on the
// board — different IDSELs, different Grand Central lines, different drive
// bays.  Both are BUILTIN: soldered down, instantiable only where a
// machine's slot table names them, never offered on a socket.

// The SCRIPTS processor's start and the selection time-out (each saved)
static const event_decl_t sym825_events[] = {
    {"script-start",   true },
    {"select-timeout", true },
    {NULL,             false}
};

// The 53C8xx's cross-block invariant (scripts53c8xx.c), run by the card class.
static const check_invariant_t sym825_invariants[] = {
    {.name = "53C8xx start and select time-out vs the queue", .holds = sym53c8xx_queue_invariant},
    {0},
};

const pci_card_kind_t sym53c825_ch0_kind = {
    .events = sym825_events,
    .invariants = sym825_invariants,
    .id = "sym53c825_0",
    .class_name = "sym53c825",
    .display_name = "Fast and wide SCSI-2 controller (channel 0)",
    .attach = PCI_ATTACH_BUILTIN,
    .card_class = "scsi",
    .ops = &sym825_ops,
    .decl = &sym825_decl,
    .init = sym825_ch0_init,
    .brings_scsi_bus = true,
    .connect_scsi_bus = sym825_connect_scsi_bus,
};

const pci_card_kind_t sym53c825_ch1_kind = {
    .events = sym825_events,
    .invariants = sym825_invariants,
    .id = "sym53c825_1",
    .class_name = "sym53c825",
    .display_name = "Fast and wide SCSI-2 controller (channel 1)",
    .attach = PCI_ATTACH_BUILTIN,
    .card_class = "scsi",
    .ops = &sym825_ops,
    .decl = &sym825_decl,
    .init = sym825_ch1_init,
    .brings_scsi_bus = true,
    .connect_scsi_bus = sym825_connect_scsi_bus,
};

// The same chip on a PCI card, for any machine's socket: a SCSI host
// adapter of the PC kind, with no FCode PROM, so Open Firmware and the Mac
// OS leave it alone and an operating system with its own 53C8xx driver --
// Windows NT's symc810.sys -- drives it.  It brings its own SCSI bus, its
// child `<card>.bus`, as the soldered ones do.
static int sym825_socket_init(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts) {
    (void)opts;
    (void)rom;
    return sym825_init_for(dev, cfg, -1);
}

const pci_card_kind_t sym53c825_kind = {
    .events = sym825_events,
    .invariants = sym825_invariants,
    .id = "sym53c825",
    .display_name = "Symbios 53C825A SCSI card",
    .attach = PCI_ATTACH_PCI,
    .card_class = "scsi",
    .ops = &sym825_ops,
    .decl = &sym825_decl,
    .init = sym825_socket_init,
    .brings_scsi_bus = true,
    .connect_scsi_bus = sym825_connect_scsi_bus,
};
