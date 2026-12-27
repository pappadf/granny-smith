// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// SCC interrupt vector (RR2).
//
// Z8530 UM section 5.3.3: "RR2 contains the interrupt vector written into
// WR2.  When this register is accessed in Channel A, the vector returned is
// the unmodified value written into WR2.  When this register is accessed in
// Channel B, the vector returned includes status information in bits 1, 2
// and 3 or in bits 6, 5 and 4."  Figure 5-21 draws D7..D0 as V7..V0 -- plain
// vector bits, only three of which the chip overwrites.
//
// rr2() built channel B's answer out of the status code ALONE and threw the
// programmed vector away, so a driver that dispatches on RR2B -- which is
// the documented way to use the chip, and what the A/UX and PDM native
// LocalTalk paths do -- got a vector with V7, V6, V5, V4 and V0 all zero.
// The bug is invisible to any guest that programs WR2 = 0, which is most of
// the corpus, and that is why nothing caught it.
//
// Sitting in rr2() was `assert((scc->ch[0].rr[2] & 0xC0) == 0)`, a leftover
// from a version that did merge.  WR2 writes land straight in rr[2], so any
// guest programming a vector in the top of the page -- a perfectly ordinary
// thing to do -- aborted the emulator.  test_high_vector_is_not_fatal pins
// that it no longer can.
//
// The suite drives the chip through its memory interface, the way the VIA
// glue does: write the register number to the control port, then read or
// write the value.

#include "checkpoint.h"
#include "scc.h"

#include "scheduler.h"

#include "test_assert.h"

#include "stub_event_type.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// ============================================================
// Link stubs
// ============================================================

void system_write_checkpoint_data_loc(checkpoint_t *cp, const void *data, size_t size, const char *tag,
                                      const char *file, int line) {
    (void)tag;
    (void)cp, (void)data, (void)size, (void)file, (void)line;
}
// A load that rejects what it read flags the checkpoint (scc_load)
void checkpoint_set_error(checkpoint_t *cp) {
    (void)cp;
}

void system_read_checkpoint_data_loc(checkpoint_t *cp, void *data, size_t size, const char *tag, const char *file,
                                     int line) {
    (void)tag;
    (void)cp, (void)data, (void)size, (void)file, (void)line;
}
sched_event_t scheduler_new_event_type(struct scheduler *s, void *src, const char *en, event_callback_t cb) {
    (void)s, (void)src, (void)en, (void)cb;
    return stub_event_type(src, en, cb);
}
event_t *scheduler_new_cpu_event_ex(struct scheduler *restrict s, sched_event_t ev_, uint64_t data, uint64_t cycles,
                                    uint64_t ns, bool periodic) {
    event_callback_t cb = stub_ev_callback(ev_);
    (void)cb;
    void *src = stub_ev_source(ev_);
    (void)src;
    (void)periodic;
    (void)s, (void)cb, (void)src, (void)data, (void)cycles, (void)ns;
    return NULL;
}
void remove_event(struct scheduler *restrict s, sched_event_t ev_) {
    event_callback_t cb = stub_ev_callback(ev_);
    (void)cb;
    void *src = stub_ev_source(ev_);
    (void)src;
    (void)s, (void)cb, (void)src;
}
bool has_event(struct scheduler *restrict s, sched_event_t ev_) {
    event_callback_t cb = stub_ev_callback(ev_);
    (void)cb;
    (void)s, (void)cb;
    return false;
}
void scheduler_forget_source(struct scheduler *s, void *source) {
    (void)s, (void)source;
}
uint64_t scheduler_cpu_cycles(struct scheduler *restrict s) {
    (void)s;
    return 0;
}
double scheduler_time_ns(struct scheduler *restrict s) {
    (void)s;
    return 0.0;
}
void remove_event_by_data(struct scheduler *restrict s, sched_event_t ev_, uint64_t data) {
    event_callback_t cb = stub_ev_callback(ev_);
    (void)cb;
    void *src = stub_ev_source(ev_);
    (void)src;
    (void)s, (void)cb, (void)src, (void)data;
}

// ============================================================
// Helpers
// ============================================================

static void irq_sink(void *ctx, bool active) {
    (void)ctx, (void)active;
}

// An SCC with its interrupt connected to irq_sink
static scc_t *new_scc(struct scheduler *sched) {
    scc_t *scc = scc_init(NULL, sched, 0, 0);
    if (scc)
        line_connect(scc_irq(scc), irq_sink, NULL, NULL);
    return scc;
}

#define CH_B_CTL 0 // Mac decode: +0 bCtl, +2 aCtl, +4 bData, +6 aData
#define CH_A_CTL 2

// The chip by its select pins, in the classic wiring the tests name them in
// (A/B on bit 1, D/C on bit 2 of `off`).
static uint8_t scc_rd(scc_t *s, uint32_t off) {
    return scc_reg_read(s, ((off >> 1) & 1) ? 0 : 1, (off >> 2) & 1, false);
}
static void scc_wr(scc_t *s, uint32_t off, uint8_t value) {
    scc_reg_write(s, ((off >> 1) & 1) ? 0 : 1, (off >> 2) & 1, value);
}

static void wr(scc_t *scc, uint32_t off, uint8_t reg, uint8_t value) {
    scc_wr(scc, off, reg); // point at the register
    scc_wr(scc, off, value); // then write it
}

static uint8_t rd(scc_t *scc, uint32_t off, uint8_t reg) {
    scc_wr(scc, off, reg); // point at the register
    return scc_rd(scc, off);
}

// A vector with something in every field the chip must NOT touch:
// V7..V4 = 1101, V0 = 1.  Only V3..V1 (mask $0E) are the chip's to write.
#define VEC      0xD9
#define VEC_KEPT (VEC & ~0x0E) // $D1 -- what must survive every read

// Enabling Tx interrupts while the transmit buffer is empty (which it is
// after reset) latches that channel's Tx-pending bit in RR3.  It is the
// cheapest guest-reachable way to put a known interrupt on the chip.
static void raise_tx_pending(scc_t *scc, uint32_t ctl) {
    wr(scc, ctl, 1, 0x02);
}

static scc_t *make(void) {
    scc_t *scc = new_scc(NULL);
    ASSERT_TRUE(scc != NULL);
    wr(scc, CH_A_CTL, 2, VEC); // WR2 is shared; channel A is where drivers write it
    return scc;
}

// ============================================================
// Tests
// ============================================================

// Channel A hands back exactly what was written, with no status at all.
TEST(test_channel_a_vector_is_unmodified) {
    scc_t *scc = make();
    ASSERT_EQ_INT(VEC, rd(scc, CH_A_CTL, 2));
    scc_delete(scc);
}

// Channel B, nothing pending: status field = 011 (UM 5.3.3), everything
// else the guest programmed still there.  The bug returned a bare $06.
TEST(test_channel_b_merges_vector_when_idle) {
    scc_t *scc = make();
    ASSERT_EQ_INT(VEC_KEPT | 0x06, rd(scc, CH_B_CTL, 2));
    scc_delete(scc);
}

// Channel B with channel B's Tx interrupt pending: status 000, and again
// the vector's own bits survive.  The bug returned a bare $00 -- so a
// driver's jump table indexed at offset zero no matter what it programmed.
TEST(test_channel_b_merges_vector_with_tx_status) {
    scc_t *scc = make();
    raise_tx_pending(scc, CH_B_CTL);
    ASSERT_EQ_INT(VEC_KEPT | 0x00, rd(scc, CH_B_CTL, 2));
    scc_delete(scc);
}

// Channel A's Tx interrupt is a different status code (100), which is how
// the two halves of the same jump table stay apart.  Pinning both codes
// keeps the merge from being "mask everything to the same constant".
TEST(test_channel_a_tx_status_differs) {
    scc_t *scc = make();
    raise_tx_pending(scc, CH_A_CTL);
    ASSERT_EQ_INT(VEC_KEPT | 0x08, rd(scc, CH_B_CTL, 2));
    scc_delete(scc);
}

// A vector with bits set in D7/D6 used to abort the emulator on the first
// RR2B read.  Nothing about those bits is special.
TEST(test_high_vector_is_not_fatal) {
    scc_t *scc = new_scc(NULL);
    ASSERT_TRUE(scc != NULL);
    wr(scc, CH_A_CTL, 2, 0xC0);
    ASSERT_EQ_INT(0xC0 | 0x06, rd(scc, CH_B_CTL, 2));
    scc_delete(scc);
}

int main(void) {
    RUN(test_channel_a_vector_is_unmodified);
    RUN(test_channel_b_merges_vector_when_idle);
    RUN(test_channel_b_merges_vector_with_tx_status);
    RUN(test_channel_a_tx_status_differs);
    RUN(test_high_vector_is_not_fatal);
    printf("[PASS] All scc_vector tests passed\n");
    return 0;
}
