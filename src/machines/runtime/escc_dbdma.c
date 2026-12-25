// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// escc_dbdma.c
// The MacRISC ESCC aperture and its four DBDMA ports, shared by Grand
// Central (TNT) and Heathrow (Gossamer) -- see escc_dbdma.h.

#include "escc_dbdma.h"

#include "dbdma.h"
#include "memory.h"
#include "scc.h"
#include "system_internal.h"

// ============================================================================
// Constants and Macros
// ============================================================================

#define ESCC_CHANNEL_REGS_END 0x40u // +$00..+$3F: the four channel registers

// ============================================================================
// Static Helpers
// ============================================================================

// The ESCC aperture's register select: channel A at +$20, the data
// register at +$10.
static unsigned escc_channel(uint32_t off) {
    return (off >> 5) & 1u ? 0u : 1u; // 0 = A
}
static bool escc_data(uint32_t off) {
    return (off >> 4) & 1u;
}

// Re-run whichever receive program is waiting for bytes
static void scc_dma_kick_rx(escc_dbdma_t *e) {
    for (unsigned ch = 0; ch < 2; ch++)
        if (dbdma_active(e->dbdma, e->rx_base + 2 * (int)ch))
            dbdma_kick(e->dbdma, e->rx_base + 2 * (int)ch);
}

// OUTPUT_*: memory -> the channel's data register, a byte at a time
static int scc_port_out(void *ctx, const uint8_t *buf, int len) {
    escc_dbdma_port_t *c = (escc_dbdma_port_t *)ctx;
    struct scc *scc = c->owner->scc;
    for (int n = 0; n < len; n++)
        scc_reg_write(scc, c->ch, true, buf[n]);
    scc_dma_kick_rx(c->owner);
    return len;
}

// INPUT_*: what the channel has received -> memory
static int scc_port_in(void *ctx, uint8_t *buf, int len) {
    escc_dbdma_port_t *c = (escc_dbdma_port_t *)ctx;
    struct scc *scc = c->owner->scc;
    int n = 0;
    while (n < len && scc_channel_rx_pending(scc, c->ch) > 0)
        buf[n++] = scc_reg_read(scc, c->ch, true, false);
    return n;
}

// ============================================================================
// Lifecycle
// ============================================================================

// A byte or frame landed in a channel's receive buffer: the channel's
// receive program, if one is waiting, takes it now (on hardware the DBDMA
// channel serves the SCC's receive request).
static void scc_rx_arrived_in(void *ctx, uint32_t ch) {
    escc_dbdma_t *e = ctx;
    if (ch < 2 && dbdma_active(e->dbdma, e->rx_base + 2 * (int)ch))
        dbdma_kick(e->dbdma, e->rx_base + 2 * (int)ch);
}

void escc_dbdma_init(escc_dbdma_t *e, struct scc *scc, struct dbdma *dbdma, int tx_base, int rx_base) {
    e->scc = scc;
    e->dbdma = dbdma;
    e->tx_base = tx_base;
    e->rx_base = rx_base;
    for (unsigned ch = 0; ch < 2; ch++) {
        e->port[ch].owner = e;
        e->port[ch].ch = ch;
        // Each SCC channel: a transmit port and a receive port, two apart per channel
        dbdma_port_t tx = {.out = scc_port_out, .in = NULL, .s_bits = NULL, .ctx = &e->port[ch]};
        dbdma_port_t rx = {.out = NULL, .in = scc_port_in, .s_bits = NULL, .ctx = &e->port[ch]};
        *dbdma_chan_port(dbdma, tx_base + 2 * (int)ch) = tx;
        *dbdma_chan_port(dbdma, rx_base + 2 * (int)ch) = rx;
    }
    pulse_connect(scc_rx_arrived(scc), scc_rx_arrived_in, e);
}

// ============================================================================
// Operations
// ============================================================================

bool escc_is_channel_reg(uint32_t off) {
    return off < ESCC_CHANNEL_REGS_END;
}

uint8_t escc_aperture_read(struct scc *scc, uint32_t off, bool peek) {
    // Past the four channel registers nothing reaches the cell
    if (!escc_is_channel_reg(off))
        return 0;
    return scc_reg_read(scc, escc_channel(off), escc_data(off), peek);
}

bool escc_aperture_write(escc_dbdma_t *e, uint32_t off, uint8_t value) {
    // Past the four channel registers nothing reaches the cell (the OT LocalTalk +$A0 stores)
    if (!escc_is_channel_reg(off))
        return false;
    scc_reg_write(e->scc, escc_channel(off), escc_data(off), value);
    scc_dma_kick_rx(e);
    return true;
}
