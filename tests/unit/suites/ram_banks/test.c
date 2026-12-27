// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// ram_banks unit tests
// The banked-RAM decode every memory controller shares (ram_banks.h), over
// the real memory map: nothing before the first decode, a bank aliasing
// through its window, the later window winning, empty pages, placement by
// bank starts (each bank up to the next populated one, capped by the span),
// and a decode replacing the last.

#include "memory.h"
#include "ram_banks.h"
#include "test_assert.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

// ============================================================================
// Helpers
// ============================================================================

#define MB (1024u * 1024u)

static memory_map_t *s_mem;
static ram_banks_t s_ram;

// A 32-bit map with 8 MB of RAM and the decode claimed over 64 MB.
static uint8_t *fixture(void) {
    s_mem = memory_map_init(NULL, 32, 8 * MB, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    ASSERT_TRUE(s_mem != NULL);
    memory_map_power_on(s_mem);
    ram_banks_claim(s_mem, &s_ram, 0, 64 * MB, "RAM");
    return ram_native_pointer(s_mem, 0);
}

// The host byte the page table shows at `a` (NULL: empty).
static uint8_t *host_at(uint32_t a) {
    page_entry_t *pe = memory_phys_page(a >> MEM_PAGE_SHIFT);
    return pe && pe->host_rd ? pe->host_rd + (a & MEM_PAGE_MASK) : NULL;
}

// ============================================================================
// Tests
// ============================================================================

// Before the first decode nothing shows; a window aliases its bank
TEST(window_aliases_its_bank) {
    uint8_t *ram = fixture();
    ASSERT_TRUE(host_at(0) == NULL);
    ram_banks_decode(&s_ram, &(ram_window_t){0, 8 * MB, ram, 2 * MB}, 1);
    ASSERT_TRUE(host_at(0x1234) == ram + 0x1234);
    ASSERT_TRUE(host_at(2 * MB + 0x1234) == ram + 0x1234); // the alias the sizing probe finds
    ASSERT_TRUE(host_at(7 * MB) == ram + 1 * MB);
    ASSERT_TRUE(host_at(8 * MB) == NULL); // past the window: empty, not an echo
    ASSERT_TRUE(ram_banks_host(&s_ram, 6 * MB) == ram);
    memory_map_delete(s_mem);
}

// Where two windows meet the later wins, and a new decode replaces the last
TEST(later_window_wins_and_decode_replaces) {
    uint8_t *ram = fixture();
    const ram_window_t w[2] = {
        {0,      16 * MB, ram,          4 * MB},
        {8 * MB, 4 * MB,  ram + 4 * MB, 4 * MB}
    };
    ram_banks_decode(&s_ram, w, 2);
    ASSERT_TRUE(host_at(4 * MB) == ram);
    ASSERT_TRUE(host_at(8 * MB + 16) == ram + 4 * MB + 16);
    ASSERT_TRUE(host_at(12 * MB) == ram); // the first window again past the second
    ram_banks_decode(&s_ram, w + 1, 1);
    ASSERT_TRUE(host_at(4 * MB) == NULL);
    ASSERT_TRUE(host_at(9 * MB) == ram + 5 * MB);
    memory_map_delete(s_mem);
}

// Placement: each populated bank decodes up to the next populated bank's
// start (or `window`), capped by the span; an empty bank decodes nothing
TEST(place_banks) {
    uint8_t *ram = fixture();
    const ram_bank_t banks[3] = {
        {0,       4 * MB, ram         },
        {16 * MB, 0,      ram + 4 * MB},
        {20 * MB, 4 * MB, ram + 4 * MB}
    };
    ram_banks_place(&s_ram, banks, 3, 64 * MB, 28 * MB);
    ASSERT_TRUE(host_at(12 * MB) == ram); // bank 0 mirrors up to bank 2
    ASSERT_TRUE(host_at(16 * MB) == ram); // the empty bank 1 takes nothing
    ASSERT_TRUE(host_at(24 * MB + 8) == ram + 4 * MB + 8); // bank 2 aliases
    ASSERT_TRUE(host_at(28 * MB) == NULL); // the span caps it
    memory_map_delete(s_mem);
}

int main(void) {
    RUN(window_aliases_its_bank);
    RUN(later_window_wins_and_decode_replaces);
    RUN(place_banks);
    printf("[PASS] All ram_banks tests passed\n");
    return 0;
}
