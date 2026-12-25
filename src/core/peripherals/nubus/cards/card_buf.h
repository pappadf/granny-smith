// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// card_buf.h
// Big-endian access of 1, 2 or 4 bytes into a card's RAM buffer, as a NuBus
// card's device handlers serve it: what the 8*24 GC and the 24AC do for the
// parts of their memories that go through a register window.

#ifndef NUBUS_CARDS_CARD_BUF_H
#define NUBUS_CARDS_CARD_BUF_H

#include "memory.h" // LOAD_BE16/32, STORE_BE16/32

#include <stdint.h>

// Read `width` bytes at `off` of a `size`-byte buffer; past the end, the bus
// floats high.
static inline uint32_t card_buf_read(const uint8_t *buf, uint32_t off, uint32_t size, unsigned width) {
    if (width == 1)
        return off < size ? buf[off] : 0xFFu;
    if (width == 2)
        return off < size && size - off >= 2 ? LOAD_BE16(buf + off) : 0xFFFFu;
    return off < size && size - off >= 4 ? LOAD_BE32(buf + off) : 0xFFFFFFFFu;
}

// Write `width` bytes at `off`; past the end, nothing.
static inline void card_buf_write(uint8_t *buf, uint32_t off, uint32_t size, uint32_t val, unsigned width) {
    if (width == 1) {
        if (off < size)
            buf[off] = (uint8_t)val;
    } else if (width == 2) {
        if (off < size && size - off >= 2)
            STORE_BE16(buf + off, (uint16_t)val);
    } else if (off < size && size - off >= 4) {
        STORE_BE32(buf + off, val);
    }
}

#endif // NUBUS_CARDS_CARD_BUF_H
