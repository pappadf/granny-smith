// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// tnt_mace.c
// The TNT boards' MACE Ethernet: the shared Curio MACE core (core/
// peripherals/mace.c) at Grand Central +$11000 (thirty-two byte-wide
// registers on $10 centres), its interrupt on Grand Central source 14,
// transmit on DBDMA channel 2 and receive on channel 3, and the AAUI port
// cabled to the emulator's AppleTalk network.
//
// Transmit: a frame the channel hands over is the core's FIFO-direct
// transmit, its OUTPUT_LAST the EOF; the core completes it as a good
// transmission (XMTFS = XMTSV, XMTINT in IR) and puts it on the cable.
// Rhapsody DR2's Mace driver (and Open Firmware's, and MkLinux's) transmits
// as soon as the interface comes up; with no device on the channel the
// first frame's OUTPUT_LAST stalled for good.
//
// Receive: the channel reads the FIFO location with FIFO-direct cycles: the
// frame's bytes (FCS included unless stripped), then the four receive-status
// bytes RFS0-RFS3 through the same location, and the frame's end ends the
// INPUT_LAST command early -- its residual count is what the drivers use to
// find the status, which they read from the buffer's last four bytes (the
// frame length in RFS0 and RFS1's low nibble).  A frame the network
// delivers reaches the channel one wire time later (10 Mb/s plus the
// inter-frame gap); a channel with no descriptor ready leaves it in the
// MACE, which holds it until the driver's next program asks.
//
// Sources: Linux drivers/net/ethernet/apple/mace.{c,h} (the Grand Central
// register stride, channels 2 and 3, the transmit completion path that
// reads IR then XMTFS, the receive status at the buffer's end); the Darwin
// MaceEnet driver (the residual-count frame size, "the Mace Ethernet
// controller appends four bytes to each receive buffer containing the
// buffer size and receive frame status"); the Grand Central interrupt map
// (docs/reference/machines/tnt/grand-central.md §3.2: source 14, MACE).

#include "tnt.h"

#include "appletalk.h"
#include "dbdma.h"
#include "log.h"
#include "machine.h"
#include "scheduler.h"

LOG_USE_CLASS(mace);

#define MACE_TX_CHAN 2 // Grand Central DBDMA channel 2: Ethernet transmit
#define MACE_RX_CHAN 3 // channel 3: Ethernet receive

#define MACE_NS_PER_BYT 800u // 10 Mb/s
#define MACE_IFG_NS     9600u // inter-frame gap

// The core's INTR on Grand Central source 14.
static void tnt_mace_irq(void *ctx, bool level) {
    tnt_gc_set_source(ctx, TNT_INT_MACE, level);
}

void tnt_mace_reset(tnt_gc_t *gc) {
    gc->mace_tx_bytes = 0;
    if (gc->machine && gc->machine->scheduler)
        remove_event(gc->machine->scheduler, gc->mace_ev_rx);
    mace_reset(gc->mace);
}

// --- the DBDMA ports --------------------------------------------------------

// Transmit: every byte the channel offers goes into the transmit FIFO.
static int tx_port_out(void *ctx, const uint8_t *buf, int len) {
    tnt_gc_t *gc = ctx;
    gc->mace_tx_bytes += (uint32_t)len;
    mace_tx_write(gc->mace, buf, len);
    return len;
}

// The OUTPUT_LAST that ends a frame is the FIFO's EOF: the frame goes.
static void tx_port_out_last(void *ctx) {
    tnt_gc_t *gc = ctx;
    LOG(3, "frame of %u bytes transmitted", gc->mace_tx_bytes);
    gc->mace_tx_bytes = 0;
    mace_tx_eof(gc->mace);
}

// The transmit channel's device status: s5 is MACE's "transmit status
// valid" (XMTSV).  Rhapsody DR2's driver ends every frame with an
// OUTPUT_LAST carrying w=IFCLR against WaitSelect $00200020 -- the channel
// holds after the frame until s5 rises -- so a port without it parks the
// channel ACTIVE after the first frame (the "Tx DMA Error - Status = 8400"
// watchdog).  The status is valid from the frame's completion until the
// guest reads XMTFS.
static uint8_t tx_port_s_bits(void *ctx) {
    tnt_gc_t *gc = ctx;
    return (mace_peek(gc->mace, MACE_XMTFS) & MACE_XMTFS_XMTSV) ? 0x20u : 0x00u;
}

// Receive: the FIFO-direct stream, the frame and then its status.
static int rx_port_in(void *ctx, uint8_t *buf, int len) {
    tnt_gc_t *gc = ctx;
    return mace_rx_stream(gc->mace, buf, len);
}

// The frame's end, once: the INPUT_LAST it fell in completes.
static bool rx_port_end(void *ctx) {
    tnt_gc_t *gc = ctx;
    return mace_rx_stream_end(gc->mace);
}

// A frame waits: the channel reads it one wire time after its arrival.
// Through an event, never inside the call that queued it (a loopback frame
// is queued from the transmit channel's OUTPUT_LAST).
static void tnt_mace_rx_ready(void *ctx) {
    tnt_gc_t *gc = ctx;
    scheduler_t *s = gc->machine->scheduler;
    int len = mace_rx_pending(gc->mace);
    if (len && !has_event(s, gc->mace_ev_rx))
        scheduler_new_cpu_event(s, gc->mace_ev_rx, 0, 0, (uint64_t)len * MACE_NS_PER_BYT + MACE_IFG_NS);
}

static void tnt_mace_rx_event(void *source, uint64_t data) {
    (void)data;
    tnt_gc_t *gc = mace_host(source);
    dbdma_kick(gc->mio.dbdma, MACE_RX_CHAN);
    tnt_mace_rx_ready(gc); // the next frame, if one waits and the channel took this one
}

void tnt_mace_connect(tnt_gc_t *gc) {
    static const mace_ops_t ops = {.rx_ready = tnt_mace_rx_ready};
    mace_connect(gc->mace, &ops, gc);
    line_connect(mace_irq(gc->mace), tnt_mace_irq, gc, NULL);
    // The event's source is the core, whose class declares it
    gc->mace_ev_rx = scheduler_new_event_type(gc->machine->scheduler, gc->mace, "rx", tnt_mace_rx_event);
    dbdma_port_t tx = {.out = tx_port_out, .out_last = tx_port_out_last, .s_bits = tx_port_s_bits, .ctx = gc};
    dbdma_port_t rx = {.in = rx_port_in, .in_end = rx_port_end, .ctx = gc};
    *dbdma_chan_port(gc->mio.dbdma, MACE_TX_CHAN) = tx;
    *dbdma_chan_port(gc->mio.dbdma, MACE_RX_CHAN) = rx;
    // The AAUI port's cable: the MACE transmits into the AppleTalk network,
    // and the network delivers into its receiver (ether_common.h)
    atalk_conn_t *atalk = machine_find_role("appletalk", 0);
    if (atalk) {
        ether_link_t to_net = atalk_conn_ether_link(atalk), to_nic = mace_rx_link(gc->mace);
        mace_attach_wire(gc->mace, &to_net);
        atalk_conn_attach_ether(atalk, &to_nic);
    }
}

// Before the core is freed: the network must not deliver into it (the
// network is built before the machine, so it is still there).
void tnt_mace_unplug(void) {
    atalk_conn_t *atalk = machine_find_role("appletalk", 0);
    if (atalk)
        atalk_conn_attach_ether(atalk, NULL);
}

// --- the register file ------------------------------------------------------

uint8_t tnt_mace_read(tnt_gc_t *gc, uint32_t off) {
    return mace_read(gc->mace, (off >> 4) & 0x1Fu);
}

uint8_t tnt_mace_peek(tnt_gc_t *gc, uint32_t off) {
    return mace_peek(gc->mace, (off >> 4) & 0x1Fu);
}

void tnt_mace_write(tnt_gc_t *gc, uint32_t off, uint8_t value) {
    mace_write(gc->mace, (off >> 4) & 0x1Fu, value);
}
