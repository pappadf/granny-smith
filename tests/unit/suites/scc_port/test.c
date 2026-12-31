// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// SCC behaviour a device plugged into a port relies on
// (docs/core/peripherals/scc.md, "Interrupt request" and "Devices on a
// port"), each pinned because the Lisa OS RS-232 driver broke without it:
//
// - input pins a device drives (scc_set_input_pin) show in RR0 the way the
//   chip reports them -- SYNC only in asynchronous mode -- and survive a
//   channel reset, because they are the cable's, not the chip's;
// - a channel's output file (scc_set_output) receives its asynchronous
//   bytes, and the port's wired ready line (scc_set_port_ready_line)
//   follows whether an output is attached;
// - the WR1 enables gate what reaches the INT pin: a pending bit whose
//   enable is off stays in RR3 but requests nothing;
// - Reset Tx Int Pending holds the Tx interrupt off until another character
//   leaves the buffer, while a freshly reset channel still interrupts once
//   when Tx interrupts are enabled (how the Mac drivers prime output);
// - on the LocalTalk channel, the Tx Underrun/EOM interrupt comes when the
//   frame has drained, and a Special Receive Condition (end of frame)
//   survives a DMA engine reading the CRC bytes, as the Open Transport
//   LocalTalk driver on the Heathrow Macs needs.
//
// Driven through the memory interface, as the machine glue does.

#include "checkpoint.h"
#include "scc.h"

#include "scheduler.h"

#include "test_assert.h"

#include "stub_event_type.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
// The last event scheduled on a (fake) scheduler, so a test can fire it.
static struct {
    int count;
    event_callback_t cb;
    void *src;
    uint64_t data, ns;
} g_ev;
event_t *scheduler_new_cpu_event_ex(struct scheduler *restrict s, sched_event_t ev_, uint64_t data, uint64_t cycles,
                                    uint64_t ns, bool periodic) {
    event_callback_t cb = stub_ev_callback(ev_);
    (void)cb;
    void *src = stub_ev_source(ev_);
    (void)src;
    (void)periodic;
    (void)s, (void)cycles;
    g_ev.count++;
    g_ev.cb = cb;
    g_ev.src = src;
    g_ev.data = data;
    g_ev.ns = ns;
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

static bool g_irq; // the INT pin as the SCC last drove it

static void irq_sink(void *ctx, bool active) {
    (void)ctx;
    g_irq = active;
}

// An SCC with its interrupt connected to irq_sink
static scc_t *new_scc(struct scheduler *sched) {
    scc_t *scc = scc_init(NULL, sched, 0, 0);
    if (scc)
        line_connect(scc_irq(scc), irq_sink, NULL, NULL);
    return scc;
}

#define CH_B_CTL  0 // Mac decode: +0 bCtl, +2 aCtl, +4 bData, +6 aData
#define CH_A_CTL  2
#define CH_A_DATA 6

#define RR0_SYNC 0x10
#define RR0_CTS  0x20
#define RR3_A_TX 0x10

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

// Writes one byte to channel A's transmit buffer (WR8, the data port).
static void send_a(scc_t *scc, uint8_t byte) {
    scc_wr(scc, CH_A_DATA, byte);
}

// A chip with interrupts on (WR9 MIE) and channel A in asynchronous mode
// (WR4 $44: x16 clock, one stop bit), as the Lisa driver programs it.
static scc_t *make_async(void) {
    g_irq = false;
    scc_t *scc = new_scc(NULL);
    ASSERT_TRUE(scc != NULL);
    wr(scc, CH_A_CTL, 9, 0x08); // MIE
    wr(scc, CH_A_CTL, 4, 0x44);
    return scc;
}

// A scratch path for an output file, unique per run.
static void scratch_path(char *buf, size_t n) {
    snprintf(buf, n, "/tmp/scc_port_%d.bin", (int)getpid());
}

// Reads back up to `cap` bytes of `path`; the count read.
static size_t read_back(const char *path, uint8_t *buf, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    return n;
}

// ============================================================
// Tests
// ============================================================

// A driven SYNC input reads as RR0 bit 4 in asynchronous mode, and a
// channel reset (WR9 $8A, what the Lisa driver issues on open) keeps it:
// once the guest selects asynchronous mode again, the level is back.
TEST(test_sync_pin_survives_channel_reset) {
    scc_t *scc = make_async();
    scc_set_input_pin(scc, 0, SCC_PIN_SYNC, true);
    ASSERT_TRUE(rd(scc, CH_A_CTL, 0) & RR0_SYNC);
    wr(scc, CH_A_CTL, 9, 0x8A); // channel A reset (MIE kept on, no vector)
    wr(scc, CH_A_CTL, 4, 0x44);
    ASSERT_TRUE(rd(scc, CH_A_CTL, 0) & RR0_SYNC);
    scc_set_input_pin(scc, 0, SCC_PIN_SYNC, false);
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 0) & RR0_SYNC));
    scc_delete(scc);
}

// Outside asynchronous mode RR0 bit 4 is the receiver's hunt state, not the
// pin: a driven SYNC must not show there in SDLC mode.
TEST(test_sync_pin_not_reported_in_sdlc) {
    scc_t *scc = make_async();
    scc_set_input_pin(scc, 0, SCC_PIN_SYNC, true);
    wr(scc, CH_A_CTL, 4, 0x20); // SDLC
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 0) & RR0_SYNC));
    scc_delete(scc);
}

// CTS is a plain modem input: reported in RR0 bit 5 in any mode.
TEST(test_cts_pin_reported) {
    scc_t *scc = make_async();
    scc_set_input_pin(scc, 0, SCC_PIN_CTS, true);
    ASSERT_TRUE(rd(scc, CH_A_CTL, 0) & RR0_CTS);
    scc_set_input_pin(scc, 0, SCC_PIN_CTS, false);
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 0) & RR0_CTS));
    scc_delete(scc);
}

// A driven input changing raises the External/Status interrupt when the
// guest enabled it for that input (WR15) and Ext interrupts (WR1 bit 0).
TEST(test_pin_change_raises_ext_interrupt) {
    scc_t *scc = make_async();
    wr(scc, CH_A_CTL, 15, 0x10); // SYNC/HUNT IE
    wr(scc, CH_A_CTL, 1, 0x01); // Ext int enable
    ASSERT_TRUE(!(g_irq));
    scc_set_input_pin(scc, 0, SCC_PIN_SYNC, true);
    ASSERT_TRUE(g_irq);
    scc_delete(scc);
}

// The output file receives the asynchronous bytes, in order, as they are
// written (a reader need not wait for the file to close); `none` closes it
// and later bytes go nowhere.
TEST(test_output_file_receives_async_bytes) {
    char path[64];
    scratch_path(path, sizeof(path));
    scc_t *scc = make_async();
    ASSERT_TRUE(scc_get_output(scc, 0) == NULL);
    ASSERT_TRUE(scc_set_output(scc, 0, path));
    ASSERT_TRUE(strcmp(scc_get_output(scc, 0), path) == 0);
    send_a(scc, 0x18);
    send_a(scc, 0x1B);
    uint8_t got[8];
    ASSERT_EQ_INT(2, (int)read_back(path, got, sizeof(got)));
    ASSERT_EQ_INT(0x18, got[0]);
    ASSERT_EQ_INT(0x1B, got[1]);
    ASSERT_TRUE(scc_set_output(scc, 0, NULL));
    ASSERT_TRUE(scc_get_output(scc, 0) == NULL);
    send_a(scc, 0x41);
    ASSERT_EQ_INT(2, (int)read_back(path, got, sizeof(got)));
    scc_delete(scc);
    unlink(path);
}

// A path that cannot be opened is refused and changes nothing.
TEST(test_output_bad_path_refused) {
    scc_t *scc = make_async();
    ASSERT_TRUE(!scc_set_output(scc, 0, "/nonexistent-dir/x/y.bin"));
    ASSERT_TRUE(scc_get_output(scc, 0) == NULL);
    scc_delete(scc);
}

// The wired ready line is "not ready" with no output and "ready" while one
// is open -- here the Lisa's port A wiring: SYNC, asserted when ready.
TEST(test_ready_line_follows_output) {
    char path[64];
    scratch_path(path, sizeof(path));
    scc_t *scc = make_async();
    scc_wire_port_ready(scc, 0, SCC_PIN_SYNC, true, true);
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 0) & RR0_SYNC));
    ASSERT_TRUE(scc_set_output(scc, 0, path));
    ASSERT_TRUE(rd(scc, CH_A_CTL, 0) & RR0_SYNC);
    ASSERT_TRUE(scc_set_output(scc, 0, NULL));
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 0) & RR0_SYNC));
    scc_delete(scc);
    unlink(path);
}

// A pending Tx interrupt whose enable is turned off stays in RR3 but no
// longer drives INT; turning the enable back on brings the request back.
TEST(test_wr1_enables_gate_int) {
    scc_t *scc = make_async();
    wr(scc, CH_A_CTL, 1, 0x02); // Tx IE on an empty, freshly reset channel
    ASSERT_TRUE(g_irq);
    ASSERT_TRUE(rd(scc, CH_A_CTL, 3) & RR3_A_TX);
    wr(scc, CH_A_CTL, 1, 0x00); // "no more ints this port"
    ASSERT_TRUE(!(g_irq));
    ASSERT_TRUE(rd(scc, CH_A_CTL, 3) & RR3_A_TX); // still pending
    wr(scc, CH_A_CTL, 1, 0x02);
    ASSERT_TRUE(g_irq);
    scc_delete(scc);
}

// Reset Tx Int Pending (WR0 $28) clears the Tx interrupt, and re-enabling
// Tx interrupts with nothing sent does not raise it again; writing a
// character (which leaves the buffer at once) does.
TEST(test_reset_tx_pending_holds_until_next_char) {
    scc_t *scc = make_async();
    wr(scc, CH_A_CTL, 1, 0x02);
    ASSERT_TRUE(g_irq);
    scc_wr(scc, CH_A_CTL, 0x28); // Reset Tx Int Pending
    ASSERT_TRUE(!(g_irq));
    wr(scc, CH_A_CTL, 1, 0x00);
    wr(scc, CH_A_CTL, 1, 0x02);
    ASSERT_TRUE(!(g_irq));
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 3) & RR3_A_TX));
    send_a(scc, 0x41);
    ASSERT_TRUE(g_irq);
    scc_delete(scc);
}

// The port peer (a printer, joined to both ports) hears the asynchronous
// bytes of the port it is present on -- beside an output file, if both are
// attached -- and nothing in SDLC mode.  Its presence and readiness are two
// lines per port, whose levels the chip keeps (its saved copies).
static uint8_t g_dev_bytes[16];
static int g_dev_n;
static unsigned g_dev_port;
static void dev_tx(void *ctx, unsigned int ch, uint8_t byte) {
    (void)ctx;
    g_dev_port = ch;
    if (g_dev_n < (int)sizeof(g_dev_bytes))
        g_dev_bytes[g_dev_n++] = byte;
}
static const char *dev_name(void *ctx, unsigned int ch) {
    (void)ctx;
    (void)ch;
    return "testdev";
}
static const scc_port_peer_t test_peer = {.name = dev_name, .tx_byte = dev_tx};

TEST(test_device_hears_async_bytes) {
    scc_t *scc = make_async();
    g_dev_n = 0;
    scc_set_port_peer(scc, &test_peer, NULL);
    send_a(scc, 0x20); // not present on port A yet: nothing heard
    ASSERT_EQ_INT(g_dev_n, 0);
    scc_port_present_in(scc_port_rx(scc, 0), true);
    ASSERT_TRUE(*scc_port_present_copy(scc, 0));
    send_a(scc, 0x1B);
    send_a(scc, 0x45);
    ASSERT_EQ_INT(g_dev_n, 2);
    ASSERT_EQ_INT(g_dev_bytes[1], 0x45);
    ASSERT_EQ_INT(g_dev_port, 0);
    wr(scc, CH_A_CTL, 4, 0x20); // SDLC: not for a device
    send_a(scc, 0x7E);
    ASSERT_EQ_INT(g_dev_n, 2);
    scc_port_present_in(scc_port_rx(scc, 0), false);
    ASSERT_TRUE(!*scc_port_present_copy(scc, 0));
    scc_delete(scc);
}

// A byte sent in local loopback (WR14 bit 4) comes back on the channel's own
// receiver and never reaches the cable: the IIci ROM's self-test sends 255
// such bytes at every boot, which a plugged-in ImageWriter printed.
TEST(test_local_loopback_stays_off_the_line) {
    scc_t *scc = make_async();
    g_dev_n = 0;
    scc_set_port_peer(scc, &test_peer, NULL);
    scc_port_present_in(scc_port_rx(scc, 0), true);
    wr(scc, CH_A_CTL, 14, 0x10); // local loopback
    send_a(scc, 0xFE);
    ASSERT_EQ_INT(g_dev_n, 0);
    ASSERT_TRUE(rd(scc, CH_A_CTL, 0) & 0x01); // received on the chip
    wr(scc, CH_A_CTL, 14, 0x00); // back on the line
    send_a(scc, 0x41);
    ASSERT_EQ_INT(g_dev_n, 1);
    ASSERT_EQ_INT(g_dev_bytes[0], 0x41);
    scc_port_present_in(scc_port_rx(scc, 0), false);
    scc_delete(scc);
}

// The wired ready input follows the peer's lines: not driven with nothing on
// the cable (a Mac's wiring), not ready while present and not ready, ready
// while ready; the peer leaving leaves the input undriven and not asserted.
TEST(test_ready_line_follows_device) {
    scc_t *scc = make_async();
    scc_set_port_peer(scc, &test_peer, NULL);
    // A Mac's wiring: CTS, not asserted when ready, undriven when empty
    scc_wire_port_ready(scc, 0, SCC_PIN_CTS, false, false);
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 0) & RR0_CTS)); // nothing on the cable
    scc_port_present_in(scc_port_rx(scc, 0), true);
    ASSERT_TRUE(rd(scc, CH_A_CTL, 0) & RR0_CTS); // present, not ready
    scc_port_ready_in(scc_port_rx(scc, 0), true);
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 0) & RR0_CTS));
    scc_port_ready_in(scc_port_rx(scc, 0), false);
    ASSERT_TRUE(rd(scc, CH_A_CTL, 0) & RR0_CTS);
    scc_port_present_in(scc_port_rx(scc, 0), false);
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 0) & RR0_CTS)); // undriven again
    scc_delete(scc);
    // The Lisa's Serial A: SYNC, asserted when ready, driven when empty
    scc = make_async();
    scc_set_port_peer(scc, &test_peer, NULL);
    scc_wire_port_ready(scc, 0, SCC_PIN_SYNC, true, true);
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 0) & RR0_SYNC)); // a device starts not ready
    scc_port_present_in(scc_port_rx(scc, 0), true);
    scc_port_ready_in(scc_port_rx(scc, 0), true);
    ASSERT_TRUE(rd(scc, CH_A_CTL, 0) & RR0_SYNC);
    ASSERT_TRUE(*scc_port_ready_copy(scc, 0));
    scc_port_ready_in(scc_port_rx(scc, 0), false);
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 0) & RR0_SYNC));
    scc_delete(scc);
}

// Host text (`receive`) goes onto the line one character time apart: it
// waits host-side, and each character time moves one byte into the FIFO and
// schedules the next.  Clocks unknown, so the character time is 9600 baud's.
TEST(test_line_send_is_paced) {
    static int fake_scheduler;
    g_irq = false;
    memset(&g_ev, 0, sizeof g_ev);
    scc_t *scc = new_scc((struct scheduler *)&fake_scheduler);
    ASSERT_TRUE(scc != NULL);
    wr(scc, CH_A_CTL, 9, 0x08); // MIE
    wr(scc, CH_A_CTL, 4, 0x44);
    int before = g_ev.count;

    ASSERT_EQ_INT((int)scc_line_send(scc, 0, (const uint8_t *)"AB", 2), 2);
    ASSERT_EQ_INT(scc_channel_rx_pending(scc, 0), 0); // nothing in the FIFO yet
    ASSERT_EQ_INT(scc_channel_line_in_pending(scc, 0), 2);
    ASSERT_EQ_INT(g_ev.count, before + 1); // one character time scheduled
    ASSERT_TRUE(g_ev.ns == 1041667);
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 0) & 0x01));

    g_ev.cb(g_ev.src, g_ev.data); // one character time later
    ASSERT_EQ_INT(scc_channel_rx_pending(scc, 0), 1);
    ASSERT_EQ_INT(scc_channel_line_in_pending(scc, 0), 1);
    ASSERT_TRUE(rd(scc, CH_A_CTL, 0) & 0x01);
    ASSERT_EQ_INT(g_ev.count, before + 2); // and the next one is due

    // Sending more while the line is busy does not restart the pacing
    ASSERT_EQ_INT((int)scc_line_send(scc, 0, (const uint8_t *)"C", 1), 1);
    ASSERT_EQ_INT(g_ev.count, before + 2);

    g_ev.cb(g_ev.src, g_ev.data);
    g_ev.cb(g_ev.src, g_ev.data);
    ASSERT_EQ_INT(scc_channel_rx_pending(scc, 0), 3);
    ASSERT_EQ_INT(scc_channel_line_in_pending(scc, 0), 0);
    ASSERT_EQ_INT(g_ev.count, before + 3); // nothing left: no further event
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 8), 'A');
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 8), 'B');
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 8), 'C');
    scc_delete(scc);
}

// The character time follows the programmed rate: the BRG divides its
// source clock by 2 x (time constant + 2) (Z8530 UM, WR12/WR13), so with
// the Mac's 3.6864 MHz RTxC and a x16 clock, TC 10 is 9600 baud, TC 1 is
// 38,400 and TC 0 is 57,600.  Ten bits per character.
TEST(test_line_send_follows_brg_rate) {
    static int fake_scheduler;
    static const struct {
        uint8_t tc;
        uint64_t ns; // integer arithmetic of the model: (tc+2)e9/3686400, x2 x16 x10
    } rates[] = {
        {10, 1041600},
        {1,  260160 },
        {0,  173440 }
    };
    for (size_t i = 0; i < sizeof rates / sizeof rates[0]; i++) {
        memset(&g_ev, 0, sizeof g_ev);
        scc_t *scc = scc_init(NULL, (struct scheduler *)&fake_scheduler, 0, 3686400);
        ASSERT_TRUE(scc != NULL);
        wr(scc, CH_A_CTL, 4, 0x44); // x16 clock, one stop bit
        wr(scc, CH_A_CTL, 12, rates[i].tc);
        wr(scc, CH_A_CTL, 13, 0);
        ASSERT_EQ_INT((int)scc_line_send(scc, 0, (const uint8_t *)"A", 1), 1);
        ASSERT_TRUE(g_ev.ns == rates[i].ns);
        scc_delete(scc);
    }
}

// ============================================================
// LocalTalk on channel B: the interrupts a DMA-driven driver waits on
// ============================================================

#define CH_B_DATA  4
#define RR0_ABORT  0x80
#define RR0_TX_EOM 0x40
#define RR1_EOF    0x80
#define RR3_B_EXT  0x01
#define RR3_B_RX   0x04

// Channel B in SDLC with interrupts on (WR9 MIE, no vector), as the Open
// Transport LocalTalk driver on the Heathrow Macs programs it.
static scc_t *make_sdlc(struct scheduler *s) {
    g_irq = false;
    memset(&g_ev, 0, sizeof g_ev);
    scc_t *scc = new_scc(s);
    ASSERT_TRUE(scc != NULL);
    wr(scc, CH_B_CTL, 4, 0x20); // SDLC
    wr(scc, CH_B_CTL, 9, 0x0A);
    return scc;
}

// Puts a 3-byte lapRTS in channel B's transmitter and ends it with WR0
// "reset Tx underrun/EOM latch", as the driver does after its DMA stops.
static void send_rts_b(scc_t *scc) {
    wr(scc, CH_B_CTL, 5, 0x6B); // Tx enable, RTS, CRC
    scc_wr(scc, CH_B_DATA, 0xFF);
    scc_wr(scc, CH_B_DATA, 0x01);
    scc_wr(scc, CH_B_DATA, 0x84);
    scc_wr(scc, CH_B_CTL, 0xC0);
}

// With WR15 bit 6 set, the Tx Underrun/EOM latch rises -- and raises an
// External/Status interrupt -- once the frame has drained from the Tx FIFO,
// not inside the WR0 write that ends it: the driver arms the flag its
// handler checks only after that write, and ignored an interrupt taken in
// it, so it never sent the data frame after a lapRTS.
TEST(test_tx_eom_interrupt_waits_for_the_frame) {
    static int fake_scheduler;
    scc_t *scc = make_sdlc((struct scheduler *)&fake_scheduler);
    wr(scc, CH_B_CTL, 15, 0x40); // Tx Underrun/EOM IE
    wr(scc, CH_B_CTL, 1, 0x01); // External/Status interrupts
    int before = g_ev.count;

    send_rts_b(scc);
    ASSERT_TRUE(!g_irq);
    ASSERT_TRUE(!(rd(scc, CH_B_CTL, 0) & RR0_TX_EOM));
    ASSERT_EQ_INT(g_ev.count, before + 1);
    ASSERT_TRUE(g_ev.ns == 3 * 34722); // three bytes at 230.4 kbit/s

    g_ev.cb(g_ev.src, g_ev.data); // the FIFO has drained
    ASSERT_TRUE(g_irq);
    ASSERT_TRUE(rd(scc, CH_B_CTL, 0) & RR0_TX_EOM);
    ASSERT_TRUE(rd(scc, CH_A_CTL, 3) & RR3_B_EXT);
    ASSERT_EQ_INT((int)scc_irq_channels(scc), 2); // channel B's source only

    scc_wr(scc, CH_B_CTL, 0x10); // Reset Ext/Status Interrupts
    ASSERT_TRUE(!g_irq);
    ASSERT_EQ_INT((int)scc_irq_channels(scc), 0);
    scc_delete(scc);
}

// Without the enable the latch reads 1 as soon as the frame is ended, which
// the classic .MPP polls for, and nothing interrupts.  (WR15 is $F8 after a
// reset, so the driver clears the enable itself.)
TEST(test_tx_eom_latch_without_interrupt) {
    static int fake_scheduler;
    scc_t *scc = make_sdlc((struct scheduler *)&fake_scheduler);
    wr(scc, CH_B_CTL, 15, 0x00);
    wr(scc, CH_B_CTL, 1, 0x01);
    int before = g_ev.count;

    send_rts_b(scc);
    ASSERT_TRUE(rd(scc, CH_B_CTL, 0) & RR0_TX_EOM);
    ASSERT_TRUE(!g_irq);
    ASSERT_EQ_INT(g_ev.count, before);
    scc_delete(scc);
}

// A DMA engine that drains a received frame's CRC bytes after its last data
// byte leaves the end-of-frame Special Receive Condition standing until
// Error Reset: reading a character clears only Rx Character Available.
// Heathrow's DBDMA does exactly that, and the Open Transport LocalTalk
// driver found nothing in RR3 when it came to take the frame.
TEST(test_end_of_frame_survives_the_crc_reads) {
    scc_t *scc = make_sdlc(NULL);
    wr(scc, CH_B_CTL, 6, 0x01); // node 1
    wr(scc, CH_B_CTL, 1, 0x08); // Rx interrupt on first character or special condition
    wr(scc, CH_B_CTL, 3, 0xDD); // 8 bits, hunt, Rx CRC, address search, Rx enable
    uint8_t cts[] = {0x01, 0x02, 0x85};
    ASSERT_EQ_INT(scc_sdlc_send(scc, cts, sizeof cts), 0);
    ASSERT_TRUE(g_irq);

    uint8_t buf[8];
    ASSERT_EQ_INT((int)scc_dma_rx(scc, 1, buf, sizeof buf), 5); // the frame and its CRC
    ASSERT_TRUE(g_irq);
    ASSERT_TRUE(rd(scc, CH_A_CTL, 3) & RR3_B_RX);
    ASSERT_TRUE(rd(scc, CH_B_CTL, 1) & RR1_EOF);

    scc_wr(scc, CH_B_CTL, 0x30); // Error Reset
    ASSERT_TRUE(!g_irq);
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 3) & RR3_B_RX));
    scc_delete(scc);
}

// The sender's abort sequence follows a frame's end: the receiver is back in
// hunt (the line is free) though the driver left the last CRC byte unread,
// and Break/Abort interrupts at its begin and end when WR15 enables it.  The
// System 7 .MPP waits for this before it transmits.
TEST(test_abort_after_a_frame_frees_the_line) {
    static int fake_scheduler;
    scc_t *scc = make_sdlc((struct scheduler *)&fake_scheduler);
    wr(scc, CH_B_CTL, 6, 0x01); // node 1
    wr(scc, CH_B_CTL, 15, 0x88); // Break/Abort and DCD IE
    wr(scc, CH_B_CTL, 1, 0x09); // Rx on first character or special condition, External/Status
    wr(scc, CH_B_CTL, 3, 0xDD); // 8 bits, hunt, Rx CRC, address search, Rx enable
    uint8_t cts[] = {0x01, 0x02, 0x85};
    ASSERT_EQ_INT(scc_sdlc_send(scc, cts, sizeof cts), 0);
    int before = g_ev.count;
    for (int i = 0; i < 4; i++)
        scc_rd(scc, CH_B_DATA); // the frame and its end-of-frame character
    ASSERT_EQ_INT(g_ev.count, before + 1);
    scc_wr(scc, CH_B_CTL, 0x30); // Error Reset
    ASSERT_TRUE(!(rd(scc, CH_B_CTL, 0) & (RR0_ABORT | RR0_SYNC)));
    ASSERT_TRUE(!g_irq);

    g_ev.cb(g_ev.src, g_ev.data); // seven ones on the line
    ASSERT_EQ_INT((int)(rd(scc, CH_B_CTL, 0) & (RR0_ABORT | RR0_SYNC)), RR0_ABORT | RR0_SYNC);
    ASSERT_TRUE(rd(scc, CH_A_CTL, 3) & RR3_B_EXT);
    ASSERT_TRUE(g_irq);
    scc_wr(scc, CH_B_CTL, 0x10); // Reset Ext/Status Interrupts
    ASSERT_TRUE(!g_irq);
    g_ev.cb(g_ev.src, g_ev.data); // the abort is over
    ASSERT_EQ_INT((int)(rd(scc, CH_B_CTL, 0) & (RR0_ABORT | RR0_SYNC)), RR0_SYNC);
    ASSERT_TRUE(g_irq);
    ASSERT_EQ_INT(g_ev.count, before + 2);
    scc_delete(scc);
}

// A receive DMA program waiting for a frame is served from the arrival pulse:
// the frame, its end-of-frame character and the interrupt are all there by then
static int g_dma_taken;
static bool g_dma_irq;
static uint8_t g_dma_buf[16];
static void take_frame(void *ctx, uint32_t ch) {
    g_dma_irq = g_irq;
    while (scc_channel_rx_pending(ctx, ch) > 0 && g_dma_taken < (int)sizeof g_dma_buf)
        g_dma_buf[g_dma_taken++] = scc_reg_read(ctx, ch, true, false);
}
TEST(test_arrival_pulse_finds_the_frame) {
    scc_t *scc = make_sdlc(NULL);
    pulse_connect(scc_rx_arrived(scc), take_frame, scc);
    wr(scc, CH_B_CTL, 6, 0x01); // node 1
    wr(scc, CH_B_CTL, 1, 0x08); // Rx interrupt on first character or special condition
    wr(scc, CH_B_CTL, 3, 0xDD); // 8 bits, hunt, Rx CRC, address search, Rx enable
    uint8_t rts[] = {0x01, 0x02, 0x84};
    g_dma_taken = 0;
    ASSERT_EQ_INT(scc_sdlc_send(scc, rts, sizeof rts), 0);
    ASSERT_EQ_INT(g_dma_taken, 5); // three bytes and the CRC
    ASSERT_TRUE(memcmp(g_dma_buf, rts, sizeof rts) == 0);
    ASSERT_TRUE(g_dma_irq);
    scc_delete(scc);
}

// Mode 1 in SDLC, the way the LocalTalk driver runs it: the first character
// interrupts, the driver reads the frame to End of Frame, issues Error Reset
// and Enable Int on Next Rx Character, then reads the CRC trailer left in the
// FIFO.  The trailer belongs to the ended frame: it neither raises the
// first-character interrupt nor uses it up, so the next frame interrupts.
TEST(test_sdlc_mode1_next_frame_interrupts_after_trailer) {
    scc_t *scc = make_sdlc(NULL);
    wr(scc, CH_B_CTL, 6, 0x01); // node 1
    wr(scc, CH_B_CTL, 1, 0x08); // Rx interrupt on first character or special condition
    wr(scc, CH_B_CTL, 3, 0xDD); // 8 bits, hunt, Rx CRC, address search, Rx enable
    uint8_t rts[] = {0x01, 0x02, 0x84};
    ASSERT_EQ_INT(scc_sdlc_send(scc, rts, sizeof rts), 0);
    ASSERT_TRUE(g_irq);
    int n = 0;
    while (!(rd(scc, CH_B_CTL, 1) & RR1_EOF) && n < 8) {
        scc_rd(scc, CH_B_DATA);
        n++;
    }
    ASSERT_TRUE(n >= 3); // the frame's bytes came first
    scc_wr(scc, CH_B_CTL, 0x30); // Error Reset
    scc_wr(scc, CH_B_CTL, 0x20); // Enable Int on Next Rx Character
    ASSERT_TRUE(!g_irq); // the trailer is not a first character
    while (rd(scc, CH_B_CTL, 0) & 0x01)
        scc_rd(scc, CH_B_DATA);
    scc_wr(scc, CH_B_CTL, 0x30); // Error Reset (the trailer's own end)
    ASSERT_TRUE(!g_irq);

    uint8_t data[] = {0x01, 0x02, 0x01, 0x00, 0x27};
    ASSERT_EQ_INT(scc_sdlc_send(scc, data, sizeof data), 0);
    ASSERT_TRUE(g_irq); // still armed: the next frame interrupts
    ASSERT_TRUE(rd(scc, CH_A_CTL, 3) & RR3_B_RX);
    scc_delete(scc);
}

// A device's reply arrives in the receive FIFO with Rx Character Available.
TEST(test_device_rx_byte) {
    scc_t *scc = make_async();
    ASSERT_TRUE(scc_port_rx_byte(scc, 0, 'I'));
    ASSERT_TRUE(scc_port_rx_byte(scc, 0, 'W'));
    ASSERT_TRUE(rd(scc, CH_A_CTL, 0) & 0x01);
    ASSERT_EQ_INT(scc_channel_rx_pending(scc, 0), 2);
    scc_delete(scc);
}

// Reset values (Z8530 UM Table 2-4): WR15 $F8, RR0 Tx Buffer Empty, RR1
// residue 011 and All Sent.  (RR0 bit 6 is not set: see reset_ch.)  A channel reset clears only
// that channel's RR3 pending bits.
TEST(test_reset_values_and_rr3) {
    scc_t *scc = make_async();
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 15), 0xF8);
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 0) & 0x04, 0x04);
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 1) & 0x07, 0x07);

    // Pending Tx interrupts on both channels (a freshly reset channel is armed)
    wr(scc, CH_A_CTL, 1, 0x02);
    wr(scc, CH_B_CTL, 1, 0x02);
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 3) & 0x12, 0x12);

    wr(scc, CH_A_CTL, 9, 0x48); // channel reset B, MIE kept
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 3) & 0x12, 0x10); // B's bit gone, A's kept
    wr(scc, CH_B_CTL, 1, 0x02);
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 3) & 0x12, 0x12);
    wr(scc, CH_A_CTL, 9, 0x88); // channel reset A
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 3) & 0x12, 0x02); // A's bit gone, B's kept
    scc_delete(scc);
}

// ============================================================
// Receive interrupt modes (Z8530 UM 2.4.7), through local loopback
// ============================================================

// Channel A async, local loopback, interrupts on, WR1 = `wr1`
static scc_t *make_rx_mode(uint8_t wr1) {
    scc_t *scc = make_async();
    wr(scc, CH_A_CTL, 14, 0x10); // local loopback
    wr(scc, CH_A_CTL, 1, wr1);
    return scc;
}

#define RR3_A_RX 0x20

// Mode 2 (all characters): the IP follows Rx Character Available, so a
// character left in the FIFO after a read keeps it standing.
TEST(test_rx_mode2_ip_follows_fifo) {
    scc_t *scc = make_rx_mode(0x10);
    send_a(scc, 'A');
    send_a(scc, 'B');
    ASSERT_TRUE(g_irq);
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 8), 'A');
    ASSERT_TRUE(g_irq); // 'B' still waiting
    ASSERT_TRUE(rd(scc, CH_A_CTL, 3) & RR3_A_RX);
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 8), 'B');
    ASSERT_TRUE(!g_irq);
    scc_delete(scc);
}

// An interrupt handler that reads one character per interrupt takes every
// character, however many arrived back to back.
TEST(test_rx_mode2_one_char_per_interrupt) {
    scc_t *scc = make_rx_mode(0x10);
    send_a(scc, '1');
    send_a(scc, '2');
    send_a(scc, '3');
    int taken = 0;
    while (g_irq && taken < 10) {
        rd(scc, CH_A_CTL, 8);
        taken++;
    }
    ASSERT_EQ_INT(taken, 3);
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 0) & 0x01));
    scc_delete(scc);
}

// Mode 3 (special condition only): a plain character raises no IP.
TEST(test_rx_mode3_plain_char_no_ip) {
    scc_t *scc = make_rx_mode(0x18);
    send_a(scc, 'A');
    ASSERT_TRUE(rd(scc, CH_A_CTL, 0) & 0x01);
    ASSERT_TRUE(!g_irq);
    ASSERT_TRUE(!(rd(scc, CH_A_CTL, 3) & RR3_A_RX));
    scc_delete(scc);
}

// Mode 1 (first character): one IP, removed with that character; no more
// until WR0 "Enable Int on Next Rx Character", which raises it at once for a
// character already in the FIFO.
TEST(test_rx_mode1_first_char_rearm) {
    scc_t *scc = make_rx_mode(0x08);
    send_a(scc, 'A');
    ASSERT_TRUE(g_irq);
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 8), 'A');
    ASSERT_TRUE(!g_irq);
    send_a(scc, 'B');
    ASSERT_TRUE(!g_irq); // not re-armed
    scc_wr(scc, CH_A_CTL, 0x20); // Enable Int on Next Rx Character
    ASSERT_TRUE(g_irq); // 'B' is already in the FIFO
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 8), 'B');
    ASSERT_TRUE(!g_irq);
    scc_delete(scc);
}

// NMOS register images: RR4-RR7 read RR0-RR3, RR9 RR13, RR11 RR15; and
// WR9 Status High moves the RR2B status into V4..V6.
TEST(test_register_images_and_status_high) {
    scc_t *scc = make_async();
    wr(scc, CH_A_CTL, 13, 0x5A);
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 9), 0x5A);
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 11), rd(scc, CH_A_CTL, 15));
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 4), rd(scc, CH_A_CTL, 0));
    ASSERT_EQ_INT(rd(scc, CH_A_CTL, 5), rd(scc, CH_A_CTL, 1));
    wr(scc, CH_A_CTL, 2, 0x81);
    ASSERT_EQ_INT(rd(scc, CH_B_CTL, 2), 0x87); // nothing pending: status 011 in V3..V1
    ASSERT_EQ_INT(rd(scc, CH_B_CTL, 6), 0x87);
    wr(scc, CH_A_CTL, 9, 0x18); // MIE, Status High
    ASSERT_EQ_INT(rd(scc, CH_B_CTL, 2), 0xE1); // 011 -> V4=0, V5=1, V6=1
    scc_delete(scc);
}

int main(void) {
    RUN(test_register_images_and_status_high);
    RUN(test_rx_mode2_ip_follows_fifo);
    RUN(test_abort_after_a_frame_frees_the_line);
    RUN(test_arrival_pulse_finds_the_frame);
    RUN(test_sdlc_mode1_next_frame_interrupts_after_trailer);
    RUN(test_rx_mode2_one_char_per_interrupt);
    RUN(test_rx_mode3_plain_char_no_ip);
    RUN(test_rx_mode1_first_char_rearm);
    RUN(test_reset_values_and_rr3);
    RUN(test_sync_pin_survives_channel_reset);
    RUN(test_sync_pin_not_reported_in_sdlc);
    RUN(test_cts_pin_reported);
    RUN(test_pin_change_raises_ext_interrupt);
    RUN(test_output_file_receives_async_bytes);
    RUN(test_output_bad_path_refused);
    RUN(test_ready_line_follows_output);
    RUN(test_wr1_enables_gate_int);
    RUN(test_reset_tx_pending_holds_until_next_char);
    RUN(test_device_hears_async_bytes);
    RUN(test_local_loopback_stays_off_the_line);
    RUN(test_ready_line_follows_device);
    RUN(test_device_rx_byte);
    RUN(test_line_send_is_paced);
    RUN(test_line_send_follows_brg_rate);
    RUN(test_tx_eom_interrupt_waits_for_the_frame);
    RUN(test_tx_eom_latch_without_interrupt);
    RUN(test_end_of_frame_survives_the_crc_reads);
    printf("[PASS] All scc_port tests passed\n");
    return 0;
}
