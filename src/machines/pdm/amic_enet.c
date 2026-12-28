// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// amic_enet.c
// The AMIC's Ethernet DMA -- see amic_enet.h.  Its own file, as the mac-io
// boards' leaf datapaths (escc_dbdma.c, swim3_dbdma.c) are: a datapath
// between a shared chip core and a memory window, unit-tested on its own.
//
// Register behaviour, from Apple's equates for the AMIC's Ethernet block and
// the PDM MACE driver that programs it (the Power Macintosh 6100/7100/8100
// ROM's .ENET):
//   * receive control ($50F32028): RST, RUN, IE, OVRRUN (bit 6) and IF (bit
//     7), the two flags write-1-to-clear -- the driver acks a frame with $8A
//     (IF + IE + RUN) and recovers from an overrun with $4A (OVRRUN + IE +
//     RUN); RST stops the channel and clears its flags and leaves the head
//     and tail where they are (the driver's error recovery resets the
//     channel with a non-zero tail and carries on from it);
//   * the head and tail registers are page indices 0..$BF; the driver
//     writes the tail as it consumes pages and reads the head;
//   * transmit control ($50F31C20): the driver checks bit 5 or 6 for a free
//     set, writes the set's count (low byte, then high, 12 bits), then $8A;
//     the completion interrupt is acked with $80.  A read of the control
//     register clears its IF as well (the MkLinux driver acks that way);
//   * the frame layout in the ring: status longword RFS1 RFS0 RFS3 RFS2,
//     four unused bytes, the frame with its FCS (the driver sets RCVFC = 0).
//     The data is written before the status and the head moves last, the
//     order the AMIC4 parts keep (the driver's early-AMIC workaround of
//     pre-zeroed status longwords is not needed with it).

#include "amic_enet.h"

#include "log.h"
#include "mace.h"

#include <string.h>

LOG_USE_CLASS(mace);

// The bits a control write stores (the flags are write-1-to-clear, RST acts
// and is not kept, the transmit set bits are status)
#define RX_STORED ((uint8_t) ~(AMIC_ENET_RST | AMIC_ENET_IF | AMIC_ENET_OVRRUN))
#define TX_STORED ((uint8_t) ~(AMIC_ENET_RST | AMIC_ENET_IF | AMIC_ENET_SET0 | AMIC_ENET_SET1))

void amic_enet_reset(amic_enet_t *e) {
    memset(e->r, 0, sizeof *e->r);
}

bool amic_enet_decodes(uint32_t off) {
    switch (off) {
    case AMIC_ENET_TX_CTRL:
    case AMIC_ENET_RX_CTRL:
    case AMIC_ENET_RX_HEAD:
    case AMIC_ENET_RX_TAIL:
    case AMIC_ENET_TX_CNT0:
    case AMIC_ENET_TX_CNT0 + 1:
    case AMIC_ENET_TX_CNT1:
    case AMIC_ENET_TX_CNT1 + 1:
        return true;
    default:
        return false;
    }
}

// The transmit control register as read: the stored bits and the two sets'
// empty flags.
static uint8_t tx_ctrl_value(const amic_enet_regs_t *r) {
    return (uint8_t)(r->tx_ctrl | (r->tx_count[0] ? 0 : AMIC_ENET_SET0) | (r->tx_count[1] ? 0 : AMIC_ENET_SET1));
}

uint8_t amic_enet_read(amic_enet_t *e, uint32_t off, bool peek) {
    amic_enet_regs_t *r = e->r;
    switch (off) {
    case AMIC_ENET_TX_CTRL: {
        uint8_t v = tx_ctrl_value(r);
        if (!peek)
            r->tx_ctrl &= (uint8_t)~AMIC_ENET_IF;
        return v;
    }
    case AMIC_ENET_RX_CTRL:
        return r->rx_ctrl;
    case AMIC_ENET_RX_HEAD:
        return r->rx_head;
    case AMIC_ENET_RX_TAIL:
        return r->rx_tail;
    case AMIC_ENET_TX_CNT0:
    case AMIC_ENET_TX_CNT1:
        return (uint8_t)(r->tx_count[off == AMIC_ENET_TX_CNT1] >> 8);
    case AMIC_ENET_TX_CNT0 + 1:
    case AMIC_ENET_TX_CNT1 + 1:
        return (uint8_t)r->tx_count[off == AMIC_ENET_TX_CNT1 + 1];
    default:
        return 0;
    }
}

// A control write: RST stops the channel and clears its flags; otherwise the
// flags written as 1 clear and the rest of `stored` is taken.
static uint8_t ctrl_write(uint8_t old, uint8_t value, uint8_t flags, uint8_t stored) {
    if (value & AMIC_ENET_RST)
        return 0;
    return (uint8_t)((old & flags & ~(value & flags)) | (value & stored));
}

void amic_enet_write(amic_enet_t *e, uint32_t off, uint8_t value) {
    amic_enet_regs_t *r = e->r;
    switch (off) {
    case AMIC_ENET_TX_CTRL:
        if (value & AMIC_ENET_RST)
            r->tx_count[0] = r->tx_count[1] = 0; // the transfer is abandoned
        r->tx_ctrl = ctrl_write(r->tx_ctrl, value, AMIC_ENET_IF, TX_STORED);
        LOG(4, "ETX ctrl $%02X (counts %u/%u)", r->tx_ctrl, r->tx_count[0], r->tx_count[1]);
        break;
    case AMIC_ENET_RX_CTRL:
        r->rx_ctrl = ctrl_write(r->rx_ctrl, value, AMIC_ENET_IF | AMIC_ENET_OVRRUN, RX_STORED);
        LOG(4, "ERX ctrl $%02X (head %u tail %u)", r->rx_ctrl, r->rx_head, r->rx_tail);
        break;
    case AMIC_ENET_RX_HEAD:
        r->rx_head = (uint8_t)(value % AMIC_ENET_RX_PAGES);
        break;
    case AMIC_ENET_RX_TAIL:
        r->rx_tail = (uint8_t)(value % AMIC_ENET_RX_PAGES);
        break;
    case AMIC_ENET_TX_CNT0:
    case AMIC_ENET_TX_CNT1: {
        uint16_t *c = &r->tx_count[off == AMIC_ENET_TX_CNT1];
        *c = (uint16_t)((*c & 0x00FFu) | ((value & 0x0Fu) << 8));
        break;
    }
    case AMIC_ENET_TX_CNT0 + 1:
    case AMIC_ENET_TX_CNT1 + 1: {
        uint16_t *c = &r->tx_count[off == AMIC_ENET_TX_CNT1 + 1];
        *c = (uint16_t)((*c & 0xFF00u) | value);
        break;
    }
    default:
        break;
    }
}

// ============================================================
// Receive
// ============================================================

static bool rx_running(const amic_enet_regs_t *r) {
    return (r->rx_ctrl & AMIC_ENET_RUN) && !(r->rx_ctrl & AMIC_ENET_OVRRUN);
}

// Pages a frame of `len` bytes takes, with its header
static unsigned rx_pages(int len) {
    return (AMIC_ENET_RX_HDR + (unsigned)len + AMIC_ENET_PAGE - 1u) / AMIC_ENET_PAGE;
}

// Pages free in front of the head: the head may come up to one short of the
// tail (head == tail is an empty ring)
static unsigned rx_free(const amic_enet_regs_t *r) {
    return (r->rx_tail + AMIC_ENET_RX_PAGES - r->rx_head - 1u) % AMIC_ENET_RX_PAGES;
}

bool amic_enet_rx_wanted(const amic_enet_t *e) {
    return rx_running(e->r) && mace_rx_pending(e->mace) > 0;
}

// Write `len` bytes at ring byte offset `pos` (from the ring's start),
// wrapping at the ring's end
static void ring_write(amic_enet_t *e, uint32_t window, uint32_t pos, const uint8_t *buf, uint32_t len) {
    const uint32_t ring = AMIC_ENET_RX_PAGES * AMIC_ENET_PAGE;
    while (len) {
        pos %= ring;
        uint32_t n = ring - pos < len ? ring - pos : len;
        dma_mem_write_block(&e->mem, window + pos, buf, n);
        buf += n;
        pos += n;
        len -= n;
    }
}

bool amic_enet_rx_step(amic_enet_t *e, uint32_t window) {
    amic_enet_regs_t *r = e->r;
    if (!rx_running(r))
        return false;
    int len = mace_rx_pending(e->mace);
    if (len <= 0)
        return false;
    unsigned pages = rx_pages(len);
    if (pages > rx_free(r)) {
        // The ring is full: the channel stops with OVRRUN until the driver
        // writes it clear; the frame stays in the MACE
        r->rx_ctrl |= AMIC_ENET_OVRRUN | AMIC_ENET_IF;
        LOG(1, "ERX overrun: %u pages wanted, %u free (head %u tail %u)", pages, rx_free(r), r->rx_head, r->rx_tail);
        return false;
    }
    uint8_t frame[MACE_FRAME_MAX];
    uint8_t rfs[4];
    len = mace_rx_take(e->mace, frame, (int)sizeof frame, rfs);
    uint32_t page = (uint32_t)r->rx_head * AMIC_ENET_PAGE;
    // The frame first, then its status, then the head
    ring_write(e, window, page + AMIC_ENET_RX_HDR, frame, (uint32_t)len);
    const uint8_t status[4] = {rfs[1], rfs[0], rfs[3], rfs[2]};
    ring_write(e, window, page, status, sizeof status);
    r->rx_head = (uint8_t)((r->rx_head + pages) % AMIC_ENET_RX_PAGES);
    r->rx_ctrl |= AMIC_ENET_IF;
    LOG(3, "ERX: %d-byte frame at page %u, head now %u", len, page / AMIC_ENET_PAGE, r->rx_head);
    return true;
}

// ============================================================
// Transmit
// ============================================================

// What tx_set answers when no set is loaded (or the channel is stopped)
#define TX_SET_NONE (-1)

// The loaded set the engine serves next, or TX_SET_NONE
static int tx_set(const amic_enet_regs_t *r) {
    if (!(r->tx_ctrl & AMIC_ENET_RUN))
        return TX_SET_NONE;
    for (int i = 0; i < 2; i++) {
        int s = (r->tx_next + i) & 1;
        if (r->tx_count[s])
            return s;
    }
    return TX_SET_NONE;
}

bool amic_enet_tx_wanted(const amic_enet_t *e) {
    return tx_set(e->r) != TX_SET_NONE && mace_tx_ready(e->mace);
}

bool amic_enet_tx_step(amic_enet_t *e, uint32_t window) {
    amic_enet_regs_t *r = e->r;
    int s = tx_set(r);
    if (s == TX_SET_NONE || !mace_tx_ready(e->mace))
        return false;
    uint32_t n = r->tx_count[s];
    // The set's buffer is 2 KB; a longer count wraps into nothing useful
    if (n > AMIC_ENET_TX_BUF_SIZE)
        n = AMIC_ENET_TX_BUF_SIZE;
    uint8_t buf[AMIC_ENET_TX_BUF_SIZE];
    dma_mem_read_block(&e->mem, window + AMIC_ENET_TX_BUF + (uint32_t)s * AMIC_ENET_TX_BUF_SIZE, buf, n);
    mace_tx_write(e->mace, buf, (int)n);
    mace_tx_eof(e->mace);
    r->tx_count[s] = 0;
    r->tx_next = (uint8_t)(s ^ 1);
    r->tx_ctrl |= AMIC_ENET_IF;
    LOG(3, "ETX: set %d, %u-byte frame into the MACE", s, n);
    return true;
}

uint8_t amic_enet_irq_bits(const amic_enet_t *e) {
    const amic_enet_regs_t *r = e->r;
    uint8_t bits = 0;
    if ((r->rx_ctrl & AMIC_ENET_IF) && (r->rx_ctrl & AMIC_ENET_IE))
        bits |= 0x10u;
    if ((r->tx_ctrl & AMIC_ENET_IF) && (r->tx_ctrl & AMIC_ENET_IE))
        bits |= 0x20u;
    return bits;
}
