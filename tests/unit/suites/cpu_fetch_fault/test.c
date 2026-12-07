// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Extension-word fetch fault: the instruction must abort before its data
// cycle.
//
// When an instruction's extension word lies in a page whose descriptor is
// invalid (A/UX demand paging), the fetch takes a deferred bus error and
// returns the all-ones sentinel. Real 68030 hardware aborts the instruction
// on the prefetch bus error and re-executes it after the Format $B retry;
// it never runs the data cycle. The emulator's write_ea_* helpers used to
// carry on with the sentinel as the displacement — CLR.L $4(A0) whose
// displacement word crossed into a non-resident page computed EA = A0 +
// 0xFFFF(-1) and wrote four zero bytes at A0-1, corrupting the byte before
// the intended target. Under A/UX 3.0.1 this destroyed an Xt heap pointer
// in xload/xlogo during every X11 session start ("/usr/lib/X11/.x11start:
// 174 Memory fault").
//
// The tests build a minimal two-level PMMU table: a code page whose last
// word is the CLR opcode, an INVALID page right after it (where the
// displacement word would be fetched from), and a mapped data page holding
// a sentinel pattern around A0. After executing the instruction, no byte
// around A0 may have changed and the bus error must have vectored.

#include "cpu.h"
#include "cpu_internal.h"
#include "fpu.h"
#include "harness.h"
#include "memory.h"
#include "mmu.h"
#include "predecode.h"
#include "test_assert.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

// An MMU strapped as a board would: a translated access with nothing behind
// it in [fault_lo, fault_hi) times out (mmu_set_board_strap)
static mmu_state_t *test_pmmu(uint32_t fault_lo, uint32_t fault_hi) {
    mmu_state_t *m = mmu_init();
    mmu_set_board_strap(m, &(mmu_board_strap_t){.fault_lo = fault_lo, .fault_hi = fault_hi});
    return m;
}

// Logical/physical layout (identity-mapped except the hole):
//   page 0x0000: vector table (mapped)
//   page 0x3000: code page (mapped);  opcode at 0x3FFE
//   page 0x4000: INVALID (the displacement word would be at 0x4000)
//   page 0x5000: data + stack page (mapped); A0 = 0x5100, SSP = 0x5F00
#define CODE_LAST_WORD 0x3FFEu
#define DATA_A0        0x5100u
#define STACK_TOP      0x5F00u
#define HANDLER_ADDR   0x3800u

#define LEVEL_A_BASE 0x10000u
#define LEVEL_B_BASE 0x11000u

static void store_be32(uint8_t *p, uint32_t val) {
    p[0] = (uint8_t)(val >> 24);
    p[1] = (uint8_t)(val >> 16);
    p[2] = (uint8_t)(val >> 8);
    p[3] = (uint8_t)(val);
}

static void store_be16(uint8_t *p, uint16_t val) {
    p[0] = (uint8_t)(val >> 8);
    p[1] = (uint8_t)(val);
}

// Run one 68030 instruction (plus any pending exception dispatch), through
// the dispatcher as the scheduler does: it publishes the register file the
// MMU-fault copy is taken from, which the retry's rollbacks read.
static void run_one(cpu_t *cpu) {
    uint32_t one = 1;
    cpu_run_sprint(cpu, &one);
}

// Build the two-level table and switch the MMU on. Maps pages 0x0000,
// 0x3000 and 0x5000 identity; leaves 0x4000 invalid. Returns the MMU.
static mmu_state_t *setup_mmu(cpu_t *cpu, memory_map_t *mem) {
    uint8_t *ram = ram_native_pointer(mem, 0);

    mmu_state_t *mmu = test_pmmu(0x8000000, 0x40000000);
    if (!mmu)
        return NULL;

    // TC: enable, PS=4KB, IS=0, TIA=8, TIB=12 (8+12+12 = 32)
    uint32_t tc = (1u << 31) | (4u << 20) | (0u << 16) | (8u << 12) | (12u << 8);

    // Level-A entry 0 -> level-B table
    store_be32(ram + LEVEL_A_BASE, LEVEL_B_BASE | DESC_DT_TABLE4);
    // Level-B: identity page descriptors for pages 0, 3 and 5; page 4 invalid
    memset(ram + LEVEL_B_BASE, 0, 16 * 4);
    store_be32(ram + LEVEL_B_BASE + 0 * 4, 0x0000 | DESC_DT_PAGE);
    store_be32(ram + LEVEL_B_BASE + 3 * 4, 0x3000 | DESC_DT_PAGE);
    store_be32(ram + LEVEL_B_BASE + 5 * 4, 0x5000 | DESC_DT_PAGE);

    mmu->tc = tc;
    mmu->crp = ((uint64_t)DESC_DT_TABLE4 << 32) | LEVEL_A_BASE;
    mmu->enabled = true;
    g_mmu = mmu;
    cpu->mmu = mmu;
    mmu_invalidate_tlb(mmu); // drop the identity SoA entries

    // Bus error vector (vector 2, VBR=0) -> handler stub in the code page
    store_be32(ram + 8, HANDLER_ADDR);
    store_be16(ram + HANDLER_ADDR, 0x4E71); // NOP

    return mmu;
}

static void teardown_mmu(cpu_t *cpu, mmu_state_t *mmu) {
    cpu->mmu = NULL;
    g_mmu = NULL; // mmu_delete clears it too, but be explicit
    mmu_delete(mmu);
}

// Common body: place `opcode` as the last word of the code page so its
// extension word falls in the invalid page, seed a sentinel around A0,
// execute, and assert nothing around A0 changed.
static void check_no_stray_write(cpu_t *cpu, memory_map_t *mem, uint16_t opcode) {
    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = setup_mmu(cpu, mem);
    ASSERT_TRUE(mmu != NULL);

    // Sentinel pattern around A0 (A0-8 .. A0+11)
    for (int i = -8; i < 12; i++)
        ram[DATA_A0 + i] = (uint8_t)(0xC5 + i);

    store_be16(ram + CODE_LAST_WORD, opcode);

    cpu->pc = CODE_LAST_WORD;
    cpu->a[0] = DATA_A0;
    cpu->a[7] = STACK_TOP;
    cpu->supervisor = 1;

    run_one(cpu); // faulting instruction
    run_one(cpu); // give a deferred bus error a boundary to vector at

    // The data cycle must not have run: every byte around A0 unchanged.
    // (The old bug wrote 4 zero bytes at A0-1 for d16 = 0xFFFF.)
    for (int i = -8; i < 12; i++)
        ASSERT_EQ_INT(ram[DATA_A0 + i], (uint8_t)(0xC5 + i));

    // The fetch fault must have vectored to the bus-error handler
    // (Format $B frame pushed on the supervisor stack, PC at/past the stub).
    ASSERT_TRUE(cpu->pc >= HANDLER_ADDR && cpu->pc <= HANDLER_ADDR + 4);
    ASSERT_TRUE(cpu->halted == 0);

    teardown_mmu(cpu, mmu);
}

TEST(clr_l_d16_ext_word_fetch_fault_aborts_write) {
    // CLR.L $4(A0) = 0x42A8 0x0004 — displacement in the invalid page
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68030;
    check_no_stray_write(cpu, test_get_memory(test_get_active_context()), 0x42A8);
}

TEST(clr_w_d16_ext_word_fetch_fault_aborts_write) {
    // CLR.W $4(A0) = 0x4268 0x0004
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68030;
    check_no_stray_write(cpu, test_get_memory(test_get_active_context()), 0x4268);
}

TEST(clr_b_d16_ext_word_fetch_fault_aborts_write) {
    // CLR.B $4(A0) = 0x4228 0x0004
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68030;
    check_no_stray_write(cpu, test_get_memory(test_get_active_context()), 0x4228);
}

TEST(clr_l_d16_valid_ext_word_still_writes) {
    // Control: same instruction fully inside the mapped code page must
    // write its four zero bytes at A0+4 exactly.
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    memory_map_t *mem = test_get_memory(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68030;

    uint8_t *ram = ram_native_pointer(mem, 0);
    mmu_state_t *mmu = setup_mmu(cpu, mem);
    ASSERT_TRUE(mmu != NULL);

    for (int i = -8; i < 12; i++)
        ram[DATA_A0 + i] = (uint8_t)(0xC5 + i);

    store_be16(ram + 0x3F00, 0x42A8); // CLR.L $4(A0), fully in-page
    store_be16(ram + 0x3F02, 0x0004);

    cpu->pc = 0x3F00;
    cpu->a[0] = DATA_A0;
    cpu->a[7] = STACK_TOP;
    cpu->supervisor = 1;

    run_one(cpu);

    for (int i = -8; i < 12; i++) {
        uint8_t expect = (i >= 4 && i < 8) ? 0 : (uint8_t)(0xC5 + i);
        ASSERT_EQ_INT(ram[DATA_A0 + i], expect);
    }
    ASSERT_EQ_INT((int)cpu->pc, 0x3F04);

    teardown_mmu(cpu, mmu);
}

// Data-fault restart safety: an instruction whose data access faults must
// leave every register as it found it, so the Format $B retry re-executes
// from the original state. Runs in user mode so the bus-error frame goes on
// the (valid) supervisor stack even when the faulting access is a USP push.
// `words` is placed at 0x3F00 in the mapped code page.
static void run_user_faulting(cpu_t *cpu, memory_map_t *mem, const uint16_t *words, int n, uint32_t usp) {
    uint8_t *ram = ram_native_pointer(mem, 0);
    // A NOP first, in the same sprint: the first instruction on a freshly
    // walked page runs in the generic step (it fills the page's fast-path
    // entry), so only the next one reaches a predecoded handler.
    store_be16(ram + 0x3EFE, 0x4E71);
    for (int i = 0; i < n; i++)
        store_be16(ram + 0x3F00 + 2 * i, words[i]);
    predecode_invalidate_host(ram + 0x3000, 0x1000); // the code was stored behind the predecoder's back
    cpu->pc = 0x3EFE;
    cpu->a[7] = STACK_TOP;
    cpu->supervisor = 1;
    cpu->usp = usp;
    cpu_set_sr(cpu, 0x0000); // drop to user mode: A7 <- USP
    uint32_t two = 2;
    cpu_run_sprint(cpu, &two); // NOP, then the faulting instruction
    run_one(cpu); // let the deferred bus error vector
    ASSERT_TRUE(cpu->pc >= HANDLER_ADDR && cpu->pc <= HANDLER_ADDR + 4);
    ASSERT_TRUE(cpu->halted == 0);
}

TEST(link_push_fault_leaves_an_and_sp) {
    // LINK A6,#-8 with USP at the bottom of the mapped data page: the push
    // lands at 0x4FFC in the invalid page.
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    memory_map_t *mem = test_get_memory(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68030;
    mmu_state_t *mmu = setup_mmu(cpu, mem);
    ASSERT_TRUE(mmu != NULL);
    cpu->a[6] = 0x12345678;
    const uint16_t code[] = {0x4E56, 0xFFF8};
    run_user_faulting(cpu, mem, code, 2, 0x5000);
    ASSERT_EQ_INT((int)cpu->a[6], 0x12345678);
    ASSERT_EQ_INT((int)cpu->usp, 0x5000);
    teardown_mmu(cpu, mmu);
}

TEST(unlk_pop_fault_leaves_an_and_sp) {
    // UNLK A6 with A6 pointing into the invalid page.
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    memory_map_t *mem = test_get_memory(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68030;
    mmu_state_t *mmu = setup_mmu(cpu, mem);
    ASSERT_TRUE(mmu != NULL);
    cpu->a[6] = 0x4100;
    const uint16_t code[] = {0x4E5E};
    run_user_faulting(cpu, mem, code, 1, 0x5800);
    ASSERT_EQ_INT((int)cpu->a[6], 0x4100);
    ASSERT_EQ_INT((int)cpu->usp, 0x5800);
    teardown_mmu(cpu, mmu);
}

// The Format $B frame's stacked PC (SR at SSP, PC at SSP+2): the retry must
// restart the faulting instruction, never the target it jumped to.
static uint32_t frame_pc(cpu_t *cpu, memory_map_t *mem) {
    uint8_t *ram = ram_native_pointer(mem, 0);
    uint32_t sp = cpu->a[7];
    return ((uint32_t)ram[sp + 2] << 24) | ((uint32_t)ram[sp + 3] << 16) | ((uint32_t)ram[sp + 4] << 8) | ram[sp + 5];
}

TEST(rts_pop_fault_leaves_sp) {
    // RTS with USP in the invalid page: the pop faults, the op still added 4
    // to SP and jumped to the fill value; the retry must pop from USP again.
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    memory_map_t *mem = test_get_memory(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68030;
    mmu_state_t *mmu = setup_mmu(cpu, mem);
    ASSERT_TRUE(mmu != NULL);
    const uint16_t code[] = {0x4E75};
    run_user_faulting(cpu, mem, code, 1, 0x4100);
    ASSERT_EQ_INT((int)cpu->usp, 0x4100);
    ASSERT_EQ_INT((int)frame_pc(cpu, mem), 0x3F00);
    teardown_mmu(cpu, mmu);
}

TEST(rtd_pop_fault_leaves_sp) {
    // RTD #16: as RTS, and the displacement must not be added either.
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    memory_map_t *mem = test_get_memory(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68030;
    mmu_state_t *mmu = setup_mmu(cpu, mem);
    ASSERT_TRUE(mmu != NULL);
    const uint16_t code[] = {0x4E74, 0x0010};
    run_user_faulting(cpu, mem, code, 2, 0x4100);
    ASSERT_EQ_INT((int)cpu->usp, 0x4100);
    ASSERT_EQ_INT((int)frame_pc(cpu, mem), 0x3F00);
    teardown_mmu(cpu, mmu);
}

TEST(movem_postinc_fault_leaves_an) {
    // MOVEM.L (A0)+,D0-D1 with A0 = 0x3FFC: D0 reads fine, D1 faults at
    // 0x4000. A0 must not keep calculate_ea's +4 bump.
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    memory_map_t *mem = test_get_memory(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68030;
    mmu_state_t *mmu = setup_mmu(cpu, mem);
    ASSERT_TRUE(mmu != NULL);
    cpu->a[0] = 0x3FFC;
    cpu->d[0] = 0x11111111;
    cpu->d[1] = 0x22222222;
    const uint16_t code[] = {0x4CD8, 0x0003};
    run_user_faulting(cpu, mem, code, 2, 0x5800);
    ASSERT_EQ_INT((int)cpu->a[0], 0x3FFC);
    ASSERT_EQ_INT((int)cpu->d[0], 0x11111111);
    ASSERT_EQ_INT((int)cpu->d[1], 0x22222222);
    teardown_mmu(cpu, mmu);
}

TEST(fsave_predec_fault_leaves_an) {
    // FSAVE -(A0) with the frame landing in the invalid page: A0 must not
    // keep its predecrement, and the FPU must stay in the state it saves
    // (an IDLE frame here), so the Format $B retry writes the same frame.
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    memory_map_t *mem = test_get_memory(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68030;
    if (!cpu->fpu)
        cpu->fpu = fpu_init();
    ((fpu_state_t *)cpu->fpu)->initialized = true; // an IDLE frame to save
    mmu_state_t *mmu = setup_mmu(cpu, mem);
    ASSERT_TRUE(mmu != NULL);
    uint8_t *ram = ram_native_pointer(mem, 0);
    store_be16(ram + 0x3F00, 0xF320); // FSAVE -(A0)
    cpu->pc = 0x3F00;
    cpu->a[0] = 0x4100;
    cpu->a[7] = STACK_TOP;
    cpu->supervisor = 1;
    cpu->halted = 0;
    run_one(cpu);
    run_one(cpu);
    ASSERT_TRUE(cpu->pc >= HANDLER_ADDR && cpu->pc <= HANDLER_ADDR + 4);
    ASSERT_EQ_INT((int)cpu->a[0], 0x4100);
    ASSERT_TRUE(((fpu_state_t *)cpu->fpu)->initialized);
    teardown_mmu(cpu, mmu);
}

TEST(fmovem_predec_fault_leaves_an) {
    // FMOVEM.X FP2,-(A0) with the 12-byte frame in the invalid page: A0
    // keeps its value, so the retry pushes FP2 once (glib's function
    // prologues: `FMOVEM.X FP2,-(SP)` on a fresh stack page).
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    memory_map_t *mem = test_get_memory(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68030;
    if (!cpu->fpu)
        cpu->fpu = fpu_init();
    mmu_state_t *mmu = setup_mmu(cpu, mem);
    ASSERT_TRUE(mmu != NULL);
    uint8_t *ram = ram_native_pointer(mem, 0);
    store_be16(ram + 0x3F00, 0xF220); // FMOVEM.X <list>,-(A0)
    store_be16(ram + 0x3F02, 0xE004); // predecrement list: FP2
    cpu->pc = 0x3F00;
    cpu->a[0] = 0x4100;
    cpu->a[7] = STACK_TOP;
    cpu->supervisor = 1;
    cpu->halted = 0;
    run_one(cpu);
    run_one(cpu);
    ASSERT_TRUE(cpu->pc >= HANDLER_ADDR && cpu->pc <= HANDLER_ADDR + 4);
    ASSERT_EQ_INT((int)cpu->a[0], 0x4100);
    teardown_mmu(cpu, mmu);
}

TEST(fadd_x_postinc_fault_leaves_an_and_fpn) {
    // FADD.X (A0)+,FP0 reading from the invalid page: A0 stays, and FP0 is
    // not combined with the all-ones operand the faulted read returned --
    // the retry must add the real operand to the real FP0.
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    memory_map_t *mem = test_get_memory(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68030;
    if (!cpu->fpu)
        cpu->fpu = fpu_init();
    fpu_state_t *fpu = (fpu_state_t *)cpu->fpu;
    fpu->fp[0].exponent = 0x3FFF; // 1.0
    fpu->fp[0].mantissa = 0x8000000000000000ull;
    mmu_state_t *mmu = setup_mmu(cpu, mem);
    ASSERT_TRUE(mmu != NULL);
    uint8_t *ram = ram_native_pointer(mem, 0);
    store_be16(ram + 0x3F00, 0xF218); // FADD.X (A0)+,FP0
    store_be16(ram + 0x3F02, 0x4822);
    cpu->pc = 0x3F00;
    cpu->a[0] = 0x4000;
    cpu->a[7] = STACK_TOP;
    cpu->supervisor = 1;
    cpu->halted = 0;
    run_one(cpu);
    run_one(cpu);
    ASSERT_TRUE(cpu->pc >= HANDLER_ADDR && cpu->pc <= HANDLER_ADDR + 4);
    ASSERT_EQ_INT((int)cpu->a[0], 0x4000);
    ASSERT_EQ_INT((int)fpu->fp[0].exponent, 0x3FFF);
    ASSERT_TRUE(fpu->fp[0].mantissa == 0x8000000000000000ull);
    teardown_mmu(cpu, mmu);
}

// PMOVE (A0),MMUSR whose operand read faults must not load MMUSR from the
// failed read (the fill value): the other PMOVE <ea>-to-register arms
// already refused to commit a faulted operand.  MMUSR keeps the status the
// failing walk published (I set, two levels searched).
TEST(pmove_to_mmusr_fault_leaves_mmusr) {
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    memory_map_t *mem = test_get_memory(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68030;
    mmu_state_t *mmu = setup_mmu(cpu, mem);
    ASSERT_TRUE(mmu != NULL);
    mmu->mmusr = 0x1234;
    uint8_t *ram = ram_native_pointer(mem, 0);
    store_be16(ram + 0x3F00, 0xF010); // PMOVE (A0),MMUSR
    store_be16(ram + 0x3F02, 0x6000);
    cpu->pc = 0x3F00;
    cpu->a[0] = 0x4100; // in the invalid page
    cpu->a[7] = STACK_TOP;
    cpu->supervisor = 1;
    cpu->halted = 0;
    run_one(cpu);
    run_one(cpu);
    ASSERT_TRUE(cpu->pc >= HANDLER_ADDR && cpu->pc <= HANDLER_ADDR + 4);
    ASSERT_EQ_INT((int)mmu->mmusr, MMUSR_I | 2);
    teardown_mmu(cpu, mmu);
}

int main(void) {
    test_context_t *ctx = test_harness_init();
    if (!ctx) {
        fprintf(stderr, "Failed to initialize test harness\n");
        return 1;
    }
    // Under CPU_TEST_PREDECODE=1 the faulting instruction must run in its
    // predecoded handler: switch off the thrash rule, which would keep these
    // one-instruction pages on the generic tier (as the cpu suite does).
    predecode_set_thrash_ratio(0);

    RUN(clr_l_d16_ext_word_fetch_fault_aborts_write);
    RUN(clr_w_d16_ext_word_fetch_fault_aborts_write);
    RUN(clr_b_d16_ext_word_fetch_fault_aborts_write);
    RUN(clr_l_d16_valid_ext_word_still_writes);
    RUN(link_push_fault_leaves_an_and_sp);
    RUN(unlk_pop_fault_leaves_an_and_sp);
    RUN(rts_pop_fault_leaves_sp);
    RUN(rtd_pop_fault_leaves_sp);
    RUN(movem_postinc_fault_leaves_an);
    RUN(fsave_predec_fault_leaves_an);
    RUN(fmovem_predec_fault_leaves_an);
    RUN(fadd_x_postinc_fault_leaves_an_and_fpn);
    RUN(pmove_to_mmusr_fault_leaves_mmusr);

    test_harness_destroy(ctx);
    return 0;
}
