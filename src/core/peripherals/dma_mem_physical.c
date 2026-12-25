// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// dma_mem_physical.c — the host-physical dma_mem_port_t.
//
// Split from dma_mem.c so a unit suite can link the generic port plumbing
// (which depends on nothing) without dragging in the MMU: the suites for
// SONIC, the PSC engine and DBDMA all install array-backed ports of their
// own and have no g_mmu to resolve against.

#include "dma_mem.h"

#include "memory.h"
#include "mmu.h"

#include <string.h>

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

// Block moves resolve one host pointer per 4 KB page rather than one per
// byte: a run inside a page is a memcpy.  What is not host memory reads as
// zero (as memory_phys_read8 does); a write to it, or to ROM, is dropped.
// Each written span is reported to the code-page tracker once.
static void phys_read_block(void *ctx, uint32_t phys, uint8_t *buf, uint32_t len) {
    (void)ctx;
    while (len) {
        uint32_t n = MEM_PAGE_SIZE - (phys & MEM_PAGE_MASK);
        if (n > len)
            n = len;
        const uint8_t *host = memory_phys_host(phys, NULL);
        if (host)
            memcpy(buf, host, n);
        else
            memset(buf, 0, n);
        phys += n, buf += n, len -= n;
    }
}

static void phys_write_block(void *ctx, uint32_t phys, const uint8_t *buf, uint32_t len) {
    (void)ctx;
    while (len) {
        uint32_t n = MEM_PAGE_SIZE - (phys & MEM_PAGE_MASK);
        if (n > len)
            n = len;
        bool writable;
        uint8_t *host = memory_phys_host(phys, &writable);
        if (host && writable) {
            memory_host_written(host, n); // a bus master writing over cached code
            memcpy(host, buf, n);
        }
        phys += n, buf += n, len -= n;
    }
}

const dma_mem_port_t dma_mem_port_physical = {
    .read = phys_read,
    .write = phys_write,
    .read_block = phys_read_block,
    .write_block = phys_write_block,
};
