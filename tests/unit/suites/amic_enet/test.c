// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// AMIC Ethernet DMA unit test.
//
// The real machines/pdm/amic_enet.c in front of the real MACE core, the DMA
// window a flat RAM.  The sequences are the PDM MACE driver's: ResetMACE's
// channel resets, PrimeXmitRS's count (low byte, then high) and $8A arm,
// the transmit handler's $80 ack, the receive handler's $8A ack and $4A
// overrun recovery, CopyRcvBuffer's tail moves, and the open-time loopback
// self-test's 80-byte frame.

#include "amic_enet.h"
#include "checkpoint.h"
#include "mace.h"
#include "test_assert.h"

#include <stdint.h>
#include <string.h>

// The checkpoint stream mace.c refers to (unused here)
void system_write_checkpoint_data_loc(checkpoint_t *cp, const void *data, size_t size, const char *tag,
                                      const char *file, int line) {
    (void)cp, (void)data, (void)size, (void)tag, (void)file, (void)line;
}
void system_read_checkpoint_data_loc(checkpoint_t *cp, void *data, size_t size, const char *tag, const char *file,
                                     int line) {
    (void)cp, (void)data, (void)size, (void)tag, (void)file, (void)line;
}

// ============================================================================
// The DMA window: 160 KB of RAM at a 256 KB-aligned base
// ============================================================================

#define WINDOW 0x00040000u
static uint8_t s_ram[0x80000];

static void ram_read(void *ctx, uint32_t phys, uint8_t *buf, uint32_t len) {
    (void)ctx;
    ASSERT_TRUE(phys + len <= sizeof s_ram);
    memcpy(buf, s_ram + phys, len);
}
static void ram_write(void *ctx, uint32_t phys, const uint8_t *buf, uint32_t len) {
    (void)ctx;
    ASSERT_TRUE(phys + len <= sizeof s_ram);
    memcpy(s_ram + phys, buf, len);
}

static const uint8_t k_mac[6] = {0x02, 0x00, 0x00, 0x09, 0x07, 0x04};

static amic_enet_regs_t s_regs;
static amic_enet_t s_e;

// A fresh engine and MACE, the MACE programmed as MaceInit leaves it:
// RCVFC = 0 (FCS kept), the station address, receiver and transmitter on.
static void setup(uint8_t utr) {
    if (s_e.mace)
        mace_delete(s_e.mace);
    memset(s_ram, 0, sizeof s_ram);
    s_e = (amic_enet_t){
        .r = &s_regs, .mace = mace_init(), .mem = {.read_block = ram_read, .write_block = ram_write}
    };
    amic_enet_reset(&s_e);
    mace_t *m = s_e.mace;
    mace_write(m, MACE_RCVFC, 0x00);
    mace_write(m, MACE_IAC, 0x80 | 0x04); // ADDRCHG + PHYADDR
    for (int i = 0; i < 6; i++)
        mace_write(m, MACE_PADR, k_mac[i]);
    mace_write(m, MACE_UTR, utr);
    mace_write(m, MACE_MACCC, MACE_MACCC_ENXMT | MACE_MACCC_ENRCV);
    // ResetMACE / MaceInit: both channels reset, then the receive channel run
    amic_enet_write(&s_e, AMIC_ENET_RX_CTRL, AMIC_ENET_RST);
    amic_enet_write(&s_e, AMIC_ENET_RX_CTRL, 0x80);
    amic_enet_write(&s_e, AMIC_ENET_TX_CTRL, AMIC_ENET_RST);
    amic_enet_write(&s_e, AMIC_ENET_TX_CTRL, 0x80);
    amic_enet_write(&s_e, AMIC_ENET_RX_CTRL, 0x8A);
    amic_enet_write(&s_e, AMIC_ENET_RX_TAIL, 0);
}

// A frame addressed to the station, `len` bytes, payload a counting pattern
static int make_frame(uint8_t *f, int len) {
    memcpy(f, k_mac, 6);
    memcpy(f + 6, k_mac, 6);
    f[12] = 0x80, f[13] = 0x9B;
    for (int i = 14; i < len; i++)
        f[i] = (uint8_t)(i * 7);
    return len;
}

// PrimeXmitRS: the frame into the set's buffer, the count low byte then
// high, the channel armed with $8A.
static void prime_set(int set, const uint8_t *f, int len) {
    memcpy(s_ram + WINDOW + AMIC_ENET_TX_BUF + (uint32_t)set * AMIC_ENET_TX_BUF_SIZE, f, (size_t)len);
    uint32_t cnt = set ? AMIC_ENET_TX_CNT1 : AMIC_ENET_TX_CNT0;
    amic_enet_write(&s_e, cnt + 1, (uint8_t)len);
    amic_enet_write(&s_e, cnt, (uint8_t)(len >> 8));
    amic_enet_write(&s_e, AMIC_ENET_TX_CTRL, 0x8A);
}

// ============================================================================
// Tests
// ============================================================================

static void test_reset_state(void) {
    setup(0);
    // Both sets empty; the receive channel running with no frame
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_TX_CTRL, true), 0x60);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_RX_CTRL, true), 0x0A);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_RX_HEAD, true), 0);
    ASSERT_TRUE(!amic_enet_rx_wanted(&s_e));
    ASSERT_TRUE(!amic_enet_tx_wanted(&s_e));
    ASSERT_EQ_INT(amic_enet_irq_bits(&s_e), 0);
    ASSERT_TRUE(amic_enet_decodes(AMIC_ENET_TX_CNT1 + 1));
    ASSERT_TRUE(!amic_enet_decodes(0x1008));
}

// The open-time self-test: an 80-byte frame to itself in internal loopback
// comes back 84 bytes (FCS appended) at page 0 of the ring.
static void test_loopback_frame_through_ring(void) {
    setup(MACE_UTR_INTLPB);
    uint8_t f[80];
    make_frame(f, 80);
    prime_set(0, f, 80);
    // The count loaded set 0: it no longer reads empty
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_TX_CTRL, true) & 0x60, 0x40);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_TX_CNT0 + 1, true), 80);
    ASSERT_TRUE(amic_enet_tx_wanted(&s_e));
    ASSERT_TRUE(amic_enet_tx_step(&s_e, WINDOW));
    ASSERT_EQ_INT(mace_tx_frames(s_e.mace), 1);
    // Drained: the count reads zero, both sets empty, the flag up
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_TX_CNT0 + 1, true), 0);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_TX_CTRL, true), 0x80 | 0x60 | 0x0A);
    ASSERT_EQ_INT(amic_enet_irq_bits(&s_e), 0x20);
    // The handler acks with $80
    amic_enet_write(&s_e, AMIC_ENET_TX_CTRL, 0x80);
    ASSERT_EQ_INT(amic_enet_irq_bits(&s_e), 0);

    // The looped frame waits for the receive channel
    ASSERT_TRUE(amic_enet_rx_wanted(&s_e));
    ASSERT_TRUE(amic_enet_rx_step(&s_e, WINDOW));
    // Status RFS1 RFS0 RFS3 RFS2: RCVCNT = 84, no errors
    ASSERT_EQ_INT(s_ram[WINDOW + 0], 0x00);
    ASSERT_EQ_INT(s_ram[WINDOW + 1], 84);
    ASSERT_EQ_INT(s_ram[WINDOW + 2], 0x00);
    ASSERT_EQ_INT(s_ram[WINDOW + 3], 0x00);
    ASSERT_TRUE(memcmp(s_ram + WINDOW + 8, f, 80) == 0);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_RX_HEAD, true), 1);
    ASSERT_EQ_INT(amic_enet_irq_bits(&s_e), 0x10);
    // The handler acks with $8A: the flag clears, the channel keeps running
    amic_enet_write(&s_e, AMIC_ENET_RX_CTRL, 0x8A);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_RX_CTRL, true), 0x0A);
    ASSERT_TRUE(!amic_enet_rx_wanted(&s_e));
    // The driver consumed the page
    amic_enet_write(&s_e, AMIC_ENET_RX_TAIL, 1);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_RX_TAIL, true), 1);
}

// A read of the transmit control register clears its flag; a peek does not.
static void test_tx_flag_read_clears(void) {
    setup(MACE_UTR_INTLPB);
    uint8_t f[64];
    prime_set(1, f, make_frame(f, 64));
    ASSERT_TRUE(amic_enet_tx_step(&s_e, WINDOW));
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_TX_CTRL, true) & 0x80, 0x80);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_TX_CTRL, false) & 0x80, 0x80);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_TX_CTRL, true) & 0x80, 0);
    ASSERT_EQ_INT(amic_enet_irq_bits(&s_e), 0);
}

// A stopped transmit channel moves nothing; a set waits for the MACE's
// one-deep status to be read.
static void test_tx_waits_for_run_and_status(void) {
    setup(0);
    uint8_t f[100];
    make_frame(f, 100);
    memcpy(s_ram + WINDOW + AMIC_ENET_TX_BUF, f, 100);
    amic_enet_write(&s_e, AMIC_ENET_TX_CNT0 + 1, 100);
    amic_enet_write(&s_e, AMIC_ENET_TX_CNT0, 0);
    ASSERT_TRUE(!amic_enet_tx_wanted(&s_e)); // not running
    amic_enet_write(&s_e, AMIC_ENET_TX_CTRL, 0x8A);
    ASSERT_TRUE(amic_enet_tx_step(&s_e, WINDOW));
    prime_set(1, f, 100);
    ASSERT_TRUE(!amic_enet_tx_wanted(&s_e)); // the first frame's status is pending
    ASSERT_TRUE(!amic_enet_tx_step(&s_e, WINDOW));
    (void)mace_read(s_e.mace, MACE_XMTRC);
    ASSERT_EQ_INT(mace_read(s_e.mace, MACE_XMTFS) & MACE_XMTFS_XMTSV, MACE_XMTFS_XMTSV);
    ASSERT_TRUE(amic_enet_tx_wanted(&s_e));
    ASSERT_TRUE(amic_enet_tx_step(&s_e, WINDOW));
    ASSERT_EQ_INT(mace_tx_frames(s_e.mace), 2);
}

// A frame that starts near the ring's end continues at page 0.
static void test_rx_ring_wraps(void) {
    setup(0);
    amic_enet_write(&s_e, AMIC_ENET_RX_HEAD, 190);
    amic_enet_write(&s_e, AMIC_ENET_RX_TAIL, 190);
    uint8_t f[600];
    make_frame(f, 600);
    ASSERT_TRUE(mace_wire_rx(s_e.mace, f, 600));
    ASSERT_TRUE(amic_enet_rx_step(&s_e, WINDOW));
    // 8 + 604 bytes: three pages, 190, 191 and 0
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_RX_HEAD, true), 1);
    uint32_t p190 = WINDOW + 190u * AMIC_ENET_PAGE;
    ASSERT_EQ_INT(s_ram[p190 + 0], 604 >> 8);
    ASSERT_EQ_INT(s_ram[p190 + 1], 604 & 0xFF);
    uint32_t first = 2u * AMIC_ENET_PAGE - 8u; // bytes before the ring's end
    ASSERT_TRUE(memcmp(s_ram + p190 + 8, f, first) == 0);
    ASSERT_TRUE(memcmp(s_ram + WINDOW, f + first, 600 - first) == 0);
}

// A frame that does not fit stops the channel with OVRRUN; it waits in the
// MACE until the driver frees pages and writes $4A.
static void test_rx_overrun_stalls(void) {
    setup(0);
    amic_enet_write(&s_e, AMIC_ENET_RX_HEAD, 5);
    amic_enet_write(&s_e, AMIC_ENET_RX_TAIL, 6); // no page free
    uint8_t f[64];
    ASSERT_TRUE(mace_wire_rx(s_e.mace, f, make_frame(f, 64)));
    ASSERT_TRUE(!amic_enet_rx_step(&s_e, WINDOW));
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_RX_CTRL, true), 0x80 | 0x40 | 0x0A);
    ASSERT_EQ_INT(amic_enet_irq_bits(&s_e), 0x10);
    ASSERT_TRUE(!amic_enet_rx_wanted(&s_e));
    ASSERT_TRUE(mace_rx_pending(s_e.mace) > 0);
    // An $80 ack leaves the overrun standing
    amic_enet_write(&s_e, AMIC_ENET_RX_CTRL, 0x80 | 0x0A);
    ASSERT_TRUE(!amic_enet_rx_wanted(&s_e));
    // Pages consumed, then $4A: the channel resumes with the frame
    amic_enet_write(&s_e, AMIC_ENET_RX_TAIL, 9);
    amic_enet_write(&s_e, AMIC_ENET_RX_CTRL, 0x4A);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_RX_CTRL, true), 0x0A);
    ASSERT_TRUE(amic_enet_rx_wanted(&s_e));
    ASSERT_TRUE(amic_enet_rx_step(&s_e, WINDOW));
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_RX_HEAD, true), 6);
}

// RST stops a channel and clears its flags; the ring pointers stay, the
// transmit sets empty.
static void test_rst(void) {
    setup(MACE_UTR_INTLPB);
    amic_enet_write(&s_e, AMIC_ENET_RX_HEAD, 12);
    amic_enet_write(&s_e, AMIC_ENET_RX_TAIL, 10);
    amic_enet_write(&s_e, AMIC_ENET_RX_CTRL, AMIC_ENET_RST);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_RX_CTRL, true), 0);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_RX_HEAD, true), 12);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_RX_TAIL, true), 10);
    amic_enet_write(&s_e, AMIC_ENET_TX_CNT0 + 1, 60);
    amic_enet_write(&s_e, AMIC_ENET_TX_CTRL, AMIC_ENET_RST);
    ASSERT_EQ_INT(amic_enet_read(&s_e, AMIC_ENET_TX_CTRL, true), 0x60);
    ASSERT_TRUE(!amic_enet_tx_wanted(&s_e));
}

int main(void) {
    RUN(test_reset_state);
    RUN(test_loopback_frame_through_ring);
    RUN(test_tx_flag_read_clears);
    RUN(test_tx_waits_for_run_and_status);
    RUN(test_rx_ring_wraps);
    RUN(test_rx_overrun_stalls);
    RUN(test_rst);
    if (s_e.mace)
        mace_delete(s_e.mace);
    return 0;
}
