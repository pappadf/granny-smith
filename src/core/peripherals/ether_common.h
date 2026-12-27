// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ether_common.h
// What the Ethernet NIC models share (MACE, BMAC, SONIC): the frame-size
// constants, padding a short frame, the frame check sequence and the
// multicast hash; the link a chip transmits into; the receive queue of the
// chips that hold frames for their DMA engine; and the interrupt-restore
// rule.  Each chip keeps its own filters and interrupt logic.
//
// The cable.  Each chip has one transmit hook, an ether_link_t its board
// attaches (X_attach_wire), and one receive entry, X_wire_rx(chip, frame,
// len): a frame on the cable, destination address first, no FCS.  The
// board joins the two ends to whatever is on the other side -- the AppleTalk
// network's EtherTalk port (atalk_conn_attach_ether / atalk_conn_ether_link)
// or another NIC -- so every chip is cabled the same way.
//
// The interrupt-restore rule.  A chip's interrupt output is a line whose
// level is a function of its registers; a load restores the registers and
// then the level from them (line_restore of the computed value), never a
// saved copy of the level, and never by calling the receiver.

#ifndef ETHER_COMMON_H
#define ETHER_COMMON_H

#include "codec.h" // codec_crc32

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define ETH_HDR 14 // destination, source, type/length
#define ETH_MIN 60 // the shortest frame, FCS not counted
#define ETH_FCS 4

// The broadcast destination
static inline bool eth_is_broadcast(const uint8_t *da) {
    static const uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    return memcmp(da, bcast, 6) == 0;
}

// Pad a short frame with zeros to ETH_MIN; the new length.  `buf` must hold
// ETH_MIN bytes.
static inline int eth_pad_min(uint8_t *buf, int len) {
    if (len >= ETH_MIN)
        return len;
    memset(buf + len, 0, (size_t)(ETH_MIN - len));
    return ETH_MIN;
}

// The frame check sequence of `len` bytes: the IEEE CRC-32
static inline uint32_t eth_fcs(const uint8_t *buf, int len) {
    return codec_crc32(0, buf, (size_t)len);
}

// Append the FCS, least significant byte first, as it goes on the wire;
// the new length.  `buf` must hold len + ETH_FCS bytes.
static inline int eth_append_fcs(uint8_t *buf, int len) {
    uint32_t fcs = eth_fcs(buf, len);
    for (int i = 0; i < ETH_FCS; i++)
        buf[len + i] = (uint8_t)(fcs >> (8 * i));
    return len + ETH_FCS;
}

// The multicast filter's hash of a destination address: the high-order six
// bits of the address's FCS register as the chips count them -- the top six
// bits of the complemented reflected CRC-32 (0-63).
static inline int eth_hash6(const uint8_t *da) {
    return (int)((~codec_crc32(0, da, 6)) >> 26);
}

// One direction of a cable: a frame put on it (destination address first,
// no FCS) reaches the far end.  A NULL hook is a cable to nowhere.
typedef struct ether_link {
    void (*tx)(void *ctx, const uint8_t *frame, int len);
    void *ctx;
} ether_link_t;

// Put `frame` on the link
static inline void ether_link_send(const ether_link_t *link, const uint8_t *frame, int len) {
    if (link && link->tx)
        link->tx(link->ctx, frame, len);
}

// The longest frame a receive queue slot holds: 1518 bytes, the FCS, and
// room for a status trailer
#define ETHER_RXQ_FRAME 1536
#define ETHER_RXQ_DEPTH 8

// The frames a chip has received and holds for its DMA engine, oldest first,
// with a read cursor into the head frame.  Plain data: a chip checkpoints it
// as part of its own state.
typedef struct ether_rxq {
    uint8_t frame[ETHER_RXQ_DEPTH][ETHER_RXQ_FRAME];
    uint16_t len[ETHER_RXQ_DEPTH];
    uint8_t head, count;
    uint16_t pos; // bytes of the head frame already read
} ether_rxq_t;

// The slot the next frame goes into, or NULL when the queue is full; the
// caller fills it and commits its length (ether_rxq_commit)
static inline uint8_t *ether_rxq_slot(ether_rxq_t *q) {
    if (q->count >= ETHER_RXQ_DEPTH)
        return NULL;
    return q->frame[(q->head + q->count) % ETHER_RXQ_DEPTH];
}

// Queue the slot ether_rxq_slot gave, `len` bytes long
static inline void ether_rxq_commit(ether_rxq_t *q, int len) {
    q->len[(q->head + q->count) % ETHER_RXQ_DEPTH] = (uint16_t)len;
    q->count++;
}

// The head frame and its length, or NULL when the queue is empty
static inline const uint8_t *ether_rxq_head(const ether_rxq_t *q, int *len) {
    if (!q->count) {
        if (len)
            *len = 0;
        return NULL;
    }
    if (len)
        *len = q->len[q->head];
    return q->frame[q->head];
}

// Drop the head frame
static inline void ether_rxq_pop(ether_rxq_t *q) {
    if (!q->count)
        return;
    q->head = (uint8_t)((q->head + 1) % ETHER_RXQ_DEPTH);
    q->count--;
    q->pos = 0;
}

// Empty the queue
static inline void ether_rxq_clear(ether_rxq_t *q) {
    q->head = q->count = 0;
    q->pos = 0;
}

#endif // ETHER_COMMON_H
