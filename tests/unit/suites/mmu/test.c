// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// MMU unit tests (Milestone 7)
// Verifies 68030 PMMU: SoA fast-path arrays, table walk, TLB invalidation,
// transparent translation, PTEST, write protection, and supervisor-only pages.

#include "debug_mmu.h"
#include "memory.h"
#include "mmu.h"
#include "mmu851.h"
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
// Helpers
// ============================================================================

// Free a memory map and MMU state
static void cleanup(memory_map_t *mem, mmu_state_t *mmu) {
    if (mmu) {
        g_mmu = NULL;
        mmu_delete(mmu);
    }
    if (mem)
        memory_map_delete(mem);
}

// Load a 32-bit big-endian value from a buffer
static uint32_t load_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

// Store a 32-bit big-endian value into a buffer
static void store_be32(uint8_t *p, uint32_t val) {
    p[0] = (uint8_t)(val >> 24);
    p[1] = (uint8_t)(val >> 16);
    p[2] = (uint8_t)(val >> 8);
    p[3] = (uint8_t)(val);
}

// ============================================================================
// Test: the LIMIT field bounds the next level's table index
// ============================================================================
//
// Long-format descriptors -- and the root pointer -- carry L/U in bit 31 and a
// 15-bit LIMIT in bits 30:16, bounding the index into the table they point at.
// MC68030UM: "When the L/U bit is set, the limit is a lower limit, and an index
// less than the limit is out of bounds.  When the L/U bit is zero, the limit is
// an upper limit, and an index greater than the limit is out of bounds", and on
// violation a PTEST sets "the invalid (I) and limit (L) bits ... in the MMUSR".
//
// MMUSR_L was defined in mmu.h and set by nothing: the field was never checked,
// so a guest could walk straight out of a table it had explicitly bounded.
TEST(test_limit_field_bounds_index) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table

    // One level: 8 bits of index at level A, 24-bit pages (IS=0, TIA=8, PS=24).
    uint32_t tc = (1u << 31) | (24u << 20) | (8u << 12);
    uint32_t level_a_base = 0x10000;

    // Two page descriptors at level-A indexes 0 and 1.
    store_be32(ram + level_a_base + 0, 0x00000000 | DESC_DT_PAGE);
    store_be32(ram + level_a_base + 4, 0x00100000 | DESC_DT_PAGE);

    mmu->tc = tc;
    mmu->enabled = true;

    // Upper limit 0 (L/U = 0): index 0 is in bounds, index 1 is not.
    mmu->crp = ((uint64_t)((0u << 31) | (0u << 16) | DESC_DT_TABLE4) << 32) | level_a_base;
    mmu_invalidate_tlb(mmu);
    uint16_t ok = mmu_test_address(mmu, 0x00000000, false, true, NULL);
    ASSERT_TRUE((ok & MMUSR_L) == 0);
    ASSERT_TRUE((ok & MMUSR_I) == 0);
    uint16_t bad = mmu_test_address(mmu, 0x01000000, false, true, NULL); // index 1
    ASSERT_TRUE((bad & MMUSR_L) != 0);
    ASSERT_TRUE((bad & MMUSR_I) != 0);

    // Lower limit 1 (L/U = 1): the sense inverts -- index 1 is in bounds now
    // and index 0 is not.
    mmu->crp = ((uint64_t)((1u << 31) | (1u << 16) | DESC_DT_TABLE4) << 32) | level_a_base;
    mmu_invalidate_tlb(mmu);
    uint16_t lo_bad = mmu_test_address(mmu, 0x00000000, false, true, NULL);
    ASSERT_TRUE((lo_bad & MMUSR_L) != 0);
    uint16_t lo_ok = mmu_test_address(mmu, 0x01000000, false, true, NULL);
    ASSERT_TRUE((lo_ok & MMUSR_L) == 0);

    // The documented "suppress" encoding: L/U = 0 with LIMIT = $7FFF lets every
    // index through, which is what a guest that does not want limits writes.
    mmu->crp = ((uint64_t)((0u << 31) | (0x7FFFu << 16) | DESC_DT_TABLE4) << 32) | level_a_base;
    mmu_invalidate_tlb(mmu);
    ASSERT_TRUE((mmu_test_address(mmu, 0x00000000, false, true, NULL) & MMUSR_L) == 0);
    ASSERT_TRUE((mmu_test_address(mmu, 0x01000000, false, true, NULL) & MMUSR_L) == 0);

    cleanup(mem, mmu);
}

// ============================================================================
// Test: an early-termination page frame keeps its low address bits
// ============================================================================
//
// MC68030UM 9.5.3.1: for an early termination descriptor "the physical address
// in the ATC entry is the sum of the page address field in the descriptor plus
// an offset.  The offset is the logical address with the bits used in the
// search set to zero."  The page address field is bits 31..PS, so a frame may
// sit anywhere on a PAGE boundary, not only on a boundary of the whole range
// the descriptor covers.  The walker masked the frame to the covered range,
// which turned the IIci ROM's level-A descriptor $00050019 (logical 0 -> the
// RAM past the 320 KB in-RAM screen buffer) into an identity map.
TEST(test_early_termination_unaligned_frame) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table

    // The IIci ROM's 32-bit layout: IS=8, TIA=4, TIB=5, PS=15 (32 KB pages).
    uint32_t tc = (1u << 31) | (15u << 20) | (8u << 16) | (4u << 12) | (5u << 8);
    uint32_t level_a_base = 0x10000;
    // Level-A entry 0 terminates early: 1 MB of logical space from a frame at
    // physical $50000 -- a page boundary, not a 1 MB boundary.
    store_be32(ram + level_a_base + 0, 0x00050000 | DESC_DT_PAGE | (1u << 3) | (1u << 4));
    // Level-A entry 1 (logical $100000..) maps the next megabyte of RAM.
    store_be32(ram + level_a_base + 4, 0x00150000 | DESC_DT_PAGE | (1u << 3) | (1u << 4));

    mmu->tc = tc;
    mmu->crp = ((uint64_t)((0u << 31) | (0x7FFFu << 16) | DESC_DT_TABLE4) << 32) | level_a_base;
    mmu->enabled = true;
    mmu_invalidate_tlb(mmu);

    // The frame's low bits survive, and the offset ADDS to the frame.
    ASSERT_EQ_INT((int)0x00050000u, (int)mmu_translate_debug(mmu, 0x00000000, true));
    ASSERT_EQ_INT((int)0x00052000u, (int)mmu_translate_debug(mmu, 0x00002000, true));
    ASSERT_EQ_INT((int)0x0014FFFFu, (int)mmu_translate_debug(mmu, 0x000FFFFF, true));
    ASSERT_EQ_INT((int)0x00150000u, (int)mmu_translate_debug(mmu, 0x00100000, true));

    // The same through the fault path, and again once the block cache holds the
    // walked descriptor: the SoA entry must point at the shifted frame.
    ASSERT_TRUE(mmu_handle_fault(mmu, 0x00002000, false, true));
    ASSERT_TRUE(mmu_handle_fault(mmu, 0x00003000, false, true)); // block-cache hit
    ram[0x52010] = 0x5A;
    ram[0x53010] = 0xA5;
    ASSERT_EQ_INT(0x5A, memory_read_uint8(0x00002010));
    ASSERT_EQ_INT(0xA5, memory_read_uint8(0x00003010));

    cleanup(mem, mmu);
}

// ============================================================================
// Test: the architectural U/M history-bit protocol
// ============================================================================
//
// MC68030UM, descriptor field definitions.  U (bit 3): "automatically set by
// the processor when a descriptor is accessed in which the U bit is clear ...
// Updates of the U bit are performed before the MC68030 allows a page to be
// accessed.  The processor never clears this bit" -- and it is set on EVERY
// descriptor encountered, pointer tables included.  M (bit 4): "The MC68030
// sets the M bit in the corresponding page descriptor before a write operation
// to a page for which the M bit is zero ... The MC68030 never clears this bit."
//
// The walker used to read both and write neither, so a guest's VM saw every
// dirty page as clean.  PTEST must NOT touch them (M68000PRM PTEST: it "alters
// neither the used or modified bits of the translation tables nor the address
// translation cache") -- the opposite of the 68040, whose PTEST does update
// them, which is why the two walkers cannot share a default.
TEST(test_um_history_bits) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table

    // Two-level walk with 4KB pages: 8 bits level-A, 12 bits level-B.
    uint32_t tc = (1u << 31) | (4u << 20) | (8u << 12) | (12u << 8);
    uint32_t level_a_base = 0x10000;
    uint32_t level_b_base = 0x20000;
    uint64_t crp = ((uint64_t)DESC_DT_TABLE4 << 32) | level_a_base;

    // Both descriptors start with U and M clear.
    store_be32(ram + level_a_base, level_b_base | DESC_DT_TABLE4);
    store_be32(ram + level_b_base, 0x00080000 | DESC_DT_PAGE);

    mmu->tc = tc;
    mmu->crp = crp;
    mmu->enabled = true;
    mmu_invalidate_tlb(mmu);

    // A READ sets U on the pointer table AND the page descriptor, and leaves M
    // clear on both.
    ASSERT_TRUE(mmu_handle_fault(mmu, 0x00000000, false, true));
    ASSERT_TRUE((load_be32(ram + level_a_base) & (1u << 3)) != 0); // U on the table
    ASSERT_TRUE((load_be32(ram + level_b_base) & (1u << 3)) != 0); // U on the page
    ASSERT_TRUE((load_be32(ram + level_b_base) & (1u << 4)) == 0); // M still clear

    // A WRITE sets M on the page descriptor only.
    mmu_invalidate_tlb(mmu);
    ASSERT_TRUE(mmu_handle_fault(mmu, 0x00000000, true, true));
    ASSERT_TRUE((load_be32(ram + level_b_base) & (1u << 4)) != 0); // M now set
    ASSERT_TRUE((load_be32(ram + level_a_base) & (1u << 4)) == 0); // never on a table

    // PTEST must not disturb either bit.  Clear them, run a level-7 PTEST on a
    // second page, and confirm the descriptors come back untouched.
    store_be32(ram + level_a_base, level_b_base | DESC_DT_TABLE4);
    store_be32(ram + level_b_base + 4, 0x00090000 | DESC_DT_PAGE);
    mmu_invalidate_tlb(mmu);
    uint16_t mmusr = mmu_test_address(mmu, 0x00001000, true, true, NULL);
    ASSERT_TRUE((mmusr & MMUSR_I) == 0); // the walk succeeded
    ASSERT_TRUE((load_be32(ram + level_a_base) & (1u << 3)) == 0); // U untouched
    ASSERT_TRUE((load_be32(ram + level_b_base + 4) & (1u << 3)) == 0);
    ASSERT_TRUE((load_be32(ram + level_b_base + 4) & (1u << 4)) == 0); // M untouched

    cleanup(mem, mmu);
}

// ============================================================================
// Test: SoA arrays fill for RAM/ROM as pages are touched (identity mapping,
// MMU disabled); nothing fills them when the layout is claimed
// ============================================================================

TEST(test_soa_identity_mapping) {
    // Create 32-bit address space with 4MB RAM, 256KB ROM
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    ASSERT_TRUE(mem != NULL);
    ASSERT_TRUE(g_supervisor_read != NULL);
    ASSERT_TRUE(g_supervisor_write != NULL);
    ASSERT_TRUE(g_user_read != NULL);
    ASSERT_TRUE(g_user_write != NULL);
    ASSERT_TRUE(g_active_read != NULL);
    ASSERT_TRUE(g_active_write != NULL);

    // Populate pages: RAM at 0, ROM at 0x40000000
    memory_populate_pages(mem, 0x40000000, 0x40080000);
    uint32_t rom_page = 0x40000000 >> MEM_PAGE_SHIFT;

    // Claimed, not filled: the arrays are a cache of the page table
    ASSERT_TRUE(g_supervisor_read[0] == 0);
    ASSERT_TRUE(g_supervisor_read[rom_page] == 0);

    // The first access to a page installs its entries (the slow path)
    (void)memory_read_uint8_slow(0x0000);
    (void)memory_read_uint8_slow(0x1000);
    (void)memory_read_uint8_slow(0x40000000);
    (void)memory_read_uint8_slow(0x80000000);

    // RAM page 0: should have non-zero entries in all 4 SoA arrays
    ASSERT_TRUE(g_supervisor_read[0] != 0);
    ASSERT_TRUE(g_supervisor_write[0] != 0);
    ASSERT_TRUE(g_user_read[0] != 0);
    ASSERT_TRUE(g_user_write[0] != 0);

    // RAM page 1 (0x1000): should also be populated
    ASSERT_TRUE(g_supervisor_read[1] != 0);

    // ROM page at 0x40000000: read-only (read entries non-zero, write entries zero)
    ASSERT_TRUE(g_supervisor_read[rom_page] != 0);
    ASSERT_TRUE(g_supervisor_write[rom_page] == 0); // ROM is read-only
    ASSERT_TRUE(g_user_read[rom_page] != 0);
    ASSERT_TRUE(g_user_write[rom_page] == 0);

    // Unmapped page (e.g., 0x80000000): should have zero entries
    uint32_t unmapped_page = 0x80000000 >> MEM_PAGE_SHIFT;
    ASSERT_TRUE(g_supervisor_read[unmapped_page] == 0);
    ASSERT_TRUE(g_supervisor_write[unmapped_page] == 0);

    // Verify read/write through SoA fast path
    // Active pointers should be set to supervisor arrays by default
    ASSERT_TRUE(g_active_read == g_supervisor_read);
    ASSERT_TRUE(g_active_write == g_supervisor_write);

    // Write and read back through the fast path
    memory_write_uint8(0x1000, 0x42);
    ASSERT_EQ_INT(0x42, memory_read_uint8(0x1000));

    memory_write_uint16(0x2000, 0x1234);
    ASSERT_EQ_INT(0x1234, memory_read_uint16(0x2000));

    memory_write_uint32(0x3000, 0xDEADBEEF);
    ASSERT_EQ_INT((int)0xDEADBEEF, (int)memory_read_uint32(0x3000));

    cleanup(mem, NULL);
}

// ============================================================================
// Test: MMU init/delete
// ============================================================================

TEST(test_mmu_init_delete) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared

    mmu_state_t *mmu = test_pmmu(0x8000000, 0x40000000);
    ASSERT_TRUE(mmu != NULL);
    ASSERT_TRUE(!mmu->enabled);
    ASSERT_EQ_INT(0, (int)mmu->tc);
    ASSERT_EQ_INT(0, (int)mmu->tt0);
    ASSERT_EQ_INT(0, (int)mmu->tt1);

    cleanup(mem, mmu);
}

// ============================================================================
// Test: TLB invalidation zeros all SoA arrays
// ============================================================================

TEST(test_tlb_invalidation) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    memory_populate_pages(mem, 0x40000000, 0x40080000);
    (void)memory_read_uint8_slow(0); // the first access installs the page's entries

    // Verify some entries are non-zero before invalidation
    ASSERT_TRUE(g_supervisor_read[0] != 0);
    ASSERT_TRUE(g_supervisor_write[0] != 0);

    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    mmu->enabled = true; // TLB invalidation only zeroes when MMU is enabled
    mmu_invalidate_tlb(mmu);

    // After invalidation, all entries should be zero
    ASSERT_TRUE(g_supervisor_read[0] == 0);
    ASSERT_TRUE(g_supervisor_write[0] == 0);
    ASSERT_TRUE(g_user_read[0] == 0);
    ASSERT_TRUE(g_user_write[0] == 0);

    cleanup(mem, mmu);
}

// ============================================================================
// Test: Simple two-level translation table walk
// ============================================================================

TEST(test_two_level_translation) {
    // Set up a 32-bit address space with 4MB RAM
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    memory_populate_pages(mem, 0x40000000, 0x40080000);

    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0x40000000);

    // Build a simple two-level page table in RAM:
    // TC: IS=0, PS=4 (4KB pages), TIA=8, TIB=12, TIC=0, TID=0
    // This means: 8 bits for level-A index, 12 bits for level-B index, 12 bits page offset
    // Equation: 0 + (4+8) + 8 + 12 + 0 + 0 = 32 ✓
    uint32_t tc = (1u << 31) // E=1 (enable)
                  | (4u << 20) // PS=4 (4KB pages)
                  | (0u << 16) // IS=0
                  | (8u << 12) // TIA=8
                  | (12u << 8) // TIB=12
                  | (0u << 4) // TIC=0
                  | (0u << 0); // TID=0

    // Level-A table at physical 0x10000 (256 entries × 4 bytes = 1KB)
    uint32_t level_a_base = 0x10000;

    // Level-B table at physical 0x11000 (4096 entries × 4 bytes = 16KB)
    uint32_t level_b_base = 0x11000;

    // Set up CRP: DT=2 (short table descriptor), address=level_a_base
    // CRP is 64-bit: upper 32 bits = flags (DT in bits 1:0), lower 32 bits = address
    uint64_t crp = ((uint64_t)DESC_DT_TABLE4 << 32) | level_a_base;

    // Level-A entry 0: points to level-B table (DT=2, address=level_b_base)
    store_be32(ram + level_a_base, level_b_base | DESC_DT_TABLE4);

    // Level-B entry 0: page descriptor mapping logical 0x00000000 → physical 0x00000000
    // DT=1 (page descriptor), address=0x00000000
    store_be32(ram + level_b_base, 0x00000000 | DESC_DT_PAGE);

    // Level-B entry 1: page descriptor mapping logical 0x00001000 → physical 0x00002000
    store_be32(ram + level_b_base + 4, 0x00002000 | DESC_DT_PAGE);

    // Configure the MMU
    mmu->tc = tc;
    mmu->crp = crp;
    mmu->enabled = true;

    // Invalidate TLB to start fresh
    mmu_invalidate_tlb(mmu);

    // Test table walk for logical address 0x00000000 → physical 0x00000000
    // We'll use mmu_handle_fault which does the walk and fills SoA
    bool ok = mmu_handle_fault(mmu, 0x00000000, false, true);
    ASSERT_TRUE(ok);

    // Verify SoA entry was populated for page 0
    ASSERT_TRUE(g_supervisor_read[0] != 0);

    // Test PTEST for logical address 0x00001000
    uint16_t mmusr = mmu_test_address(mmu, 0x00001000, false, true, NULL);
    // Should be valid (no I bit)
    ASSERT_TRUE((mmusr & MMUSR_I) == 0);

    // Test table walk for logical address 0x00001042 → physical 0x00002042
    ok = mmu_handle_fault(mmu, 0x00001042, false, true);
    ASSERT_TRUE(ok);
    // SoA entry for page at 0x00001000 should be populated
    ASSERT_TRUE(g_supervisor_read[1] != 0);

    cleanup(mem, mmu);
}

// ============================================================================
// Test: mmu_translate_with_crp walks the supplied root, leaving mmu->crp alone
// ============================================================================
// It used to swap the supplied root into mmu->crp for the walk and back out;
// now it walks from the root directly.  Two address spaces map logical
// $1000 to different frames; asking through the second must answer from it
// and leave the MMU's own CRP exactly as it was.

TEST(test_translate_with_crp_leaves_crp_untouched) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    memory_populate_pages(mem, 0x40000000, 0x40080000);
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0x40000000);

    // TC as in test_two_level_translation: 4 KB pages, TIA=8, TIB=12
    mmu->tc = (1u << 31) | (4u << 20) | (8u << 12) | (12u << 8);
    // Space 1: level A at $10000, level B at $11000, logical $1000 -> $2000
    store_be32(ram + 0x10000, 0x11000 | DESC_DT_TABLE4);
    store_be32(ram + 0x11000 + 4, 0x00002000 | DESC_DT_PAGE);
    // Space 2: level A at $20000, level B at $21000, logical $1000 -> $5000
    store_be32(ram + 0x20000, 0x21000 | DESC_DT_TABLE4);
    store_be32(ram + 0x21000 + 4, 0x00005000 | DESC_DT_PAGE);
    uint64_t crp1 = ((uint64_t)DESC_DT_TABLE4 << 32) | 0x10000;
    uint64_t crp2 = ((uint64_t)DESC_DT_TABLE4 << 32) | 0x20000;
    mmu->crp = crp1;
    mmu->enabled = true;
    mmu_invalidate_tlb(mmu);

    uint32_t pa = 0;
    ASSERT_TRUE(mmu_translate_with_crp(mmu, 0x00001042, crp2, false, &pa));
    ASSERT_EQ_INT(0x00005042, (int)pa); // answered from the supplied root
    ASSERT_TRUE(mmu->crp == crp1); // the MMU's own root is untouched
    ASSERT_TRUE(mmu_translate_with_crp(mmu, 0x00001042, crp1, false, &pa));
    ASSERT_EQ_INT(0x00002042, (int)pa);
    ASSERT_TRUE(mmu->crp == crp1);
    // No root: no answer, and still no change.
    ASSERT_TRUE(!mmu_translate_with_crp(mmu, 0x00001042, 0, false, &pa));
    ASSERT_TRUE(mmu->crp == crp1);

    cleanup(mem, mmu);
}

// ============================================================================
// Test: mmu_translate_with_crp answers as the process's own access would
// ============================================================================
// A write through another process's root must meet that process's write
// protection.  It used to translate regardless, so the A/UX mouse route
// stored the pointer position into the write-protected text page a Unix
// program has at the Toolbox globals' addresses (MTemp $0828), and the
// program then died of an illegal instruction or a memory fault.

TEST(test_translate_with_crp_honours_write_protection) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    memory_populate_pages(mem, 0x40000000, 0x40080000);
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0x40000000);

    // TC as in test_two_level_translation: 4 KB pages, TIA=8, TIB=12
    mmu->tc = (1u << 31) | (4u << 20) | (8u << 12) | (12u << 8);
    // Space 1 (a Toolbox process): logical $0000 -> $2000, writable data
    store_be32(ram + 0x10000, 0x11000 | DESC_DT_TABLE4);
    store_be32(ram + 0x11000, 0x00002000 | DESC_DT_PAGE);
    // Space 2 (a Unix program): logical $0000 -> $5000, write-protected text
    store_be32(ram + 0x20000, 0x21000 | DESC_DT_TABLE4);
    store_be32(ram + 0x21000, 0x00005000 | DESC_DT_PAGE | (1u << 2));
    // Space 3: the same page, write-protected by its table descriptor instead
    store_be32(ram + 0x30000, 0x31000 | DESC_DT_TABLE4 | (1u << 2));
    store_be32(ram + 0x31000, 0x00006000 | DESC_DT_PAGE);
    uint64_t crp1 = ((uint64_t)DESC_DT_TABLE4 << 32) | 0x10000;
    uint64_t crp2 = ((uint64_t)DESC_DT_TABLE4 << 32) | 0x20000;
    uint64_t crp3 = ((uint64_t)DESC_DT_TABLE4 << 32) | 0x30000;
    mmu->crp = crp1;
    mmu->enabled = true;
    mmu_invalidate_tlb(mmu);

    // Writable data: reads and writes both translate
    uint32_t pa = 0;
    ASSERT_TRUE(mmu_translate_with_crp(mmu, 0x00000828, crp1, false, &pa));
    ASSERT_EQ_INT(0x00002828, (int)pa);
    pa = 0;
    ASSERT_TRUE(mmu_translate_with_crp(mmu, 0x00000828, crp1, true, &pa));
    ASSERT_EQ_INT(0x00002828, (int)pa);

    // Write-protected text: a read translates, a write does not (and leaves
    // the caller's address alone)
    pa = 0;
    ASSERT_TRUE(mmu_translate_with_crp(mmu, 0x00000828, crp2, false, &pa));
    ASSERT_EQ_INT(0x00005828, (int)pa);
    pa = 0xDEAD;
    ASSERT_TRUE(!mmu_translate_with_crp(mmu, 0x00000828, crp2, true, &pa));
    ASSERT_EQ_INT(0xDEAD, (int)pa);

    // The protection accumulates down the tree
    ASSERT_TRUE(mmu_translate_with_crp(mmu, 0x00000828, crp3, false, &pa));
    ASSERT_EQ_INT(0x00006828, (int)pa);
    ASSERT_TRUE(!mmu_translate_with_crp(mmu, 0x00000828, crp3, true, &pa));

    cleanup(mem, mmu);
}

// ============================================================================
// Test: multi-byte physical writes are all-or-nothing
// ============================================================================
// A 16/32-bit physical write that runs off the end of RAM into unmapped space
// must write nothing: it used to store the leading bytes and then fail,
// leaving a half-written value behind a `false` return.

TEST(test_write_physical_is_all_or_nothing) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0x40000000);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table

    // The last four bytes of RAM, with a known pattern
    store_be32(ram + 0x3FFFFC, 0xA1B2C3D4);

    // Straddling the end of RAM ($400000 is unmapped): refused, nothing written
    ASSERT_TRUE(!memory_phys_write32(0x3FFFFE, 0x11223344));
    ASSERT_EQ_INT((int)0xA1B2C3D4, (int)load_be32(ram + 0x3FFFFC));
    ASSERT_TRUE(!memory_phys_write16(0x3FFFFF, 0x5566));
    ASSERT_EQ_INT((int)0xA1B2C3D4, (int)load_be32(ram + 0x3FFFFC));
    // Into ROM (read-only): refused too
    ASSERT_TRUE(!memory_phys_write32(0x40000000, 0x11223344));

    // Wholly inside RAM: written, big-endian
    ASSERT_TRUE(memory_phys_write32(0x3FFFFC, 0x11223344));
    ASSERT_EQ_INT(0x11223344, (int)load_be32(ram + 0x3FFFFC));
    ASSERT_TRUE(memory_phys_write16(0x3FFFFE, 0x5566));
    ASSERT_EQ_INT(0x11225566, (int)load_be32(ram + 0x3FFFFC));

    cleanup(mem, mmu);
}

// ============================================================================
// Test: Short-format table descriptor with WP bit set
// ============================================================================
// Regression test for a mask-off-by-one bug: short-format table descriptors
// carry WP in bit 2 and U in bit 3.  If the table-address mask is 0xFFFFFFFC
// (masking only bits 1:0 for DT) instead of 0xFFFFFFF0, a descriptor with
// WP=1 will shift the table base by 4 bytes — one entry — silently
// producing wrong physical addresses for every lookup through that table.
// Observed in the wild: A/UX 3.0.1 retail kernel's level-B descriptor has
// WP=1, causing all level-C lookups to pick up entry N+1 instead of N.

TEST(test_short_table_descriptor_with_wp_bit) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table

    // Two-level walk with 4KB pages: 8 bits level-A, 12 bits level-B.
    uint32_t tc = (1u << 31) | (4u << 20) | (8u << 12) | (12u << 8);

    // Level-A table sits at 0x10000; level-B table sits at 0x20000.
    uint32_t level_a_base = 0x10000;
    uint32_t level_b_base = 0x20000;

    // CRP points to level-A, short-format table descriptor (DT=2).
    uint64_t crp = ((uint64_t)DESC_DT_TABLE4 << 32) | level_a_base;

    // Level-A entry 0 points at level-B with WP bit SET (bit 2).  The correct
    // walk must still compute the table address as level_b_base, not
    // level_b_base + 4.
    store_be32(ram + level_a_base, level_b_base | (1u << 2) | DESC_DT_TABLE4);

    // Level-B entry 0: maps logical 0x00000000 -> physical 0x00080000.
    // Level-B entry 1: maps logical 0x00001000 -> physical 0x00090000.
    // If the walk picks up the wrong table base (off by 4), it will read
    // entry 1 instead of entry 0 and resolve 0x00000000 -> 0x00090000.
    store_be32(ram + level_b_base + 0, 0x00080000 | DESC_DT_PAGE);
    store_be32(ram + level_b_base + 4, 0x00090000 | DESC_DT_PAGE);

    mmu->tc = tc;
    mmu->crp = crp;
    mmu->enabled = true;
    mmu_invalidate_tlb(mmu);

    // PTEST: logical 0x00000000 must resolve through entry 0, not entry 1.
    uint16_t mmusr = mmu_test_address(mmu, 0x00000000, false, true, NULL);
    ASSERT_TRUE((mmusr & MMUSR_I) == 0);

    // Use mmu_translate_debug to verify the resolved physical address —
    // the bug manifests as a 0x10000 jump in the physical address.
    uint32_t phys = mmu_translate_debug(mmu, 0x00000000, true);
    ASSERT_EQ_INT(0x00080000, (int)phys);

    // Also confirm entry 1 still resolves correctly (walks to entry 1).
    phys = mmu_translate_debug(mmu, 0x00001000, true);
    ASSERT_EQ_INT(0x00090000, (int)phys);

    // The WP bit on the level-A TABLE descriptor must protect every page
    // reached through it, even though both level-B page descriptors have WP
    // clear.  MC68030UM 9.5.5.4: "When a table search encounters a WP bit set in
    // ANY table or page descriptor ... an ATC descriptor ... is created with the
    // WP bit set."  The walker used to report only the leaf's bit, so a
    // write-protected pointer table was silently bypassed.
    uint16_t mmusr_wp = mmu_test_address(mmu, 0x00000000, false, true, NULL);
    ASSERT_TRUE((mmusr_wp & MMUSR_W) != 0);
    // And the neighbouring page through the same protected table.
    uint16_t mmusr_wp1 = mmu_test_address(mmu, 0x00001000, false, true, NULL);
    ASSERT_TRUE((mmusr_wp1 & MMUSR_W) != 0);

    cleanup(mem, mmu);
}

// ============================================================================
// Test: Bus error on invalid descriptor
// ============================================================================

TEST(test_invalid_descriptor_bus_error) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table

    // TC: IS=0, PS=4, TIA=8, TIB=12
    uint32_t tc = (1u << 31) | (4u << 20) | (8u << 12) | (12u << 8);

    uint32_t level_a_base = 0x10000;
    uint64_t crp = ((uint64_t)DESC_DT_TABLE4 << 32) | level_a_base;

    // Level-A entry 0: invalid descriptor (DT=0)
    store_be32(ram + level_a_base, 0x00000000); // DT=0 = invalid

    mmu->tc = tc;
    mmu->crp = crp;
    mmu->enabled = true;
    mmu_invalidate_tlb(mmu);

    // Table walk should fail
    bool ok = mmu_handle_fault(mmu, 0x00000000, false, true);
    ASSERT_TRUE(!ok);

    // PTEST should report invalid
    uint16_t mmusr = mmu_test_address(mmu, 0x00000000, false, true, NULL);
    ASSERT_TRUE((mmusr & MMUSR_I) != 0);

    cleanup(mem, mmu);
}

// ============================================================================
// Test: Transparent translation (TT0)
// ============================================================================

TEST(test_transparent_translation) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    memory_populate_pages(mem, 0x40000000, 0x40080000); // RAM too: the walks read the page table

    mmu_state_t *mmu = test_pmmu(0x8000000, 0);

    // Enable MMU but don't set up translation tables
    mmu->tc = (1u << 31) | (4u << 20) | (8u << 12) | (12u << 8);
    mmu->enabled = true;

    // TT0: match addresses 0x00xxxxxx (base=0x00, mask=0x00)
    // Enable=1, base=0x00, mask=0x00, FC base=5, FC mask=7 (match all)
    // Format: bits [31:24]=base, [23:16]=mask, [15]=enable, [4:2]=fc_base, [1:0]=fc_mask
    // TT register format:
    //   bits 31:24 = logical address base (0x00)
    //   bits 23:16 = logical address mask (0x00 = exact match on upper byte)
    //   bit 15 = enable (1)
    //   bit 9 = R/W, bit 8 = RWM (1 = R/W ignored: match both)
    //   bits 6:4 = FC base
    //   bits 2:0 = FC mask (7=match all)
    mmu->tt0 = (0x00u << 24) // base = 0x00
               | (0x00u << 16) // mask = 0x00 (exact match)
               | (1u << 15) // enable
               | (1u << 8) // RWM = 1: both directions
               | (1u << 4) // FC base = 1
               | (7u << 0); // FC mask = 7 (match all FCs)

    mmu_invalidate_tlb(mmu);

    // Check TT match for address 0x00001000 (should match TT0)
    ASSERT_TRUE(mmu_check_tt(mmu, 0x00001000, false, true));

    // Check TT no-match for address 0x10001000 (different upper byte)
    ASSERT_TRUE(!mmu_check_tt(mmu, 0x10001000, false, true));

    // Handle fault should succeed via TT (identity mapping)
    bool ok = mmu_handle_fault(mmu, 0x00001000, false, true);
    ASSERT_TRUE(ok);
    // SoA entry should be populated
    ASSERT_TRUE(g_supervisor_read[1] != 0);

    // PTEST should report transparent translation
    uint16_t mmusr = mmu_test_address(mmu, 0x00002000, false, true, NULL);
    ASSERT_TRUE((mmusr & MMUSR_T) != 0);

    cleanup(mem, mmu);
}

// The TT register's R/W qualifier sits at bits 9 (R/W) and 8 (RWM) --
// MC68030UM 9.7.3; bits 14-11 are reserved zero.  With RWM = 0 only the
// direction R/W names is transparent (1 = reads, 0 = writes), and the fill a
// match plants serves that direction only: the other goes to the tables.
TEST(test_transparent_translation_rw_qualifier) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem);
    memory_populate_pages(mem, 0x40000000, 0x40080000);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    mmu->tc = (1u << 31) | (4u << 20) | (8u << 12) | (12u << 8);
    mmu->enabled = true;
    g_mmu = mmu;

    // Reads only: RWM = 0, R/W = 1
    mmu->tt0 = (1u << 15) | (1u << 9) | 0x7;
    ASSERT_TRUE(mmu_check_tt(mmu, 0x00001000, false, true));
    ASSERT_TRUE(!mmu_check_tt(mmu, 0x00001000, true, true));
    // Writes only: RWM = 0, R/W = 0
    mmu->tt0 = (1u << 15) | 0x7;
    ASSERT_TRUE(!mmu_check_tt(mmu, 0x00001000, false, true));
    ASSERT_TRUE(mmu_check_tt(mmu, 0x00001000, true, true));
    // Both: RWM = 1, whatever R/W says
    mmu->tt0 = (1u << 15) | (1u << 8) | 0x7;
    ASSERT_TRUE(mmu_check_tt(mmu, 0x00001000, false, true) && mmu_check_tt(mmu, 0x00001000, true, true));
    // Bits 13/12 are reserved: they qualify nothing
    mmu->tt0 = (1u << 15) | (1u << 13) | (1u << 12) | (1u << 8) | 0x7;
    ASSERT_TRUE(mmu_check_tt(mmu, 0x00001000, false, true) && mmu_check_tt(mmu, 0x00001000, true, true));

    // A read-only window fills the read array only
    mmu->tt0 = (1u << 15) | (1u << 9) | 0x7;
    mmu_invalidate_tlb(mmu);
    ASSERT_TRUE(mmu_handle_fault(mmu, 0x00001000, false, true));
    ASSERT_TRUE(g_supervisor_read[1] != 0);
    ASSERT_TRUE(g_supervisor_write[1] == 0);

    cleanup(mem, mmu);
}

// A device behind a translated page: the walk plants the physical page's
// device descriptor, so later accesses dispatch from the table to the
// physical device at its physical offset, with no walk; a TLB invalidation
// clears the entry; a write-protected page keeps writes off the table.
static int s_tdev_reads, s_tdev_writes;
static uint32_t s_tdev_off;
static uint8_t tdev_read8(void *ctx, uint32_t off) {
    (void)ctx;
    s_tdev_reads++;
    s_tdev_off = off;
    return (uint8_t)(0x40u + off);
}
static void tdev_write8(void *ctx, uint32_t off, uint8_t v) {
    (void)ctx, (void)v;
    s_tdev_writes++;
    s_tdev_off = off;
}
static const memory_interface_t tdev_iface = {.read_uint8 = tdev_read8, .write_uint8 = tdev_write8};

TEST(test_device_page_planted_by_the_walk) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_add(mem, 0x50000000, 0x2000, "tdev", &tdev_iface, NULL);
    memory_map_power_on(mem);
    memory_populate_pages(mem, 0x40000000, 0x40080000);
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0, 0);
    g_mmu = mmu;

    // Two levels (TIA 8, TIB 12, 4 KB pages): logical $1000 -> the device's
    // second page, physical $50001000.
    uint32_t level_a = 0x10000, level_b = 0x11000;
    store_be32(ram + level_a, level_b | DESC_DT_TABLE4);
    store_be32(ram + level_b + 4, 0x50001000u | DESC_DT_PAGE);
    mmu->tc = (1u << 31) | (12u << 20) | (8u << 12) | (12u << 8);
    mmu->crp = ((uint64_t)DESC_DT_TABLE4 << 32) | level_a;
    mmu->enabled = true;
    mmu_invalidate_tlb(mmu);

    s_tdev_reads = s_tdev_writes = 0;
    ASSERT_EQ_INT((0x40 + 0x1010) & 0xFF, (int)memory_read_uint8(0x1010)); // offset $1010 in the device
    ASSERT_EQ_INT(0x1010, (int)s_tdev_off); // the PHYSICAL offset
    ASSERT_TRUE(MEM_ENTRY_IS_DEV(g_supervisor_read[1]));
    ASSERT_TRUE(g_supervisor_write[1] == 0); // a read: the page is clean, M not yet set
    (void)memory_read_uint8(0x1011);
    ASSERT_EQ_INT(2, s_tdev_reads);

    memory_write_uint8(0x1020, 7);
    ASSERT_EQ_INT(1, s_tdev_writes);
    ASSERT_EQ_INT(0x1020, (int)s_tdev_off);
    ASSERT_TRUE(MEM_ENTRY_IS_DEV(g_supervisor_write[1]));

    // A flush clears the device entries with the rest
    mmu_invalidate_tlb(mmu);
    ASSERT_TRUE(g_supervisor_read[1] == 0 && g_supervisor_write[1] == 0);

    // Write-protected: reads come from the table, writes fault and never
    // reach the device
    store_be32(ram + level_b + 4, 0x50001000u | DESC_DT_PAGE | (1u << 2));
    mmu_invalidate_tlb(mmu);
    (void)memory_read_uint8(0x1010);
    ASSERT_TRUE(MEM_ENTRY_IS_DEV(g_supervisor_read[1]));
    s_tdev_writes = 0;
    memory_write_uint8(0x1020, 7);
    ASSERT_TRUE(g_bus_error_pending);
    ASSERT_EQ_INT(0, s_tdev_writes);
    ASSERT_TRUE(g_supervisor_write[1] == 0);
    g_bus_error_pending = false;

    cleanup(mem, mmu);
}

// An empty NuBus slot reached through the tables times out.  The II-family
// ROMs set no TT register (reset clears TT0/TT1.E and the IIx/IIcx/SE/30 and
// IIfx ROMs never load them), so in 32-bit mode the Slot Manager's probes of
// $Fsxxxxxx go through the ROM's identity table: 16 early-termination
// descriptors of 256 MB, $F0000059 for slot space.  A read the tables send to
// a physical page with nothing behind it inside the board's bus-error window
// must fault with skip semantics, as one with the MMU off does; outside the
// window it floats.
TEST(test_table_walk_empty_slot_times_out) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000,
                                        (memory_bus_err_window_t){.lo = 0xF9000000u, .hi = 0xFEFFFFFFu}, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x400000, 0x40800000);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table
    g_mmu = mmu;

    // The IIcx ROM's 32-bit mode: TC $80F04D00 (PS 32K, TIA 4, TIB 13), one
    // level-A table of page descriptors identity-mapping each 256 MB.
    uint32_t level_a_base = 0x10000;
    for (uint32_t i = 0; i < 16; i++)
        store_be32(ram + level_a_base + 4 * i, (i << 28) | (i >= 5 ? 0x40u : 0) | 0x08u | DESC_DT_PAGE);
    mmu->tc = 0x80F04D00u;
    mmu->crp = ((uint64_t)((0x7FFFu << 16) | DESC_DT_TABLE4) << 32) | level_a_base;
    mmu->tt0 = mmu->tt1 = 0;
    mmu->enabled = true;
    mmu_invalidate_tlb(mmu);

    // Empty slot $A: a bus timeout, not a PMMU fault
    g_bus_error_is_pmmu = true;
    ASSERT_TRUE(!mmu_handle_fault(mmu, 0xFAFFFFFFu, false, true));
    ASSERT_TRUE(!g_bus_error_is_pmmu);
    // A write there is dropped, as on the transparent path
    ASSERT_TRUE(mmu_handle_fault(mmu, 0xFAFFFFFCu, true, true));
    // RAM through the same tables still translates
    ASSERT_TRUE(mmu_handle_fault(mmu, 0x00001000u, false, true));
    // Outside the window ($F0, the 040s' PDS) nothing answers and nothing faults
    ASSERT_TRUE(mmu_handle_fault(mmu, 0xF0000000u, false, true));

    cleanup(mem, mmu);
}

// ============================================================================
// Test: Write protection
// ============================================================================

TEST(test_write_protection) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table

    // TC: IS=0, PS=4, TIA=8, TIB=12
    uint32_t tc = (1u << 31) | (4u << 20) | (8u << 12) | (12u << 8);

    uint32_t level_a_base = 0x10000;
    uint32_t level_b_base = 0x11000;
    uint64_t crp = ((uint64_t)DESC_DT_TABLE4 << 32) | level_a_base;

    // Level-A entry 0 → level-B table
    store_be32(ram + level_a_base, level_b_base | DESC_DT_TABLE4);

    // Level-B entry 0: write-protected page (W bit = bit 2 set)
    store_be32(ram + level_b_base, 0x00000000 | DESC_DT_PAGE | (1u << 2));

    mmu->tc = tc;
    mmu->crp = crp;
    mmu->enabled = true;
    mmu_invalidate_tlb(mmu);

    // Read should succeed
    bool ok = mmu_handle_fault(mmu, 0x00000000, false, true);
    ASSERT_TRUE(ok);
    ASSERT_TRUE(g_supervisor_read[0] != 0);

    // Write array should remain 0 (write-protected)
    ASSERT_TRUE(g_supervisor_write[0] == 0);

    // Write fault should fail
    mmu_invalidate_tlb(mmu);
    ok = mmu_handle_fault(mmu, 0x00000000, true, true);
    ASSERT_TRUE(!ok);

    // PTEST should report W bit
    uint16_t mmusr = mmu_test_address(mmu, 0x00000000, false, true, NULL);
    ASSERT_TRUE((mmusr & MMUSR_W) != 0);

    cleanup(mem, mmu);
}

// ============================================================================
// Test: Supervisor-only pages
// ============================================================================

TEST(test_supervisor_only_pages) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table

    // TC: IS=0, PS=4, TIA=8, TIB=12
    uint32_t tc = (1u << 31) | (4u << 20) | (8u << 12) | (12u << 8);

    uint32_t level_a_base = 0x10000;
    uint32_t level_b_base = 0x11000;
    uint64_t crp = ((uint64_t)DESC_DT_TABLE8 << 32) | level_a_base;

    // CRP DT=3 → level-A entries are 8-byte long format.
    // Long table descriptor layout (per 68030 PMMU):
    //   bytes 0-3 (upper word): LIMIT | flags | DT
    //   bytes 4-7 (lower word): TABLE/PAGE ADDRESS
    // Level-A entry 0: long table descriptor pointing to level-B, DT=3 makes
    // level-B entries also 8-byte long format.
    store_be32(ram + level_a_base, DESC_DT_TABLE8);
    store_be32(ram + level_a_base + 4, level_b_base);

    // Level-B entry 0: long page descriptor, S bit set at bit 8 of upper word
    store_be32(ram + level_b_base, DESC_DT_PAGE | (1u << 8));
    store_be32(ram + level_b_base + 4, 0x00000000); // physical page 0

    mmu->tc = tc;
    mmu->crp = crp;
    mmu->enabled = true;
    mmu_invalidate_tlb(mmu);

    // Supervisor access should succeed
    bool ok = mmu_handle_fault(mmu, 0x00000000, false, true);
    ASSERT_TRUE(ok);
    // Supervisor read should be populated
    ASSERT_TRUE(g_supervisor_read[0] != 0);
    // User read should NOT be populated (supervisor-only)
    ASSERT_TRUE(g_user_read[0] == 0);
    ASSERT_TRUE(g_user_write[0] == 0);

    // User access should fail
    mmu_invalidate_tlb(mmu);
    ok = mmu_handle_fault(mmu, 0x00000000, false, false);
    ASSERT_TRUE(!ok);

    cleanup(mem, mmu);
}

// ============================================================================
// Test: 24-bit identity mapping (Macintosh Plus compatibility)
// ============================================================================

TEST(test_24bit_soa_compatibility) {
    // Create 24-bit address space with Plus layout
    memory_map_t *mem = memory_map_init(NULL, 24, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    ASSERT_TRUE(mem != NULL);

    memory_populate_pages(mem, 0x400000, 0x580000);
    (void)memory_read_uint8_slow(0x000000); // the first access installs a page's entries
    (void)memory_read_uint8_slow(0x400000);

    // RAM page 0: all four SoA arrays populated
    ASSERT_TRUE(g_supervisor_read[0] != 0);
    ASSERT_TRUE(g_supervisor_write[0] != 0);
    ASSERT_TRUE(g_user_read[0] != 0);
    ASSERT_TRUE(g_user_write[0] != 0);

    // Active pointers default to supervisor
    ASSERT_TRUE(g_active_read == g_supervisor_read);

    // Write and read through SoA fast path
    memory_write_uint32(0x000100, 0x12345678);
    ASSERT_EQ_INT((int)0x12345678, (int)memory_read_uint32(0x000100));

    // ROM page: read-only
    uint32_t rom_page_idx = 0x400000 >> MEM_PAGE_SHIFT;
    ASSERT_TRUE(g_supervisor_read[rom_page_idx] != 0);
    ASSERT_TRUE(g_supervisor_write[rom_page_idx] == 0);

    cleanup(mem, NULL);
}

// ============================================================================
// Test: the debugger's walk (machine.cpu.mmu.translate / walk / map)
// ============================================================================
//
// mmu_debug_translate records the TT check, the root pointer and every table
// level it reads into the trace, from inside the real walker, and leaves the
// guest's tables alone: no U or M bit is set by looking.

// The value of a traced step's field, or `dflt` when the step lacks it.
static uint32_t step_u(const mmu_trace_step_t *st, const char *key, uint32_t dflt) {
    for (int i = 0; i < st->n_fields; i++)
        if (strcmp(st->fields[i].key, key) == 0)
            return st->fields[i].u;
    return dflt;
}

TEST(test_debug_walk_trace) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table

    // Two levels, 4 KB pages: IS=0, TIA=8, TIB=12, PS=12.
    uint32_t tc = (1u << 31) | (12u << 20) | (8u << 12) | (12u << 8);
    uint32_t level_a = 0x10000, level_b = 0x11000;
    // A[0] -> the B table, write-protected at the pointer; A[1] invalid.
    store_be32(ram + level_a + 0, level_b | (1u << 2) | DESC_DT_TABLE4);
    store_be32(ram + level_a + 4, DESC_DT_INVALID);
    // B[2] maps logical $00002000 to physical $00300000 (U, M clear).
    store_be32(ram + level_b + 2 * 4, 0x00300000 | DESC_DT_PAGE);

    mmu->tc = tc;
    mmu->crp = ((uint64_t)((0u << 31) | (0x7FFFu << 16) | DESC_DT_TABLE4) << 32) | level_a;
    mmu->enabled = true;
    mmu_invalidate_tlb(mmu);

    mmu_xlate_t x;
    mmu_trace_t t = {0};
    mmu_debug_translate(mmu, 0x00002010, true, false, &x, &t);
    ASSERT_TRUE(x.valid);
    ASSERT_EQ_INT(0x00300010, (int)x.phys);
    ASSERT_TRUE(strcmp(x.via, "page") == 0);
    ASSERT_TRUE(strcmp(x.access, "ro") == 0); // WP on the pointer protects the leaf
    ASSERT_EQ_INT(12, (int)x.span_bits);
    ASSERT_EQ_INT(4, t.n_steps); // tt, root, A, B
    ASSERT_TRUE(strcmp(t.steps[0].step, "tt") == 0 && strcmp(t.steps[0].outcome, "miss") == 0);
    ASSERT_TRUE(strcmp(t.steps[1].step, "root") == 0 && strcmp(t.steps[1].outcome, "next") == 0);
    ASSERT_EQ_INT((int)level_a, (int)step_u(&t.steps[1], "next", 0));
    ASSERT_TRUE(strcmp(t.steps[2].outcome, "next") == 0);
    ASSERT_EQ_INT((int)level_a, (int)step_u(&t.steps[2], "addr", 0));
    ASSERT_EQ_INT((int)level_b, (int)step_u(&t.steps[2], "next", 0));
    ASSERT_EQ_INT(1, (int)step_u(&t.steps[2], "wp", 0));
    ASSERT_TRUE(strcmp(t.steps[3].outcome, "hit") == 0);
    ASSERT_EQ_INT(2, (int)step_u(&t.steps[3], "index", 99));
    ASSERT_EQ_INT((int)(level_b + 8), (int)step_u(&t.steps[3], "addr", 0));
    ASSERT_EQ_INT(0x00300010, (int)step_u(&t.steps[3], "phys", 0));
    // Looking set no history bits.
    ASSERT_EQ_INT((int)(level_b | (1u << 2) | DESC_DT_TABLE4), (int)load_be32(ram + level_a));
    ASSERT_EQ_INT((int)(0x00300000 | DESC_DT_PAGE), (int)load_be32(ram + level_b + 8));
    // The answer agrees with the translation every other debug path uses.
    uint32_t pa = 0;
    ASSERT_TRUE(mmu_translate_checked(mmu, 0x00002010, true, &pa));
    ASSERT_EQ_INT((int)pa, (int)x.phys);

    // An invalid level-A entry ends the walk there, and the whole 16 MB that
    // entry covers is declared uniformly invalid (map skips it in one step).
    t.n_steps = 0;
    mmu_debug_translate(mmu, 0x01000000, true, false, &x, &t);
    ASSERT_TRUE(!x.valid);
    ASSERT_EQ_INT(3, t.n_steps);
    ASSERT_TRUE(strcmp(t.steps[2].outcome, "fault") == 0);
    ASSERT_EQ_INT(24, (int)x.span_bits);

    // A supervisor-only page reads as no access for the user.
    store_be32(ram + level_a + 0, level_b | DESC_DT_TABLE4);
    mmu->crp = ((uint64_t)((0u << 31) | (0x7FFFu << 16) | DESC_DT_TABLE8) << 32) | 0x12000;
    store_be32(ram + 0x12000, (0x7FFFu << 16) | (1u << 8) | DESC_DT_TABLE4); // long, S=1
    store_be32(ram + 0x12004, level_b);
    mmu_debug_translate(mmu, 0x00002010, false, false, &x, NULL);
    ASSERT_TRUE(x.valid && strcmp(x.access, "none") == 0);
    mmu_debug_translate(mmu, 0x00002010, true, false, &x, NULL);
    ASSERT_TRUE(x.valid && strcmp(x.access, "rw") == 0);

    // A TT match bypasses the tables and says which register matched.
    mmu->tt0 = (0x00u << 24) | (0x00u << 16) | (1u << 15) | (1u << 8) | 0x7; // $00xxxxxx, both directions, any FC
    t.n_steps = 0;
    mmu_debug_translate(mmu, 0x00002010, true, false, &x, &t);
    ASSERT_TRUE(x.valid && strcmp(x.via, "tt") == 0);
    ASSERT_EQ_INT(0x00002010, (int)x.phys);
    ASSERT_EQ_INT(1, t.n_steps);
    ASSERT_TRUE(strcmp(t.steps[0].outcome, "hit") == 0);

    cleanup(mem, mmu);
}

// A stand-in MMU for the map sweep: identity below 1 MB in 64 KB-uniform
// blocks, a 2 MB block at $00400000 mapped to $00800000 read-only, and
// nothing anywhere else (declared invalid 4 MB at a time).
static void fake_xlate(void *ctx, uint32_t addr, bool supervisor, bool fetch, mmu_xlate_t *out, mmu_trace_t *trace) {
    (void)ctx;
    (void)supervisor;
    (void)fetch;
    (void)trace;
    out->space = NULL;
    out->via = "page";
    out->access = "rw";
    if (addr < 0x100000) {
        out->valid = true;
        out->phys = addr;
        out->span_bits = 16;
    } else if (addr >= 0x400000 && addr < 0x600000) {
        out->valid = true;
        out->phys = 0x800000 + (addr - 0x400000);
        out->access = "ro";
        out->span_bits = 12;
    } else {
        out->valid = false;
        out->phys = addr;
        out->span_bits = 22;
    }
}

TEST(test_debug_map_sweep) {
    value_t args[5] = {val_uint(4, 0), val_none(), val_none(), val_none(), val_none()};
    value_t r = debug_mmu_map(fake_xlate, NULL, true, 1ull << 32, 12, 1, args);
    ASSERT_TRUE(r.kind == VK_LIST);
    ASSERT_EQ_INT(2, (int)r.list.len);
    // Run 0: identity, [0, 1 MB).
    value_t *run0 = &r.list.items[0];
    ASSERT_EQ_INT(0, (int)run0->map.entries[0].val.u); // start
    ASSERT_EQ_INT(0x100000, (int)run0->map.entries[1].val.u); // size
    // Run 1: the read-only 2 MB block, linear from $00800000.
    value_t *run1 = &r.list.items[1];
    ASSERT_EQ_INT(0x400000, (int)run1->map.entries[0].val.u);
    ASSERT_EQ_INT(0x200000, (int)run1->map.entries[1].val.u);
    ASSERT_EQ_INT(0x800000, (int)run1->map.entries[2].val.u); // phys
    value_free(&r);

    // A limit of one stops after the first run; an empty range is an error.
    value_t args2[5] = {val_uint(4, 0), val_none(), val_none(), val_none(), val_uint(4, 1)};
    r = debug_mmu_map(fake_xlate, NULL, true, 1ull << 32, 12, 5, args2);
    ASSERT_EQ_INT(1, (int)r.list.len);
    value_free(&r);
    value_t args3[2] = {val_uint(4, 0x5000), val_uint(4, 0x5000)};
    r = debug_mmu_map(fake_xlate, NULL, true, 1ull << 32, 12, 2, args3);
    ASSERT_TRUE(r.kind == VK_ERROR);
    value_free(&r);
}

// ============================================================================
// Test: a degenerate TC (index fields overrun the address) is invalid
// ============================================================================
//
// IS=0 with TIA+TIB+TIC = 45 > 32: the walker's bit position would underflow
// and shift the logical address by a huge count.  It must report I instead.
TEST(test_degenerate_tc_invalid) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table

    // IS=0, TIA=TIB=TIC=15, PS=8; every table level is a table pointer at $10000.
    mmu->tc = (1u << 31) | (8u << 20) | (15u << 12) | (15u << 8) | (15u << 4);
    uint32_t base = 0x10000;
    store_be32(ram + base, base | DESC_DT_TABLE4);
    mmu->crp = ((uint64_t)((0u << 31) | (0x7FFFu << 16) | DESC_DT_TABLE4) << 32) | base;
    mmu->enabled = true;
    mmu_invalidate_tlb(mmu);

    uint16_t mmusr = mmu_test_address(mmu, 0x00000000, false, true, NULL);
    ASSERT_TRUE((mmusr & MMUSR_I) != 0);

    cleanup(mem, mmu);
}

// ============================================================================
// Test: host claims and their mirrors reach the page table, and the PMMU
// ============================================================================
//
// A card's frame buffer and a second window of it (the mirror a NuBus card
// declares) are claims; a page resolves from them on its first lookup, and
// the PMMU's physical view is the page table.
TEST(test_host_claim_alias_fill) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table
    static uint8_t vram[0x2000], other[0x2000];

    memory_claim_host(mem, 0x50000000, sizeof(vram), vram, sizeof(vram), true, 1, "vram");
    memory_claim_host(mem, 0x58000000, sizeof(vram), vram, sizeof(vram), true, 1, "vram mirror");
    memory_claim_host(mem, 0x60000000, sizeof(other), other, sizeof(other), true, 1, "other");
    ASSERT_TRUE(memory_phys_page(0x50000)->host_rd == vram && memory_phys_page(0x50001)->host_rd == vram + 0x1000);
    ASSERT_TRUE(memory_phys_page(0x58000)->host_rd == vram && memory_phys_page(0x58001)->host_wr == vram + 0x1000);
    ASSERT_TRUE(memory_phys_page(0x60000)->host_rd == other && memory_phys_page(0x60001)->host_rd == other + 0x1000);
    // ...and the PMMU's physical view is the page table
    vram[0x1234] = 0x5A;
    ASSERT_EQ_INT(0x5A, memory_phys_read8(0x58001234));

    cleanup(mem, mmu);
}

// ============================================================================
// Test: physical debug reads stay inside their region / bank
// ============================================================================
TEST(test_physical_read_bounds) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table

    // A 16-bit read of a region's last byte must not take its low byte from
    // the host byte past the region (here a sentinel; unmapped reads as 0).
    static uint8_t buf[0x1001];
    buf[0xFFF] = 0x12;
    buf[0x1000] = 0xAB;
    memory_claim_host(mem, 0x50000000u, MEM_PAGE_SIZE, buf, MEM_PAGE_SIZE, true, 1, "buf"); // a board's region
    ASSERT_EQ_INT(0x1200, memory_phys_read16(0x50000FFF));

    // Nothing decodes past RAM: reads as 0
    ASSERT_EQ_INT(0, (int)memory_phys_read32(0x04000100));

    cleanup(mem, mmu);
}

// ============================================================================
// Main
// ============================================================================

// ============================================================================
// MC68851: the shared walker reporting in the 851's PSR layout
// ============================================================================
//
// The 851's PSR (MC68851UM 6.1.8) agrees with the 68030's MMUSR on B, L, S,
// W, I and N, puts M at bit 9 and adds G and C; an ATC (level-0) search
// reports a refused translation as B and I and never L, S or N.  Its PSR is
// written only by PTEST, PMOVE and PRESTORE -- a faulting access leaves it.
TEST(test_68851_psr_layout) {
    memory_map_t *mem = memory_map_init(NULL, 32, 0x400000, 0x040000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(mem); // RAM comes up uncleared
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = test_pmmu(0x8000000, 0);
    memory_claim_host(mem, 0, 0x400000, ram, 0x400000, true, 1, "RAM"); // the walks read the page table
    mmu_set_pmmu_model(mmu, MMU_PMMU_68851);
    g_mmu = mmu;

    // One long-format level (IS 0, TIA 8, PS 24): entry 0 a page with M, G
    // and SG set; entry 1 supervisor-only; entry 2 invalid.
    uint32_t level_a = 0x10000;
    store_be32(ram + level_a + 0, (1u << 9) | (1u << 7) | (1u << 4) | DESC_DT_PAGE); // SG, G, M
    store_be32(ram + level_a + 4, 0x00000000);
    store_be32(ram + level_a + 8, (1u << 8) | DESC_DT_PAGE); // S
    store_be32(ram + level_a + 12, 0x01000000);
    store_be32(ram + level_a + 16, 0);
    store_be32(ram + level_a + 20, 0);
    mmu->tc = (1u << 31) | (24u << 20) | (8u << 12);
    mmu->crp = ((uint64_t)((0x7FFFu << 16) | DESC_DT_TABLE8) << 32) | level_a;
    mmu->enabled = true;
    mmu_invalidate_tlb(mmu);

    uint16_t psr = mmu_ptest(mmu, 0x00000000, false, true, 7, NULL);
    ASSERT_EQ_INT(psr, PSR851_M | PSR851_G | PSR851_C | 1);
    // A user test of the supervisor-only entry: S at levels 1-7, B|I at 0
    psr = mmu_ptest(mmu, 0x01000000, false, false, 7, NULL);
    ASSERT_EQ_INT(psr & (MMUSR_S | MMUSR_I | MMUSR_B), MMUSR_S);
    psr = mmu_ptest(mmu, 0x01000000, false, false, 0, NULL);
    ASSERT_EQ_INT(psr, MMUSR_B | MMUSR_I);
    // The supervisor may use it: no S
    psr = mmu_ptest(mmu, 0x01000000, false, true, 7, NULL);
    ASSERT_EQ_INT(psr & MMUSR_S, 0);
    // Invalid: I and the level count
    psr = mmu_ptest(mmu, 0x02000000, false, true, 7, NULL);
    ASSERT_EQ_INT(psr, MMUSR_I | 1);

    // A faulting access does not touch the PSR
    mmu->mmusr = 0x1234;
    ASSERT_TRUE(!mmu_handle_fault(mmu, 0x02000000, false, true));
    ASSERT_EQ_INT(mmu->mmusr, 0x1234);
    // ...while the 68030's MMUSR takes the walk's status (A/UX relies on it)
    mmu->pmmu_model = MMU_PMMU_68030;
    ASSERT_TRUE(!mmu_handle_fault(mmu, 0x02000000, false, true));
    ASSERT_TRUE((mmu->mmusr & MMUSR_I) != 0);

    // The 68030's MMUSR has M at bit 9 (MC68030UM Figure 9-38), the 851's
    // PSR position too; bit 4 is reserved zero there.
    ASSERT_EQ_INT((int)MMUSR_M, 1 << 9);
    uint16_t sr = mmu_test_address(mmu, 0x00000000, false, true, NULL);
    ASSERT_TRUE((sr & (1u << 9)) != 0);
    ASSERT_TRUE((sr & (1u << 4)) == 0);

    cleanup(mem, mmu);
}

// The 851 conditions test PSR bits B, L, S, A, W, I, G, C in pairs (set,
// clear); its PSAVE frame is idle unless a breakpoint is enabled; and the
// model setter strips transparent translation, which the 851 does not have.
TEST(test_68851_conditions_frames_and_model) {
    mmu_state_t *mmu = test_pmmu(0, 0);
    mmu->tt1 = 0x00FF8507u;
    mmu->tt0 = 0x40008507u;
    mmu_set_pmmu_model(mmu, MMU_PMMU_68851);
    ASSERT_EQ_INT((int)mmu->tt0, 0);
    ASSERT_EQ_INT((int)mmu->tt1, 0);

    mmu->mmusr = MMUSR_W | PSR851_G;
    for (unsigned c = 0; c < 16; c++) {
        bool set = (c >> 1) == 4 || (c >> 1) == 6; // W and G
        ASSERT_EQ_INT(mmu851_condition(mmu, c), (c & 1) ? !set : set);
    }

    uint32_t frame[MMU851_FRAME_MAX_LONGS];
    ASSERT_EQ_INT((int)mmu851_psave(mmu, frame), (int)MMU851_FRAME_IDLE_BYTES);
    ASSERT_EQ_INT((int)(frame[0] >> 16), 0xC020);
    ASSERT_EQ_INT((int)mmu851_frame_bytes(frame[0]), (int)MMU851_FRAME_IDLE_BYTES);
    ASSERT_EQ_INT((int)mmu851_frame_bytes(0x00000000u), 4);
    ASSERT_EQ_INT((int)mmu851_frame_bytes(0xC0280000u), (int)MMU851_FRAME_MID_BYTES);
    ASSERT_EQ_INT((int)mmu851_frame_bytes(0xC0300000u), 0);
    ASSERT_EQ_INT((int)mmu851_frame_bytes(0xA0200000u), 0);
    mmu->bac[7] = BAC851_BPE;
    ASSERT_EQ_INT((int)mmu851_psave(mmu, frame), (int)MMU851_FRAME_BKPT_BYTES);
    ASSERT_EQ_INT((int)(frame[0] >> 16), 0xC048);
    mmu_delete(mmu);
}

int main(void) {
    RUN(test_soa_identity_mapping);
    RUN(test_mmu_init_delete);
    RUN(test_tlb_invalidation);
    RUN(test_two_level_translation);
    RUN(test_short_table_descriptor_with_wp_bit);
    RUN(test_limit_field_bounds_index);
    RUN(test_early_termination_unaligned_frame);
    RUN(test_um_history_bits);
    RUN(test_invalid_descriptor_bus_error);
    RUN(test_transparent_translation);
    RUN(test_write_protection);
    RUN(test_supervisor_only_pages);
    RUN(test_24bit_soa_compatibility);
    RUN(test_debug_walk_trace);
    RUN(test_debug_map_sweep);
    RUN(test_degenerate_tc_invalid);
    RUN(test_host_claim_alias_fill);
    RUN(test_physical_read_bounds);
    RUN(test_translate_with_crp_leaves_crp_untouched);
    RUN(test_translate_with_crp_honours_write_protection);
    RUN(test_write_physical_is_all_or_nothing);
    RUN(test_transparent_translation_rw_qualifier);
    RUN(test_table_walk_empty_slot_times_out);
    RUN(test_device_page_planted_by_the_walk);
    RUN(test_68851_psr_layout);
    RUN(test_68851_conditions_frames_and_model);
    printf("[PASS] All MMU tests passed\n");
    return 0;
}
