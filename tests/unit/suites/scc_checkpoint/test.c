// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// SCC checkpoint round-trip.
//
// `scc_checkpoint` wrote both channels as ONE block of
// `offsetof(scc_channel_t, scc) * 2` bytes starting at ch[0]. That assumes the two
// channels are packed at the PREFIX size. They are not: the stride is
// sizeof(scc_channel_t), larger by the `scc` back-pointer each channel carries
// (eight bytes on a 64-bit host; the absolute sizes move as the struct grows --
// prefix 11440, sizeof 11448 on x86-64 when this was last checked).
//
// So the block ran eight bytes past the end of ch[0]'s prefix and straight over
// ch[0]'s `scc` pointer -- a host heap address, written into every save file,
// which an earlier sweep for host pointers in checkpoints missed -- and then
// stopped eight bytes short of the end of ch[1]'s, silently dropping channel
// B's `brg` (baud rate generator: time constant, counter, enable, clock
// source), `loopback_prev_dtr` and `rx_special`.
//
// Channel B is the LocalTalk channel on a Mac, and `rx_special` is the SDLC
// end-of-frame latch the PDM native LocalTalk driver waits on.
//
// The test below is save -> restore -> save, comparing the two streams. It
// fails on the pointer half directly: the restored instance re-binds its own
// back-pointer, so with the bug present the second stream carries a
// different heap address at that offset and the comparison breaks. The
// ordering matters -- an assertion that merely round-trips one instance
// would pass, because a save that drops the same eight bytes both times is
// self-consistent.
//
// (The neighbouring scsi_checkpoint suite's header says its fix makes SCSI
// save "the way via_t, scc_t and rtc_t do". scc_t was the one doing it
// wrong.)

#include "checkpoint.h"
#include "scc.h"

#include "scheduler.h"

#include "test_assert.h"

#include "stub_event_type.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// ============================================================
// Recording checkpoint stream (the scsi_checkpoint pattern)
// ============================================================

static uint8_t s_buf[2][65536];
static size_t s_w[2], s_r;
static int s_slot; // which buffer a save writes into

void system_write_checkpoint_data_loc(checkpoint_t *cp, const void *data, size_t size, const char *tag,
                                      const char *file, int line) {
    (void)tag;
    (void)cp, (void)file, (void)line;
    ASSERT_TRUE(s_w[s_slot] + size <= sizeof(s_buf[0]));
    memcpy(s_buf[s_slot] + s_w[s_slot], data, size);
    s_w[s_slot] += size;
}

// A load that rejects what it read flags the checkpoint (scc_load)
void checkpoint_set_error(checkpoint_t *cp) {
    (void)cp;
}

void system_read_checkpoint_data_loc(checkpoint_t *cp, void *data, size_t size, const char *tag, const char *file,
                                     int line) {
    (void)tag;
    (void)cp, (void)file, (void)line;
    ASSERT_TRUE(s_r + size <= s_w[0]);
    memcpy(data, s_buf[0] + s_r, size);
    s_r += size;
}

// ============================================================
// Link stubs
// ============================================================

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

// scc.c calls irq_cb unconditionally (scc.c:319) -- every machine supplies
// one, so the suite does too rather than making the product NULL-tolerant
// for a test's convenience.
static int s_irq_calls;
static void irq_sink(void *ctx, bool active) {
    (void)ctx, (void)active;
    s_irq_calls++;
}

// An SCC with its interrupt connected to irq_sink
static scc_t *new_scc(struct scheduler *sched) {
    scc_t *scc = scc_init(NULL, sched, 7833600, 3686400); // C8M PCLK, 3.6864 MHz RTxC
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

// Give a channel a distinctive, fully-populated BRG: a time constant in both
// halves of WR12/WR13, and WR14 bit 0 to enable it.
static void stage_brg(scc_t *scc, uint32_t ctl, uint16_t tc) {
    wr(scc, ctl, 12, (uint8_t)(tc & 0xFF));
    wr(scc, ctl, 13, (uint8_t)(tc >> 8));
    wr(scc, ctl, 14, 0x01);
}

// ============================================================
// Tests
// ============================================================

// Save -> restore -> save must produce byte-identical streams. It is the
// property the whole checkpoint format depends on, and the one the stride
// bug broke: a host pointer rode in the stream, so the second save carried a
// different address.
TEST(test_save_restore_save_is_byte_identical) {
    s_w[0] = s_w[1] = s_r = 0;

    s_slot = 0;
    scc_t *a = new_scc(NULL);
    ASSERT_TRUE(a != NULL);
    stage_brg(a, CH_B_CTL, 0x1234); // channel B, the LocalTalk one
    stage_brg(a, CH_A_CTL, 0x5678);
    scc_checkpoint(a, (checkpoint_t *)1);

    // Restore into a second instance, then save that one.
    s_r = 0;
    s_slot = 1;
    scc_t *b = new_scc(NULL);
    scc_load(b, (checkpoint_t *)1);
    ASSERT_TRUE(b != NULL);
    scc_checkpoint(b, (checkpoint_t *)1);

    ASSERT_EQ_INT((int)s_w[0], (int)s_w[1]);
    if (memcmp(s_buf[0], s_buf[1], s_w[0]) != 0) {
        size_t i = 0;
        while (i < s_w[0] && s_buf[0][i] == s_buf[1][i])
            i++;
        fprintf(stderr, "[FAIL] streams diverge at byte %zu of %zu ($%02X vs $%02X)\n", i, s_w[0], s_buf[0][i],
                s_buf[1][i]);
        exit(1);
    }

    scc_delete(a);
    scc_delete(b);
}

// Both channels' register files must survive, not just channel A's -- the
// stride bug truncated the SECOND channel. WR12/WR13 read back through
// RR12/RR13 on an 8530.
TEST(test_both_channels_registers_survive) {
    s_w[0] = s_w[1] = s_r = 0;

    s_slot = 0;
    scc_t *a = new_scc(NULL);
    ASSERT_TRUE(a != NULL);
    stage_brg(a, CH_B_CTL, 0x1234);
    stage_brg(a, CH_A_CTL, 0x5678);
    scc_checkpoint(a, (checkpoint_t *)1);

    s_r = 0;
    s_slot = 1;
    scc_t *b = new_scc(NULL);
    scc_load(b, (checkpoint_t *)1);
    ASSERT_TRUE(b != NULL);

    for (int ch = 0; ch < 2; ch++) {
        uint32_t ctl = ch == 0 ? CH_B_CTL : CH_A_CTL;
        uint16_t want = ch == 0 ? 0x1234 : 0x5678;
        scc_wr(b, ctl, 12);
        uint8_t lo = scc_rd(b, ctl);
        scc_wr(b, ctl, 13);
        uint8_t hi = scc_rd(b, ctl);
        ASSERT_EQ_INT((int)((hi << 8) | lo), (int)want);
    }

    scc_delete(a);
    scc_delete(b);
}

// The external loopback cable is a property of the two ports together, so
// it lives outside the per-channel blocks -- and it was outside the stream
// entirely.  A restore quietly unplugged it.
TEST(test_the_loopback_cable_survives) {
    s_w[0] = s_w[1] = s_r = 0;

    s_slot = 0;
    scc_t *a = new_scc(NULL);
    ASSERT_TRUE(a != NULL);
    scc_set_external_loopback(a, true);
    ASSERT_TRUE(scc_get_external_loopback(a));
    scc_checkpoint(a, (checkpoint_t *)1);

    s_r = 0;
    s_slot = 1;
    scc_t *b = new_scc(NULL);
    scc_load(b, (checkpoint_t *)1);
    ASSERT_TRUE(b != NULL);
    ASSERT_TRUE(scc_get_external_loopback(b));

    scc_delete(a);
    scc_delete(b);
}

int main(void) {
    RUN(test_save_restore_save_is_byte_identical);
    RUN(test_both_channels_registers_survive);
    RUN(test_the_loopback_cable_survives);
    printf("[PASS] All scc_checkpoint tests passed\n");
    return 0;
}
