// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// dma_mem_bus.c — the whole-bus block mover every bus-master engine shares.
// See dma_mem.h ("The whole-bus block pair").
//
// Its own translation unit, apart from dma_mem.c (no dependencies) and
// dma_mem_physical.c (the MMU's physical accessors): the unit suites that
// link a DMA engine against a flat guest-memory array stub exactly the
// functions this file calls, and nothing else.

#include "dma_mem.h"

#include "memory.h"

#include <string.h>

// Does [phys, phys+len) lie wholly inside the map's RAM?
static bool in_ram(memory_map_t *map, uint32_t phys, uint32_t len) {
    if (!map)
        return false;
    uint32_t ram = memory_ram_size(map);
    return phys < ram && len <= ram - phys;
}

// PCI byte n of a reversed transfer is host byte n^7.  The XOR never leaves
// the aligned 8-byte group, so a block inside RAM stays inside RAM.
static inline uint32_t lane(uint32_t a, bool rev) {
    return rev ? (a ^ 7u) : a;
}

void dma_mem_bus_read_block(memory_map_t *map, bool lanes_reversed, uint32_t phys, uint8_t *buf, uint32_t len) {
    if (in_ram(map, phys, len)) {
        const uint8_t *ram = ram_native_pointer(map, 0);
        if (!lanes_reversed)
            memcpy(buf, ram + phys, len);
        else
            for (uint32_t i = 0; i < len; i++)
                buf[i] = ram[(phys + i) ^ 7u];
        return;
    }
    // Device space or a range straddling the end of RAM: the slow path.
    for (uint32_t i = 0; i < len; i++)
        buf[i] = memory_read_uint8_slow(lane(phys + i, lanes_reversed));
}

void dma_mem_bus_write_block(memory_map_t *map, bool lanes_reversed, uint32_t phys, const uint8_t *buf, uint32_t len) {
    if (in_ram(map, phys, len)) {
        uint8_t *ram = ram_native_pointer(map, 0);
        if (!lanes_reversed) {
            memory_host_written(ram + phys, len); // bus-master DMA over cached code
            memcpy(ram + phys, buf, len);
        } else {
            // Reversed lanes keep each byte within its aligned doubleword.
            uint32_t lo = phys & ~7u;
            memory_host_written(ram + lo, ((phys + len + 7u) & ~7u) - lo);
            for (uint32_t i = 0; i < len; i++)
                ram[(phys + i) ^ 7u] = buf[i];
        }
        return;
    }
    // Device space or a range straddling the end of RAM: byte writes, each
    // through the bus (the slow path reports writes over cached code).  In
    // order, they stream into a device page without re-deciding it per byte.
    if (!lanes_reversed) {
        memory_write_bytes_slow(phys, buf, len);
        return;
    }
    for (uint32_t i = 0; i < len; i++)
        memory_write_uint8_slow(lane(phys + i, lanes_reversed), buf[i]);
}
