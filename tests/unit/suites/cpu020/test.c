// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// MC68020 CPU model and MC68851 PMMU tests.
//
// Hand-written cases for what the 68020 core does differently from the 68030
// it shares the decoder with, and for the 851's instruction set over the
// walker it shares with the 68030 PMMU:
//   - CACR (instruction cache only: E and F stored) and the MOVEC set
//   - CALLM/RTM with a type $00 module descriptor; the format error for the
//     rest
//   - an empty coprocessor-ID-0 socket: every PMMU instruction takes the
//     F-line exception (privilege first for PSAVE/PRESTORE)
//   - with an 851: PMOVE over its registers (and its refusal of the 030-only
//     TT/FD encodings), PCSR's task alias, privilege (PVALID excepted),
//     post-instruction exceptions in Format $2, translation through PMOVE'd
//     tables, PTEST into the PSR, the PMMU conditionals and PSAVE/PRESTORE
//
// Uses the cpu harness (real memory + CPU); the harness boots a 68000, so
// each test upgrades the model to the 68020 first.

#include "cpu.h"
#include "cpu_internal.h"
#include "fpu.h"
#include "harness.h"
#include "memory.h"
#include "mmu.h"
#include "mmu851.h"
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

#define CODE_ADDR 0x001000u
#define DATA_ADDR 0x002000u
#define MOD_ENTRY 0x003000u
#define STACK_TOP 0x005800u
#define VEC_BASE  0x006000u // vector n's handler sits at VEC_BASE + 16 * n
#define TABLE_A   0x010000u // level-A table of the translation test

#define VEC(n) (VEC_BASE + 16u * (n))

// Run `n` instructions through the dispatcher, as the scheduler does
static void run_n(cpu_t *cpu, uint32_t n) {
    cpu_run_sprint(cpu, &n);
}

static void write_words(uint32_t addr, const uint16_t *words, int n) {
    for (int i = 0; i < n; i++)
        memory_write_uint16(addr + (uint32_t)i * 2, words[i]);
}

// The harness CPU as a 68020 with its FPU, supervisor, a known stack, the
// vector table at 0 pointing every vector at its own handler, and no PMMU.
static cpu_t *make_68020(void) {
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    cpu->cpu_model = CPU_MODEL_68020;
    if (!cpu->fpu)
        cpu->fpu = fpu_init();
    cpu->mmu = NULL;
    g_mmu = NULL;
    cpu->supervisor = 1;
    cpu->m = 0;
    cpu->trace = 0;
    cpu->interrupt_mask = 7;
    cpu->ipl = 0;
    cpu->stopped = 0;
    cpu->halted = 0;
    cpu->vbr = 0;
    cpu->cacr = 0;
    cpu->a[7] = STACK_TOP;
    cpu->ssp = STACK_TOP;
    cpu->usp = STACK_TOP - 0x400;
    cpu->pc = CODE_ADDR;
    cpu->last_bus_error_pc = 0;
    for (uint32_t n = 2; n < 64; n++)
        memory_write_uint32(4 * n, VEC(n));
    return cpu;
}

// The vector of the exception frame on top of the stack
static unsigned frame_vector(cpu_t *cpu) {
    return (memory_read_uint16(cpu->a[7] + 6) & 0xFFFu) / 4u;
}

// The format of the exception frame on top of the stack
static unsigned frame_format(cpu_t *cpu) {
    return memory_read_uint16(cpu->a[7] + 6) >> 12;
}

// Fit an MC68851
static mmu_state_t *attach_mmu(cpu_t *cpu, mmu_pmmu_model_t model) {
    mmu_state_t *mmu = test_pmmu(0x8000000, 0x40000000);
    mmu_set_pmmu_model(mmu, model);
    cpu->mmu = mmu;
    g_mmu = mmu;
    return mmu;
}

// Remove the MMU again, translation off and the identity SoA restored
static void detach_mmu(cpu_t *cpu, mmu_state_t *mmu) {
    mmu->enabled = false;
    mmu_invalidate_tlb(mmu);
    cpu->mmu = NULL;
    g_mmu = NULL;
    mmu_delete(mmu); // the identity entries refill from the claims as pages are touched
}

// ============================================================================
// Trace (MC68030UM 8.1.7, Table 8-5): T1 when the instruction begins decides;
// a forced exception is processed first and the trace follows it; an
// instruction that was not executed is not traced.
// ============================================================================

// Run one traced instruction (SR = $A700: T1, S, mask 7)
static void run_traced(cpu_t *cpu, const uint16_t *code, int n) {
    write_words(CODE_ADDR, code, n);
    g_bus_error_instr_ptr = NULL; // the last sprint's counter is gone; T1 ends "the sprint"
    cpu_set_sr(cpu, 0xA700);
    run_n(cpu, 1);
}

TEST(trace_follows_a_forced_trap) {
    cpu_t *cpu = make_68020();
    uint16_t code[] = {0x4E40}; // TRAP #0
    run_traced(cpu, code, 1);
    ASSERT_EQ_INT((int)VEC(9), (int)cpu->pc); // the trace handler runs first
    // Trace frame (format $2) on top: the trap handler's entry PC and SR
    ASSERT_EQ_INT(2, (int)frame_format(cpu));
    ASSERT_EQ_INT(9, (int)frame_vector(cpu));
    ASSERT_EQ_INT(0x2700, (int)memory_read_uint16(cpu->a[7]));
    ASSERT_EQ_INT((int)VEC(32), (int)memory_read_uint32(cpu->a[7] + 2));
    ASSERT_EQ_INT((int)CODE_ADDR, (int)memory_read_uint32(cpu->a[7] + 8));
    // Below it the trap's own format $0 frame: SR with T1, PC after the TRAP
    uint32_t trap_frame = cpu->a[7] + 12;
    ASSERT_EQ_INT(0xA700, (int)memory_read_uint16(trap_frame));
    ASSERT_EQ_INT((int)(CODE_ADDR + 2), (int)memory_read_uint32(trap_frame + 2));
    ASSERT_EQ_INT(32, (int)((memory_read_uint16(trap_frame + 6) & 0xFFFu) / 4u));
    ASSERT_EQ_INT((int)(STACK_TOP - 20), (int)cpu->a[7]);
}

TEST(trace_taken_after_an_sr_write_that_clears_t1) {
    cpu_t *cpu = make_68020();
    uint16_t code[] = {0x027C, 0x7FFF}; // ANDI #$7FFF,SR
    run_traced(cpu, code, 2);
    ASSERT_EQ_INT((int)VEC(9), (int)cpu->pc);
    ASSERT_EQ_INT(9, (int)frame_vector(cpu));
    ASSERT_EQ_INT(0x2700, (int)memory_read_uint16(cpu->a[7]));
    ASSERT_EQ_INT((int)(CODE_ADDR + 4), (int)memory_read_uint32(cpu->a[7] + 2));
}

TEST(traced_stop_traces_and_does_not_stop) {
    cpu_t *cpu = make_68020();
    uint16_t code[] = {0x4E72, 0x2700}; // STOP #$2700
    run_traced(cpu, code, 2);
    ASSERT_EQ_INT(0, (int)cpu->stopped);
    ASSERT_EQ_INT((int)VEC(9), (int)cpu->pc);
    ASSERT_EQ_INT((int)(CODE_ADDR + 4), (int)memory_read_uint32(cpu->a[7] + 2));
}

TEST(instructions_not_executed_are_not_traced) {
    cpu_t *cpu = make_68020();
    uint16_t illegal[] = {0x4AFC};
    run_traced(cpu, illegal, 1);
    ASSERT_EQ_INT((int)VEC(4), (int)cpu->pc);
    ASSERT_EQ_INT((int)(STACK_TOP - 8), (int)cpu->a[7]);
    cpu = make_68020();
    uint16_t aline[] = {0xA000};
    run_traced(cpu, aline, 1);
    ASSERT_EQ_INT((int)VEC(10), (int)cpu->pc);
    ASSERT_EQ_INT((int)(STACK_TOP - 8), (int)cpu->a[7]);
}

TEST(the_68000_traces_too) {
    cpu_t *cpu = make_68020();
    cpu->cpu_model = CPU_MODEL_68000;
    uint16_t code[] = {0x4E71}; // NOP
    run_traced(cpu, code, 1);
    ASSERT_EQ_INT((int)VEC(9), (int)cpu->pc);
    ASSERT_EQ_INT((int)(STACK_TOP - 6), (int)cpu->a[7]); // 68000 frame: SR + PC
    ASSERT_EQ_INT((int)(CODE_ADDR + 2), (int)memory_read_uint32(cpu->a[7] + 2));
    cpu->cpu_model = CPU_MODEL_68020;
}

// ============================================================================
// The 68020 itself
// ============================================================================

TEST(cacr_stores_only_e_and_f) {
    cpu_t *cpu = make_68020();
    cpu->d[0] = 0xFFFFFFFFu;
    uint16_t code[] = {0x4E7B, 0x0002, 0x4E7A, 0x1002}; // MOVEC D0,CACR; MOVEC CACR,D1
    write_words(CODE_ADDR, code, 4);
    run_n(cpu, 2);
    ASSERT_EQ_INT((int)cpu->d[1], 3); // C and CE read back zero, bits 31:4 reserved
}

// The stack pointers by name read and write the live A7 for the active one
// (selected by S and M), the register for the others.
TEST(stack_pointer_accessors_follow_s_and_m) {
    cpu_t *cpu = make_68020();
    cpu->ssp = 0x1111; // stale copy of the active ISP
    cpu->msp = 0x3000;
    ASSERT_EQ_INT((int)STACK_TOP, (int)cpu_get_ssp(cpu));
    ASSERT_EQ_INT((int)(STACK_TOP - 0x400), (int)cpu_get_usp(cpu));
    ASSERT_EQ_INT(0x3000, (int)cpu_get_msp(cpu));
    cpu_set_ssp(cpu, 0x5000);
    ASSERT_EQ_INT(0x5000, (int)cpu->a[7]);
    cpu_set_usp(cpu, 0x4000);
    ASSERT_EQ_INT(0x4000, (int)cpu->usp);
    ASSERT_EQ_INT(0x5000, (int)cpu->a[7]);
    cpu_set_sr(cpu, 0x3700); // M = 1: the MSP becomes A7, the ISP is stored
    ASSERT_EQ_INT(0x3000, (int)cpu->a[7]);
    ASSERT_EQ_INT(0x5000, (int)cpu_get_ssp(cpu));
    cpu_set_msp(cpu, 0x3100);
    ASSERT_EQ_INT(0x3100, (int)cpu->a[7]);
    // MOVEC MSP,D0 / MOVEC ISP,D1 agree with the accessors
    uint16_t code[] = {0x4E7A, 0x0803, 0x4E7A, 0x1804};
    write_words(CODE_ADDR, code, 4);
    run_n(cpu, 2);
    ASSERT_EQ_INT(0x3100, (int)cpu->d[0]);
    ASSERT_EQ_INT(0x5000, (int)cpu->d[1]);
    cpu_set_sr(cpu, 0x0000); // user mode: A7 is the USP
    ASSERT_EQ_INT(0x4000, (int)cpu_get_usp(cpu));
    ASSERT_EQ_INT(0x3100, (int)cpu_get_msp(cpu));
    cpu_set_usp(cpu, 0x4100);
    ASSERT_EQ_INT(0x4100, (int)cpu->a[7]);
    cpu_set_sr(cpu, 0x2700);
}

// ============================================================================
// SR.M (MC68030UM 8.1, 8.1.9, 8.1.11): an exception stacks on the ACTIVE
// supervisor stack and leaves M alone; only an interrupt clears M, after
// pushing its frame on the master stack, and then pushes a format $1
// throwaway frame (same PC and vector, SR with S set) on the interrupt stack.
// RTE of the throwaway frame pops it, takes its SR and continues with the
// frame on the stack that SR selects.
// ============================================================================

#define MSP_TOP 0x3000u

// A TRAP in supervisor mode with M set: the frame goes on the master stack,
// M stays set, the interrupt stack is untouched.
TEST(trap_with_m_set_stacks_on_the_master_stack) {
    static const int models[] = {CPU_MODEL_68020, CPU_MODEL_68030, CPU_MODEL_68040};
    for (int i = 0; i < 3; i++) {
        cpu_t *cpu = make_68020();
        cpu->cpu_model = models[i];
        cpu->msp = MSP_TOP;
        cpu_set_sr(cpu, 0x3700); // S, M: A7 is the MSP
        uint16_t code[] = {0x4E40}; // TRAP #0
        write_words(CODE_ADDR, code, 1);
        run_n(cpu, 1);
        ASSERT_EQ_INT((int)VEC(32), (int)cpu->pc);
        ASSERT_EQ_INT(1, (int)cpu->m);
        ASSERT_EQ_INT((int)(MSP_TOP - 8), (int)cpu->a[7]);
        ASSERT_EQ_INT((int)STACK_TOP, (int)cpu_get_ssp(cpu));
        ASSERT_EQ_INT(0x3700, (int)memory_read_uint16(cpu->a[7]));
        ASSERT_EQ_INT((int)(CODE_ADDR + 2), (int)memory_read_uint32(cpu->a[7] + 2));
        ASSERT_EQ_INT(0, (int)frame_format(cpu));
        ASSERT_EQ_INT(32, (int)frame_vector(cpu));
        cpu->cpu_model = CPU_MODEL_68020;
        cpu_set_sr(cpu, 0x2700);
    }
}

// A TRAP from user mode with M set stacks on the master stack, keeps M, and
// its RTE returns to user mode with every stack pointer where it was.
TEST(trap_from_user_with_m_set_round_trips) {
    cpu_t *cpu = make_68020();
    cpu->msp = MSP_TOP;
    uint32_t usp = cpu->usp;
    cpu_set_sr(cpu, 0x1000); // user, M set: A7 is the USP
    uint16_t code[] = {0x4E40, 0x4E71}; // TRAP #0; NOP
    write_words(CODE_ADDR, code, 2);
    uint16_t handler[] = {0x4E73}; // RTE
    write_words(VEC(32), handler, 1);
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)VEC(32), (int)cpu->pc);
    ASSERT_EQ_INT(1, (int)cpu->supervisor);
    ASSERT_EQ_INT(1, (int)cpu->m);
    ASSERT_EQ_INT((int)(MSP_TOP - 8), (int)cpu->a[7]);
    ASSERT_EQ_INT(0x1000, (int)memory_read_uint16(cpu->a[7]));
    run_n(cpu, 1); // RTE
    ASSERT_EQ_INT((int)(CODE_ADDR + 2), (int)cpu->pc);
    ASSERT_EQ_INT(0, (int)cpu->supervisor);
    ASSERT_EQ_INT((int)usp, (int)cpu->a[7]);
    ASSERT_EQ_INT((int)MSP_TOP, (int)cpu_get_msp(cpu));
    ASSERT_EQ_INT((int)STACK_TOP, (int)cpu_get_ssp(cpu));
    cpu_set_sr(cpu, 0x2700);
}

// Take a level-3 interrupt with SR = `sr` (M set) and check both frames, then
// run the handler's RTE and check the machine is back where it was.
static void interrupt_with_m_set(int model, uint16_t sr) {
    cpu_t *cpu = make_68020();
    cpu->cpu_model = model;
    cpu->msp = MSP_TOP;
    uint32_t usp = cpu->usp;
    cpu_set_sr(cpu, sr);
    uint16_t code[] = {0x4E71, 0x4E71}; // NOP; NOP
    write_words(CODE_ADDR, code, 2);
    uint16_t handler[] = {0x4E71, 0x4E73}; // NOP; RTE
    write_words(VEC(27), handler, 2);
    cpu->ipl = 3;
    run_n(cpu, 1); // the interrupt, then the handler's NOP
    cpu->ipl = 0;
    ASSERT_EQ_INT((int)(VEC(27) + 2), (int)cpu->pc);
    ASSERT_EQ_INT(1, (int)cpu->supervisor);
    ASSERT_EQ_INT(0, (int)cpu->m);
    ASSERT_EQ_INT(3, (int)cpu->interrupt_mask);
    // The throwaway frame on the interrupt stack: format $1, SR with S set
    ASSERT_EQ_INT((int)(STACK_TOP - 8), (int)cpu->a[7]);
    ASSERT_EQ_INT((int)(sr | 0x2000), (int)memory_read_uint16(cpu->a[7]));
    ASSERT_EQ_INT((int)CODE_ADDR, (int)memory_read_uint32(cpu->a[7] + 2));
    ASSERT_EQ_INT(1, (int)frame_format(cpu));
    ASSERT_EQ_INT(27, (int)frame_vector(cpu));
    // The format $0 frame on the master stack, with the SR as it was
    uint32_t msp = cpu_get_msp(cpu);
    ASSERT_EQ_INT((int)(MSP_TOP - 8), (int)msp);
    ASSERT_EQ_INT((int)sr, (int)memory_read_uint16(msp));
    ASSERT_EQ_INT((int)CODE_ADDR, (int)memory_read_uint32(msp + 2));
    ASSERT_EQ_INT((int)((0u << 12) | (27u * 4u)), (int)memory_read_uint16(msp + 6));
    run_n(cpu, 1); // RTE: the throwaway frame, then the master frame
    ASSERT_EQ_INT((int)CODE_ADDR, (int)cpu->pc);
    ASSERT_EQ_INT((int)sr, (int)cpu_get_sr(cpu));
    ASSERT_EQ_INT((int)MSP_TOP, (int)cpu_get_msp(cpu));
    ASSERT_EQ_INT((int)STACK_TOP, (int)cpu_get_ssp(cpu));
    ASSERT_EQ_INT((int)usp, (int)cpu_get_usp(cpu));
    cpu->cpu_model = CPU_MODEL_68020;
    cpu_set_sr(cpu, 0x2700);
}

TEST(interrupt_with_m_set_pushes_a_throwaway_frame) {
    static const int models[] = {CPU_MODEL_68020, CPU_MODEL_68030, CPU_MODEL_68040};
    for (int i = 0; i < 3; i++) {
        interrupt_with_m_set(models[i], 0x3000); // supervisor, master stack
        interrupt_with_m_set(models[i], 0x1000); // user mode with M set
    }
}

// Without M the interrupt is an ordinary format $0 frame on the interrupt
// stack: no throwaway frame.
TEST(interrupt_without_m_pushes_one_frame) {
    cpu_t *cpu = make_68020();
    cpu_set_sr(cpu, 0x2000);
    uint16_t code[] = {0x4E71};
    write_words(CODE_ADDR, code, 1);
    uint16_t handler[] = {0x4E71};
    write_words(VEC(27), handler, 1);
    cpu->ipl = 3;
    run_n(cpu, 1);
    cpu->ipl = 0;
    ASSERT_EQ_INT((int)(STACK_TOP - 8), (int)cpu->a[7]);
    ASSERT_EQ_INT(0, (int)frame_format(cpu));
    ASSERT_EQ_INT(27, (int)frame_vector(cpu));
    ASSERT_EQ_INT(0x2000, (int)memory_read_uint16(cpu->a[7]));
    cpu_set_sr(cpu, 0x2700);
}

// The 68030 implements a subset of the MC68851's instructions: the rest take
// the F-line exception (MC68030UM 9.6), with the PC at the instruction.
TEST(the_68030_traps_mc68851_only_encodings) {
    static const uint16_t codes[][3] = {
        {0xF028, 0x4400, 0x0008}, // PMOVE (8,A0),DRP
        {0xF080, 0x0010, 0x4E71}, // PBBS.W
        {0xF127, 0x4E71, 0x4E71}, // PSAVE -(A7)
        {0xF000, 0x4000, 0x4E71}, // PMOVE D0,TC: register operand
        {0xF000, 0xA000, 0x4E71}, // op class 5 (PFLUSHR)
    };
    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        cpu_t *cpu = make_68020();
        cpu->cpu_model = CPU_MODEL_68030;
        write_words(CODE_ADDR, codes[i], 3);
        run_n(cpu, 1);
        ASSERT_EQ_INT((int)VEC(11), (int)cpu->pc);
        ASSERT_EQ_INT((int)CODE_ADDR, (int)memory_read_uint32(cpu->a[7] + 2));
        cpu->cpu_model = CPU_MODEL_68020;
    }
}

// The TC consistency check adds the TIx fields up to the first zero one:
// TIB = 0 makes a stale TIC irrelevant (MC68030UM 9.7.2).
// The Mac II-family ROMs probe the PMMU with PMOVE TC,(A7)+: on a 68030 it
// runs (the manual lists control alterable modes only); a trap would mean
// "no PMMU" to the ROM.
TEST(the_68030_runs_pmove_tc_to_postincrement) {
    cpu_t *cpu = make_68020();
    cpu->cpu_model = CPU_MODEL_68030;
    mmu_state_t *mmu = attach_mmu(cpu, MMU_PMMU_68030);
    mmu->tc = 0x00C8C050u; // E clear
    uint16_t code[] = {0x598F, 0xF01F, 0x4200}; // SUBQ.L #4,A7; PMOVE TC,(A7)+
    write_words(CODE_ADDR, code, 3);
    run_n(cpu, 2);
    ASSERT_EQ_INT((int)(CODE_ADDR + 6), (int)cpu->pc);
    ASSERT_EQ_INT((int)STACK_TOP, (int)cpu->a[7]);
    ASSERT_EQ_INT((int)0x00C8C050u, (int)memory_read_uint32(STACK_TOP - 4));
    detach_mmu(cpu, mmu);
    cpu->cpu_model = CPU_MODEL_68020;
}

TEST(the_68030_tc_check_stops_at_the_first_zero_tix) {
    cpu_t *cpu = make_68020();
    cpu->cpu_model = CPU_MODEL_68030;
    mmu_state_t *mmu = attach_mmu(cpu, MMU_PMMU_68030);
    // E, PS = 12, IS = 8, TIA = 12, TIB = 0, TIC = 5 (ignored), TID = 0
    memory_write_uint32(DATA_ADDR, 0x80C8C050u);
    cpu->a[0] = DATA_ADDR;
    uint16_t code[] = {0xF010, 0x4000}; // PMOVE (A0),TC
    write_words(CODE_ADDR, code, 2);
    run_n(cpu, 1);
    ASSERT_TRUE(mmu->enabled); // no configuration exception
    ASSERT_EQ_INT((int)(CODE_ADDR + 4), (int)cpu->pc);
    detach_mmu(cpu, mmu);
    cpu->cpu_model = CPU_MODEL_68020;
}

// A control transfer to an odd address: the prefetch there takes the
// address error (vector 3) before the instruction starts; the frame holds
// the transferring instruction's PC (MC68030UM 8.1.3, MC68040UM 8.2.2).
TEST(odd_pc_takes_the_address_error) {
    static const int models[] = {CPU_MODEL_68020, CPU_MODEL_68030, CPU_MODEL_68040};
    for (size_t i = 0; i < 3; i++) {
        cpu_t *cpu = make_68020();
        cpu->cpu_model = models[i];
        cpu->a[0] = DATA_ADDR + 1;
        uint16_t code[] = {0x4ED0}; // JMP (A0)
        write_words(CODE_ADDR, code, 1);
        run_n(cpu, 2);
        ASSERT_EQ_INT((int)VEC(3), (int)cpu->pc);
        ASSERT_EQ_INT(3, (int)frame_vector(cpu));
        ASSERT_EQ_INT((int)CODE_ADDR, (int)memory_read_uint32(cpu->a[7] + 2));
        if (models[i] == CPU_MODEL_68040) {
            ASSERT_EQ_INT(2, (int)frame_format(cpu));
            ASSERT_EQ_INT((int)DATA_ADDR, (int)memory_read_uint32(cpu->a[7] + 8)); // A0 cleared
        } else {
            ASSERT_EQ_INT(0xB, (int)frame_format(cpu));
        }
        cpu->cpu_model = CPU_MODEL_68020;
    }
}

TEST(movec_has_caar_but_no_mmu_registers) {
    cpu_t *cpu = make_68020();
    cpu->d[0] = 0x000000FCu;
    uint16_t code[] = {0x4E7B, 0x0802, 0x4E7A, 0x2802, 0x4E7B, 0x0003}; // ->CAAR, CAAR->D2, ->TC
    write_words(CODE_ADDR, code, 6);
    run_n(cpu, 2);
    ASSERT_EQ_INT((int)cpu->d[2], 0xFC);
    run_n(cpu, 1); // $003 (the 040's TC) is no 020 control register
    ASSERT_EQ_INT((int)cpu->pc, (int)VEC(4));
}

TEST(callm_rtm_type0_roundtrip) {
    cpu_t *cpu = make_68020();
    // Descriptor: opt 000, type $00; entry, data area pointer.  The entry word
    // names A6 for the data area pointer; the module is a single RTM A6.
    memory_write_uint32(DATA_ADDR + 0, 0x00000000u);
    memory_write_uint32(DATA_ADDR + 4, MOD_ENTRY);
    memory_write_uint32(DATA_ADDR + 8, 0x12345678u);
    memory_write_uint16(MOD_ENTRY, 0xE000); // D/A = 1, register 6
    memory_write_uint16(MOD_ENTRY + 2, 0x06CE); // RTM A6
    uint16_t code[] = {0x06D0, 0x0004, 0x4E71}; // CALLM #4,(A0); NOP
    write_words(CODE_ADDR, code, 3);
    cpu->a[0] = DATA_ADDR;
    cpu->a[6] = 0xAAAA5555u;
    cpu->a[7] = STACK_TOP - 4; // four bytes of arguments already pushed
    write_ccr(cpu, 0x15);
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)(MOD_ENTRY + 2));
    ASSERT_EQ_INT((int)cpu->a[6], 0x12345678);
    uint32_t frame = STACK_TOP - 4 - 0x18;
    ASSERT_EQ_INT((int)cpu->a[7], (int)frame);
    ASSERT_EQ_INT(memory_read_uint16(frame + 0x00), 0x0000); // opt/type
    ASSERT_EQ_INT(memory_read_uint16(frame + 0x02), 0x15); // caller's CCR
    ASSERT_EQ_INT(memory_read_uint16(frame + 0x04), 4); // argument count
    ASSERT_EQ_INT((int)memory_read_uint32(frame + 0x08), (int)DATA_ADDR);
    ASSERT_EQ_INT((int)memory_read_uint32(frame + 0x0C), (int)(CODE_ADDR + 4));
    ASSERT_EQ_INT((int)memory_read_uint32(frame + 0x10), (int)0xAAAA5555u);
    ASSERT_EQ_INT((int)memory_read_uint32(frame + 0x14), (int)(STACK_TOP - 4));
    write_ccr(cpu, 0);
    run_n(cpu, 1); // RTM A6
    ASSERT_EQ_INT((int)cpu->pc, (int)(CODE_ADDR + 4));
    ASSERT_EQ_INT((int)cpu->a[6], (int)0xAAAA5555u);
    ASSERT_EQ_INT((int)cpu->a[7], (int)STACK_TOP); // frame and arguments gone
    ASSERT_EQ_INT(read_ccr(cpu), 0x15);
}

TEST(callm_type1_and_bad_rtm_frame_take_format_error) {
    cpu_t *cpu = make_68020();
    memory_write_uint32(DATA_ADDR + 0, 0x01000000u); // type $01: access-level change
    memory_write_uint32(DATA_ADDR + 4, MOD_ENTRY);
    uint16_t code[] = {0x06D0, 0x0000};
    write_words(CODE_ADDR, code, 2);
    cpu->a[0] = DATA_ADDR;
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)VEC(14));
    ASSERT_EQ_INT((int)memory_read_uint32(cpu->a[7] + 2), (int)CODE_ADDR); // PC of the CALLM
    // An RTM over a frame with an unknown option
    cpu = make_68020();
    memory_write_uint16(STACK_TOP - 0x18, 0x4000); // opt 010
    cpu->a[7] = STACK_TOP - 0x18;
    uint16_t rtm[] = {0x06C8}; // RTM A0
    write_words(CODE_ADDR, rtm, 1);
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)VEC(14));
}

TEST(empty_pmmu_socket_takes_fline) {
    static const uint16_t ops[][2] = {
        {0xF010, 0x4000}, // PMOVE (A0),TC
        {0xF080, 0x0010}, // PBBS
        {0xF043, 0x0000}, // PSBS D3
        {0xF010, 0x8215}, // PTESTR #5,(A0),#0
    };
    for (unsigned i = 0; i < sizeof ops / sizeof ops[0]; i++) {
        cpu_t *cpu = make_68020();
        cpu->a[0] = DATA_ADDR;
        write_words(CODE_ADDR, ops[i], 2);
        run_n(cpu, 1);
        ASSERT_EQ_INT((int)cpu->pc, (int)VEC(11));
        ASSERT_EQ_INT((int)memory_read_uint32(cpu->a[7] + 2), (int)CODE_ADDR);
    }
    // PSAVE checks the privilege before it asks the coprocessor
    cpu_t *cpu = make_68020();
    uint16_t psave[] = {0xF110}; // PSAVE (A0)
    write_words(CODE_ADDR, psave, 1);
    cpu->a[0] = DATA_ADDR;
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)VEC(11));
    cpu = make_68020();
    write_words(CODE_ADDR, psave, 1);
    cpu->a[0] = DATA_ADDR;
    cpu_set_sr(cpu, 0x0000); // user state
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)VEC(8));
}

TEST(fpu_answers_on_the_coprocessor_interface) {
    cpu_t *cpu = make_68020();
    cpu->d[0] = 7;
    uint16_t code[] = {0xF200, 0x4000, 0xF201, 0x6000}; // FMOVE.L D0,FP0; FMOVE.L FP0,D1
    write_words(CODE_ADDR, code, 4);
    run_n(cpu, 2);
    ASSERT_EQ_INT((int)cpu->d[1], 7);
}

// ============================================================================
// The MC68851
// ============================================================================

TEST(p851_pmove_registers_and_pcsr) {
    cpu_t *cpu = make_68020();
    mmu_state_t *mmu = attach_mmu(cpu, MMU_PMMU_68851);
    // TC from a data register (an 851 form the 030 lacks), E clear
    cpu->d[0] = 0x00C08800u;
    // Root pointers A and B
    memory_write_uint32(DATA_ADDR + 0, 0x7FFF0002u);
    memory_write_uint32(DATA_ADDR + 4, 0x00010000u);
    memory_write_uint32(DATA_ADDR + 8, 0x7FFF0002u);
    memory_write_uint32(DATA_ADDR + 12, 0x00020000u);
    cpu->a[0] = DATA_ADDR;
    cpu->a[1] = DATA_ADDR + 8;
    cpu->d[3] = 0xFFFFFFFFu;
    uint16_t code[] = {
        0xF000, 0x4000, // PMOVE D0,TC
        0xF010, 0x4C00, // PMOVE (A0),CRP
        0xF011, 0x4C00, // PMOVE (A1),CRP
        0xF010, 0x4C00, // PMOVE (A0),CRP (in the root pointer table already)
        0xF003, 0x5000, // PMOVE D3,CAL
        0xF003, 0x5800, // PMOVE D3,SCC
        0xF003, 0x5C00, // PMOVE D3,AC
        0xF003, 0x7400 | (2 << 2), // PMOVE D3,BAC2
        0xF004, 0x6600, // PMOVE PCSR,D4
    };
    write_words(CODE_ADDR, code, (int)(sizeof code / 2));
    run_n(cpu, 2);
    ASSERT_EQ_INT((int)mmu->tc, 0x00C08800);
    ASSERT_EQ_INT(mmu->pcsr, PCSR851_F | 0); // new task alias 0
    run_n(cpu, 1);
    ASSERT_EQ_INT(mmu->pcsr, PCSR851_F | 1);
    run_n(cpu, 1);
    ASSERT_EQ_INT(mmu->pcsr, 0); // found: alias 0, nothing flushed
    run_n(cpu, 5);
    ASSERT_EQ_INT(mmu->cal, 0xE0); // bits 7:5 only
    ASSERT_EQ_INT(mmu->scc, 0xFF);
    ASSERT_EQ_INT(mmu->ac, AC851_WRITABLE);
    ASSERT_EQ_INT(mmu->bac[2], BAC851_WRITABLE);
    ASSERT_EQ_INT((int)(cpu->d[4] & 0xFFFF), 0);
    detach_mmu(cpu, mmu);
}

TEST(p851_refuses_030_only_encodings) {
    static const uint16_t ops[][2] = {
        {0xF010, 0x0800}, // PMOVE (A0),TT0
        {0xF010, 0x4D00}, // PMOVEFD (A0),CRP
        {0xF000, 0x4C00}, // PMOVE D0,CRP (no register-direct root)
        {0xF010, 0x6400}, // PMOVE (A0),PCSR (read-only)
    };
    for (unsigned i = 0; i < sizeof ops / sizeof ops[0]; i++) {
        cpu_t *cpu = make_68020();
        mmu_state_t *mmu = attach_mmu(cpu, MMU_PMMU_68851);
        cpu->a[0] = DATA_ADDR;
        write_words(CODE_ADDR, ops[i], 2);
        run_n(cpu, 1);
        ASSERT_EQ_INT((int)cpu->pc, (int)VEC(11));
        detach_mmu(cpu, mmu);
    }
}

TEST(p851_privilege_pvalid_and_post_exceptions) {
    // PMOVE in the user state: privilege violation
    cpu_t *cpu = make_68020();
    mmu_state_t *mmu = attach_mmu(cpu, MMU_PMMU_68851);
    uint16_t pmove[] = {0xF000, 0x4200}; // PMOVE TC,D0
    write_words(CODE_ADDR, pmove, 2);
    cpu_set_sr(cpu, 0x0000);
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)VEC(8));
    detach_mmu(cpu, mmu);
    // PVALID is not privileged; with module operations off it always takes
    // the access-level exception, post-instruction (Format $2)
    cpu = make_68020();
    mmu = attach_mmu(cpu, MMU_PMMU_68851);
    uint16_t pvalid[] = {0xF010, 0x2800}; // PVALID VAL,(A0)
    write_words(CODE_ADDR, pvalid, 2);
    cpu->a[0] = DATA_ADDR;
    cpu_set_sr(cpu, 0x0000);
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)VEC(58));
    ASSERT_EQ_INT((int)frame_format(cpu), 2);
    ASSERT_EQ_INT((int)memory_read_uint32(cpu->a[7] + 2), (int)(CODE_ADDR + 4));
    ASSERT_EQ_INT((int)memory_read_uint32(cpu->a[7] + 8), (int)CODE_ADDR);
    detach_mmu(cpu, mmu);
    // PTEST with translation off: the 851's illegal-operation exception
    cpu = make_68020();
    mmu = attach_mmu(cpu, MMU_PMMU_68851);
    uint16_t ptest[] = {0xF010, 0x9E15}; // PTESTR #5,(A0),#7
    write_words(CODE_ADDR, ptest, 2);
    cpu->a[0] = DATA_ADDR;
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)VEC(57));
    ASSERT_EQ_INT((int)frame_format(cpu), 2);
    detach_mmu(cpu, mmu);
    // An inconsistent TC with E set: configuration error, E cleared
    cpu = make_68020();
    mmu = attach_mmu(cpu, MMU_PMMU_68851);
    cpu->d[0] = 0x80C08000u; // IS+PS+TIA = 0+12+8 != 32
    write_words(CODE_ADDR, pmove, 2);
    memory_write_uint16(CODE_ADDR + 2, 0x4000); // PMOVE D0,TC
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)VEC(56));
    ASSERT_EQ_INT((int)frame_format(cpu), 2);
    ASSERT_EQ_INT((int)frame_vector(cpu), 56);
    ASSERT_TRUE(!mmu->enabled);
    detach_mmu(cpu, mmu);
}

// Identity map the low 16 MB in 1 MB blocks, except logical $300000 ->
// physical $100000, and leave logical $400000 invalid.  TC: IS 8, TIA 4,
// TIB 8, PS 12.
static void build_tables(void) {
    for (uint32_t i = 0; i < 16; i++)
        memory_write_uint32(TABLE_A + 4 * i, (i << 20) | DESC_DT_PAGE);
    memory_write_uint32(TABLE_A + 4 * 3, 0x00100000u | DESC_DT_PAGE);
    memory_write_uint32(TABLE_A + 4 * 4, 0);
}

TEST(p851_translates_and_ptests) {
    cpu_t *cpu = make_68020();
    mmu_state_t *mmu = attach_mmu(cpu, MMU_PMMU_68851);
    build_tables();
    memory_write_uint32(DATA_ADDR + 0, 0x7FFF0002u); // CRP: short table at TABLE_A
    memory_write_uint32(DATA_ADDR + 4, TABLE_A);
    memory_write_uint32(DATA_ADDR + 8, 0x80C84800u); // TC: E, PS 12, IS 8, TIA 4, TIB 8
    memory_write_uint32(0x100010, 0xCAFEF00Du);
    cpu->a[0] = DATA_ADDR;
    cpu->a[1] = DATA_ADDR + 8;
    cpu->a[2] = 0x00300010u;
    cpu->a[3] = 0x00400000u;
    uint16_t code[] = {
        0xF010, 0x4C00, // PMOVE (A0),CRP
        0xF011, 0x4000, // PMOVE (A1),TC
        0x2039, 0x0030, 0x0010, // MOVE.L $300010,D0
        0xF012, 0x9E15, // PTESTR #5,(A2),#7
        0xF08A, 0x0010, // PBIS (not taken)
        0xF013, 0x9E15, // PTESTR #5,(A3),#7
        0xF043, 0x000A, // PSIS D3
        0xF08A, 0x0010, // PBIS (taken)
    };
    write_words(CODE_ADDR, code, (int)(sizeof code / 2));
    run_n(cpu, 3);
    ASSERT_TRUE(mmu->enabled);
    ASSERT_EQ_INT((int)cpu->d[0], (int)0xCAFEF00Du);
    run_n(cpu, 1);
    ASSERT_EQ_INT(mmu->mmusr & (MMUSR_I | MMUSR_B), 0);
    ASSERT_EQ_INT(mmu->mmusr & 7, 1); // one level searched
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)(CODE_ADDR + 22));
    run_n(cpu, 2);
    ASSERT_TRUE((mmu->mmusr & MMUSR_I) != 0);
    ASSERT_EQ_INT((int)(cpu->d[3] & 0xFF), 0xFF);
    uint32_t pbis = cpu->pc;
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)(pbis + 2 + 0x10));
    detach_mmu(cpu, mmu);
}

TEST(p851_pdbcc_and_ptrapcc) {
    cpu_t *cpu = make_68020();
    mmu_state_t *mmu = attach_mmu(cpu, MMU_PMMU_68851);
    mmu->mmusr = 0; // every "set" condition false
    cpu->d[1] = 2;
    uint16_t code[] = {
        0xF049, 0x0000, 0xFFFC, // PDBBS D1,* (loops while B clear and D1 != -1)
        0xF07C, 0x0001, // PTRAPBC
    };
    write_words(CODE_ADDR, code, 5);
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)CODE_ADDR); // branched back
    run_n(cpu, 2);
    ASSERT_EQ_INT((int)(cpu->d[1] & 0xFFFF), 0xFFFF);
    ASSERT_EQ_INT((int)cpu->pc, (int)(CODE_ADDR + 6)); // fell through at -1
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)VEC(7));
    ASSERT_EQ_INT((int)frame_format(cpu), 2);
    detach_mmu(cpu, mmu);
}

TEST(p851_psave_prestore) {
    cpu_t *cpu = make_68020();
    mmu_state_t *mmu = attach_mmu(cpu, MMU_PMMU_68851);
    mmu->srp = 0x7FFF000200011110ull;
    mmu->crp = 0x7FFF000300022220ull;
    mmu->cal = 0x40;
    mmu->val = 0xA0;
    mmu->scc = 0x5A;
    mmu->mmusr = 0x0404;
    uint16_t code[] = {0xF127, 0xF15F}; // PSAVE -(A7); PRESTORE (A7)+
    write_words(CODE_ADDR, code, 2);
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->a[7], (int)(STACK_TOP - MMU851_FRAME_IDLE_BYTES));
    uint32_t f = cpu->a[7];
    ASSERT_EQ_INT(memory_read_uint16(f), 0xC020);
    ASSERT_EQ_INT((int)memory_read_uint32(f + 4), (int)0x04045A4Au); // PSR, SCC, CAL, VAL
    ASSERT_EQ_INT((int)memory_read_uint32(f + 8), 0x00011110);
    ASSERT_EQ_INT((int)memory_read_uint32(f + 12), 0x7FFF0002);
    mmu->srp = mmu->crp = 0;
    mmu->cal = mmu->val = mmu->scc = 0;
    mmu->mmusr = 0;
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->a[7], (int)STACK_TOP);
    ASSERT_TRUE(mmu->srp == 0x7FFF000200011110ull);
    ASSERT_TRUE(mmu->crp == 0x7FFF000300022220ull);
    ASSERT_EQ_INT(mmu->cal, 0x40);
    ASSERT_EQ_INT(mmu->val, 0xA0);
    ASSERT_EQ_INT(mmu->scc, 0x5A);
    ASSERT_EQ_INT(mmu->mmusr, 0x0404);
    // An enabled breakpoint makes the 76-byte frame
    mmu->bac[2] = BAC851_BPE | 5;
    mmu->bad[2] = 0x4E71;
    cpu->pc = CODE_ADDR;
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->a[7], (int)(STACK_TOP - MMU851_FRAME_BKPT_BYTES));
    ASSERT_EQ_INT(memory_read_uint16(cpu->a[7]), 0xC048);
    ASSERT_EQ_INT((int)memory_read_uint32(cpu->a[7] + 4 + 8), (int)0x80054E71u); // BAC2:BAD2
    cpu->a[7] = STACK_TOP;
    // An unknown frame format: format error, nothing restored
    memory_write_uint32(STACK_TOP - 4, 0x99000000u);
    cpu->a[7] = STACK_TOP - 4;
    cpu->pc = CODE_ADDR + 2;
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->pc, (int)VEC(14));
    ASSERT_EQ_INT(mmu->scc, 0x5A);
    // The null frame: four bytes, no register altered
    cpu = make_68020();
    cpu->mmu = mmu;
    g_mmu = mmu;
    memory_write_uint32(STACK_TOP - 4, 0);
    cpu->a[7] = STACK_TOP - 4;
    cpu->pc = CODE_ADDR + 2;
    run_n(cpu, 1);
    ASSERT_EQ_INT((int)cpu->a[7], (int)STACK_TOP);
    ASSERT_EQ_INT(mmu->scc, 0x5A);
    detach_mmu(cpu, mmu);
}

TEST(p851_pflushr_drops_root_pointer_table_entry) {
    cpu_t *cpu = make_68020();
    mmu_state_t *mmu = attach_mmu(cpu, MMU_PMMU_68851);
    memory_write_uint32(DATA_ADDR + 0, 0x7FFF0002u);
    memory_write_uint32(DATA_ADDR + 4, 0x00010000u);
    cpu->a[0] = DATA_ADDR;
    uint16_t code[] = {0xF010, 0x4C00, 0xF010, 0xA000, 0xF010, 0x4C00}; // CRP; PFLUSHR (A0); CRP
    write_words(CODE_ADDR, code, 6);
    run_n(cpu, 1);
    ASSERT_EQ_INT(mmu->pcsr, PCSR851_F | 0);
    run_n(cpu, 1);
    ASSERT_EQ_INT(mmu->rpt_valid, 0);
    run_n(cpu, 1);
    ASSERT_EQ_INT(mmu->pcsr, PCSR851_F | 0); // loaded afresh, not found
    detach_mmu(cpu, mmu);
}

TEST(p851_reset_clears_enables) {
    cpu_t *cpu = make_68020();
    mmu_state_t *mmu = attach_mmu(cpu, MMU_PMMU_68851);
    mmu->tc = 0x80C84800u;
    mmu->enabled = true;
    mmu->bac[0] = BAC851_BPE | 3;
    mmu->ac = AC851_MC | AC851_ALC_MASK | 1;
    mmu->scc = 0x11;
    memory_write_uint32(0, STACK_TOP);
    memory_write_uint32(4, CODE_ADDR);
    cpu_reset_to_vector_68030(cpu);
    ASSERT_EQ_INT((int)mmu->tc, 0x00C84800); // only E
    ASSERT_TRUE(!mmu->enabled);
    ASSERT_EQ_INT(mmu->bac[0], 3);
    ASSERT_EQ_INT(mmu->ac, AC851_MC | 1);
    ASSERT_EQ_INT(mmu->scc, 0x11);
    detach_mmu(cpu, mmu);
    for (uint32_t n = 2; n < 64; n++)
        memory_write_uint32(4 * n, VEC(n));
}

int main(void) {
    test_context_t *ctx = test_harness_init();
    if (!ctx) {
        fprintf(stderr, "harness init failed\n");
        return 1;
    }

    RUN(cacr_stores_only_e_and_f);
    RUN(trace_follows_a_forced_trap);
    RUN(trace_taken_after_an_sr_write_that_clears_t1);
    RUN(traced_stop_traces_and_does_not_stop);
    RUN(instructions_not_executed_are_not_traced);
    RUN(the_68000_traces_too);
    RUN(stack_pointer_accessors_follow_s_and_m);
    RUN(trap_with_m_set_stacks_on_the_master_stack);
    RUN(trap_from_user_with_m_set_round_trips);
    RUN(interrupt_with_m_set_pushes_a_throwaway_frame);
    RUN(interrupt_without_m_pushes_one_frame);
    RUN(the_68030_traps_mc68851_only_encodings);
    RUN(the_68030_runs_pmove_tc_to_postincrement);
    RUN(the_68030_tc_check_stops_at_the_first_zero_tix);
    RUN(odd_pc_takes_the_address_error);
    RUN(movec_has_caar_but_no_mmu_registers);
    RUN(callm_rtm_type0_roundtrip);
    RUN(callm_type1_and_bad_rtm_frame_take_format_error);
    RUN(empty_pmmu_socket_takes_fline);
    RUN(fpu_answers_on_the_coprocessor_interface);
    RUN(p851_pmove_registers_and_pcsr);
    RUN(p851_refuses_030_only_encodings);
    RUN(p851_privilege_pvalid_and_post_exceptions);
    RUN(p851_translates_and_ptests);
    RUN(p851_pdbcc_and_ptrapcc);
    RUN(p851_psave_prestore);
    RUN(p851_pflushr_drops_root_pointer_table_entry);
    RUN(p851_reset_clears_enables);

    test_harness_destroy(ctx);
    printf("[cpu020] all tests passed\n");
    return 0;
}
