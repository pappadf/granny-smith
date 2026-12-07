// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// dma_mem_physical.c — the host-physical dma_mem_port_t.
//
// Split from dma_mem.c so a unit suite can link the generic port plumbing
// (which depends on nothing) without dragging in the MMU: the suites for
// SONIC, the PSC engine and DBDMA all install array-backed ports of their
// own and have no g_mmu to resolve against.

#include "dma_mem.h"

#include "mmu.h"

// === The host-physical port =================================================

static uint32_t phys_read(void *ctx, uint32_t phys, unsigned width) {
    (void)ctx;
    if (width == 1)
        return memory_phys_read8(phys);
    if (width == 2)
        return memory_phys_read16(phys);
    return memory_phys_read32(phys);
}

static void phys_write(void *ctx, uint32_t phys, uint32_t value, unsigned width) {
    (void)ctx;
    if (width == 1)
        memory_phys_write8(phys, (uint8_t)value);
    else if (width == 2)
        memory_phys_write16(phys, (uint16_t)value);
    else
        memory_phys_write32(phys, value);
}

const dma_mem_port_t dma_mem_port_physical = {
    .read = phys_read,
    .write = phys_write,
};
