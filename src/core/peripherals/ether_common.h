// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ether_common.h
// The stateless Ethernet frame helpers the NIC models share (MACE, BMAC,
// SONIC): the frame-size constants, padding a short frame, the frame check
// sequence and the multicast hash.  Each chip keeps its own queues, filters
// and interrupt logic.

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

#endif // ETHER_COMMON_H
