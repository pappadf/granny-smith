// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Code-page coherence unit tests (memory.h "Code-page coherence",
// docs/internals/core/cpu/predecode.md).  A predecoded block makes its host page a "code page":
// the page's WRITE SoA entries must vanish for every logical alias, stay
// vanished across every refill site, and every store into the page — guest
// or host-side — must reach the invalidation hook before it lands.

#include "memory.h"
#include "mmu.h"
#include "test_assert.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// An MMU strapped as a board would: a translated access with nothing behind
// it in [fault_lo, fault_hi) times out (mmu_set_board_strap)
static mmu_state_t *test_pmmu(uint32_t fault_lo, uint32_t fault_hi) {
    mmu_state_t *m = mmu_init();
    mmu_set_board_strap(m, &(mmu_board_strap_t){.fault_lo = fault_lo, .fault_hi = fault_hi});
    return m;
}

// ============================================================================
// Hook capture
// ============================================================================

static const uint8_t *hook_host;
static uint32_t hook_len;
static int hook_calls;

static void capture_hook(const uint8_t *host, uint32_t len) {
    hook_host = host;
    hook_len = len;
    hook_calls++;
}

static void reset_hook(void) {
    hook_host = NULL;
    hook_len = 0;
    hook_calls = 0;
    g_mem_code_written_hook = capture_hook;
}

// Touch pages [first, end) through the slow path with the MMU off, so each
// host page's fast-path entries are installed from its claim as a guest
// access would (nothing fills them at construction)
static void touch_pages(uint32_t first, uint32_t end) {
    for (uint32_t p = first; p < end; p++)
        (void)memory_read_uint8_slow(p << MEM_PAGE_SHIFT);
}

// Plus layout: 4 MB RAM at 0, 128 KB ROM at $400000, the pages touched.
static memory_map_t *make_plus(void) {
    memory_map_t *mem = memory_map_init(NULL, 24, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    memory_populate_pages(mem, 0x400000, 0x580000);
    touch_pages(0, 0x580);
    return mem;
}

// Host pointer of guest RAM page `page`.
static uint8_t *ram_page(memory_map_t *mem, uint32_t page) {
    return ram_native_pointer(mem, page << MEM_PAGE_SHIFT);
}

// ============================================================================
// Tests
// ============================================================================

// A fresh map registers its image as region 0 and bumps the generation.
TEST(test_region_and_generation) {
    uint32_t gen0 = g_mem_map_generation;
    memory_map_t *mem = make_plus();
    ASSERT_TRUE(g_mem_map_generation != gen0);
    ASSERT_EQ_INT(1, g_mem_code_region_count);
    uint32_t page;
    ASSERT_EQ_INT(0, memory_code_region_of(ram_page(mem, 3), &page));
    ASSERT_EQ_INT(3, (int)page);
    // ROM bytes are in the image too (after RAM).
    ASSERT_EQ_INT(0, memory_code_region_of(memory_rom_bytes(mem), &page));
    ASSERT_EQ_INT(0x400, (int)page);
    // Something outside the image is nobody's code region.
    uint8_t outside[16];
    ASSERT_EQ_INT(-1, memory_code_region_of(outside, &page));
    ASSERT_TRUE(!memory_host_is_code(ram_page(mem, 3)));
    memory_map_delete(mem);
    ASSERT_EQ_INT(0, g_mem_code_region_count);
}

// Marking zeroes the write entries of every alias and leaves reads alone.
TEST(test_mark_suppresses_writes) {
    memory_map_t *mem = make_plus();
    uint8_t *host = ram_page(mem, 5);
    ASSERT_TRUE(g_supervisor_write[5] != 0);
    ASSERT_TRUE(g_user_write[5] != 0);
    memory_code_page_mark(host);
    ASSERT_TRUE(memory_host_is_code(host));
    ASSERT_TRUE(memory_host_is_code(host + 100)); // any pointer into the page
    ASSERT_EQ_INT(0, (int)g_supervisor_write[5]);
    ASSERT_EQ_INT(0, (int)g_user_write[5]);
    ASSERT_TRUE(g_supervisor_read[5] != 0);
    ASSERT_TRUE(g_user_read[5] != 0);
    // Neighbours untouched.
    ASSERT_TRUE(g_supervisor_write[4] != 0);
    ASSERT_TRUE(g_supervisor_write[6] != 0);
    memory_map_delete(mem);
}

// The refused-write record: marking notes every write entry it zeroes, for
// the table it was in; a refused fill notes the tables it was for; a TLB
// invalidation (where the switch core loses its entries too) drops them all.
TEST(test_refused_write_record) {
    memory_map_t *mem = make_plus();
    uint8_t *host = ram_page(mem, 5);
    ASSERT_TRUE(!memory_write_refused(5, true));
    memory_code_page_mark(host);
    ASSERT_TRUE(memory_write_refused(5, true));
    ASSERT_TRUE(memory_write_refused(5, false));
    ASSERT_TRUE(!memory_write_refused(4, true)); // neighbours untouched
    memory_write_refused_reset();
    ASSERT_TRUE(!memory_write_refused(5, true));
    ASSERT_TRUE(!memory_write_refused(5, false));
    // A refused fill notes only the tables it names.
    ASSERT_EQ_INT(0, (int)memory_write_fill(5, host, 1234, MEM_WT_SUPER));
    ASSERT_TRUE(memory_write_refused(5, true));
    ASSERT_TRUE(!memory_write_refused(5, false));
    memory_write_refused_clear(5, MEM_WT_SUPER);
    ASSERT_TRUE(!memory_write_refused(5, true));
    // Nothing is noted for a page that is not code.
    ASSERT_TRUE(memory_write_fill(6, ram_page(mem, 6), 1234, MEM_WT_SUPER | MEM_WT_USER) == 1234);
    ASSERT_TRUE(!memory_write_refused(6, true));
    memory_map_delete(mem);
}

// A guest store into a marked page takes the slow path, reaches the hook
// with the exact host bytes, lands, and does not re-plant the write entry.
TEST(test_guest_store_invalidates) {
    memory_map_t *mem = make_plus();
    reset_hook();
    uint8_t *host = ram_page(mem, 5);
    memory_code_page_mark(host);
    g_active_read = g_supervisor_read;
    g_active_write = g_supervisor_write;
    memory_write_uint16(0x5010, 0x4E71);
    ASSERT_EQ_INT(1, hook_calls);
    ASSERT_TRUE(hook_host == host + 0x10);
    ASSERT_EQ_INT(2, (int)hook_len);
    ASSERT_EQ_INT(0x4E71, memory_read_uint16(0x5010)); // the store landed
    ASSERT_EQ_INT(0, (int)g_supervisor_write[5]); // lazy install refused the write entry
    ASSERT_TRUE(g_supervisor_read[5] != 0);
    ASSERT_EQ_INT(1, (int)g_mem_code_write_count);
    // Byte and long stores too.
    memory_write_uint8(0x5FFF, 0xAA);
    ASSERT_EQ_INT(2, hook_calls);
    ASSERT_EQ_INT(1, (int)hook_len);
    memory_write_uint32(0x5100, 0x12345678);
    ASSERT_EQ_INT(3, hook_calls);
    ASSERT_EQ_INT(4, (int)hook_len);
    ASSERT_EQ_INT((int)0x12345678, (int)memory_read_uint32(0x5100));
    // A store to an unmarked page never reaches the hook.
    memory_write_uint32(0x6100, 1);
    ASSERT_EQ_INT(3, hook_calls);
    memory_map_delete(mem);
}

// Unmarking lets the write entry refill lazily on the next store.
TEST(test_unmark_refills) {
    memory_map_t *mem = make_plus();
    reset_hook();
    uint8_t *host = ram_page(mem, 7);
    memory_code_page_mark(host);
    g_active_read = g_supervisor_read;
    g_active_write = g_supervisor_write;
    memory_code_page_unmark(host);
    ASSERT_TRUE(!memory_host_is_code(host));
    ASSERT_EQ_INT(0, (int)g_supervisor_write[7]); // still zero until a store
    memory_write_uint16(0x7000, 1);
    ASSERT_EQ_INT(0, hook_calls); // not a code page any more
    ASSERT_TRUE(g_supervisor_write[7] != 0); // lazily re-planted
    memory_map_delete(mem);
}

// A host-side writer over a marked range reaches the hook once per page,
// with the in-page span; unmarked pages are skipped.
TEST(test_host_written) {
    memory_map_t *mem = make_plus();
    reset_hook();
    uint8_t *p8 = ram_page(mem, 8);
    memory_code_page_mark(p8);
    memory_host_written(p8 + 0xFF0, 0x40); // crosses into page 9 (unmarked)
    ASSERT_EQ_INT(1, hook_calls);
    ASSERT_TRUE(hook_host == p8 + 0xFF0);
    ASSERT_EQ_INT(0x10, (int)hook_len);
    memory_code_page_mark(ram_page(mem, 9));
    memory_host_written(p8 + 0xFF0, 0x40);
    ASSERT_EQ_INT(3, hook_calls);
    ASSERT_TRUE(hook_host == ram_page(mem, 9));
    ASSERT_EQ_INT(0x30, (int)hook_len);
    memory_host_written(ram_page(mem, 20), 4096); // unmarked: silent
    ASSERT_EQ_INT(3, hook_calls);
    memory_map_delete(mem);
}

// The debug poke path (memory.poke) reports through memory_host_written.
TEST(test_debug_write_reports) {
    memory_map_t *mem = make_plus();
    reset_hook();
    memory_code_page_mark(ram_page(mem, 2));
    g_active_write = g_supervisor_write;
    ASSERT_TRUE(memory_debug_write_uint16(0x2004, 0x1234));
    ASSERT_EQ_INT(1, hook_calls);
    ASSERT_TRUE(hook_host == ram_page(mem, 2) + 4);
    memory_map_delete(mem);
}

// The physical write path (a bus master, the A/UX mouse route) reports too,
// at every width: the 16- and 32-bit forms used to store without a report,
// so code patched through them kept running from its stale decoded form.
TEST(test_phys_write_reports) {
    memory_map_t *mem = make_plus();
    reset_hook();
    uint8_t *host = ram_page(mem, 2);
    memory_code_page_mark(host);
    ASSERT_TRUE(memory_phys_write8(0x2004, 0x12));
    ASSERT_EQ_INT(1, hook_calls);
    ASSERT_TRUE(hook_host == host + 4);
    ASSERT_EQ_INT(1, (int)hook_len);
    // A wider store reports each byte it lands on.
    ASSERT_TRUE(memory_phys_write16(0x2828, 0x4E71));
    ASSERT_EQ_INT(3, hook_calls);
    ASSERT_TRUE(hook_host == host + 0x829);
    ASSERT_EQ_INT(1, (int)hook_len);
    ASSERT_EQ_INT(0x4E, host[0x828]); // the store landed, big-endian
    ASSERT_EQ_INT(0x71, host[0x829]);
    ASSERT_TRUE(memory_phys_write32(0x2100, 0x12345678));
    ASSERT_EQ_INT(7, hook_calls);
    ASSERT_TRUE(hook_host == host + 0x103);
    ASSERT_EQ_INT(1, (int)hook_len);
    // An unmarked page stays silent.
    ASSERT_TRUE(memory_phys_write32(0x6100, 1));
    ASSERT_EQ_INT(7, hook_calls);
    memory_map_delete(mem);
}

// Aliases: the Plus mirrors RAM under the ROM; a mark through one alias
// suppresses the write entry of the other, and a store through the alias
// invalidates the same host bytes.
TEST(test_alias_mirror) {
    memory_map_t *mem = memory_map_init(NULL, 24, 0x100000, 0x020000, MEMORY_BUS_ERR_NONE, NULL); // 1 MB RAM
    memory_populate_pages(mem, 0x400000, 0x580000);
    // 3 aliases of RAM, as the Plus's undecoded high address bits give
    memory_claim_host(mem, 0x100000, 0x300000, ram_native_pointer(mem, 0), 0x100000, true, 1, "RAM mirror");
    touch_pages(0, 0x580);
    reset_hook();
    uint32_t page = 0x30; // $030000
    uint32_t alias = 0x130; // $130000 → same host bytes
    ASSERT_TRUE(memory_phys_page(alias)->host_rd == memory_phys_page(page)->host_rd);
    ASSERT_TRUE(g_supervisor_write[alias] != 0);
    memory_code_page_mark(memory_phys_page(page)->host_rd);
    ASSERT_EQ_INT(0, (int)g_supervisor_write[page]);
    ASSERT_EQ_INT(0, (int)g_supervisor_write[alias]);
    ASSERT_EQ_INT(0, (int)g_user_write[alias]);
    g_active_read = g_supervisor_read;
    g_active_write = g_supervisor_write;
    memory_write_uint16(0x130020, 0x6000);
    ASSERT_EQ_INT(1, hook_calls);
    ASSERT_TRUE(hook_host == memory_phys_page(page)->host_rd + 0x20);
    ASSERT_EQ_INT(0x6000, memory_read_uint16(0x030020)); // visible through the primary
    ASSERT_EQ_INT(0, (int)g_supervisor_write[alias]); // still suppressed
    memory_map_delete(mem);
}

// Refill sites: the 68040/030 shared fill declines a write entry for a
// marked physical page (and plants the read entry), and rebuild after a
// logpoint uninstall declines too.
TEST(test_refill_sites_honour_mark) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x080000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    memory_populate_pages(mem, 0x40800000, 0x40900000);
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x40000000, 0x40800000);
    ASSERT_TRUE(mmu != NULL);
    g_mmu = mmu;
    // Logical page $1000 → physical page $3 (a plain RAM page).
    memory_code_page_mark(ram + 3 * MEM_PAGE_SIZE);
    mmu_fill_soa_page(mmu, 0x1000000, 0x3000, true, true, true);
    ASSERT_TRUE(g_supervisor_read[0x1000] != 0);
    ASSERT_EQ_INT(0, (int)g_supervisor_write[0x1000]);
    ASSERT_TRUE(g_user_read[0x1000] != 0);
    ASSERT_EQ_INT(0, (int)g_user_write[0x1000]);
    // An unmarked physical page fills both.
    mmu_fill_soa_page(mmu, 0x1001000, 0x4000, true, true, true);
    ASSERT_TRUE(g_supervisor_write[0x1001] != 0);
    // Unmark → the next fill plants the write entry again.
    memory_code_page_unmark(ram + 3 * MEM_PAGE_SIZE);
    mmu_fill_soa_page(mmu, 0x1000000, 0x3000, true, true, true);
    ASSERT_TRUE(g_supervisor_write[0x1000] != 0);
    // Identity rebuild after a logpoint round trip (MMU off) declines too.
    mmu->enabled = false;
    memory_code_page_mark(ram + 9 * MEM_PAGE_SIZE);
    memory_logpoint_install(9, 9);
    memory_logpoint_uninstall(9, 9); // rebuild_soa_page(9)
    ASSERT_TRUE(g_supervisor_read[9] != 0);
    ASSERT_EQ_INT(0, (int)g_supervisor_write[9]);
    g_mmu = NULL;
    mmu_delete(mmu);
    memory_map_delete(mem);
}

// The MMU-enabled slow write path completes a store to a marked page
// through the physical host pointer (the write entry stays suppressed).
TEST(test_mmu_slow_write_lands) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x080000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    memory_populate_pages(mem, 0x40800000, 0x40900000);
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x40000000, 0x40800000);
    g_mmu = mmu;
    // Transparent translation of the whole space (TT0: all addresses, any FC).
    mmu->tt0 = 0x00FF8143u; // RWM = 1: both directions
    mmu->enabled = true;
    g_active_read = g_supervisor_read;
    g_active_write = g_supervisor_write;
    reset_hook();
    memory_code_page_mark(ram + 0x20 * MEM_PAGE_SIZE);
    memory_write_uint32(0x20010, 0xCAFEBABE);
    ASSERT_EQ_INT(1, hook_calls);
    ASSERT_TRUE(hook_host == ram + 0x20 * MEM_PAGE_SIZE + 0x10);
    ASSERT_EQ_INT((int)0xCAFEBABE, (int)LOAD_BE32(ram + 0x20010));
    ASSERT_EQ_INT(0, (int)g_supervisor_write[0x20]);
    mmu->enabled = false;
    g_mmu = NULL;
    mmu_delete(mmu);
    memory_map_delete(mem);
}

// A page's decode turning read-only (the ROM overlay going on over a RAM page
// that holds code) drops the page's refused-write record with its write
// entries, as memory.h requires.  The GLUE/MDU/MCU/AV fill used to leave the
// record standing, so with the MMU on the slow path completed a store through
// the read entry -- straight into the ROM image now mapped there.
typedef struct test_overlay {
    bool armed;
    uint8_t *rom;
} test_overlay_t;
static void test_overlay_resolve(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    (void)page;
    test_overlay_t *ov = owner;
    if (!ov->armed)
        return; // declined: the RAM beneath
    *rd = (decode_side_t){.kind = DECODE_HOST, .host = ov->rom};
    *wr = (decode_side_t){.kind = DECODE_EMPTY};
}

TEST(test_read_only_fill_drops_refused_record) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x080000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    memory_populate_pages(mem, 0x40800000, 0x40900000);
    uint8_t *ram = ram_native_pointer(mem, 0);
    uint8_t *rom = (uint8_t *)memory_rom_bytes(mem);
    static test_overlay_t ov;
    ov = (test_overlay_t){.armed = false, .rom = rom};
    memory_claim(mem, &(decode_claim_t){.owner = &ov,
                                        .base = 0x20000,
                                        .size = MEM_PAGE_SIZE,
                                        .level = 2,
                                        .resolve = test_overlay_resolve,
                                        .name = "overlay"});
    mmu_state_t *mmu = test_pmmu(0x40000000, 0x40800000);
    ASSERT_TRUE(mmu != NULL);
    g_mmu = mmu;
    // RAM page $20 holds code: its write entries are refused and recorded.
    touch_pages(0x20, 0x21);
    memory_code_page_mark(ram + 0x20 * MEM_PAGE_SIZE);
    ASSERT_TRUE(memory_write_refused(0x20, true));
    ASSERT_TRUE(memory_write_refused(0x20, false));
    // The overlay maps a ROM page there read-only.
    ov.armed = true;
    memory_decode_changed(mem, 0x20000, MEM_PAGE_SIZE);
    ASSERT_EQ_INT(0, (int)g_supervisor_write[0x20]);
    ASSERT_EQ_INT(0, (int)g_user_write[0x20]);
    ASSERT_TRUE(!memory_write_refused(0x20, true));
    ASSERT_TRUE(!memory_write_refused(0x20, false));
    // A store under the MMU (transparent translation) leaves the ROM alone.
    mmu->tt0 = 0x00FF8143u; // RWM = 1: both directions
    mmu->enabled = true;
    g_active_read = g_supervisor_read;
    g_active_write = g_supervisor_write;
    uint32_t rom_word = LOAD_BE32(rom + 0x10);
    memory_write_uint32(0x20010, ~rom_word);
    ASSERT_TRUE(LOAD_BE32(rom + 0x10) == rom_word);
    mmu->enabled = false;
    g_mmu = NULL;
    mmu_delete(mmu);
    memory_map_delete(mem);
}

// A second registered region (a unit-test buffer) gets its own marks.
TEST(test_extra_region) {
    memory_map_t *mem = make_plus();
    uint8_t *buf = calloc(8 * MEM_PAGE_SIZE + MEM_PAGE_SIZE, 1);
    uint8_t *base = (uint8_t *)(((uintptr_t)buf + MEM_PAGE_SIZE - 1) & ~(uintptr_t)MEM_PAGE_MASK);
    int r = memory_code_region_register(base, 8 * MEM_PAGE_SIZE);
    ASSERT_EQ_INT(1, r);
    uint32_t page;
    ASSERT_EQ_INT(1, memory_code_region_of(base + 2 * MEM_PAGE_SIZE + 5, &page));
    ASSERT_EQ_INT(2, (int)page);
    memory_code_page_mark(base + 2 * MEM_PAGE_SIZE);
    ASSERT_TRUE(memory_host_is_code(base + 2 * MEM_PAGE_SIZE + 7));
    ASSERT_TRUE(!memory_host_is_code(ram_page(mem, 2)));
    memory_map_delete(mem);
    ASSERT_EQ_INT(0, g_mem_code_region_count);
    free(buf);
}

// ============================================================================
// Main
// ============================================================================

int main(void) {
    RUN(test_region_and_generation);
    RUN(test_mark_suppresses_writes);
    RUN(test_refused_write_record);
    RUN(test_guest_store_invalidates);
    RUN(test_unmark_refills);
    RUN(test_host_written);
    RUN(test_debug_write_reports);
    RUN(test_phys_write_reports);
    RUN(test_alias_mirror);
    RUN(test_refill_sites_honour_mark);
    RUN(test_mmu_slow_write_lands);
    RUN(test_read_only_fill_drops_refused_record);
    RUN(test_extra_region);
    printf("[PASS] All memory_codepage tests passed\n");
    return 0;
}
