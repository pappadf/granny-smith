// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Memory subsystem unit tests
// Verifies parameterised memory_map_init() for 24-bit and 32-bit address spaces,
// correct page table allocation, and page population for RAM and ROM regions.

#include "memory.h"
#include "test_assert.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Helpers
// ============================================================================

// Free a memory map and clear global state
static void cleanup(memory_map_t *mem) {
    if (mem)
        memory_map_delete(mem);
}

// ============================================================================
// Tests
// ============================================================================

// Verify 24-bit init produces correct address mask and page count
TEST(test_24bit_init) {
    memory_map_t *mem = memory_map_init(NULL, 24, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    ASSERT_TRUE(mem != NULL);
    ASSERT_EQ_INT((int)0x00FFFFFFUL, (int)g_mem_active.address_mask);
    ASSERT_EQ_INT(1 << (24 - 12), g_mem_active.page_count); // 4096 pages
    ASSERT_TRUE(memory_phys_page(0) != NULL);
    cleanup(mem);
}

// Verify 32-bit init produces correct address mask and page count
TEST(test_32bit_init) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    ASSERT_TRUE(mem != NULL);
    ASSERT_EQ_INT((int)0xFFFFFFFFUL, (int)g_mem_active.address_mask);
    // 1M pages for 32-bit space (2^20)
    ASSERT_EQ_INT(1 << (32 - 12), g_mem_active.page_count);
    ASSERT_TRUE(memory_phys_page(0) != NULL);
    cleanup(mem);
}

// Verify RAM pages are writable and point into the flat buffer
TEST(test_24bit_ram_pages) {
    memory_map_t *mem = memory_map_init(NULL, 24, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    ASSERT_TRUE(mem != NULL);

    // Populate the Plus memory layout
    memory_populate_pages(mem, 0x400000, 0x580000);

    // First RAM page (addr 0x000000)
    page_entry_t *p0 = memory_phys_page(0x000000 >> 12);
    ASSERT_TRUE(p0->host_rd != NULL);
    ASSERT_TRUE(p0->host_wr);
    ASSERT_TRUE(p0->dev == NULL);

    // Last RAM page (addr 0x3FF000)
    page_entry_t *p_last_ram = memory_phys_page(0x3FF000 >> 12);
    ASSERT_TRUE(p_last_ram->host_rd != NULL);
    ASSERT_TRUE(p_last_ram->host_wr);

    // RAM page at 0x001000 should follow the first by one page worth of bytes
    page_entry_t *p1 = memory_phys_page(0x001000 >> 12);
    ASSERT_EQ_INT((int)(p1->host_rd - p0->host_rd), 0x1000);

    cleanup(mem);
}

// Verify ROM pages are read-only and correctly mirrored in the page table
TEST(test_24bit_rom_pages) {
    memory_map_t *mem = memory_map_init(NULL, 24, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    ASSERT_TRUE(mem != NULL);

    memory_populate_pages(mem, 0x400000, 0x580000);

    // Primary ROM page (addr 0x400000)
    page_entry_t *p_rom0 = memory_phys_page(0x400000 >> 12);
    ASSERT_TRUE(p_rom0->host_rd != NULL);
    ASSERT_TRUE(!p_rom0->host_wr);
    ASSERT_TRUE(p_rom0->dev == NULL);

    // ROM mirror at 0x440000 should map to the same host data as 0x400000
    page_entry_t *p_mirror = memory_phys_page(0x440000 >> 12);
    ASSERT_TRUE(p_mirror->host_rd != NULL);
    ASSERT_TRUE(!p_mirror->host_wr);
    ASSERT_EQ_INT((int)(p_mirror->host_rd - p_rom0->host_rd), 0);

    // ROM page inside primary region: 0x401000 → one page into ROM
    page_entry_t *p_rom1 = memory_phys_page(0x401000 >> 12);
    ASSERT_EQ_INT((int)(p_rom1->host_rd - p_rom0->host_rd), 0x1000);

    // Interleaved I/O range (A17=1 relative to ROM base) must be unmapped, not ROM
    page_entry_t *p_io = memory_phys_page(0x420000 >> 12);
    ASSERT_TRUE(p_io->host_rd == NULL);
    ASSERT_TRUE(p_io->dev == NULL);

    cleanup(mem);
}

// Verify delete clears globals
TEST(test_delete_clears_globals) {
    memory_map_t *mem = memory_map_init(NULL, 24, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    ASSERT_TRUE(mem != NULL);
    ASSERT_TRUE(memory_phys_page(0) != NULL);

    memory_map_delete(mem);

    ASSERT_TRUE(memory_phys_page(0) == NULL);
    ASSERT_EQ_INT(0, g_mem_active.page_count);
}

// The bus-error window belongs to the map that was built with it: a board
// without a watchdog built after one with a window must float, not fault.
TEST(test_bus_err_window_is_the_maps) {
    const memory_bus_err_window_t nubus = {.lo = 0xF1000000u, .hi = 0xFFFFFFFFu};
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x020000, nubus, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    ASSERT_TRUE(mem != NULL);
    ASSERT_TRUE(memory_addr_faults_when_unmapped(0xF9000000u));
    ASSERT_TRUE(!memory_addr_faults_when_unmapped(0x50000000u));
    memory_map_delete(mem);
    ASSERT_TRUE(!memory_addr_faults_when_unmapped(0xF9000000u));

    mem = memory_map_init(NULL, 32, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    ASSERT_TRUE(mem != NULL);
    ASSERT_TRUE(!memory_addr_faults_when_unmapped(0xF9000000u));
    cleanup(mem);
}

// ============================================================================
// Main
// ============================================================================

// ============================================================================
// Claims (memory.h): the page table as a cache of the owners' decode
// ============================================================================

// A toy board: RAM claimed at level 1 over [0, 4 MB), an overlay at level 2
// over [0, 128 KB) that steers reads to the ROM while armed, and a device at
// level 1 over [4 MB, 4 MB + 64 KB).
typedef struct {
    memory_map_t *mem;
    bool armed;
    int resolves; // how often any claim was asked
} toy_board_t;

static uint8_t toy_dev_read8(void *dev, uint32_t off) {
    (void)dev;
    return (uint8_t)off;
}
static const memory_interface_t toy_dev = {.read_uint8 = toy_dev_read8};

// RAM: the page at its own offset
static void toy_resolve_ram(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    toy_board_t *b = owner;
    b->resolves++;
    uint8_t *host = ram_native_pointer(b->mem, 0) + ((uint32_t)page << MEM_PAGE_SHIFT);
    *rd = *wr = (decode_side_t){.kind = DECODE_HOST, .host = host};
}

// The overlay: the ROM for reads while armed, writes left to the RAM beneath
static void toy_resolve_overlay(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    toy_board_t *b = owner;
    b->resolves++;
    (void)wr;
    if (b->armed)
        *rd = (decode_side_t){.kind = DECODE_HOST,
                              .host = ram_native_pointer(b->mem, 0) + 0x400000 + (page << MEM_PAGE_SHIFT)};
}

// The device: one handler for both directions
static void toy_resolve_dev(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    toy_board_t *b = owner;
    b->resolves++;
    (void)page;
    *rd = *wr = (decode_side_t){.kind = DECODE_DEVICE, .dev = &toy_dev, .dev_context = b, .base_addr = 0x400000};
}

// Build the toy board's map and claims
static void toy_build(toy_board_t *b) {
    memset(b, 0, sizeof *b);
    b->mem = memory_map_init(NULL, 24, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(b->mem); // RAM comes up uncleared
    ASSERT_TRUE(b->mem != NULL);
    memory_claim(b->mem,
                 &(decode_claim_t){
                     .owner = b, .base = 0, .size = 0x400000, .level = 1, .resolve = toy_resolve_ram, .name = "RAM"});
    memory_claim(
        b->mem,
        &(decode_claim_t){
            .owner = b, .base = 0, .size = 0x20000, .level = 2, .resolve = toy_resolve_overlay, .name = "overlay"});
    memory_claim(
        b->mem,
        &(decode_claim_t){
            .owner = b, .base = 0x400000, .size = 0x10000, .level = 1, .resolve = toy_resolve_dev, .name = "device"});
}

// Nothing is resolved until a page is looked up, and a page is resolved once
TEST(claims_resolve_lazily_and_once) {
    toy_board_t b;
    toy_build(&b);
    ASSERT_EQ_INT(b.resolves, 0);
    page_entry_t *pe = memory_phys_page(0x200);
    ASSERT_TRUE(pe->host_rd == ram_native_pointer(b.mem, 0) + 0x200000 && pe->host_wr == pe->host_rd);
    int after = b.resolves;
    ASSERT_TRUE(after > 0);
    memory_phys_page(0x200);
    ASSERT_EQ_INT(b.resolves, after);
    // A page no claim covers is empty
    pe = memory_phys_page(0x900);
    ASSERT_TRUE(!pe->host_rd && !pe->host_wr && !pe->dev);
    cleanup(b.mem);
}

// The overlay's read side wins; its declined write side falls to the RAM:
// a split page, which the debugger peeks and pokes by direction
TEST(claims_levels_fold_into_a_split_page) {
    toy_board_t b;
    toy_build(&b);
    b.armed = true;
    memory_decode_changed(b.mem, 0, 0x20000);
    page_entry_t *pe = memory_phys_page(0x10);
    ASSERT_TRUE(pe->host_rd == ram_native_pointer(b.mem, 0) + 0x400000 + 0x10000);
    ASSERT_TRUE(pe->host_wr == ram_native_pointer(b.mem, 0) + 0x10000);
    memory_debug_write_uint8(0x10000, 0x5A); // the write side: RAM
    ASSERT_EQ_INT(ram_native_pointer(b.mem, 0)[0x10000], 0x5A);
    ASSERT_EQ_INT(ram_native_pointer(b.mem, 0)[0x400000 + 0x10000], 0);
    // Dropped: the overlay declines both sides and the RAM answers
    b.armed = false;
    memory_decode_changed(b.mem, 0, 0x20000);
    pe = memory_phys_page(0x10);
    ASSERT_TRUE(pe->host_rd == ram_native_pointer(b.mem, 0) + 0x10000 && pe->host_wr == pe->host_rd);
    ASSERT_EQ_INT(memory_debug_read_uint8(0x10000), 0x5A);
    cleanup(b.mem);
}

// A device claim resolves to its handler, at its mapping base
TEST(claims_resolve_devices) {
    toy_board_t b;
    toy_build(&b);
    page_entry_t *pe = memory_phys_page(0x401);
    ASSERT_TRUE(pe->dev == &toy_dev && pe->base_addr == 0x400000);
    cleanup(b.mem);
}

// An owner's cpu_decode: the CPU's address mask and bus-error window follow
// the owner's state, read when the claim is registered and on a change
static bool s_narrow;
static void toy_cpu_decode(void *owner, uint32_t *addr_mask, memory_bus_err_window_t *win) {
    (void)owner;
    if (!s_narrow)
        return; // the board's
    *addr_mask = 0x000FFFFFu;
    *win = (memory_bus_err_window_t){.lo = 0x00090000u, .hi = 0x000EFFFFu};
}
static void toy_resolve_none(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    (void)owner, (void)page, (void)rd, (void)wr; // declines both sides
}
TEST(claims_cpu_decode) {
    memory_map_t *mem =
        memory_map_init(NULL, 24, 0x400000, 0x020000, (memory_bus_err_window_t){.lo = 0xF00000, .hi = 0xFFFFFF}, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    ASSERT_TRUE(mem != NULL);
    s_narrow = true;
    memory_claim(mem, &(decode_claim_t){.owner = mem,
                                        .base = 0x800000,
                                        .size = 0x10000,
                                        .level = 1,
                                        .resolve = toy_resolve_none,
                                        .cpu_decode = toy_cpu_decode,
                                        .name = "mode"});
    ASSERT_EQ_INT(0x000FFFFF, (int)g_mem_active.address_mask); // read at registration
    ASSERT_TRUE(memory_addr_faults_when_unmapped(0x00090000u));
    ASSERT_TRUE(!memory_addr_faults_when_unmapped(0x00F00000u));
    s_narrow = false;
    memory_cpu_decode_changed(mem);
    ASSERT_EQ_INT(0x00FFFFFF, (int)g_mem_active.address_mask); // the board's span and window again
    ASSERT_TRUE(!memory_addr_faults_when_unmapped(0x00090000u));
    ASSERT_TRUE(memory_addr_faults_when_unmapped(0x00F00000u));
    s_narrow = true;
    memory_decode_changed(mem, 0x800000, 0x1000); // a decode change reads it too
    ASSERT_EQ_INT(0x000FFFFF, (int)g_mem_active.address_mask);
    cleanup(mem);
}

// A change marks only its range: the rest stays resolved
TEST(claims_change_marks_only_its_range) {
    toy_board_t b;
    toy_build(&b);
    memory_phys_page(0x300);
    memory_phys_page(0x10);
    int before = b.resolves;
    memory_decode_changed(b.mem, 0, 0x20000);
    memory_phys_page(0x300); // outside the change: no new resolve
    ASSERT_EQ_INT(b.resolves, before);
    memory_phys_page(0x10); // inside it: resolved again
    ASSERT_TRUE(b.resolves > before);
    cleanup(b.mem);
}

// memory_map_add is a claim: a decode change over a range wider than the
// mapping (a board marking its whole space stale after a load, as the V8 did
// over its 24-bit I/O window) leaves the mapping decoding its device, and
// the claims beside it what they decode
static uint8_t map_dev_read8(void *ctx, uint32_t addr) {
    (void)ctx;
    return (uint8_t)(addr ^ 0x5A);
}
static const memory_interface_t map_dev = {.read_uint8 = map_dev_read8};
TEST(map_add_survives_a_decode_change) {
    toy_board_t b;
    toy_build(&b);
    int ctx;
    memory_map_add(b.mem, 0xF00000, 0x20000, "I/O", &map_dev, &ctx);
    page_entry_t *pe = memory_phys_page(0xF01);
    ASSERT_TRUE(pe->dev != NULL && pe->dev->read_uint8 == map_dev_read8 && pe->dev_context == &ctx);
    ASSERT_EQ_INT(pe->base_addr, 0xF00000);
    // Over the whole space, then over a range straddling the mapping's edge
    memory_decode_changed(b.mem, 0, 0);
    memory_decode_changed(b.mem, 0xE00000, 0x110000);
    for (uint32_t p = 0xF00; p < 0xF20; p++) {
        pe = memory_phys_page(p);
        ASSERT_TRUE(pe->dev != NULL && pe->dev->read_uint8 == map_dev_read8 && pe->dev_context == &ctx);
        ASSERT_EQ_INT(pe->base_addr, 0xF00000);
    }
    ASSERT_EQ_INT(memory_debug_read_uint8(0xF01234), (0x01234 ^ 0x5A) & 0xFF);
    pe = memory_phys_page(0xF20); // past it: nothing
    ASSERT_TRUE(!pe->host_rd && !pe->dev);
    pe = memory_phys_page(0x200); // the RAM claim, resolved again
    ASSERT_TRUE(pe->host_rd == ram_native_pointer(b.mem, 0) + 0x200000);
    cleanup(b.mem);
}

// ============================================================================
// The translation interface (mem_translate_if_t)
// ============================================================================

// A toy MMU: logical + 0x100000, its own context counter for `selected`, and
// a bus that answers every slow-path access itself.
typedef struct toy_mmu {
    int selected; // +1 per selection, -1 per deselection
    int bus_reads, bus_writes;
    uint32_t last_write;
} toy_mmu_t;

static bool toy_translate(void *ctx, uint32_t logical, bool supervisor, bool fetch, uint32_t *phys,
                          const char **space) {
    (void)ctx, (void)supervisor;
    *phys = logical + (fetch ? 0x200000u : 0x100000u);
    if (space)
        *space = logical >= 0xF00000u ? "io" : NULL;
    return logical < 0xF80000u;
}
static void toy_selected(void *ctx, bool selected) {
    ((toy_mmu_t *)ctx)->selected += selected ? 1 : -1;
}
static uint32_t toy_bus_read(void *ctx, uint32_t addr, unsigned size, bool supervisor) {
    (void)supervisor, (void)size;
    ((toy_mmu_t *)ctx)->bus_reads++;
    return addr & 0xFF;
}
static void toy_bus_write(void *ctx, uint32_t addr, unsigned size, bool supervisor, uint32_t value) {
    (void)addr, (void)size, (void)supervisor;
    ((toy_mmu_t *)ctx)->bus_writes++;
    ((toy_mmu_t *)ctx)->last_write = value;
}
static uint32_t toy_bus_debug_read(void *ctx, uint32_t addr, unsigned size, bool supervisor) {
    (void)ctx, (void)size, (void)supervisor;
    return 0xA5000000u | addr;
}
static bool toy_bus_debug_write(void *ctx, uint32_t addr, unsigned size, bool supervisor, uint32_t value) {
    (void)ctx, (void)addr, (void)size, (void)supervisor, (void)value;
    return true;
}
static uint32_t toy_bus_debug_read_phys(void *ctx, uint32_t phys, unsigned size, bool *ok) {
    (void)ctx, (void)size;
    if (ok)
        *ok = true;
    return phys ^ 0xFFu;
}
static const mem_bus_owner_t toy_bus = {.read = toy_bus_read,
                                        .write = toy_bus_write,
                                        .debug_read = toy_bus_debug_read,
                                        .debug_write = toy_bus_debug_write,
                                        .debug_read_phys = toy_bus_debug_read_phys};

// Without a translation a map is identity: valid, main memory, no paging
TEST(translate_none_is_identity) {
    memory_map_t *mem = memory_map_init(NULL, 24, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    ASSERT_TRUE(memory_translate_if() == NULL);
    uint32_t phys = 0;
    const char *space = "x";
    ASSERT_TRUE(memory_translate(0x1234, true, false, &phys, &space));
    ASSERT_EQ_INT(0x1234, (int)phys);
    ASSERT_TRUE(space == NULL);
    ASSERT_TRUE(!memory_paging_on());
    ASSERT_TRUE(memory_predecode_ok());
    cleanup(mem);
}

// An installed translation answers for the selected map, follows selection,
// and is removed again; its flags and capabilities reach the asking core.
TEST(translate_installed_follows_the_selected_map) {
    toy_mmu_t toy = {0};
    memory_map_t *a = memory_map_init(NULL, 24, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    mem_translate_if_t xif = {
        .ctx = &toy, .translate = toy_translate, .selected = toy_selected, .flags = MEM_XLATE_NO_PREDECODE};
    memory_map_set_translate(a, &xif);
    ASSERT_EQ_INT(1, toy.selected); // installed on the selected map: selected at once
    uint32_t phys = 0;
    const char *space = NULL;
    ASSERT_TRUE(memory_translate(0x1000, false, false, &phys, &space));
    ASSERT_EQ_INT(0x101000, (int)phys);
    ASSERT_TRUE(memory_translate(0x1000, false, true, &phys, NULL));
    ASSERT_EQ_INT(0x201000, (int)phys); // the instruction side
    ASSERT_TRUE(memory_translate(0xF00010, true, false, &phys, &space));
    ASSERT_TRUE(space != NULL && strcmp(space, "io") == 0);
    ASSERT_TRUE(!memory_translate(0xFF0000, true, false, &phys, NULL));
    ASSERT_TRUE(!memory_paging_on()); // no paging_on member: no paging switch
    ASSERT_TRUE(!memory_predecode_ok());
    // Another map selected: the first one's MMU is deselected, none answers
    memory_map_t *b = memory_map_init(NULL, 24, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    ASSERT_EQ_INT(0, toy.selected);
    ASSERT_TRUE(memory_translate_if() == NULL);
    memory_map_select(a);
    ASSERT_EQ_INT(1, toy.selected);
    ASSERT_TRUE(memory_translate_if() != NULL && memory_translate_if()->ctx == &toy);
    memory_map_set_translate(a, NULL);
    ASSERT_EQ_INT(0, toy.selected);
    ASSERT_TRUE(memory_translate_if() == NULL);
    cleanup(b);
    cleanup(a);
}

// An MMU that owns the bus takes every slow-path access and the debugger's
// side-effect-free reads and writes.
TEST(translate_bus_owner_takes_the_slow_path) {
    toy_mmu_t toy = {0};
    memory_map_t *mem = memory_map_init(NULL, 24, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    mem_translate_if_t xif = {.ctx = &toy, .translate = toy_translate, .bus = &toy_bus};
    memory_map_set_translate(mem, &xif);
    ASSERT_EQ_INT(0x34, (int)memory_read_uint8(0x001234)); // no fast-path entry: the slow path
    ASSERT_EQ_INT(1, toy.bus_reads);
    memory_write_uint16(0x002000, 0xBEEF);
    ASSERT_EQ_INT(1, toy.bus_writes);
    ASSERT_EQ_INT(0xBEEF, (int)toy.last_write);
    ASSERT_EQ_INT((int)(0xA5000000u | 0x10u), (int)memory_debug_read_uint32(0x10));
    bool ok = false;
    ASSERT_EQ_INT(0x00, (int)memory_debug_read_phys(0xFF, 1, &ok));
    ASSERT_TRUE(ok);
    memory_map_set_translate(mem, NULL);
    cleanup(mem);
}

int main(void) {
    RUN(test_24bit_init);
    RUN(test_32bit_init);
    RUN(test_24bit_ram_pages);
    RUN(test_24bit_rom_pages);
    RUN(test_delete_clears_globals);
    RUN(test_bus_err_window_is_the_maps);
    RUN(claims_resolve_lazily_and_once);
    RUN(claims_levels_fold_into_a_split_page);
    RUN(claims_resolve_devices);
    RUN(claims_change_marks_only_its_range);
    RUN(claims_cpu_decode);
    RUN(map_add_survives_a_decode_change);
    RUN(translate_none_is_identity);
    RUN(translate_installed_follows_the_selected_map);
    RUN(translate_bus_owner_takes_the_slow_path);
    printf("[PASS] All memory tests passed\n");
    return 0;
}
