// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ram_banks.c
// The banked-RAM decode every memory controller shares -- see ram_banks.h.

#include "ram_banks.h"

#include "gs_assert.h"
#include "memory.h"

#include <string.h>

// ============================================================================
// Static Helpers
// ============================================================================

// The host byte the windows show at `a`: the last window covering it, its
// offset into the bank wrapped to the bank's size.
static uint8_t *windows_host(const ram_banks_t *r, uint32_t a) {
    uint8_t *host = NULL;
    for (int i = 0; i < r->n; i++) {
        const ram_window_t *w = &r->w[i];
        if (!w->size || a < w->base || a - w->base >= w->len)
            continue;
        host = w->host + (a - w->base) % w->size;
    }
    return host;
}

// The claim's resolve: the page as the last decode shows it.
static void ram_banks_resolve(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    const ram_banks_t *r = owner;
    uint8_t *host = r->decoded ? windows_host(r, page << MEM_PAGE_SHIFT) : NULL;
    *rd = *wr = host ? (decode_side_t){.kind = DECODE_HOST, .host = host} : (decode_side_t){.kind = DECODE_EMPTY};
}

// The claim's CPU decode: the board's, with its owner.
static void ram_banks_cpu_decode(void *owner, uint32_t *addr_mask, memory_bus_err_window_t *win) {
    const ram_banks_t *r = owner;
    r->cpu_decode(r->cpu_owner, addr_mask, win);
}

// ============================================================================
// Lifecycle
// ============================================================================

void ram_banks_claim_cpu(memory_map_t *map, ram_banks_t *r, uint32_t base, uint32_t reach, const char *name,
                         void (*fn)(void *owner, uint32_t *addr_mask, memory_bus_err_window_t *win), void *owner) {
    *r = (ram_banks_t){.map = map, .base = base, .reach = reach, .cpu_decode = fn, .cpu_owner = owner};
    memory_claim(map, &(decode_claim_t){.owner = r,
                                        .base = base,
                                        .size = reach,
                                        .level = 1,
                                        .resolve = ram_banks_resolve,
                                        .cpu_decode = fn ? ram_banks_cpu_decode : NULL,
                                        .name = name});
}

void ram_banks_claim(memory_map_t *map, ram_banks_t *r, uint32_t base, uint32_t reach, const char *name) {
    ram_banks_claim_cpu(map, r, base, reach, name, NULL, NULL);
}

// ============================================================================
// Operations
// ============================================================================

void ram_banks_decode(ram_banks_t *r, const ram_window_t *w, int n) {
    GS_ASSERT(n <= RAM_BANKS_WINDOWS);
    r->n = n;
    memcpy(r->w, w, (size_t)n * sizeof *w);
    r->decoded = true;
    memory_decode_changed(r->map, r->base, r->reach);
}

void ram_banks_place(ram_banks_t *r, const ram_bank_t *banks, int count, uint32_t window, uint32_t span) {
    ram_window_t w[RAM_BANKS_WINDOWS];
    int n = 0;
    for (int b = 0; b < count && n < RAM_BANKS_WINDOWS; b++) {
        uint32_t size = banks[b].size;
        if (!size)
            continue;
        uint32_t start = banks[b].start;
        // The span this bank owns ends at the next populated bank above it.
        uint32_t end = start + window;
        for (int o = 0; o < count; o++) {
            if (o != b && banks[o].size && banks[o].start > start && banks[o].start < end)
                end = banks[o].start;
        }
        if (span && end > span)
            end = span; // the controller decodes nothing beyond its reach
        if (start >= end)
            continue;
        w[n++] = (ram_window_t){start, end - start, banks[b].host, size};
    }
    ram_banks_decode(r, w, n);
}

uint8_t *ram_banks_host(const ram_banks_t *r, uint32_t addr) {
    return r->decoded ? windows_host(r, addr) : NULL;
}
