// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// Guest-reachable NCR 5380 register transitions must be declined, not asserted.
//
// The bus state machine used plain assert() to guard transitions a guest drives
// entirely through the register file.  Two builds, two opposite wrong answers:
//
//   - The DEFAULT headless build keeps assertions live (Makefile.headless:
//     "No -DNDEBUG: keep assertions active in the headless test/debug tool"),
//     and CI runs every integration row with it.  Five byte-writes to the ICR
//     from guest address space killed the process with SIGABRT.
//   - GS_FAST / NDEBUG (the release wasm profile) compiled the guard out and
//     walked straight into the state the rest of the file assumes cannot
//     happen.
//
// Neither is "decline the request", which is what the file does elsewhere and
// what the comment on the INQUIRY path argues for ("the guest may legitimately
// try").  Five sites were reachable; all five are pinned below.
//
// Reachability was established by fuzzing the register file from guest address
// space on a Mac Plus: ~100,000 random writes across 125 seeds reached exactly
// these five and no others.  The buffer-capacity asserts (buf.size < buf.max,
// buf.size <= scsi_cmd_size) were never violated and remain assert()s -- they are
// real invariants, because buf.size increments by one and always lands exactly
// on the dispatch boundary.
//
// These tests call scsi->memory_interface.write_uint8 directly.  That is the
// exact function a guest store lands on once the memory map has decoded the
// address, so no map, machine or ROM is required -- and it is the only way to
// reach the register file from a unit test.

#include "cpu.h"
#include "image.h"
#include "memory.h"
#include "scsi.h"
#include "scsi_internal.h"
#include "system.h"
#include "test_assert.h"
#include "via.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// A 5380 DMA send that waits out the target's settle charges memory_io_penalty;
// cpi_x256 == 0 makes it a no-op.
sprint_io_t g_sprint_io;

// ============================================================
// Link stubs
// ============================================================
// scsi.c registers an object-model node and carries shell-facing helpers, so it
// references the wider emulator.  None of that is on the path these tests drive.

// The active machine, as scsi.c asks for it: none in this suite.
config_t *system_config(void) {
    return NULL;
}

// The machine has not run: a hard disk may be ejected.
const char *system_hd_eject_refusal(void) {
    return NULL;
}

void memory_map_add(memory_map_t *mem, uint32_t addr, uint32_t size, const char *name, const memory_interface_t *iface,
                    void *context) {
    (void)mem, (void)addr, (void)size, (void)name, (void)iface, (void)context;
}
uint32_t cpu_get_pc(cpu_t *restrict cpu) {
    (void)cpu;
    return 0;
}
void via_input_c(via_t *via, int port, int c, bool value) {
    (void)via, (void)port, (void)c, (void)value;
}
int system_hd_attach_on(struct scsi *bus, const char *path, int scsi_id) {
    (void)bus, (void)path, (void)scsi_id;
    return -1;
}
bool system_attach_scsi_cdrom(struct config *restrict config, struct scsi *bus, const char *filename, int scsi_id) {
    (void)config, (void)bus, (void)filename, (void)scsi_id;
    return false;
}

#define TARGET 0
#define BLK    512
#define BLOCKS 64

static char g_path[] = "/tmp/gs-scsi-registers-XXXXXX";

static void make_disk(void) {
    int fd = mkstemp(g_path);
    ASSERT_TRUE(fd >= 0);
    uint8_t *blk = calloc(1, BLK);
    ASSERT_TRUE(blk != NULL);
    for (int i = 0; i < BLOCKS; i++)
        ASSERT_TRUE(write(fd, blk, BLK) == BLK);
    free(blk);
    close(fd);
}

static scsi_t *attach_disk(void) {
    scsi_t *scsi = scsi_init_named(NULL, NULL, "scsi");
    ASSERT_TRUE(scsi != NULL);
    // These tests drive the 5380's register file, so the bus needs one
    // attached -- a bus on its own has no registers to write.
    ASSERT_TRUE(scsi_5380_attach(scsi) != NULL);
    image_t *img = image_create(g_path, NULL);
    ASSERT_TRUE(img != NULL);
    scsi_add_device(scsi, TARGET, "GS", "SCRATCH", "1.0", img, scsi_dev_hd, BLK, false);
    return scsi;
}

// Write one 5380 register the way the guest does.  Register select is A4-A6
// (see the decode in scsi.c write_uint8), so the register index shifts left 4.
static void wr(scsi_t *scsi, int reg, uint8_t val) {
    ncr5380_reg_write(scsi, (unsigned)reg, val);
}

// ...and read one back the same way.
static uint8_t rd(scsi_t *scsi, int reg) {
    return ncr5380_reg_read(scsi, (unsigned)reg, false);
}

// The first sequence that used to abort: select normally, then drive SEL/BSY a
// second time.  The second BSY-release reaches the end-of-selection branch with
// phase == command, which used to be `assert(phase == scsi_selection)`.
//
// ICR = SEL, SEL|BSY, SEL  completes a selection and lands in COMMAND; doing it
// again is what a driver does when it believes the bus is hung.
TEST(test_reselect_from_command_is_declined) {
    scsi_t *scsi = attach_disk();

    wr(scsi, NCR5380_ODR, 1 << TARGET | 1 << 7); // target + initiator ID on the data bus
    wr(scsi, NCR5380_ICR, ICR_SEL);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL); // selection completes -> COMMAND
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_command);

    // Round two.  Before the fix this aborted the process.
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL);

    // Declined: the live transaction is untouched, not restarted.
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_command);
    scsi_delete(scsi);
}

// The second, and by far the most frequently reached in the fuzz: a single
// write of MR.DMA while the bus is idle.  There is no REQ/ACK partner in BUS
// FREE, so on real silicon arming DMA transfers nothing.
TEST(test_dma_mode_in_bus_free_is_declined) {
    scsi_t *scsi = attach_disk();
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_bus_free);

    wr(scsi, NCR5380_MR, MR_DMA); // before the fix: SIGABRT

    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_bus_free);
    // "BSY must be active in order to set the DMA Mode bit" (S6.3)
    ASSERT_TRUE((rd(scsi, NCR5380_MR) & MR_DMA) == 0);
    scsi_delete(scsi);
}

// scsi_phase_arbitration: MR.ARBITRATE is only meaningful from BUS FREE.  Setting it
// mid-transaction must not drag a live bus backwards into arbitration.
TEST(test_arbitrate_outside_bus_free_is_declined) {
    scsi_t *scsi = attach_disk();

    wr(scsi, NCR5380_ODR, 1 << TARGET | 1 << 7);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_command);

    wr(scsi, NCR5380_MR, MR_ARBITRATE);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_command);
    scsi_delete(scsi);
}

// scsi_phase_selection: SEL asserted from a phase that is neither BUS FREE nor
// ARBITRATION.  Same rule -- the transaction in flight wins.
TEST(test_select_from_command_is_declined) {
    scsi_t *scsi = attach_disk();

    wr(scsi, NCR5380_ODR, 1 << TARGET | 1 << 7);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_command);

    wr(scsi, NCR5380_ICR, 0); // drop SEL
    wr(scsi, NCR5380_ICR, ICR_SEL); // re-assert from COMMAND
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_command);
    scsi_delete(scsi);
}

// Declining must not cost the bus its ability to work afterwards: a normal
// selection still succeeds once the guest stops driving nonsense.
TEST(test_bus_still_usable_after_declines) {
    scsi_t *scsi = attach_disk();

    wr(scsi, NCR5380_MR, MR_DMA); // declined (BUS FREE)
    wr(scsi, NCR5380_MR, MR_ARBITRATE); // legal from BUS FREE
    wr(scsi, NCR5380_MR, 0);
    wr(scsi, NCR5380_ODR, 1 << TARGET | 1 << 7); // target + initiator ID on the data bus
    wr(scsi, NCR5380_ICR, ICR_SEL);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_command);
    scsi_delete(scsi);
}

// A selection whose data bus carries only the initiator's ID names no
// target: nothing answers, so the bus goes free.  The empty mask used to
// decode as target 0 and select whatever device sat there.
TEST(test_select_with_no_target_bit_goes_free) {
    scsi_t *scsi = attach_disk(); // a device IS at ID 0

    wr(scsi, NCR5380_ODR, 1 << 7); // initiator only
    wr(scsi, NCR5380_ICR, ICR_SEL);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_bus_free);
    scsi_delete(scsi);
}

// A drive with no medium still answers selection: an empty CD-ROM drive is on
// the bus.  The 5380 path used to answer only for an ID holding an image, so
// System 7's CD driver never found an empty drive and a disc inserted later
// never mounted.
TEST(test_empty_cdrom_drive_answers_selection) {
    scsi_t *scsi = attach_disk();
    scsi_add_device(scsi, 3, "SONY", "CD-ROM CDU-8002", "1.8g", NULL, scsi_dev_cdrom, 2048, true);

    wr(scsi, NCR5380_ODR, 1 << 3 | 1 << 7);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_command);
    scsi_delete(scsi);
}

// ...and an ID with no device at all still does not.
TEST(test_select_of_absent_id_goes_free) {
    scsi_t *scsi = attach_disk();

    wr(scsi, NCR5380_ODR, 1 << 5 | 1 << 7);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_bus_free);
    scsi_delete(scsi);
}

// ANSI X3.131-1986 Table 5-1, the encoding every controller publishes: the 5380
// in CSR bits 4:2, the 53C96 in STATREG bits 2:0, the 53C825 in SSTAT1/SBCL,
// MESH in bus_status0.  Four chips carried four copies of this table and one of
// them had a hole in it -- MESH reported MESSAGE OUT as 0x00, DATA OUT.  Now
// there is one table, so this pins it.
TEST(phase_wire_bits_match_ansi_table_5_1) {
    ASSERT_EQ_INT(scsi_phase_wire_bits(scsi_data_out), 0x0); // -   -   -
    ASSERT_EQ_INT(scsi_phase_wire_bits(scsi_data_in), 0x1); // -   -   I/O
    ASSERT_EQ_INT(scsi_phase_wire_bits(scsi_command), 0x2); // -   C/D -
    ASSERT_EQ_INT(scsi_phase_wire_bits(scsi_status), 0x3); // -   C/D I/O
    ASSERT_EQ_INT(scsi_phase_wire_bits(scsi_message_out), 0x6); // MSG C/D -
    ASSERT_EQ_INT(scsi_phase_wire_bits(scsi_message_in), 0x7); // MSG C/D I/O

    // 0x4 and 0x5 are ANSI reserved and must never be produced.
    for (int p = 0; p <= 9; p++) {
        uint8_t v = scsi_phase_wire_bits(p);
        ASSERT_TRUE(v != 0x4 && v != 0x5);
    }

    // Outside an information transfer phase the three lines are deasserted, so
    // the field reads 000 -- not a sentinel.  Both the NCR 53C94/95/96 manual
    // (STATREG) and the SYM53C825A manual (SBCL) describe these bits as an
    // unlatched, true representation of the bus.
    ASSERT_EQ_INT(scsi_phase_wire_bits(scsi_bus_free), 0x0);
    ASSERT_EQ_INT(scsi_phase_wire_bits(scsi_arbitration), 0x0);
    ASSERT_EQ_INT(scsi_phase_wire_bits(scsi_selection), 0x0);
    ASSERT_EQ_INT(scsi_phase_wire_bits(scsi_reselection), 0x0);
}

// NCR 5380 design manual S8.3: "The NCR 5380 generates an interrupt when the
// RST signal (pin 16) transitions to true. ... This interrupt also occurs after
// setting the ASSERT RST bit (port 1, bit 7).  THIS INTERRUPT CANNOT BE
// DISABLED."
//
// It used to reach BSR[4] and stop there.  A bus reset clears the Mode
// Register, and scsi_update_irq() derived /IRQ purely from MR-gated sources --
// so the one source the manual says cannot be disabled was disabled by the
// reset that caused it.
TEST(bus_reset_raises_an_irq_that_no_mode_bit_gates) {
    scsi_t *scsi = attach_disk();
    // Mode register explicitly empty: no DMA, nothing enabled.  The reset
    // interrupt must not care.
    wr(scsi, NCR5380_MR, 0x00);
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active);

    wr(scsi, NCR5380_ICR, ICR_RST); // assert RST -- the bus reset
    ASSERT_TRUE(scsi_5380_of(scsi)->irq_active); // the PIN, not just the status bit
    ASSERT_TRUE((rd(scsi, NCR5380_BSR) & BSR_INT) != 0);

    // S6.9: reading the Reset Parity/Interrupt register clears the latch, and
    // the pin follows it down.
    (void)rd(scsi, NCR5380_RESET);
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active);
    ASSERT_TRUE((rd(scsi, NCR5380_BSR) & BSR_INT) == 0);
    scsi_delete(scsi);
}

// A chip /RESET is not a bus RST: it clears the latch rather than setting one,
// so a rebooting ROM sees an idle controller rather than an interrupt it never
// caused.
TEST(chip_reset_leaves_no_interrupt_behind) {
    scsi_t *scsi = attach_disk();
    wr(scsi, NCR5380_ICR, ICR_RST); // a bus reset first, so there IS a latch to clear
    ASSERT_TRUE(scsi_5380_of(scsi)->irq_active);

    scsi_reset_pin(scsi); // the 68k RESET instruction
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active);
    ASSERT_TRUE((rd(scsi, NCR5380_BSR) & BSR_INT) == 0);
    scsi_delete(scsi);
}

// Start DMA Send (S6.8.1) initiates a send.  DRQ means "the data register is
// ready to be read or written" (pin 22), so for a send it needs somewhere to
// send: an initiator-out phase, a target asking, and room for the byte.
//
// This used to raise DRQ unconditionally, so a Start DMA Send issued with no
// send to do -- in STATUS phase, say -- asserted DRQ and with it a VIA2 CA2
// edge.  No guest was measured doing that, which is exactly why it needs a
// test: nothing observable would notice it coming back.
TEST(start_dma_send_asserts_drq_only_when_there_is_a_send_to_do) {
    scsi_t *scsi = attach_disk();

    // Park the bus in STATUS with nothing to send.  A Start DMA Send here is
    // meaningless and must not raise DRQ.
    scsi->bus.phase = scsi_status;
    scsi->bus.req = true;
    scsi_5380_of(scsi)->reg.bsr &= (uint8_t)~BSR_DR;
    wr(scsi, NCR5380_MR, MR_DMA);
    wr(scsi, NCR5380_DMA, 0x00); // the write's data is meaningless per S6.8
    ASSERT_TRUE((rd(scsi, NCR5380_BSR) & BSR_DR) == 0);
    ASSERT_TRUE(!scsi_5380_of(scsi)->drq_active);

    scsi_delete(scsi);
}

// ...and the ordinary case still works: an out phase with the target asking.
TEST(start_dma_send_asserts_drq_in_an_out_phase) {
    scsi_t *scsi = attach_disk();

    scsi->bus.phase = scsi_data_out;
    scsi->bus.req = true;
    scsi->buf.size = 0;
    scsi->buf.max = 512;
    scsi_5380_of(scsi)->reg.bsr &= (uint8_t)~BSR_DR;
    wr(scsi, NCR5380_MR, MR_DMA);
    wr(scsi, NCR5380_DMA, 0x00);
    ASSERT_TRUE((rd(scsi, NCR5380_BSR) & BSR_DR) != 0);

    scsi_delete(scsi);
}

// TCR is the phase the initiator expects; the target never sees it.  A driver
// that has taken part of a DATA IN transfer and programs TCR for STATUS leaves
// the target in DATA IN, and drains the rest itself (SCSIComplete bit-buckets
// it by programmed I/O) -- after which the target reaches STATUS on its own,
// with nothing left staged: scsi_phase_status() owns resetting the buffer, which
// the checkpoint saves as [0 .. pos + size).
TEST(tcr_write_does_not_change_the_target_phase) {
    scsi_t *scsi = attach_disk();

    wr(scsi, NCR5380_ODR, 1 << TARGET | 1 << 7);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL); // selection completes -> COMMAND
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_command);

    // READ(6), two blocks.  The CDB goes out through the ODR the way a
    // programmed-I/O driver sends it.
    const uint8_t cdb[6] = {0x08, 0x00, 0x00, 0x00, 0x02, 0x00};
    for (int i = 0; i < 6; i++) {
        wr(scsi, NCR5380_ODR, cdb[i]);
        wr(scsi, NCR5380_ICR, ICR_DB | ICR_ACK);
        wr(scsi, NCR5380_ICR, ICR_DB);
    }
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_data_in);
    ASSERT_TRUE(scsi->buf.size == 2u * BLK); // the whole transfer is staged

    // Take a few bytes, then program TCR for STATUS.
    for (int i = 0; i < 4; i++) {
        (void)rd(scsi, NCR5380_CDR);
        wr(scsi, NCR5380_ICR, ICR_ACK);
        wr(scsi, NCR5380_ICR, 0);
    }
    wr(scsi, NCR5380_TCR, 3); // C/D | I/O
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_data_in); // the target is still sending
    ASSERT_TRUE((rd(scsi, NCR5380_BSR) & BSR_PM) == 0); // ...and the chip reports the mismatch

    // Bit-bucket the rest by PIO
    for (int i = 4; i < 2 * BLK; i++) {
        (void)rd(scsi, NCR5380_CDR);
        wr(scsi, NCR5380_ICR, ICR_ACK);
        wr(scsi, NCR5380_ICR, 0);
    }
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_status);
    ASSERT_EQ_INT((int)scsi->buf.size, 0);
    ASSERT_EQ_INT(scsi->buf.max, 0);
    ASSERT_EQ_INT((int)scsi->buf.pos, 0);
    scsi_delete(scsi);
}

// ...and the ordinary ending clears it too: a command that runs to completion
// leaves nothing staged either, so a checkpoint taken between commands carries
// no transfer payload at all.
TEST(a_completed_command_leaves_no_staged_bytes) {
    scsi_t *scsi = attach_disk();

    wr(scsi, NCR5380_ODR, 1 << TARGET | 1 << 7);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL);

    // TEST UNIT READY: no data phase at all, straight to STATUS.
    const uint8_t cdb[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    for (int i = 0; i < 6; i++) {
        wr(scsi, NCR5380_ODR, cdb[i]);
        wr(scsi, NCR5380_ICR, ICR_DB | ICR_ACK);
        wr(scsi, NCR5380_ICR, ICR_DB);
    }
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_status);
    ASSERT_EQ_INT((int)scsi->buf.size, 0);
    ASSERT_EQ_INT(scsi->buf.max, 0);
    ASSERT_EQ_INT((int)scsi->buf.pos, 0);
    scsi_delete(scsi);
}

// ============================================================
// MESSAGE OUT through the shared message session
// ============================================================

// Select TARGET and run TEST UNIT READY to STATUS, then raise ATN under the
// ACK of the status byte: the target answers with MESSAGE OUT.  `first` is the
// first message byte, latched in ODR before ACK drops; `atn` says whether the
// initiator still holds ATN (more bytes to come) when it does.
static scsi_t *enter_message_out(uint8_t first, bool atn) {
    scsi_t *scsi = attach_disk();
    wr(scsi, NCR5380_ODR, 1 << TARGET | 1 << 7);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    for (int i = 0; i < 6; i++) {
        wr(scsi, NCR5380_ODR, 0x00);
        wr(scsi, NCR5380_ICR, ICR_DB | ICR_ACK);
        wr(scsi, NCR5380_ICR, ICR_DB);
    }
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_status);
    wr(scsi, NCR5380_ICR, ICR_ACK); // ACK the status byte: REQ drops
    wr(scsi, NCR5380_ICR, ICR_ACK | ICR_ATN); // ...and ATN under it: the target goes to MESSAGE OUT
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_message_out);
    wr(scsi, NCR5380_ODR, first);
    wr(scsi, NCR5380_ICR, atn ? (ICR_DB | ICR_ATN) : ICR_DB); // ACK released: the target takes the byte
    return scsi;
}

// One more MESSAGE OUT byte over the REQ/ACK handshake.  The initiator drops
// ATN before the ACK of the LAST byte (SCSI-2 5.1.9), which is how the target
// knows the message is over.
static void message_out_byte(scsi_t *scsi, uint8_t byte, bool last) {
    uint8_t atn = last ? 0 : ICR_ATN;
    wr(scsi, NCR5380_ODR, byte);
    wr(scsi, NCR5380_ICR, ICR_DB | atn);
    wr(scsi, NCR5380_ICR, ICR_DB | atn | ICR_ACK);
    wr(scsi, NCR5380_ICR, ICR_DB | atn);
}

// Read one MESSAGE IN byte over the REQ/ACK handshake.
static uint8_t message_in_byte(scsi_t *scsi) {
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_message_in);
    uint8_t b = rd(scsi, NCR5380_CDR);
    wr(scsi, NCR5380_ICR, ICR_ACK);
    wr(scsi, NCR5380_ICR, 0);
    return b;
}

// A single-byte message completes the command with GOOD status, as it always
// did: the 5380 path has no other use for one.
TEST(message_out_single_byte_completes_with_good_status) {
    scsi_t *scsi = enter_message_out(0x80, false); // IDENTIFY, LUN 0
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_status);
    ASSERT_EQ_INT(rd(scsi, NCR5380_CDR), 0x00); // GOOD
    scsi_delete(scsi);
}

// ABORT ($06) and BUS DEVICE RESET ($0C) release the bus.
TEST(message_out_abort_goes_bus_free) {
    scsi_t *scsi = enter_message_out(0x06, false);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_bus_free);
    scsi_delete(scsi);
    scsi = enter_message_out(0x0C, false);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_bus_free);
    scsi_delete(scsi);
}

// An extended message is several bytes long, and the target keeps MESSAGE OUT
// while ATN says more are coming.  The 5380 path used to decode each byte on
// its own: the $01 that opens an SDTR was "unhandled -- complete with GOOD
// status", so the target walked off to STATUS after the first byte and the
// other four landed in the wrong phase.  MESH and the 53C8xx always ran the
// whole message through scsi_msgsession; now the 5380 does too, and the
// target answers the SDTR -- asynchronous, offset 0, the only transfer mode a
// 5380 has -- before completing.
TEST(message_out_sdtr_is_collected_and_answered) {
    scsi_t *scsi = enter_message_out(0x01, true); // EXTENDED ...
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_message_out); // ...more to come
    message_out_byte(scsi, 0x03, false); // length
    message_out_byte(scsi, 0x01, false); // SDTR
    message_out_byte(scsi, 0x19, false); // period 100 ns
    message_out_byte(scsi, 0x0F, true); // offset 15, the last byte
    ASSERT_EQ_INT(message_in_byte(scsi), 0x01); // EXTENDED
    ASSERT_EQ_INT(message_in_byte(scsi), 0x03);
    ASSERT_EQ_INT(message_in_byte(scsi), 0x01); // SDTR
    ASSERT_EQ_INT(message_in_byte(scsi), 0x19); // the period stands
    ASSERT_EQ_INT(message_in_byte(scsi), 0x00); // offset 0: asynchronous
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_status);
    ASSERT_EQ_INT(rd(scsi, NCR5380_CDR), 0x00); // GOOD
    ASSERT_EQ_INT(scsi_5380_of(scsi)->msg.out_len, 0); // the session is spent
    scsi_delete(scsi);
}

// An extended message nobody implements is rejected (SCSI-2 6.6.2), not
// swallowed.
TEST(message_out_unknown_extended_message_is_rejected) {
    scsi_t *scsi = enter_message_out(0x01, true);
    message_out_byte(scsi, 0x02, false); // length 2
    message_out_byte(scsi, 0x7F, false); // a vendor code
    message_out_byte(scsi, 0x00, true);
    ASSERT_EQ_INT(message_in_byte(scsi), 0x07); // MESSAGE REJECT
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_status);
    scsi_delete(scsi);
}

// ============================================================
// The /IRQ latch: edges, not levels
// ============================================================

// Park the bus in `phase` with REQ and BSY up and let the chip see it, so the
// next evaluation starts from that state.
static void park(scsi_t *scsi, scsi_phase_t phase, uint8_t tcr) {
    scsi->bus.phase = phase;
    scsi->bus.req = scsi->bus.bsy = true;
    wr(scsi, NCR5380_TCR, tcr);
    wr(scsi, NCR5380_MR, MR_DMA);
    scsi_update_irq(scsi);
}

// The bus going free under MR.DMA with TCR still describing the last phase: no
// REQ goes true, so there is no phase-mismatch interrupt (S8.5).
TEST(bus_free_under_dma_raises_no_interrupt) {
    scsi_t *scsi = attach_disk();
    park(scsi, scsi_status, 3); // STATUS, TCR matching
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active);
    scsi_phase_free(scsi);
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active);
    scsi_delete(scsi);
}

// A TCR write that creates a mismatch while REQ is already true is not an
// edge either.
TEST(tcr_mismatch_with_req_already_high_raises_no_interrupt) {
    scsi_t *scsi = attach_disk();
    park(scsi, scsi_data_in, 1); // DATA IN, TCR matching
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active);
    wr(scsi, NCR5380_TCR, 3);
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active);
    scsi_delete(scsi);
}

// REQ going true in a phase TCR does not describe latches /IRQ, and the latch
// holds after MR.DMA is cleared until the Reset Parity/Interrupt read (S6.9).
// Clearing MR.DMA does clear END OF DMA; the read does not (S6.7).
TEST(mismatch_on_req_edge_latches_until_register_7_read) {
    scsi_t *scsi = attach_disk();
    park(scsi, scsi_command, 2); // COMMAND, TCR matching
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active);
    scsi_phase_data_in(scsi, 4); // REQ in DATA IN while TCR says COMMAND
    ASSERT_TRUE(scsi_5380_of(scsi)->irq_active);
    ASSERT_TRUE((rd(scsi, NCR5380_BSR) & BSR_INT) != 0);
    scsi_5380_of(scsi)->end_of_dma = true; // the end of DMA, while the latch is set
    scsi_update_irq(scsi);
    (void)rd(scsi, NCR5380_RESET);
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active);
    ASSERT_TRUE((rd(scsi, NCR5380_BSR) & BSR_EDMA) != 0); // EDMA survives the read
    scsi_5380_of(scsi)->irq_latch = true; // latch again, then leave DMA mode
    scsi_update_irq(scsi);
    wr(scsi, NCR5380_MR, 0);
    ASSERT_TRUE(scsi_5380_of(scsi)->irq_active); // the latch survives MR.DMA=0
    ASSERT_TRUE((rd(scsi, NCR5380_BSR) & BSR_EDMA) == 0); // ...EDMA does not
    (void)rd(scsi, NCR5380_RESET);
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active);
    scsi_delete(scsi);
}

// END OF DMA interrupts only with ENABLE EOP INTERRUPT (MR bit 3) set (S8.2:
// the EOP "will set the END OF DMA status bit ... and will optionally generate
// an interrupt if ENABLE EOP INTERRUPT bit (port 2, bit 3) is true").  The
// status bit is set either way.  Every non-IIfx Mac driver arms pseudo-DMA
// with MR=$02 and so never takes this interrupt; the IIfx's drivers use $0A.
TEST(end_of_dma_interrupts_only_when_enabled) {
    scsi_t *scsi = attach_disk();
    park(scsi, scsi_data_in, 1); // DATA IN, TCR matching, MR=DMA only
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active);
    scsi_5380_of(scsi)->end_of_dma = true;
    scsi_update_irq(scsi);
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active); // no interrupt...
    ASSERT_TRUE((rd(scsi, NCR5380_BSR) & BSR_EDMA) != 0); // ...but the bit is set
    scsi_signal_eop(scsi); // an external EOP pulse: likewise
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active);

    wr(scsi, NCR5380_MR, MR_DMA | MR_EOP_INT); // enable, then a fresh EOP
    scsi_signal_eop(scsi);
    ASSERT_TRUE(scsi_5380_of(scsi)->irq_active);
    ASSERT_TRUE((rd(scsi, NCR5380_BSR) & BSR_INT) != 0);
    (void)rd(scsi, NCR5380_RESET);
    ASSERT_TRUE(!scsi_5380_of(scsi)->irq_active);

    wr(scsi, NCR5380_MR, 0); // leaving DMA mode clears END OF DMA (S6.7)
    park(scsi, scsi_data_in, 1);
    wr(scsi, NCR5380_MR, MR_DMA | MR_EOP_INT);
    scsi_5380_of(scsi)->end_of_dma = true; // END OF DMA rising, enabled
    scsi_update_irq(scsi);
    ASSERT_TRUE(scsi_5380_of(scsi)->irq_active);
    scsi_delete(scsi);
}

// AIP and LA are read-only status (S6.2): AIP holds from ARBITRATE until it is
// reset, whatever the ICR writes in between; written bits 5 and 6 (DIFF ENBL,
// TEST MODE) never read back.
TEST(icr_aip_is_derived_not_stored) {
    scsi_t *scsi = attach_disk();
    wr(scsi, NCR5380_ICR, ICR_AIP | ICR_LA);
    ASSERT_EQ_INT(rd(scsi, NCR5380_ICR) & (ICR_AIP | ICR_LA), 0);
    wr(scsi, NCR5380_ODR, 1 << 7);
    wr(scsi, NCR5380_MR, MR_ARBITRATE);
    ASSERT_TRUE((rd(scsi, NCR5380_ICR) & ICR_AIP) != 0);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY); // the next step after winning
    ASSERT_TRUE((rd(scsi, NCR5380_ICR) & ICR_AIP) != 0); // still arbitrating
    ASSERT_TRUE((rd(scsi, NCR5380_ICR) & ICR_LA) == 0);
    wr(scsi, NCR5380_MR, 0);
    ASSERT_TRUE((rd(scsi, NCR5380_ICR) & ICR_AIP) == 0);
    scsi_delete(scsi);
}

// BSR's ACK and ATN and CSR's SEL are the bus lines this initiator drives from
// the ICR, outside loopback too (S6.5, S6.7).
TEST(bsr_and_csr_reflect_icr_driven_lines) {
    scsi_t *scsi = attach_disk();
    wr(scsi, NCR5380_ICR, ICR_SEL);
    ASSERT_TRUE((rd(scsi, NCR5380_CSR) & CSR_SEL) != 0);
    wr(scsi, NCR5380_ICR, 0);
    ASSERT_TRUE((rd(scsi, NCR5380_CSR) & CSR_SEL) == 0);
    park(scsi, scsi_data_in, 1);
    wr(scsi, NCR5380_ICR, ICR_ACK | ICR_ATN);
    uint8_t bsr = rd(scsi, NCR5380_BSR);
    ASSERT_TRUE((bsr & BSR_ACK) != 0);
    ASSERT_TRUE((bsr & BSR_ATN) != 0);
    scsi_delete(scsi);
}

// ATN raised during DATA OUT to send NO OPERATION: the target takes the
// message and returns to DATA OUT, and the write completes with every byte.
TEST(message_out_during_data_out_resumes_the_transfer) {
    scsi_t *scsi = attach_disk();
    wr(scsi, NCR5380_ODR, 1 << TARGET | 1 << 7);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    const uint8_t cdb[6] = {0x0A, 0x00, 0x00, 0x03, 0x01, 0x00}; // WRITE(6) LBA 3, 1 block
    for (int i = 0; i < 6; i++) {
        wr(scsi, NCR5380_ODR, cdb[i]);
        wr(scsi, NCR5380_ICR, ICR_DB | ICR_ACK);
        wr(scsi, NCR5380_ICR, ICR_DB);
    }
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_data_out);
    for (int i = 0; i < 10; i++) {
        wr(scsi, NCR5380_ODR, (uint8_t)(0xA0 + i));
        wr(scsi, NCR5380_ICR, ICR_DB | ICR_ACK);
        wr(scsi, NCR5380_ICR, ICR_DB);
    }
    // The eleventh byte's ACK, with ATN raised under it
    wr(scsi, NCR5380_ODR, 0xAA);
    wr(scsi, NCR5380_ICR, ICR_DB | ICR_ACK);
    wr(scsi, NCR5380_ICR, ICR_DB | ICR_ACK | ICR_ATN);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_message_out);
    wr(scsi, NCR5380_ODR, 0x08); // NO OPERATION
    wr(scsi, NCR5380_ICR, ICR_DB); // ATN and ACK dropped: the message is over
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_data_out);
    for (int i = 11; i < BLK; i++) {
        wr(scsi, NCR5380_ODR, (uint8_t)i);
        wr(scsi, NCR5380_ICR, ICR_DB | ICR_ACK);
        wr(scsi, NCR5380_ICR, ICR_DB);
    }
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_status);
    ASSERT_EQ_INT(rd(scsi, NCR5380_CDR), 0x00); // GOOD
    uint8_t blk[BLK];
    ASSERT_TRUE(disk_read_data(scsi_device_image(scsi, TARGET), 3 * BLK, blk, BLK) == BLK);
    ASSERT_EQ_INT(blk[0], 0xA0);
    ASSERT_EQ_INT(blk[10], 0xAA);
    ASSERT_EQ_INT(blk[11], 11);
    scsi_delete(scsi);
}

// A command to a logical unit other than 0 is refused with LOGICAL UNIT NOT
// SUPPORTED (SCSI-2 7.5.3) rather than reaching the LUN-0 device.
TEST(command_to_lun_1_is_refused) {
    scsi_t *scsi = attach_disk();
    wr(scsi, NCR5380_ODR, 1 << TARGET | 1 << 7);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    const uint8_t cdb[6] = {0x00, 0x20, 0x00, 0x00, 0x00, 0x00}; // TEST UNIT READY, LUN 1
    for (int i = 0; i < 6; i++) {
        wr(scsi, NCR5380_ODR, cdb[i]);
        wr(scsi, NCR5380_ICR, ICR_DB | ICR_ACK);
        wr(scsi, NCR5380_ICR, ICR_DB);
    }
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_status);
    ASSERT_EQ_INT(rd(scsi, NCR5380_CDR), STATUS_CHECK_CONDITION);
    ASSERT_EQ_INT(scsi->devices[TARGET].sense.key, SENSE_ILLEGAL_REQUEST);
    ASSERT_EQ_INT(scsi->devices[TARGET].sense.asc, ASC_LUN_NOT_SUPPORTED);
    scsi_delete(scsi);
}

// Send a six-byte CDB to TARGET over programmed I/O and return the phase after.
static int send_cdb6(scsi_t *scsi, const uint8_t cdb[6]) {
    wr(scsi, NCR5380_ODR, 1 << TARGET | 1 << 7);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    wr(scsi, NCR5380_ICR, ICR_SEL | ICR_BSY);
    wr(scsi, NCR5380_ICR, ICR_SEL);
    for (int i = 0; i < 6; i++) {
        wr(scsi, NCR5380_ODR, cdb[i]);
        wr(scsi, NCR5380_ICR, ICR_DB | ICR_ACK);
        wr(scsi, NCR5380_ICR, ICR_DB);
    }
    return scsi_get_bus_phase(scsi);
}

// A hard disk refuses a MODE SENSE page it does not have (SCSI-2 8.2.10)
// instead of answering GOOD with an empty page area; page 01h is answered.
TEST(hd_mode_sense_refuses_an_unknown_page) {
    scsi_t *scsi = attach_disk();
    const uint8_t caching[6] = {0x1A, 0x00, 0x08, 0x00, 0xFF, 0x00};
    ASSERT_EQ_INT(send_cdb6(scsi, caching), scsi_status);
    ASSERT_EQ_INT(rd(scsi, NCR5380_CDR), STATUS_CHECK_CONDITION);
    ASSERT_EQ_INT(scsi->devices[TARGET].sense.asc, ASC_INVALID_FIELD_IN_CDB);
    scsi_delete(scsi);

    scsi = attach_disk();
    const uint8_t page1[6] = {0x1A, 0x00, 0x01, 0x00, 0xFF, 0x00};
    ASSERT_EQ_INT(send_cdb6(scsi, page1), scsi_data_in);
    ASSERT_EQ_INT((int)scsi->buf.size, 4 + 8 + 12); // header, descriptor, page 1
    scsi_delete(scsi);
}

int main(void) {
    make_disk();
    RUN(phase_wire_bits_match_ansi_table_5_1);
    RUN(start_dma_send_asserts_drq_only_when_there_is_a_send_to_do);
    RUN(start_dma_send_asserts_drq_in_an_out_phase);
    RUN(tcr_write_does_not_change_the_target_phase);
    RUN(a_completed_command_leaves_no_staged_bytes);
    RUN(bus_reset_raises_an_irq_that_no_mode_bit_gates);
    RUN(chip_reset_leaves_no_interrupt_behind);
    RUN(test_reselect_from_command_is_declined);
    RUN(test_dma_mode_in_bus_free_is_declined);
    RUN(test_arbitrate_outside_bus_free_is_declined);
    RUN(test_select_from_command_is_declined);
    RUN(test_bus_still_usable_after_declines);
    RUN(test_select_with_no_target_bit_goes_free);
    RUN(test_empty_cdrom_drive_answers_selection);
    RUN(test_select_of_absent_id_goes_free);
    RUN(message_out_single_byte_completes_with_good_status);
    RUN(message_out_abort_goes_bus_free);
    RUN(message_out_sdtr_is_collected_and_answered);
    RUN(message_out_unknown_extended_message_is_rejected);
    RUN(bus_free_under_dma_raises_no_interrupt);
    RUN(tcr_mismatch_with_req_already_high_raises_no_interrupt);
    RUN(mismatch_on_req_edge_latches_until_register_7_read);
    RUN(end_of_dma_interrupts_only_when_enabled);
    RUN(icr_aip_is_derived_not_stored);
    RUN(bsr_and_csr_reflect_icr_driven_lines);
    RUN(message_out_during_data_out_resumes_the_transfer);
    RUN(command_to_lun_1_is_refused);
    RUN(hd_mode_sense_refuses_an_unknown_page);
    unlink(g_path);
    printf("All scsi_registers tests passed\n");
    return 0;
    return true;
}
