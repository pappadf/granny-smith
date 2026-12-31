// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// 68K predecoded-executor unit tests (docs/internals/core/cpu/predecode.md,
// the cpu_predecode suite).  Hand-assembled programs in the harness's
// RAM, run through cpu_run_sprint with the predecoded executor enabled, and
// checked against the switch core where the answer is "the same timeline".

#include "cpu.h"
#include "cpu_internal.h"
#include "cpu_pd_ids.h"
#include "debug.h"
#include "harness.h"
#include "memory.h"
#include "predecode.h"
#include "scheduler.h"
#include "test_assert.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static test_context_t *CTX;
static cpu_t *CPU;

// === Helpers ================================================================

// Write big-endian words at addr (the guest path: lands through the code-
// page marks like a store from the program would).
static void emit(uint32_t addr, int n, ...) {
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n; i++) {
        uint16_t w = (uint16_t)va_arg(ap, int);
        memory_write_uint16(addr + 2u * (uint32_t)i, w);
    }
    va_end(ap);
}

// Reset the register file to a known state at pc, supervisor mode, SSP.
static void reset_cpu(uint32_t pc) {
    for (int i = 0; i < 8; i++) {
        cpu_set_dn(CPU, i, 0);
        cpu_set_an(CPU, i, 0);
    }
    cpu_set_an(CPU, 7, 0x3000);
    cpu_set_ssp(CPU, 0x3000);
    cpu_set_usp(CPU, 0x2F00);
    cpu_set_sr(CPU, 0x2700);
    cpu_set_pc(CPU, pc);
    CPU->instruction_pc = pc;
    CPU->ir = 0;
    CPU->ir_pc = 0;
    CPU->last_bus_error_pc = 0;
}

// Run n instructions in sprints of `budget`.
static void run(uint32_t n, uint32_t budget) {
    while (n > 0) {
        uint32_t b = n < budget ? n : budget;
        uint32_t left = b;
        cpu_run_sprint(CPU, &left);
        n -= b - left;
        if (left == b)
            break; // nothing retired (stopped)
    }
}

// The block for a RAM page, if the pool holds one (NULL otherwise).
static pd_block_t *block_of(uint32_t page) {
    uintptr_t base = g_supervisor_read[page];
    if (!base)
        return NULL;
    return predecode_lookup((uint8_t *)(base + (page << MEM_PAGE_SHIFT)), page << MEM_PAGE_SHIFT, PD_ARCH_68K);
}

// The POD part of cpu_t (everything before the pointers).
#define CPU_POD_SIZE offsetof(cpu_t, mmu)

// === Programs ===============================================================

// A mixed loop: ALU, memory stores, immediates, compare/branch, DBRA, LEA,
// JSR/LINK/UNLK/RTS, a stack push/pop, then a self-branch to park.
#define PROG_BASE 0x1000u
static void emit_program(void) {
    emit(0x1000, 5, 0x7000, 0x7205, 0x207C, 0x0000, 0x2000); // MOVEQ #0,D0; MOVEQ #5,D1; MOVEA.L #$2000,A0
    emit(0x100A, 1, 0x2248); // MOVEA.L A0,A1
    emit(0x100C, 2, 0xD081, 0x30C1); // loop: ADD.L D1,D0; MOVE.W D1,(A0)+
    emit(0x1010, 3, 0x0680, 0x0000, 0x0003); // ADDI.L #3,D0
    emit(0x1016, 3, 0xB081, 0x6602, 0x4E71); // CMP.L D1,D0; BNE.S skip; NOP
    emit(0x101C, 3, 0x4A80, 0x51C9, 0xFFEC); // skip: TST.L D0; DBRA D1,loop
    emit(0x1022, 3, 0x43E8, 0x0010, 0x2611); // LEA 16(A0),A1; MOVE.L (A1),D3
    emit(0x1028, 3, 0x4EB9, 0x0000, 0x1040); // JSR $1040
    emit(0x102E, 4, 0x2F00, 0x4EB9, 0x0000, 0x1040); // MOVE.L D0,-(SP); JSR $1040
    emit(0x1036, 2, 0x201F, 0x60FE); // MOVE.L (SP)+,D0; BRA.S self
    emit(0x1040, 4, 0x4E56, 0xFFF8, 0x282E, 0x0008); // sub: LINK A6,#-8; MOVE.L 8(A6),D4
    emit(0x1048, 3, 0xE288, 0x4E5E, 0x4E75); // LSR.L #1,D0; UNLK A6; RTS
}
#define PROG_INSTRUCTIONS 80

// === Tests ==================================================================

// The program computes the same registers on both executors, and the
// predecoded run actually used the cache.
TEST(test_basic_loop) {
    emit_program();
    predecode_set_enabled(false);
    reset_cpu(PROG_BASE);
    run(PROG_INSTRUCTIONS, 1000);
    uint32_t ref_d0 = cpu_get_dn(CPU, 0), ref_d3 = cpu_get_dn(CPU, 3), ref_d4 = cpu_get_dn(CPU, 4);
    uint32_t ref_pc = cpu_get_pc(CPU);
    ASSERT_EQ_INT(0x1038, (int)ref_pc); // parked

    predecode_set_enabled(true);
    predecode_reset();
    reset_cpu(PROG_BASE);
    run(PROG_INSTRUCTIONS, 1000);
    ASSERT_EQ_INT((int)ref_d0, (int)cpu_get_dn(CPU, 0));
    ASSERT_EQ_INT((int)ref_d3, (int)cpu_get_dn(CPU, 3));
    ASSERT_EQ_INT((int)ref_d4, (int)cpu_get_dn(CPU, 4));
    ASSERT_EQ_INT((int)ref_pc, (int)cpu_get_pc(CPU));
    ASSERT_TRUE(g_pd_blocks_live >= 1);
    ASSERT_TRUE(g_pd_stats.decodes > 10);
    predecode_set_enabled(false);
}

// Differential run: the whole POD cpu_t and the touched RAM are identical
// between the switch core (one sprint) and the predecoded core at every
// sprint length and elision level (§5.4 in miniature).
TEST(test_differential) {
    emit_program();
    predecode_set_enabled(false);
    reset_cpu(PROG_BASE);
    uint8_t ram_before[0x100];
    memory_debug_read_block(0x2000, ram_before, sizeof(ram_before));
    static const uint32_t counts[] = {1, 2, 3, 5, 7, 11, 13, 40, 79, 80};
    for (size_t ci = 0; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
        uint32_t n = counts[ci];
        // Reference: the switch core, in one sprint.
        predecode_set_enabled(false);
        reset_cpu(PROG_BASE);
        run(n, 1000);
        uint8_t ref[CPU_POD_SIZE];
        memcpy(ref, CPU, CPU_POD_SIZE);
        uint8_t ref_ram[0x100], ref_stack[0x100];
        memory_debug_read_block(0x2000, ref_ram, sizeof(ref_ram));
        memory_debug_read_block(0x2F00, ref_stack, sizeof(ref_stack));
        for (int level = 0; level <= 2; level++) {
            static const uint32_t budgets[] = {1, 2, 3, 4, 5, 8, 1000};
            for (size_t bi = 0; bi < sizeof(budgets) / sizeof(budgets[0]); bi++) {
                predecode_set_elide(level);
                predecode_set_enabled(true);
                predecode_reset();
                reset_cpu(PROG_BASE);
                run(n, budgets[bi]);
                if (memcmp(ref, CPU, CPU_POD_SIZE) != 0) {
                    fprintf(stderr, "cpu_t differs: n=%u level=%d budget=%u\n", n, level, budgets[bi]);
                    const uint32_t *a = (const uint32_t *)ref, *b = (const uint32_t *)CPU;
                    for (size_t i = 0; i < CPU_POD_SIZE / 4; i++)
                        if (a[i] != b[i])
                            fprintf(stderr, "  word %zu (byte %zu): ref %08X pd %08X\n", i, i * 4, a[i], b[i]);
                    ASSERT_TRUE(!"predecoded cpu_t differs from the switch core");
                }
                uint8_t got[0x100];
                memory_debug_read_block(0x2000, got, sizeof(got));
                ASSERT_TRUE(memcmp(ref_ram, got, sizeof(got)) == 0);
                memory_debug_read_block(0x2F00, got, sizeof(got));
                ASSERT_TRUE(memcmp(ref_stack, got, sizeof(got)) == 0);
                predecode_set_enabled(false);
            }
        }
    }
    predecode_set_elide(0);
    predecode_set_enabled(false);
}

// ASL Dx,Dy with a count at or past the operand width (Dx & 63 reaches 63):
// the result is 0, V is set exactly when any bit of the operand was set (the
// MSB changed on the way out), C and X are the last bit shifted out.  Both
// executors compute V with one macro (UPDATE_V_ASL), whose shift counts are
// masked to the width: the predecoded handler once shifted by the raw count
// and by a negative (width - count - 1), which is undefined.
TEST(test_asl_count_past_width) {
    static const uint16_t ops[3] = {0xE320, 0xE360, 0xE3A0}; // ASL.B/W/L D1,D0
    static const int widths[3] = {8, 16, 32};
    static const uint32_t data[] = {0, 1, 0x80, 0x8000, 0x80000000u, 0xFFFFFFFFu, 0x40, 0x55555555u};
    static const uint32_t counts[] = {7, 8, 9, 15, 16, 17, 31, 32, 33, 63};
    for (int sz = 0; sz < 3; sz++) {
        emit(0x1000, 3, 0x4E71, ops[sz], 0x60FE); // NOP; ASL D1,D0; BRA.S self
        uint32_t mask = widths[sz] == 32 ? 0xFFFFFFFFu : (1u << widths[sz]) - 1;
        for (size_t di = 0; di < sizeof(data) / sizeof(data[0]); di++) {
            for (size_t ci = 0; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
                uint32_t c = counts[ci];
                if ((int)c < widths[sz])
                    continue;
                uint32_t d = data[di] | 0x12345600u; // the bits above the operand must survive
                uint32_t ref_d0 = 0, ref_sr = 0;
                for (int pd = 0; pd <= 1; pd++) {
                    predecode_set_enabled(pd != 0);
                    predecode_reset();
                    reset_cpu(0x1000);
                    cpu_set_dn(CPU, 0, widths[sz] == 32 ? data[di] : d);
                    cpu_set_dn(CPU, 1, c);
                    run(2, 1000);
                    uint32_t d0 = cpu_get_dn(CPU, 0);
                    uint32_t sr = cpu_get_sr(CPU) & 0x1F;
                    uint32_t op = (widths[sz] == 32 ? data[di] : d) & mask;
                    // Expected: result 0, Z set, V = operand non-zero, C = X = bit 0 when
                    // the count equals the width (the last bit out), else 0.
                    uint32_t cx = ((int)c == widths[sz]) ? (op & 1) : 0;
                    uint32_t want_sr = 0x04 | (op ? 0x02 : 0) | (cx ? 0x11 : 0);
                    ASSERT_EQ_INT((int)want_sr, (int)sr);
                    ASSERT_EQ_INT(0, (int)(d0 & mask));
                    if (pd == 0) {
                        ref_d0 = d0, ref_sr = sr;
                    } else {
                        ASSERT_EQ_INT((int)ref_d0, (int)d0);
                        ASSERT_EQ_INT((int)ref_sr, (int)sr);
                    }
                }
            }
        }
    }
    predecode_set_enabled(false);
}

// A store through the guest path into cached code takes effect at the next
// execution (invalidation), including when the program patches itself.
TEST(test_self_modifying) {
    predecode_set_enabled(true);
    predecode_reset();
    emit(0x4000, 4, 0x7001, 0x4E71, 0x4E71, 0x60F8); // MOVEQ #1,D0; NOP; NOP; BRA.S $4000
    reset_cpu(0x4000);
    run(20, 20);
    ASSERT_EQ_INT(1, (int)cpu_get_dn(CPU, 0));
    uint64_t inv0 = g_pd_stats.invalidations;
    emit(0x4000, 1, 0x7002); // patch: MOVEQ #2,D0
    ASSERT_TRUE(g_pd_stats.invalidations > inv0);
    run(20, 20);
    ASSERT_EQ_INT(2, (int)cpu_get_dn(CPU, 0));

    // The program patches its own first instruction, then jumps back to it.
    emit(0x4100, 1, 0x7001); // MOVEQ #1,D0
    emit(0x4102, 4, 0x33FC, 0x7002, 0x0000, 0x4100); // MOVE.W #$7002,$4100.L
    emit(0x410A, 3, 0x4EF9, 0x0000, 0x4100); // JMP $4100.L
    reset_cpu(0x4100);
    run(6, 6);
    ASSERT_EQ_INT(2, (int)cpu_get_dn(CPU, 0));
    ASSERT_TRUE(g_mem_code_write_count > 0);
    predecode_set_enabled(false);
}

// The look-back rule: a store resets the entries covering it and the
// eleven before, not the twelfth.
TEST(test_invalidate_lookback) {
    predecode_set_enabled(true);
    predecode_reset();
    // 32 NOPs then a self-branch at $5040.
    for (uint32_t i = 0; i < 32; i++)
        emit(0x5000 + 2 * i, 1, 0x4E71);
    emit(0x5040, 1, 0x60FE);
    reset_cpu(0x5000);
    run(40, 40);
    pd_block_t *blk = block_of(5);
    ASSERT_TRUE(blk != NULL);
    for (uint32_t i = 0; i < 33; i++)
        ASSERT_TRUE(blk->e[i].id != PD_UNDECODED);
    emit(0x5030, 1, 0x4E71); // word index 24: rewrite (same value)
    ASSERT_EQ_INT(PD_UNDECODED, blk->e[24].id);
    ASSERT_EQ_INT(PD_UNDECODED, blk->e[24 - 11].id);
    ASSERT_TRUE(blk->e[24 - 12].id != PD_UNDECODED);
    ASSERT_TRUE(blk->e[25].id != PD_UNDECODED);
    predecode_set_enabled(false);
}

// A host-side writer (DMA, debug poke) that reports through
// memory_host_written is honoured too.
TEST(test_host_written) {
    predecode_set_enabled(true);
    predecode_reset();
    emit(0x6000, 2, 0x7003, 0x60FC); // MOVEQ #3,D0; BRA.S $6000
    reset_cpu(0x6000);
    run(10, 10);
    ASSERT_EQ_INT(3, (int)cpu_get_dn(CPU, 0));
    uint8_t *host = MEM_ENTRY_HOST(g_supervisor_read[6], 0x6000);
    uint8_t patch[2] = {0x70, 0x04}; // MOVEQ #4,D0
    memory_host_written(host, 2);
    memcpy(host, patch, 2);
    run(10, 10);
    ASSERT_EQ_INT(4, (int)cpu_get_dn(CPU, 0));
    // The debug poke path reports on its own.
    ASSERT_TRUE(memory_debug_write_uint16(0x6000, 0x7005));
    run(10, 10);
    ASSERT_EQ_INT(5, (int)cpu_get_dn(CPU, 0));
    predecode_set_enabled(false);
}

// An instruction straddling the page boundary is a generic (T2) entry and
// executes correctly through the memory system.
TEST(test_cross_page) {
    predecode_set_enabled(true);
    predecode_reset();
    emit(0x1FFC, 3, 0x203C, 0x1122, 0x3344); // MOVE.L #$11223344,D0 (ext words in the next page)
    emit(0x2002, 2, 0x4E71, 0x60FE); // NOP; BRA.S self
    reset_cpu(0x1FFC);
    run(2, 2);
    ASSERT_EQ_INT((int)0x11223344, (int)cpu_get_dn(CPU, 0));
    ASSERT_EQ_INT(0x2004, (int)cpu_get_pc(CPU));
    // The entry is generic: PD_CROSS, or the leaf's T1 id (whose body
    // fetches its extension words through memory exactly as the switch
    // core does) — never a specialized id, which would need the words.
    pd_block_t *blk = block_of(1);
    ASSERT_TRUE(blk != NULL);
    uint16_t id = blk->e[(0x1FFC & MEM_PAGE_MASK) >> 1].id;
    ASSERT_TRUE(id != PD_UNDECODED && id < T1_END);
    predecode_set_enabled(false);
}

// Entering an instruction's middle decodes from that word (a jump into an
// immediate that happens to be two NOPs).
TEST(test_mid_instruction_entry) {
    predecode_set_enabled(true);
    predecode_reset();
    emit(0x5200, 3, 0x203C, 0x4E71, 0x4E71); // MOVE.L #$4E714E71,D0
    emit(0x5206, 2, 0x7207, 0x60FE); // MOVEQ #7,D1; BRA.S self
    reset_cpu(0x5200);
    run(1, 1); // the MOVE decodes at $5200
    ASSERT_EQ_INT((int)0x4E714E71, (int)cpu_get_dn(CPU, 0));
    cpu_set_pc(CPU, 0x5202); // jump into the immediate
    run(3, 3);
    ASSERT_EQ_INT(7, (int)cpu_get_dn(CPU, 1));
    ASSERT_EQ_INT(0x5208, (int)cpu_get_pc(CPU));
    predecode_set_enabled(false);
}

// A logpointed page never gets a block; it does once the logpoint is gone.
TEST(test_logpoint_page) {
    predecode_set_enabled(true);
    predecode_reset();
    emit(0x8000, 2, 0x7009, 0x60FC); // MOVEQ #9,D0; BRA.S self
    memory_logpoint_install(8, 8);
    reset_cpu(0x8000);
    uint64_t allocs0 = g_pd_stats.allocs;
    run(10, 10);
    ASSERT_EQ_INT(9, (int)cpu_get_dn(CPU, 0));
    ASSERT_TRUE(g_pd_stats.allocs == allocs0);
    memory_logpoint_uninstall(8, 8);
    run(10, 10);
    ASSERT_TRUE(g_pd_stats.allocs == allocs0 + 1);
    predecode_set_enabled(false);
}

// Pool pressure: more code pages than blocks evicts round-robin and the
// program still computes the right answer.
TEST(test_eviction) {
    predecode_set_enabled(true);
    predecode_set_pool_cap(4);
    predecode_reset();
    // Eight pages: MOVEQ #k,D0; ADD.L D0,D1; JMP next; the last parks.
    for (uint32_t k = 0; k < 8; k++) {
        uint32_t base = 0x10000 + k * 0x1000;
        emit(base, 2, 0x7000 | (k + 1), 0xD280);
        if (k < 7)
            emit(base + 4, 3, 0x4EF9, (uint16_t)((base + 0x1000) >> 16), (uint16_t)(base + 0x1000));
        else
            emit(base + 4, 1, 0x60FE);
    }
    reset_cpu(0x10000);
    run(30, 30);
    ASSERT_EQ_INT(36, (int)cpu_get_dn(CPU, 1));
    ASSERT_TRUE(g_pd_stats.evictions >= 4);
    ASSERT_TRUE(g_pd_blocks_live <= 4);
    predecode_set_pool_cap(2048);
    predecode_set_enabled(false);
}

// Thrash demotion: a page that keeps storing into itself is released to the
// generic tier after the limit and keeps computing correctly.
TEST(test_demotion) {
    predecode_set_enabled(true);
    predecode_set_thrash(4, 100000, 2);
    predecode_reset();
    emit(0x7000, 2, 0x7000, 0x5280); // MOVEQ #0,D0; loop: ADDQ.L #1,D0
    emit(0x7004, 3, 0x33C0, 0x0000, 0x7800); // MOVE.W D0,$7800.L (same page)
    emit(0x700A, 2, 0x0C40, 0x0014); // CMPI.W #20,D0
    emit(0x700E, 2, 0x66F2, 0x60FE); // BNE.S loop; BRA.S self
    reset_cpu(0x7000);
    run(120, 10);
    ASSERT_EQ_INT(20, (int)cpu_get_dn(CPU, 0));
    ASSERT_EQ_INT(20, memory_read_uint16(0x7800));
    ASSERT_TRUE(g_pd_stats.demotions >= 1);
    predecode_set_thrash(32, 4096, 65536);
    predecode_set_enabled(false);
}

// A page that was never demoted gets a block however far the lookup clock
// has run: past 2^31 lookups a 32-bit wrapping compare against the zero
// stamp read every fresh page as "held".
TEST(test_lookup_clock_past_2_31) {
    predecode_set_enabled(true);
    predecode_reset();
    emit(0x7000, 2, 0x7000, 0x60FE); // MOVEQ #0,D0; BRA.S self
    g_pd_stats.lookups = 0x80000001ull;
    uint64_t held = g_pd_stats.lookup_held;
    ASSERT_TRUE(block_of(0x7000 >> MEM_PAGE_SHIFT) != NULL);
    ASSERT_EQ_INT((int)held, (int)g_pd_stats.lookup_held);
    emit(0x9000, 2, 0x7000, 0x60FE);
    g_pd_stats.lookups = 0xFFFFFFF0ull;
    ASSERT_TRUE(block_of(0x9000 >> MEM_PAGE_SHIFT) != NULL);
    predecode_set_enabled(false);
}

// A one-word instruction in a page's last slot falls through to the next
// page: the sentinel entry past the last slot hands over to the next block
// (an entry decoded there would index the raw shadow out of bounds).
TEST(test_page_end) {
    predecode_set_enabled(true);
    predecode_reset();
    emit(0x1FFC, 2, 0x4E71, 0x4E71); // NOP; NOP (the last word of page 1)
    emit(0x2000, 2, 0x7005, 0x60FE); // MOVEQ #5,D0; BRA.S self
    reset_cpu(0x1FFC);
    run(3, 3);
    ASSERT_EQ_INT(5, (int)cpu_get_dn(CPU, 0));
    ASSERT_EQ_INT(0x2002, (int)cpu_get_pc(CPU));
    pd_block_t *blk = block_of(1);
    ASSERT_TRUE(blk != NULL);
    ASSERT_EQ_INT(PD_PAGE_END, blk->e[PD_ENTRIES_68K].id);
    ASSERT_TRUE(block_of(2) != NULL);
    // On the 68000 that instruction takes the generic tier, which latches the
    // instruction register: the next page's fetch may fault, and the frame
    // then holds this opcode.
    bool latches = CPU->cpu_model == CPU_MODEL_68000;
    if (latches)
        ASSERT_EQ_INT(PD_CROSS, blk->e[PD_ENTRIES_68K - 1].id);
    // So does a longer one that ends exactly at the page end.
    emit(0x1FFC, 2, 0x0240, 0x0001); // ANDI.W #1,D0
    reset_cpu(0x1FFC);
    run(5, 5);
    ASSERT_EQ_INT(5, (int)cpu_get_dn(CPU, 0));
    ASSERT_EQ_INT(latches, blk->e[PD_ENTRIES_68K - 2].id == PD_CROSS);
    predecode_set_enabled(false);
}

// A new memory map (checkpoint restore, machine boot) invalidates the pool.
TEST(test_generation_reset) {
    predecode_set_enabled(true);
    predecode_reset();
    emit(0x9000, 2, 0x7001, 0x60FC);
    reset_cpu(0x9000);
    run(4, 4);
    ASSERT_TRUE(g_pd_blocks_live >= 1);
    g_mem_map_generation++; // what memory_map_init does
    run(4, 4);
    ASSERT_EQ_INT(1, (int)g_pd_stats.allocs); // reset, then one fresh block
    predecode_set_enabled(false);
}

// === Benchmark (PD_BENCH=1: not a test; prints interpreter-loop MIPS) =======

#include <time.h>

// === Probed sprints (the debugger's instruments) ===

extern int (*stub_debug_probe)(void); // stub_debugger.c
extern bool (*stub_debug_site)(uint32_t pc);

// The one or two sites, and what each probe there saw
#define PROBES_MAX 64
static uint32_t s_site[2];
static uint32_t s_nprobes;
static struct {
    uint32_t pc, sr, d[8], a[8];
} s_probes[PROBES_MAX], s_want[PROBES_MAX];
static uint32_t s_stop_at; // the probe that stops, counted from 1 (0: none)
static uint32_t s_add_site; // a site the first probe adds (0: none)

static bool site_picked(uint32_t pc) {
    return pc == s_site[0] || pc == s_site[1];
}

static int record_probe(void) {
    if (s_nprobes < PROBES_MAX) {
        s_probes[s_nprobes].pc = cpu_get_pc(CPU);
        s_probes[s_nprobes].sr = cpu_get_sr(CPU);
        memcpy(s_probes[s_nprobes].d, CPU->d, sizeof(CPU->d));
        memcpy(s_probes[s_nprobes].a, CPU->a, sizeof(CPU->a));
    }
    s_nprobes++;
    if (s_add_site) {
        s_site[1] = s_add_site;
        s_add_site = 0;
        predecode_site_added(s_site[1]);
    }
    return s_nprobes == s_stop_at;
}

// Arm probes at `a` (and `b`, unless 0)
static void sites_arm(uint32_t a, uint32_t b) {
    s_site[0] = a;
    s_site[1] = b ? b : a;
    s_nprobes = 0;
    s_stop_at = 0;
    s_add_site = 0;
    stub_debug_probe = record_probe;
    stub_debug_site = site_picked;
    g_debug_sites = true;
    predecode_sites_changed();
}

static void sites_disarm(void) {
    g_debug_sites = false;
    stub_debug_probe = NULL;
    stub_debug_site = NULL;
    predecode_sites_changed();
}

// One probed sprint, as the scheduler runs it but for the probe after it
static uint32_t probed_sprint(uint32_t slots) {
    g_sprint_io.unrun_slots = 0;
    predecode_probe_start(cpu_get_pc(CPU));
    cpu_run_sprint(CPU, &slots);
    ASSERT_EQ_INT(0, (int)slots);
    return predecode_probe_finish(cpu_get_pc(CPU));
}

// A probe at any one instruction sees, each time it runs and before it does,
// the state the switch core has there -- the condition codes included, which
// the predecoded core does not keep for the next instruction to overwrite --
// and the sprint around it is the one it would have been.  With and without
// the pool.
TEST(test_probe_state) {
    emit_program();
    for (uint32_t site = 0x1000; site < 0x1050; site += 2) {
        for (int pool = 0; pool <= 1; pool++) {
            uint32_t want = 0;
            predecode_set_enabled(false);
            reset_cpu(PROG_BASE);
            for (int i = 0; i < PROG_INSTRUCTIONS; i++) {
                if (i > 0 && cpu_get_pc(CPU) == site && want < PROBES_MAX) {
                    s_want[want].pc = site;
                    s_want[want].sr = cpu_get_sr(CPU);
                    memcpy(s_want[want].d, CPU->d, sizeof(CPU->d));
                    memcpy(s_want[want].a, CPU->a, sizeof(CPU->a));
                    want++;
                }
                run(1, 1);
            }
            uint8_t ref[CPU_POD_SIZE];
            memcpy(ref, CPU, CPU_POD_SIZE);

            predecode_set_elide(2);
            predecode_set_enabled(pool != 0);
            predecode_reset();
            sites_arm(site, 0);
            reset_cpu(PROG_BASE);
            ASSERT_EQ_INT(SCHED_PROBE_DUE, (int)probed_sprint(PROG_INSTRUCTIONS));
            sites_disarm();
            ASSERT_EQ_INT((int)want, (int)s_nprobes);
            uint32_t n = want < PROBES_MAX ? want : PROBES_MAX;
            ASSERT_TRUE(memcmp(s_want, s_probes, n * sizeof(s_probes[0])) == 0);
            ASSERT_TRUE(memcmp(ref, CPU, CPU_POD_SIZE) == 0);
            // Only the instructions at the site took the generic tier for it;
            // on the 68000 also those that may lead to it (two in a loop of six)
            uint32_t most = CPU->cpu_model == CPU_MODEL_68000 ? want + 12 : want;
            ASSERT_TRUE(!pool || g_pd_stats.generic_steps <= most + 4);
        }
    }
    predecode_set_elide(0);
    predecode_set_enabled(false);
}

// A stop at a breakpoint leaves the state the switch core has there, down to
// the 68000's instruction register.  (`instruction_pc` alone differs: a
// probe moves it to the instruction it stops in front of.)
TEST(test_probe_stop_state) {
    emit_program();
    for (uint32_t site = 0x1002; site < 0x1050; site += 2) {
        predecode_set_enabled(false);
        reset_cpu(PROG_BASE);
        int n = 0;
        do
            run(1, 1);
        while (++n < PROG_INSTRUCTIONS && cpu_get_pc(CPU) != site);
        if (n == PROG_INSTRUCTIONS)
            continue; // no instruction there
        uint32_t ref_ipc = CPU->instruction_pc;
        uint8_t ref[CPU_POD_SIZE];
        memcpy(ref, CPU, CPU_POD_SIZE);
        for (int level = 0; level <= 2; level++) {
            predecode_set_elide(level);
            predecode_set_enabled(true);
            predecode_reset();
            sites_arm(site, 0);
            s_stop_at = 1;
            reset_cpu(PROG_BASE);
            ASSERT_EQ_INT(SCHED_PROBE_STOP, (int)probed_sprint(PROG_INSTRUCTIONS));
            sites_disarm();
            ASSERT_EQ_INT(n, PROG_INSTRUCTIONS - (int)g_sprint_io.unrun_slots);
            CPU->instruction_pc = ref_ipc;
            ASSERT_TRUE(memcmp(ref, CPU, CPU_POD_SIZE) == 0);
        }
    }
    g_sprint_io.unrun_slots = 0;
    predecode_set_elide(0);
    predecode_set_enabled(false);
}

// === Slow accesses ===

// A device page whose registers, by address bits 2-3, just answer, end the
// sprint, or raise a bus error.
#define DEV_BASE 0x600000u
static uint32_t s_dev_value; // what a read returns, truncated
static uint32_t s_dev_log; // a hash of the accesses

static void dev_access(uint32_t addr, uint32_t value, bool write) {
    s_dev_log = ((s_dev_log * 31 + addr) * 31 + value) * 2 + write;
    switch (addr >> 2 & 3) {
    case 1:
        memory_end_sprint(g_bus_error_instr_ptr);
        break;
    case 2:
        memory_signal_bus_error(DEV_BASE + (addr & 0xFFF), write);
        break;
    }
}
static uint8_t dev_read8(void *dev, uint32_t addr) {
    (void)dev;
    dev_access(addr, 0, false);
    return (uint8_t)s_dev_value;
}
static uint16_t dev_read16(void *dev, uint32_t addr) {
    (void)dev;
    dev_access(addr, 0, false);
    return (uint16_t)s_dev_value;
}
static uint32_t dev_read32(void *dev, uint32_t addr) {
    (void)dev;
    dev_access(addr, 0, false);
    return s_dev_value;
}
static void dev_write8(void *dev, uint32_t addr, uint8_t v) {
    (void)dev;
    dev_access(addr, v, true);
}
static void dev_write16(void *dev, uint32_t addr, uint16_t v) {
    (void)dev;
    dev_access(addr, v, true);
}
static void dev_write32(void *dev, uint32_t addr, uint32_t v) {
    (void)dev;
    dev_access(addr, v, true);
}
static const memory_interface_t s_dev = {
    .read_uint8 = dev_read8,
    .read_uint16 = dev_read16,
    .read_uint32 = dev_read32,
    .write_uint8 = dev_write8,
    .write_uint16 = dev_write16,
    .write_uint32 = dev_write32,
};

// An instruction whose access leaves the fast path -- at a device, one that
// ends the sprint there, one that faults, an odd address, or its own
// successor's code -- in front of an instruction that would let its flags be
// elided, and in front of a branch it fuses with.  State, slots left and
// device accesses are the switch core's.  The compiler matters here: the
// cpu_predecode_o2 suite runs this file optimized.
TEST(test_slow_access) {
    static const struct {
        int n; // words
        uint16_t w[2];
    } ops[] = {
        {1, {0x1618}        }, // MOVE.B (A0)+,D3
        {1, {0x3610}        }, // MOVE.W (A0),D3
        {1, {0x2620}        }, // MOVE.L -(A0),D3
        {1, {0x1080}        }, // MOVE.B D0,(A0)
        {1, {0x3100}        }, // MOVE.W D0,-(A0)
        {1, {0x20C0}        }, // MOVE.L D0,(A0)+
        {1, {0x32D8}        }, // MOVE.W (A0)+,(A1)+
        {1, {0x20D9}        }, // MOVE.L (A1)+,(A0)+
        {1, {0x4210}        }, // CLR.B (A0)
        {1, {0x4298}        }, // CLR.L (A0)+
        {1, {0xB050}        }, // CMP.W (A0),D0
        {1, {0xB4D0}        }, // CMPA.W (A0),A2
        {1, {0x4A98}        }, // TST.L (A0)+
        {1, {0xC090}        }, // AND.L (A0),D0
        {2, {0x0C58, 0x0001}}, // CMPI.W #1,(A0)+
        {1, {0x5350}        }, // SUBQ.W #1,(A0)
        {1, {0x5258}        }, // ADDQ.W #1,(A0)+
        {1, {0xD190}        }, // ADD.L D0,(A0)
    };
    static const uint32_t data[] = {0, 1, 0x80808080u};
    // Below: the four kinds of register, an odd address, the next instruction
    static const uint32_t where[] = {DEV_BASE + 0x40, DEV_BASE + 0x44, DEV_BASE + 0x48, 0x2001, 0};
    emit(0x5000, 1, 0x60FE); // the bus and address error handler: BRA.S self
    for (uint32_t v = 8; v <= 12; v += 4)
        memory_write_uint32(v, 0x5000);
    predecode_set_thrash_ratio(0); // (code stores would demote the page)
    for (size_t oi = 0; oi < sizeof(ops) / sizeof(ops[0]); oi++) {
        for (int branch = 0; branch < 2; branch++) {
            uint32_t next = 0x1300u + 2u * (uint32_t)ops[oi].n;
            for (size_t ai = 0; ai < sizeof(where) / sizeof(where[0]); ai++) {
                for (size_t di = 0; di < sizeof(data) / sizeof(data[0]); di++) {
                    for (uint32_t n = 1; n <= 6; n++) {
                        uint8_t ref[CPU_POD_SIZE], ref_ram[16], got[16];
                        uint32_t ref_left = 0, ref_log = 0;
                        for (int level = -1; level <= 2; level++) { // -1: the switch core
                            predecode_set_elide(level < 0 ? 0 : level);
                            predecode_set_enabled(level >= 0);
                            predecode_reset();
                            for (int i = 0; i < ops[oi].n; i++)
                                emit(0x1300u + 2u * (uint32_t)i, 1, ops[oi].w[i]);
                            // BNE.S +4 or MOVEQ #0,D4; then ADDQ.L #1,D5; BRA self; ADDQ.L #2,D6; BRA self
                            emit(next, 5, branch ? 0x6604 : 0x7800, 0x5285, 0x60FE, 0x5486, 0x60FE);
                            for (uint32_t a = 0x1FF8; a < 0x2008; a += 4)
                                memory_write_uint32(a, data[di]);
                            // Decode the code first, away from the slow access
                            reset_cpu(0x1300);
                            cpu_set_an(CPU, 0, 0x2000);
                            cpu_set_an(CPU, 1, 0x2000);
                            run(8, 8);
                            for (uint32_t a = 0x1FF8; a < 0x2008; a += 4)
                                memory_write_uint32(a, data[di]);
                            s_dev_value = data[di];
                            s_dev_log = 0;
                            g_sprint_io.unrun_slots = 0;
                            reset_cpu(0x1300);
                            cpu_set_sr(CPU, 0x271B); // not what a zero sets
                            cpu_set_dn(CPU, 0, data[di]);
                            cpu_set_an(CPU, 0, where[ai] ? where[ai] : next);
                            cpu_set_an(CPU, 1, 0x2000);
                            uint32_t left = n;
                            cpu_run_sprint(CPU, &left);
                            left += g_sprint_io.unrun_slots;
                            memory_debug_read_block(0x1FF8, got, sizeof(got));
                            if (level < 0) {
                                memcpy(ref, CPU, CPU_POD_SIZE);
                                memcpy(ref_ram, got, sizeof(got));
                                ref_left = left;
                                ref_log = s_dev_log;
                                continue;
                            }
                            if (memcmp(ref, CPU, CPU_POD_SIZE) != 0)
                                fprintf(stderr, "cpu_t differs: op=%04X branch=%d a0=%X data=%X n=%u level=%d\n",
                                        ops[oi].w[0], branch, where[ai], data[di], n, level);
                            ASSERT_TRUE(memcmp(ref, CPU, CPU_POD_SIZE) == 0);
                            ASSERT_TRUE(memcmp(ref_ram, got, sizeof(got)) == 0);
                            ASSERT_EQ_INT((int)ref_left, (int)left);
                            ASSERT_EQ_INT((int)ref_log, (int)s_dev_log);
                        }
                    }
                }
            }
        }
    }
    g_sprint_io.unrun_slots = 0;
    predecode_set_thrash_ratio(64);
    predecode_set_elide(0);
    predecode_set_enabled(false);
}

// A flag setter and the BEQ/BNE behind it fuse into one handler (elision
// levels 1 and 2).  Every fusing family, both branch senses and sizes, with
// the condition true and false, leaves the switch core's state at every
// sprint length; the branch stays its own entry, for a jump straight to it.
TEST(test_fused_branch) {
    static const struct {
        int n; // words
        uint16_t w[4];
        uint16_t id; // the fused family's first id
        uint16_t last;
    } setters[] = {
#define F(fam) PDF_FUSED_##fam, PDF_FUSED_##fam##_END
        {1, {0xB001},                 F(CMP_B_EA_DN)}, // CMP.B D1,D0
        {1, {0xB050},                 F(CMP_W_EA_DN)}, // CMP.W (A0),D0
        {1, {0xB098},                 F(CMP_L_EA_DN)}, // CMP.L (A0)+,D0
        {1, {0xB2C0},                 F(CMPA_W)     }, // CMPA.W D0,A1
        {1, {0xB1C1},                 F(CMPA_L)     }, // CMPA.L D1,A0
        {1, {0x4A20},                 F(TST_B)      }, // TST.B -(A0)
        {2, {0x4A68, 0x0002},         F(TST_W)      }, // TST.W 2(A0)
        {3, {0x4AB9, 0x0000, 0x2000}, F(TST_L)      }, // TST.L $2000.L
        {2, {0xC07C, 0x0001},         F(AND_W_EA_DN)}, // AND.W #1,D0
        {1, {0xC081},                 F(AND_L_EA_DN)}, // AND.L D1,D0
        {1, {0x1410},                 F(MOVE_B_D)   }, // MOVE.B (A0),D2
        {2, {0x3428, 0x0002},         F(MOVE_W_D)   }, // MOVE.W 2(A0),D2
        {1, {0x2400},                 F(MOVE_L_D)   }, // MOVE.L D0,D2
        {2, {0x0C00, 0x0001},         F(CMPI_B)     }, // CMPI.B #1,D0
        {2, {0x0C50, 0x0001},         F(CMPI_W)     }, // CMPI.W #1,(A0)
        {3, {0x0C90, 0x0000, 0x0001}, F(CMPI_L)     }, // CMPI.L #1,(A0)
        {1, {0x5350},                 F(SUBQ_W)     }, // SUBQ.W #1,(A0)
        {1, {0x5380},                 F(SUBQ_L)     }, // SUBQ.L #1,D0
        {1, {0x5240},                 F(ADDQ_W)     }, // ADDQ.W #1,D0
#undef F
    };
    static const uint32_t data[] = {0, 1, 0x00010001, 0xFFFFFFFFu, 0x00000100};
    for (size_t si = 0; si < sizeof(setters) / sizeof(setters[0]); si++) {
        for (int form = 0; form < 4; form++) { // BNE.B, BEQ.B, BNE.W, BEQ.W
            uint32_t bcc = 0x1100u + 2u * (uint32_t)setters[si].n;
            for (int i = 0; i < setters[si].n; i++)
                emit(0x1100u + 2u * (uint32_t)i, 1, setters[si].w[i]);
            uint32_t after = bcc + (form < 2 ? 2 : 4);
            if (form < 2)
                emit(bcc, 1, form ? 0x6704 : 0x6604);
            else
                emit(bcc, 2, form == 3 ? 0x6700 : 0x6600, 0x0006);
            emit(after, 4, 0x5283, 0x60FE, 0x5484, 0x60FE); // ADDQ.L #1,D3; BRA self; ADDQ.L #2,D4; BRA self
            for (size_t di = 0; di < sizeof(data) / sizeof(data[0]); di++) {
                for (uint32_t n = 1; n <= 6; n++) {
                    uint8_t ref[CPU_POD_SIZE], ref_ram[16], got[16];
                    for (int level = -1; level <= 2; level++) { // -1: the switch core
                        predecode_set_elide(level < 0 ? 0 : level);
                        predecode_set_enabled(level >= 0);
                        predecode_reset();
                        for (uint32_t a = 0x1FF8; a < 0x2008; a += 4)
                            memory_write_uint32(a, data[di]);
                        reset_cpu(0x1100);
                        cpu_set_dn(CPU, 0, data[di]);
                        cpu_set_dn(CPU, 1, 1);
                        cpu_set_an(CPU, 0, 0x2000);
                        cpu_set_an(CPU, 1, (uint32_t)(int32_t)(int16_t)data[di] ^ (di & 1) << 16); // for CMPA.W
                        run(n, 1000);
                        memory_debug_read_block(0x1FF8, got, sizeof(got));
                        if (level < 0) {
                            memcpy(ref, CPU, CPU_POD_SIZE);
                            memcpy(ref_ram, got, sizeof(got));
                            continue;
                        }
                        ASSERT_TRUE(memcmp(ref, CPU, CPU_POD_SIZE) == 0);
                        ASSERT_TRUE(memcmp(ref_ram, got, sizeof(got)) == 0);
                        uint16_t id = block_of(1)->e[0x80].id;
                        bool fused = id >= setters[si].id && id <= setters[si].last;
                        ASSERT_EQ_INT(level > 0, fused);
                        if (fused)
                            ASSERT_EQ_INT(form & 1, (id - setters[si].id) & 1);
                    }
                }
            }
        }
    }
    predecode_set_elide(0);
    predecode_set_enabled(false);
}

// A fused pair follows its branch: a store into the branch splits or
// re-senses the pair, and a debugger site on the branch keeps it separate.
TEST(test_fused_branch_changes) {
    predecode_set_elide(2);
    predecode_set_enabled(true);
    predecode_reset();
    emit(0x1200, 4, 0x4A80, 0x6702, 0x7001, 0x60FE); // TST.L D0; BEQ.S +2; MOVEQ #1,D0; BRA.S self
    reset_cpu(0x1200);
    run(10, 10);
    ASSERT_EQ_INT(0, (int)cpu_get_dn(CPU, 0)); // taken
    pd_block_t *blk = block_of(1);
    ASSERT_EQ_INT(PDF_FUSED_TST_L + 1, blk->e[0x100].id);
    ASSERT_EQ_INT(1, (int)g_pd_stats.fused);
    emit(0x1202, 1, 0x6602); // BNE.S
    ASSERT_EQ_INT(PD_UNDECODED, blk->e[0x100].id);
    reset_cpu(0x1200);
    run(10, 10);
    ASSERT_EQ_INT(1, (int)cpu_get_dn(CPU, 0)); // not taken
    ASSERT_EQ_INT(PDF_FUSED_TST_L, blk->e[0x100].id);
    emit(0x1202, 1, 0x4E71); // NOP
    reset_cpu(0x1200);
    run(10, 10);
    ASSERT_EQ_INT(PDF_TST_L, blk->e[0x100].id);

    emit(0x1202, 1, 0x6702); // BEQ.S again, with a site on it
    sites_arm(0x1202, 0);
    reset_cpu(0x1200);
    probed_sprint(10);
    sites_disarm();
    ASSERT_EQ_INT(1, (int)s_nprobes);
    ASSERT_EQ_INT(0x1202, (int)s_probes[0].pc);
    predecode_set_elide(0);
    predecode_set_enabled(false);
}

// A stop is before the instruction, gives the rest of the sprint back, and
// the next sprint runs the instruction without another probe.
TEST(test_probe_stop_and_resume) {
    emit_program();
    predecode_set_enabled(true);
    predecode_reset();
    sites_arm(0x100C, 0);
    reset_cpu(PROG_BASE);
    s_stop_at = 2; // the second time round the loop
    ASSERT_EQ_INT(SCHED_PROBE_STOP, (int)probed_sprint(PROG_INSTRUCTIONS));
    ASSERT_EQ_INT(0x100C, (int)cpu_get_pc(CPU));
    ASSERT_EQ_INT(4, (int)cpu_get_dn(CPU, 1)); // one DBRA so far
    uint32_t ran = PROG_INSTRUCTIONS - g_sprint_io.unrun_slots;
    ASSERT_EQ_INT(4 + 7, (int)ran); // four before the loop, and one round of it
    s_stop_at = 0;
    ASSERT_EQ_INT(SCHED_PROBE_DUE, (int)probed_sprint(1));
    ASSERT_EQ_INT(0x100E, (int)cpu_get_pc(CPU));
    ASSERT_EQ_INT(2, (int)s_nprobes);
    // Reached by a sprint that ends there, the scheduler's probe is due
    ASSERT_EQ_INT(SCHED_PROBE_DUE, (int)probed_sprint(6));
    ASSERT_EQ_INT(0x100C, (int)cpu_get_pc(CPU));
    ASSERT_EQ_INT(2, (int)s_nprobes);
    g_sprint_io.unrun_slots = 0;
    sites_disarm();
    predecode_set_enabled(false);
}

// A site in code that rewrites itself stays one, and the new instruction runs.
TEST(test_probe_self_modifying) {
    emit(0x1000, 3, 0x5279, 0x0000, 0x1006); // loop: ADDQ.W #1,$1006
    emit(0x1006, 4, 0x7000, 0xD280, 0x51CA, 0xFFF4); // MOVEQ #n,D0; ADD.L D0,D1; DBRA D2,loop
    emit(0x100E, 1, 0x60FE); // BRA.S self
    predecode_set_thrash_ratio(0); // (the page would be demoted for its stores)
    predecode_set_enabled(true);
    predecode_reset();
    sites_arm(0x1006, 0);
    reset_cpu(0x1000);
    cpu_set_dn(CPU, 2, 9);
    probed_sprint(41);
    sites_disarm();
    ASSERT_EQ_INT(10, (int)s_nprobes);
    ASSERT_EQ_INT(55, (int)cpu_get_dn(CPU, 1)); // 1 + 2 + ... + 10
    predecode_set_thrash_ratio(64);
    predecode_set_enabled(false);
}

// A site added by a probe (a call span's return address) holds from the next
// instruction on, although the code there was decoded before.
TEST(test_probe_site_added) {
    emit_program();
    predecode_set_enabled(true);
    predecode_reset();
    sites_arm(0x1010, 0);
    reset_cpu(PROG_BASE);
    s_add_site = 0x1016; // the CMP that follows
    probed_sprint(PROG_INSTRUCTIONS);
    sites_disarm();
    ASSERT_EQ_INT(12, (int)s_nprobes); // six rounds, two sites
    predecode_set_enabled(false);
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

// The program's inner loop runs forever with a large counter: a compact
// mix of ALU, memory, compare/branch and DBRA — the study's alu/mem kernels.
static void bench(void) {
    emit(0x1000, 5, 0x7000, 0x223C, 0x7FFF, 0xFFFF, 0x2079); // MOVEQ #0,D0; MOVE.L #$7FFFFFFF,D1; MOVEA.L $2000.L,A0
    emit(0x100A, 2, 0x0000, 0x2000); //   (the abs address)
    emit(0x100E, 2, 0xD081, 0x30C1); // loop: ADD.L D1,D0; MOVE.W D1,(A0)+
    emit(0x1012, 3, 0x0680, 0x0000, 0x0003); // ADDI.L #3,D0
    emit(0x1018, 3, 0xB081, 0x6602, 0x4E71); // CMP.L D1,D0; BNE.S skip; NOP
    emit(0x101E, 4, 0x4A80, 0x5388, 0x2208, 0x60EC); // skip: TST.L D0; SUBQ.L #1,A0; MOVE.L A0,D1; BRA.S loop
    emit(0x2000, 2, 0x0000, 0x3000);
    for (int pd = 0; pd <= 1; pd++) {
        for (int level = 0; level <= (pd ? 2 : 0); level++) {
            predecode_set_enabled(pd != 0);
            predecode_set_elide(level);
            predecode_reset();
            reset_cpu(0x1000);
            const uint32_t n = 50000000;
            double t0 = now_s();
            run(n, 100000);
            double dt = now_s() - t0;
            printf("bench: predecode=%d elide=%d  %.1f MIPS  (%u instructions in %.3f s)\n", pd, level, n / dt / 1e6, n,
                   dt);
        }
    }
    predecode_set_enabled(false);
    predecode_set_elide(0);
}

// === Main ===================================================================

int main(void) {
    CTX = test_harness_init();
    if (!CTX) {
        fprintf(stderr, "harness init failed\n");
        return 1;
    }
    CPU = test_get_cpu(CTX);
    memory_map_add(test_get_memory(CTX), DEV_BASE, 0x1000, "dev", &s_dev, NULL);
    if (getenv("PD_BENCH")) {
        bench();
        return 0;
    }
    RUN(test_basic_loop);
    RUN(test_differential);
    RUN(test_asl_count_past_width);
    RUN(test_self_modifying);
    RUN(test_invalidate_lookback);
    RUN(test_host_written);
    RUN(test_cross_page);
    RUN(test_mid_instruction_entry);
    RUN(test_logpoint_page);
    RUN(test_eviction);
    RUN(test_demotion);
    RUN(test_lookup_clock_past_2_31);
    RUN(test_page_end);
    RUN(test_generation_reset);
    RUN(test_probe_state);
    RUN(test_probe_stop_state);
    RUN(test_slow_access);
    RUN(test_fused_branch);
    RUN(test_fused_branch_changes);
    RUN(test_probe_stop_and_resume);
    RUN(test_probe_self_modifying);
    RUN(test_probe_site_added);
    test_harness_destroy(CTX);
    printf("[PASS] All cpu_predecode tests passed\n");
    return 0;
}
