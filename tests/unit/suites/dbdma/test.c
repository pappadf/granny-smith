// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// DBDMA engine unit test.
//
// Drives the real core/peripherals/dbdma.c against a flat guest-memory array and a
// scripted device port.  Register values on this API are already in the
// little-endian register domain (the island dispatcher owns the bus-edge
// swap), so the test writes the same constants a driver would compose
// with stwbrx.  Sequences pinned here:
//
//  1. Control mask/value writes and the synchronous status transitions
//     behind the canonical Linux/OSF poll loops (stop, reset, start).
//  2. A full OUTPUT program: data delivered, resCount/xferStatus written
//     back, the channel interrupt raised AFTER the write-back, cmdptr
//     parked on the STOP descriptor.
//  3. Device stalls mid-command and dbdma_kick resumption (INPUT).
//  4. The NOP+branch ring idiom and the runaway-budget guard.
//  5. The STOP/WAKE descriptor-overwrite idiom (commit rule: descriptors
//     are refetched, never cached).
//  6. STORE_QUAD / LOAD_QUAD, conditional branch/wait/interrupt against
//     the select registers and the device's s-bits, host s-bit latches,
//     cmdptr write protection while running, partial-residual write-back
//     on stop.
//  7. The result word written by every command but STOP (no interrupt
//     needed), a quad as one scalar bus access, and the port's stop hook
//     on a RUN clear.

#include "checkpoint.h"
#include "dbdma.h"
#include "test_assert.h"

#include <stdint.h>
#include <string.h>

// ============================================================================
// Recording checkpoint stream (a real byte round-trip, unlike the no-op
// stub) — the engine only calls the two data movers.
// ============================================================================

static uint8_t s_cp_buf[4096];
static size_t s_cp_w, s_cp_r;

void system_write_checkpoint_data_loc(checkpoint_t *cp, const void *data, size_t size, const char *tag,
                                      const char *file, int line) {
    (void)tag;
    (void)cp;
    (void)file;
    (void)line;
    memcpy(s_cp_buf + s_cp_w, data, size);
    s_cp_w += size;
}

void system_read_checkpoint_data_loc(checkpoint_t *cp, void *data, size_t size, const char *tag, const char *file,
                                     int line) {
    (void)tag;
    (void)cp;
    (void)file;
    (void)line;
    memcpy(data, s_cp_buf + s_cp_r, size);
    s_cp_r += size;
}

// ============================================================================
// Guest memory + hooks
// ============================================================================

#define MEM_SIZE 0x10000
static uint8_t s_mem[MEM_SIZE];

static void mem_read(void *ctx, uint32_t phys, uint8_t *buf, uint32_t len) {
    (void)ctx;
    ASSERT_TRUE(phys + len <= MEM_SIZE);
    memcpy(buf, s_mem + phys, len);
}

static void mem_write(void *ctx, uint32_t phys, const uint8_t *buf, uint32_t len) {
    (void)ctx;
    ASSERT_TRUE(phys + len <= MEM_SIZE);
    memcpy(s_mem + phys, buf, len);
}

// Little-endian guest-memory accessors for building/reading descriptors.
static void poke32(uint32_t addr, uint32_t v) {
    s_mem[addr] = (uint8_t)v;
    s_mem[addr + 1] = (uint8_t)(v >> 8);
    s_mem[addr + 2] = (uint8_t)(v >> 16);
    s_mem[addr + 3] = (uint8_t)(v >> 24);
}

static uint32_t peek32(uint32_t addr) {
    return (uint32_t)s_mem[addr] | ((uint32_t)s_mem[addr + 1] << 8) | ((uint32_t)s_mem[addr + 2] << 16) |
           ((uint32_t)s_mem[addr + 3] << 24);
}

// Build one descriptor at `addr` in the driver's commit order (result,
// data32, address first; operation LAST — Apple's MakeCCDescriptor rule).
static void desc(uint32_t addr, uint32_t op, uint32_t data_addr, uint32_t cmd_dep) {
    poke32(addr + 12, 0);
    poke32(addr + 8, cmd_dep);
    poke32(addr + 4, data_addr);
    poke32(addr, op);
}

// Operation-word builder: cmd nibble 31:28, key 26:24, i 21:20, b 19:18,
// w 17:16, reqCount 15:0 (Linux struct dbdma_cmd bit positions).
static uint32_t op(uint32_t cmd, uint32_t i, uint32_t b, uint32_t w, uint32_t req) {
    return (cmd << 28) | (i << 20) | (b << 18) | (w << 16) | (req & 0xFFFFu);
}

#define OUTPUT_MORE 0u
#define OUTPUT_LAST 1u
#define INPUT_MORE  2u
#define INPUT_LAST  3u
#define STORE_QUAD  4u
#define LOAD_QUAD   5u
#define NOP_CMD     6u
#define STOP_CMD    7u

#define NEVER  0u
#define IFSET  1u
#define IFCLR  2u
#define ALWAYS 3u

// ============================================================================
// Scripted device port
// ============================================================================

static uint8_t s_dev_data[1024]; // bytes the device produced/consumed
static int s_dev_len; // bytes recorded (out) / staged (in)
static int s_dev_pos; // in-side read cursor
static int s_dev_budget; // max bytes the port moves per call batch (-1 = all)
static uint8_t s_dev_sbits; // live device status bits

static int dev_out(void *ctx, const uint8_t *buf, int len) {
    (void)ctx;
    int n = (s_dev_budget < 0 || len <= s_dev_budget) ? len : s_dev_budget;
    if (s_dev_budget > 0)
        s_dev_budget -= n;
    memcpy(s_dev_data + s_dev_len, buf, (size_t)n);
    s_dev_len += n;
    return n;
}

static int dev_in(void *ctx, uint8_t *buf, int len) {
    (void)ctx;
    int avail = s_dev_len - s_dev_pos;
    int n = len < avail ? len : avail;
    if (s_dev_budget >= 0 && n > s_dev_budget)
        n = s_dev_budget;
    if (s_dev_budget > 0)
        s_dev_budget -= n;
    memcpy(buf, s_dev_data + s_dev_pos, (size_t)n);
    s_dev_pos += n;
    return n;
}

static uint8_t dev_s_bits(void *ctx) {
    (void)ctx;
    return s_dev_sbits;
}

static void dev_reset(void) {
    memset(s_dev_data, 0, sizeof(s_dev_data));
    s_dev_len = 0;
    s_dev_pos = 0;
    s_dev_budget = -1;
    s_dev_sbits = 0;
}

// ============================================================================
// Interrupt recorder — snapshots the result field AT interrupt time so
// the write-back-before-interrupt order is directly asserted.
// ============================================================================

static int s_irq_count;
static int s_irq_chan;
static uint32_t s_irq_watch_addr; // descriptor whose result we snapshot
static uint32_t s_irq_result; // result field content at irq delivery

static void irq_hook(void *ctx, uint32_t chan) {
    (void)ctx;
    s_irq_count++;
    s_irq_chan = chan;
    if (s_irq_watch_addr)
        s_irq_result = peek32(s_irq_watch_addr + 12);
}

static void irq_reset(void) {
    s_irq_count = 0;
    s_irq_chan = -1;
    s_irq_watch_addr = 0;
    s_irq_result = 0;
}

// ============================================================================
// Fixture
// ============================================================================

static dbdma_t *s_d;

// Fresh engine with hooks and a port on channel 0 (and none on 1).
static void fixture(void) {
    static dbdma_port_t port;
    if (s_d)
        dbdma_delete(s_d);
    s_d = dbdma_init(DBDMA_CHANNELS_GRAND_CENTRAL);
    static const dma_mem_port_t mem_port = {.read_block = mem_read, .write_block = mem_write};
    *dbdma_mem(s_d) = mem_port;
    pulse_connect(dbdma_irq(s_d), irq_hook, NULL);
    port.out = dev_out;
    port.in = dev_in;
    port.s_bits = dev_s_bits;
    port.ctx = NULL;
    *dbdma_chan_port(s_d, 0) = port;
    memset(s_mem, 0, sizeof(s_mem));
    dev_reset();
    irq_reset();
}

static uint32_t status(int chan) {
    return dbdma_reg_read(s_d, chan, DBDMA_REG_STATUS);
}

static void control(int chan, uint32_t v) {
    dbdma_reg_write(s_d, chan, DBDMA_REG_CONTROL, v);
}

static void start(int chan, uint32_t cmdptr) {
    dbdma_reg_write(s_d, chan, DBDMA_REG_CMDPTRLO, cmdptr);
    control(chan, (DBDMA_RUN << 16) | DBDMA_RUN); // the canonical start
}

// ============================================================================
// Tests
// ============================================================================

// Mask/value convention: only masked bits change; value bits without a
// mask bit are ignored; host s-bits latch and clear.
TEST(test_control_mask_value) {
    fixture();
    control(0, 0x00010001); // set s0
    ASSERT_EQ_INT((int)(status(0) & 0xFF), 0x01);
    control(0, 0x00020002); // set s1 — s0 must survive (unmasked)
    ASSERT_EQ_INT((int)(status(0) & 0xFF), 0x03);
    control(0, 0x0001FFFE); // mask s0, value bit clear -> s0 drops, s1 stays
    ASSERT_EQ_INT((int)(status(0) & 0xFF), 0x02);
    control(0, 0x0000FFFF); // empty mask: no change
    ASSERT_EQ_INT((int)(status(0) & 0xFF), 0x02);
    // Engine-owned bits cannot be SET from the host side.
    control(0, (DBDMA_ACTIVE << 16) | DBDMA_ACTIVE);
    ASSERT_EQ_INT((int)(status(0) & DBDMA_ACTIVE), 0);
}

// The canonical start: RUN set -> ACTIVE synchronously; program runs to
// its STOP; both canonical poll conditions read terminal immediately.
TEST(test_output_program) {
    fixture();
    for (int i = 0; i < 8; i++)
        s_mem[0x2000 + i] = (uint8_t)(0xA0 + i);
    desc(0x1000, op(OUTPUT_LAST, ALWAYS, NEVER, NEVER, 8), 0x2000, 0);
    desc(0x1010, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    s_irq_watch_addr = 0x1000;
    start(0, 0x1000);
    // Transfer happened, in order.
    ASSERT_EQ_INT(s_dev_len, 8);
    ASSERT_EQ_INT(memcmp(s_dev_data, s_mem + 0x2000, 8), 0);
    // STOP parked the channel ON the STOP descriptor, ACTIVE dropped.
    ASSERT_EQ_INT((int)(status(0) & DBDMA_ACTIVE), 0);
    ASSERT_EQ_INT((int)dbdma_reg_read(s_d, 0, DBDMA_REG_CMDPTRLO), 0x1010);
    // One interrupt, and the result field ALREADY held the write-back
    // when it fired: resCount 0, xferStatus with ACTIVE set.
    ASSERT_EQ_INT(s_irq_count, 1);
    ASSERT_EQ_INT(s_irq_chan, 0);
    ASSERT_EQ_INT((int)(s_irq_result & 0xFFFF), 0);
    ASSERT_TRUE(s_irq_result & ((uint32_t)DBDMA_ACTIVE << 16));
}

// The canonical stop and reset sequences terminate synchronously with a
// partial transfer's residual made guest-visible.
TEST(test_stop_reset_sequences) {
    fixture();
    desc(0x1000, op(INPUT_LAST, ALWAYS, NEVER, NEVER, 8), 0x2000, 0);
    desc(0x1010, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    // Device has only 3 bytes -> the command stalls mid-transfer.
    s_dev_data[0] = 0x11;
    s_dev_data[1] = 0x22;
    s_dev_data[2] = 0x33;
    s_dev_len = 3;
    start(0, 0x1000);
    ASSERT_TRUE(status(0) & DBDMA_ACTIVE);
    ASSERT_EQ_INT(s_irq_count, 0);
    ASSERT_EQ_INT(s_mem[0x2000], 0x11);
    ASSERT_EQ_INT(s_mem[0x2002], 0x33);
    // Canonical stop: clear RUN|FLUSH; poll condition (ACTIVE|FLUSH)==0
    // must hold on the very next read, and the residual is written back.
    control(0, (uint32_t)(DBDMA_RUN | DBDMA_FLUSH) << 16);
    ASSERT_EQ_INT((int)(status(0) & (DBDMA_ACTIVE | DBDMA_FLUSH)), 0);
    ASSERT_EQ_INT((int)(peek32(0x100C) & 0xFFFF), 5); // 8 requested - 3 moved
    // Canonical reset: clear everything; poll condition (RUN)==0.
    control(0, (uint32_t)(DBDMA_ACTIVE | DBDMA_DEAD | DBDMA_WAKE | DBDMA_FLUSH | DBDMA_PAUSE | DBDMA_RUN) << 16);
    ASSERT_EQ_INT((int)(status(0) & DBDMA_RUN), 0);
}

// A stalled INPUT resumes on the device's kick and completes.
TEST(test_stall_and_kick) {
    fixture();
    desc(0x1000, op(INPUT_LAST, ALWAYS, NEVER, NEVER, 6), 0x2000, 0);
    desc(0x1010, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    s_dev_len = 2; // two bytes now, four later
    s_dev_data[0] = 0x51;
    s_dev_data[1] = 0x52;
    start(0, 0x1000);
    ASSERT_TRUE(dbdma_active(s_d, 0));
    ASSERT_EQ_INT(s_irq_count, 0);
    // Device produces the rest and kicks.
    memcpy(s_dev_data + 2, "\x53\x54\x55\x56", 4);
    s_dev_len = 6;
    s_irq_watch_addr = 0x1000;
    dbdma_kick(s_d, 0);
    ASSERT_EQ_INT(s_irq_count, 1);
    ASSERT_EQ_INT((int)(s_irq_result & 0xFFFF), 0); // full transfer: residual 0
    ASSERT_EQ_INT(memcmp(s_mem + 0x2000, "\x51\x52\x53\x54\x55\x56", 6), 0);
    ASSERT_EQ_INT((int)(status(0) & DBDMA_ACTIVE), 0); // parked on STOP
}

// Setting PAUSE suspends the program and clears ACTIVE at once, so the
// set-PAUSE-then-poll-ACTIVE loop ends; clearing PAUSE resumes it.  A channel
// parked on its STOP stays parked when PAUSE is cleared.
TEST(test_pause_clears_active_and_resumes) {
    fixture();
    desc(0x1000, op(INPUT_LAST, ALWAYS, NEVER, NEVER, 4), 0x2000, 0);
    desc(0x1010, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    s_dev_len = 1; // one byte now: the command stalls
    s_dev_data[0] = 0x61;
    start(0, 0x1000);
    ASSERT_TRUE(status(0) & DBDMA_ACTIVE);
    control(0, (DBDMA_PAUSE << 16) | DBDMA_PAUSE);
    ASSERT_EQ_INT((int)(status(0) & DBDMA_ACTIVE), 0);
    memcpy(s_dev_data + 1, "\x62\x63\x64", 3);
    s_dev_len = 4;
    dbdma_kick(s_d, 0); // paused: nothing runs
    ASSERT_EQ_INT(s_irq_count, 0);
    control(0, DBDMA_PAUSE << 16); // clear PAUSE: the program resumes and completes
    ASSERT_EQ_INT(s_irq_count, 1);
    ASSERT_EQ_INT(memcmp(s_mem + 0x2000, "\x61\x62\x63\x64", 4), 0);
    ASSERT_EQ_INT((int)(status(0) & DBDMA_ACTIVE), 0); // parked on STOP
    control(0, (DBDMA_PAUSE << 16) | DBDMA_PAUSE);
    control(0, DBDMA_PAUSE << 16);
    ASSERT_EQ_INT((int)(status(0) & DBDMA_ACTIVE), 0); // still parked
}

// FLUSH on an INPUT command that has received nothing still writes its
// status (ACTIVE|FLUSH, full residual): the serial receive drivers' poll.
TEST(test_flush_idle_input_reports_status) {
    fixture();
    desc(0x1000, op(INPUT_MORE, NEVER, NEVER, NEVER, 768), 0x2000, 0);
    start(0, 0x1000);
    ASSERT_TRUE(dbdma_active(s_d, 0));
    ASSERT_EQ_INT((int)peek32(0x100C), 0);
    control(0, ((uint32_t)DBDMA_FLUSH << 16) | DBDMA_FLUSH);
    uint32_t result = peek32(0x100C);
    ASSERT_EQ_INT((int)(result & 0xFFFF), 768);
    ASSERT_TRUE(((result >> 16) & (DBDMA_ACTIVE | DBDMA_FLUSH)) == (DBDMA_ACTIVE | DBDMA_FLUSH));
    ASSERT_EQ_INT((int)(status(0) & DBDMA_FLUSH), 0); // self-cleared
    ASSERT_TRUE(dbdma_active(s_d, 0)); // still waiting for data
}

// Clearing RUN on an INPUT command that has received nothing writes the final
// status (ACTIVE, FLUSH clear, full residual), over a flush's partial one:
// Mac OS 8.1's serial driver retires the command on it.
TEST(test_stop_idle_input_reports_final_status) {
    fixture();
    desc(0x1000, op(INPUT_MORE, NEVER, NEVER, NEVER, 768), 0x2000, 0);
    start(0, 0x1000);
    control(0, ((uint32_t)DBDMA_FLUSH << 16) | DBDMA_FLUSH);
    control(0, (uint32_t)DBDMA_RUN << 16);
    uint32_t result = peek32(0x100C);
    ASSERT_EQ_INT((int)(result & 0xFFFF), 768);
    ASSERT_EQ_INT((int)((result >> 16) & (DBDMA_ACTIVE | DBDMA_FLUSH)), DBDMA_ACTIVE);
    ASSERT_EQ_INT((int)(status(0) & DBDMA_ACTIVE), 0);
    // A channel already parked on its STOP has no command to report
    desc(0x1100, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    start(0, 0x1100);
    control(0, (uint32_t)DBDMA_RUN << 16);
    ASSERT_EQ_INT((int)peek32(0x110C), 0);
}

// Frame devices (BMAC): `in_end` ends an INPUT command short at a frame's
// last byte, its residual the unused remainder; a frame ending exactly on
// a descriptor's last byte ends that descriptor only.  `out_last` fires
// once per OUTPUT_LAST, before the result write-back.
static bool s_frame_end;
static int s_in_end_calls, s_out_last_calls;
static uint32_t s_out_last_result;

static bool dev_in_end(void *ctx) {
    (void)ctx;
    s_in_end_calls++;
    bool e = s_frame_end;
    s_frame_end = false;
    return e;
}

static int dev_in_frame(void *ctx, uint8_t *buf, int len) {
    if (s_frame_end)
        return 0; // a boundary is pending
    int n = dev_in(ctx, buf, len);
    if (s_dev_pos == s_dev_len && n > 0)
        s_frame_end = true;
    return n;
}

static void dev_out_last(void *ctx) {
    (void)ctx;
    s_out_last_calls++;
    s_out_last_result = peek32(0x1010 + 12);
}

TEST(test_frame_boundaries) {
    fixture();
    dbdma_port_t p = {.out = dev_out,
                      .in = dev_in_frame,
                      .s_bits = dev_s_bits,
                      .ctx = NULL,
                      .out_last = dev_out_last,
                      .in_end = dev_in_end};
    *dbdma_chan_port(s_d, 0) = p;
    s_frame_end = false;
    s_in_end_calls = 0;
    // A 5-byte frame into a 16-byte INPUT_LAST: completes at 5, residual 11.
    memcpy(s_dev_data, "\x01\x02\x03\x04\x05", 5);
    s_dev_len = 5;
    desc(0x1000, op(INPUT_LAST, ALWAYS, NEVER, NEVER, 16), 0x2000, 0);
    desc(0x1010, op(INPUT_LAST, ALWAYS, NEVER, NEVER, 5), 0x2100, 0);
    desc(0x1020, op(INPUT_LAST, ALWAYS, NEVER, NEVER, 16), 0x2200, 0);
    desc(0x1030, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    start(0, 0x1000);
    ASSERT_EQ_INT(s_irq_count, 1);
    ASSERT_EQ_INT((int)(peek32(0x1000 + 12) & 0xFFFF), 11);
    // The next frame is exactly the second descriptor's size: it ends there
    // and the third waits rather than completing empty.
    memcpy(s_dev_data, "\x11\x12\x13\x14\x15", 5);
    s_dev_pos = 0;
    dbdma_kick(s_d, 0);
    ASSERT_EQ_INT(s_irq_count, 2);
    ASSERT_EQ_INT((int)(peek32(0x1010 + 12) & 0xFFFF), 0);
    ASSERT_EQ_INT((int)peek32(0x1020 + 12), 0);
    ASSERT_TRUE(dbdma_active(s_d, 0));
    ASSERT_EQ_INT(memcmp(s_mem + 0x2100, "\x11\x12\x13\x14\x15", 5), 0);

    // OUTPUT_MORE then OUTPUT_LAST: one out_last, after the last byte and
    // before the last descriptor's result is written.
    fixture();
    *dbdma_chan_port(s_d, 0) = p;
    s_out_last_calls = 0;
    s_out_last_result = 0xFFFFFFFFu;
    desc(0x1000, op(OUTPUT_MORE, NEVER, NEVER, NEVER, 3), 0x2000, 0);
    desc(0x1010, op(OUTPUT_LAST, NEVER, NEVER, NEVER, 3), 0x2003, 0);
    desc(0x1020, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    start(0, 0x1000);
    ASSERT_EQ_INT(s_out_last_calls, 1);
    ASSERT_EQ_INT(s_dev_len, 6);
    ASSERT_EQ_INT((int)s_out_last_result, 0); // not yet written back
    ASSERT_TRUE(peek32(0x1010 + 12) != 0);
}

// A rate-limited port yields mid-command and resumes on a kick.
//
// Without this, a port that never returns short -- MESH pops straight off
// the SCSI bus -- runs a whole data command inside the guest's
// control-register store: measured at 61,440 bytes in one run_channel call
// on suite-tnt's pm7500-76-hd, against the 2 KB per firing the AV and PDM families
// already observe for the same job.  The burst makes the channel yield the
// same way a short device return does, and the device's scheduler pump
// kicks it back on the bus's cadence.
TEST(test_port_burst_yields_mid_command_and_resumes) {
    fixture();
    dbdma_port_t p = {.out = dev_out, .in = dev_in, .s_bits = dev_s_bits, .burst = 4, .ctx = NULL};
    *dbdma_chan_port(s_d, 0) = p;

    // Ten bytes available up front: the device never stalls, only the burst
    // does.
    desc(0x1000, op(INPUT_LAST, ALWAYS, NEVER, NEVER, 10), 0x2000, 0);
    desc(0x1010, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    memcpy(s_dev_data, "\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0A", 10);
    s_dev_len = 10;

    s_irq_watch_addr = 0x1000;
    start(0, 0x1000);
    // Yielded after four bytes, still ACTIVE, no completion interrupt.
    ASSERT_TRUE(dbdma_active(s_d, 0));
    ASSERT_EQ_INT(s_irq_count, 0);
    ASSERT_EQ_INT(memcmp(s_mem + 0x2000, "\x01\x02\x03\x04", 4), 0);
    ASSERT_EQ_INT((int)s_mem[0x2004], 0); // and nothing past the burst

    dbdma_kick(s_d, 0); // the pump fires
    ASSERT_EQ_INT(s_irq_count, 0);
    ASSERT_EQ_INT(memcmp(s_mem + 0x2000, "\x01\x02\x03\x04\x05\x06\x07\x08", 8), 0);

    dbdma_kick(s_d, 0); // ...and the last two bytes finish it
    ASSERT_EQ_INT(s_irq_count, 1);
    ASSERT_EQ_INT((int)(s_irq_result & 0xFFFF), 0); // residual 0: nothing lost
    ASSERT_EQ_INT(memcmp(s_mem + 0x2000, "\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0A", 10), 0);
    ASSERT_EQ_INT((int)(status(0) & DBDMA_ACTIVE), 0); // parked on STOP
}

// burst = 0 is "as many as the device offers", which is what every port
// whose device is already rate-limited (AWACS, SWIM3, the SCC rings) relies
// on -- so the default must not have changed.
TEST(test_zero_burst_still_runs_a_command_to_completion) {
    fixture(); // channel 0's port leaves .burst at 0
    desc(0x1000, op(INPUT_LAST, ALWAYS, NEVER, NEVER, 10), 0x2000, 0);
    desc(0x1010, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    memcpy(s_dev_data, "\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0A", 10);
    s_dev_len = 10;
    start(0, 0x1000);
    ASSERT_EQ_INT(s_irq_count, 1); // all ten in one activation
    ASSERT_EQ_INT(memcmp(s_mem + 0x2000, "\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0A", 10), 0);
}

// A channel with no device port stalls its data command honestly.
TEST(test_no_port_stalls) {
    fixture();
    desc(0x1000, op(OUTPUT_LAST, ALWAYS, NEVER, NEVER, 4), 0x2000, 0);
    start(1, 0x1000); // channel 1 has no port
    ASSERT_TRUE(status(1) & DBDMA_ACTIVE);
    ASSERT_EQ_INT(s_irq_count, 0);
}

// NOP+BR_ALWAYS is the ring jump; a ring with a data command drains the
// device each lap, and a ring of pure NOPs trips the runaway guard
// without hanging the host.
TEST(test_nop_branch_ring) {
    fixture();
    // Ring: OUTPUT 4 @ $2000 -> NOP jump back to head.
    desc(0x1000, op(OUTPUT_MORE, NEVER, NEVER, NEVER, 4), 0x2000, 0);
    desc(0x1010, op(NOP_CMD, NEVER, ALWAYS, NEVER, 0), 0, 0x1000);
    poke32(0x2000, 0x64636261);
    s_dev_budget = 12; // three laps' worth, then the device stalls
    start(0, 0x1000);
    ASSERT_EQ_INT(s_dev_len, 12); // three laps drained
    ASSERT_TRUE(status(0) & DBDMA_ACTIVE); // stalled mid-lap 4
    ASSERT_TRUE(status(0) & DBDMA_BT); // last branch was taken
    // Pure-NOP ring on channel 1: the budget guard must return control.
    desc(0x3000, op(NOP_CMD, NEVER, ALWAYS, NEVER, 0), 0, 0x3000);
    start(1, 0x3000);
    ASSERT_TRUE(status(1) & DBDMA_ACTIVE); // parked, not dead, not hung
}

// The STOP/WAKE idiom: overwrite the parked-on STOP descriptor (commit
// order: operation last), then WAKE — the engine must refetch, not
// replay a cached copy.
TEST(test_stop_wake_overwrite) {
    fixture();
    poke32(0x2000, 0x71717171);
    desc(0x1000, op(OUTPUT_LAST, NEVER, NEVER, NEVER, 4), 0x2000, 0);
    desc(0x1010, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    start(0, 0x1000);
    ASSERT_EQ_INT(s_dev_len, 4);
    ASSERT_EQ_INT((int)(status(0) & DBDMA_ACTIVE), 0);
    ASSERT_TRUE(status(0) & DBDMA_RUN); // still enabled, just parked
    // Driver appends: the old STOP becomes OUTPUT_LAST(2), a new STOP
    // follows; then the WAKE control write restarts the channel.
    poke32(0x2100, 0x0000A2A1);
    desc(0x1020, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    desc(0x1010, op(OUTPUT_LAST, NEVER, NEVER, NEVER, 2), 0x2100, 0);
    control(0, (DBDMA_WAKE << 16) | DBDMA_WAKE);
    ASSERT_EQ_INT(s_dev_len, 6);
    ASSERT_EQ_INT(s_dev_data[4], 0xA1);
    ASSERT_EQ_INT(s_dev_data[5], 0xA2);
    ASSERT_EQ_INT((int)dbdma_reg_read(s_d, 0, DBDMA_REG_CMDPTRLO), 0x1020);
}

// STORE_QUAD writes its little-endian quad to memory; LOAD_QUAD reads
// one back into the descriptor's cmdDep field.
TEST(test_quads) {
    fixture();
    desc(0x1000, op(STORE_QUAD, NEVER, NEVER, NEVER, 4), 0x2000, 0xDEADBEEF);
    desc(0x1010, op(LOAD_QUAD, NEVER, NEVER, NEVER, 4), 0x2004, 0);
    desc(0x1020, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    poke32(0x2004, 0xCAFEF00D);
    start(0, 0x1000);
    ASSERT_EQ_INT((int)peek32(0x2000), (int)0xDEADBEEF);
    ASSERT_EQ_INT((int)peek32(0x1018), (int)0xCAFEF00D); // cmdDep write-back
    ASSERT_EQ_INT((int)dbdma_reg_read(s_d, 0, DBDMA_REG_CMDPTRLO), 0x1020);
}

// Every completed command but STOP writes its result word, interrupt or
// not: the active bit in xferStatus is the done flag a driver polls (a
// STORE_QUAD to a device register, then a wait for exactly that).
TEST(test_result_written_without_interrupt) {
    fixture();
    desc(0x1000, op(STORE_QUAD, NEVER, NEVER, NEVER, 4), 0x2000, 0x1);
    desc(0x1010, op(NOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    desc(0x1020, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    start(0, 0x1000);
    ASSERT_EQ_INT(s_irq_count, 0);
    ASSERT_EQ_INT((int)(peek32(0x100C) >> 16) & (DBDMA_RUN | DBDMA_ACTIVE), DBDMA_RUN | DBDMA_ACTIVE);
    ASSERT_EQ_INT((int)(peek32(0x101C) >> 16) & DBDMA_ACTIVE, DBDMA_ACTIVE);
    ASSERT_EQ_INT((int)peek32(0x102C), 0); // STOP parks without a result
}

// A quad is ONE bus access of the command's width: a port with a scalar
// writer sees a single 4-byte write, cmdDep's low byte at the lowest
// address (big-endian value), not four byte writes.
static int s_scalar_writes;
static uint32_t s_scalar_addr, s_scalar_value;
static unsigned s_scalar_width;
static void mem_write1(void *ctx, uint32_t phys, uint32_t value, unsigned width) {
    (void)ctx;
    s_scalar_writes++;
    s_scalar_addr = phys;
    s_scalar_value = value;
    s_scalar_width = width;
}

TEST(test_quad_is_one_access) {
    fixture();
    static const dma_mem_port_t scalar_port = {.write = mem_write1, .read_block = mem_read, .write_block = mem_write};
    *dbdma_mem(s_d) = scalar_port;
    s_scalar_writes = 0;
    desc(0x1000, op(STORE_QUAD, NEVER, NEVER, NEVER, 4), 0x3000, 0x00004145);
    desc(0x1010, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    start(0, 0x1000);
    ASSERT_EQ_INT(s_scalar_writes, 1);
    ASSERT_EQ_INT((int)s_scalar_addr, 0x3000);
    ASSERT_EQ_INT((int)s_scalar_width, 4);
    ASSERT_EQ_INT((int)s_scalar_value, 0x45410000);
}

// Clearing RUN tells the port its program is gone (a device that staged
// bytes for it drops them); setting RUN, or a STOP command, does not.
static int s_stop_calls;
static void dev_stop(void *ctx) {
    (void)ctx;
    s_stop_calls++;
}

TEST(test_port_stop_hook) {
    fixture();
    static dbdma_port_t port;
    port.out = dev_out;
    port.in = dev_in;
    port.stop = dev_stop;
    *dbdma_chan_port(s_d, 0) = port;
    s_stop_calls = 0;
    desc(0x1000, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    start(0, 0x1000);
    ASSERT_EQ_INT(s_stop_calls, 0);
    control(0, DBDMA_RUN << 16); // clear RUN
    ASSERT_EQ_INT(s_stop_calls, 1);
    control(0, DBDMA_RUN << 16); // already clear: no transition
    ASSERT_EQ_INT(s_stop_calls, 1);
}

// Conditional branch/wait/interrupt against the select registers and the
// device's live s-bits (mask 23:16 / value 7:0; cond is masked equality).
TEST(test_conditions) {
    fixture();
    // Branch: br_sel selects s0==1.  With s0 clear, BR_IFSET falls
    // through; with s0 set, it branches (and sets BT).
    dbdma_reg_write(s_d, 0, DBDMA_REG_BRSEL, 0x00010001);
    desc(0x1000, op(NOP_CMD, NEVER, IFSET, NEVER, 0), 0, 0x1030);
    desc(0x1010, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    desc(0x1030, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    start(0, 0x1000);
    ASSERT_EQ_INT((int)dbdma_reg_read(s_d, 0, DBDMA_REG_CMDPTRLO), 0x1010); // fell through
    ASSERT_EQ_INT((int)(status(0) & DBDMA_BT), 0);
    control(0, (uint32_t)DBDMA_RUN << 16); // rundown
    s_dev_sbits = 0x01;
    start(0, 0x1000);
    ASSERT_EQ_INT((int)dbdma_reg_read(s_d, 0, DBDMA_REG_CMDPTRLO), 0x1030); // branched
    ASSERT_TRUE(status(0) & DBDMA_BT);
    control(0, (uint32_t)DBDMA_RUN << 16);
    // Wait: WAIT_IFSET on s1 holds the command AT COMPLETION until the bit
    // drops -- the command has done its work (the store landed), its
    // completion processing has not (cmdptr stays on it), and resuming
    // must not run it again (CHRP I/O Device Reference §15.4.5-§15.4.7;
    // Rhapsody's MESH driver stores a sequence command with a wait on
    // "sequence running").
    dbdma_reg_write(s_d, 0, DBDMA_REG_WAITSEL, 0x00020002);
    s_dev_sbits = 0x02;
    desc(0x4000, op(STORE_QUAD, NEVER, NEVER, IFSET, 4), 0x2000, 0x1234);
    desc(0x4010, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    poke32(0x2000, 0);
    start(0, 0x4000);
    ASSERT_TRUE(status(0) & DBDMA_ACTIVE); // held by its wait
    ASSERT_EQ_INT((int)peek32(0x2000), 0x1234); // the store ran first
    ASSERT_EQ_INT((int)dbdma_reg_read(s_d, 0, DBDMA_REG_CMDPTRLO), 0x4000); // not yet complete
    poke32(0x2000, 0); // a resumed wait must not repeat the store
    s_dev_sbits = 0; // condition clears; the device kicks
    dbdma_kick(s_d, 0);
    ASSERT_EQ_INT((int)peek32(0x2000), 0);
    ASSERT_EQ_INT((int)dbdma_reg_read(s_d, 0, DBDMA_REG_CMDPTRLO), 0x4010); // completed, on the STOP
    control(0, (uint32_t)DBDMA_RUN << 16);
    // Interrupt: INTR_IFCLR on s2 — fires only while the bit is clear.
    dbdma_reg_write(s_d, 0, DBDMA_REG_INTRSEL, 0x00040004);
    desc(0x5000, op(NOP_CMD, IFCLR, NEVER, NEVER, 0), 0, 0);
    desc(0x5010, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    s_dev_sbits = 0x04;
    start(0, 0x5000);
    ASSERT_EQ_INT(s_irq_count, 0); // condition true -> IFCLR suppressed
    control(0, (uint32_t)DBDMA_RUN << 16);
    s_dev_sbits = 0;
    start(0, 0x5000);
    ASSERT_EQ_INT(s_irq_count, 1);
}

// cmdptr is load-protected while the channel runs; PAUSE suspends the
// engine at a command boundary and resuming continues the program.
TEST(test_cmdptr_protect_and_pause) {
    fixture();
    desc(0x1000, op(OUTPUT_LAST, NEVER, NEVER, NEVER, 4), 0x2000, 0);
    desc(0x1010, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    s_dev_budget = 0; // stall immediately
    start(0, 0x1000);
    ASSERT_TRUE(status(0) & DBDMA_ACTIVE);
    dbdma_reg_write(s_d, 0, DBDMA_REG_CMDPTRLO, 0x9999); // must be ignored
    ASSERT_EQ_INT((int)dbdma_reg_read(s_d, 0, DBDMA_REG_CMDPTRLO), 0x1000);
    // Pause, then feed the device: the kick must NOT move data while
    // paused; unpausing resumes and completes.
    control(0, (DBDMA_PAUSE << 16) | DBDMA_PAUSE);
    s_dev_budget = -1;
    dbdma_kick(s_d, 0);
    ASSERT_EQ_INT(s_dev_len, 0);
    control(0, (uint32_t)DBDMA_PAUSE << 16);
    ASSERT_EQ_INT(s_dev_len, 4);
    ASSERT_EQ_INT((int)(status(0) & DBDMA_ACTIVE), 0);
}

// Checkpoint round-trip: a mid-stall channel survives save/restore (the
// stream carries status, pointers, selects and the byte cursor).
TEST(test_checkpoint_roundtrip) {
    fixture();
    desc(0x1000, op(INPUT_LAST, ALWAYS, NEVER, NEVER, 8), 0x2000, 0);
    desc(0x1010, op(STOP_CMD, NEVER, NEVER, NEVER, 0), 0, 0);
    s_dev_data[0] = 0x77;
    s_dev_len = 1;
    start(0, 0x1000);
    ASSERT_TRUE(status(0) & DBDMA_ACTIVE);
    // Save, rebuild, restore through the recording byte stream.
    s_cp_w = s_cp_r = 0;
    dbdma_checkpoint(s_d, (checkpoint_t *)1);
    dbdma_delete(s_d);
    s_d = dbdma_init(DBDMA_CHANNELS_GRAND_CENTRAL);
    dbdma_load(s_d, (checkpoint_t *)1);
    static const dma_mem_port_t mem_port = {.read_block = mem_read, .write_block = mem_write};
    *dbdma_mem(s_d) = mem_port;
    pulse_connect(dbdma_irq(s_d), irq_hook, NULL);
    static dbdma_port_t port = {.out = dev_out, .in = dev_in, .s_bits = dev_s_bits, .ctx = NULL};
    *dbdma_chan_port(s_d, 0) = port;
    ASSERT_TRUE(status(0) & DBDMA_ACTIVE); // still mid-program
    // The rest of the data arrives; the transfer completes from byte 1.
    memcpy(s_dev_data + 1, "\x78\x79\x7A\x7B\x7C\x7D\x7E", 7);
    s_dev_len = 8;
    dbdma_kick(s_d, 0);
    ASSERT_EQ_INT(s_irq_count, 1);
    ASSERT_EQ_INT(memcmp(s_mem + 0x2000, "\x77\x78\x79\x7A\x7B\x7C\x7D\x7E", 8), 0);
}

int main(void) {
    RUN(test_control_mask_value);
    RUN(test_output_program);
    RUN(test_stop_reset_sequences);
    RUN(test_pause_clears_active_and_resumes);
    RUN(test_stall_and_kick);
    RUN(test_flush_idle_input_reports_status);
    RUN(test_stop_idle_input_reports_final_status);
    RUN(test_frame_boundaries);
    RUN(test_port_burst_yields_mid_command_and_resumes);
    RUN(test_zero_burst_still_runs_a_command_to_completion);
    RUN(test_no_port_stalls);
    RUN(test_nop_branch_ring);
    RUN(test_stop_wake_overwrite);
    RUN(test_quads);
    RUN(test_result_written_without_interrupt);
    RUN(test_quad_is_one_access);
    RUN(test_port_stop_hook);
    RUN(test_conditions);
    RUN(test_cmdptr_protect_and_pause);
    RUN(test_checkpoint_roundtrip);
    return 0;
}
