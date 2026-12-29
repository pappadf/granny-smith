// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// test.c — directed unit tests for the PPC (MPC601) core
// (src/core/cpu/ppc/).
//
// Written when no public 601 instruction-level test corpus existed (the
// core's largest correctness risk).  One does now — see
// suites/ppc_vectors — and these stay the place where a manual-cited rule
// is pinned in our own words.  They are directed semantics tests
// written from the 601UM chapter-10 RTL and chapter-5 exception tables:
// carry/overflow/record-form matrices, rotate-mask edges, every POWER
// holdover against its documented RTL (MQ side effects included), the SPR
// read/write asymmetries, the exception model, and the §5.4.6 alignment
// rules.  Encodings are built by the helpers below (chapter-10 field
// layouts); the same words are cross-checked against the objdump-validated
// disassembler so a field-layout typo here cannot silently agree with the
// same typo in the decoder.

#include "ppc_internal.h"

#include "harness.h"
#include "memory.h"
#include "ppc_disasm.h"
#include "ppc_softfp.h" // PPC_FPSCR_* bit names
#include "predecode.h"
#include "scheduler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_ASSERT_COUNTING
#include "test_assert.h"

static ppc_t *P;

// === Encoders (601UM chapter-10 field layouts) ===
static uint32_t e_d(uint32_t op, uint32_t rt, uint32_t ra, uint32_t imm16) {
    return (op << 26) | (rt << 21) | (ra << 16) | (imm16 & 0xFFFFu);
}
static uint32_t e_x(uint32_t rt, uint32_t ra, uint32_t rb, uint32_t xo, uint32_t rc) {
    return (31u << 26) | (rt << 21) | (ra << 16) | (rb << 11) | (xo << 1) | rc;
}
static uint32_t e_xo(uint32_t rt, uint32_t ra, uint32_t rb, uint32_t oe, uint32_t xo9, uint32_t rc) {
    return (31u << 26) | (rt << 21) | (ra << 16) | (rb << 11) | (oe << 10) | (xo9 << 1) | rc;
}
static uint32_t e_rlw(uint32_t op, uint32_t rs, uint32_t ra, uint32_t sh, uint32_t mb, uint32_t me, uint32_t rc) {
    return (op << 26) | (rs << 21) | (ra << 16) | (sh << 11) | (mb << 6) | (me << 1) | rc;
}
static uint32_t e_bc(uint32_t bo, uint32_t bi, int32_t bd, uint32_t aa, uint32_t lk) {
    return (16u << 26) | (bo << 21) | (bi << 16) | ((uint32_t)bd & 0xFFFCu) | (aa << 1) | lk;
}
// Opcode-63 X-form (mffs, mtfsb0/mtfsb1, fcmpu/fcmpo)
static uint32_t e_x63(uint32_t d, uint32_t a, uint32_t b, uint32_t xo, uint32_t rc) {
    return (63u << 26) | (d << 21) | (a << 16) | (b << 11) | (xo << 1) | rc;
}
static uint32_t e_bcctr(uint32_t bo, uint32_t bi, uint32_t lk) {
    return (19u << 26) | (bo << 21) | (bi << 16) | (528u << 1) | lk;
}
static uint32_t e_spr(uint32_t rt, uint32_t spr, int to_spr) {
    uint32_t f = ((spr & 0x1Fu) << 16) | ((spr >> 5) << 11);
    return (31u << 26) | (rt << 21) | f | ((to_spr ? 467u : 339u) << 1);
}

// === Execution helpers ===

// Write one instruction at `addr` and execute exactly n instructions
// starting there.
static void run_at(uint32_t addr, int n) {
    P->pc = addr;
    uint32_t budget = (uint32_t)n;
    ppc_run(P, &budget);
}

static void step1(uint32_t iw) {
    memory_write_uint32(0x1000, iw);
    run_at(0x1000, 1);
}

// Execute one instruction and cross-check the decoder against the
// objdump-validated disassembler: an executed word must disassemble, and
// expected-illegal words must not.
static void step1_valid(uint32_t iw) {
    ppc_insn ins;
    ppc_disassemble(iw, 0x1000, &ins);
    CHECK(ins.status == PPC_DIS_OK);
    step1(iw);
}

// Reset to a clean 601 supervisor state with EP cleared so exception
// vectors land at $00000xxx (mapped RAM), translation off, FP on.  The
// model is pinned explicitly: ppc_reset preserves cpu_model, and the 604
// section below flips it.
static void fresh(void) {
    P->wire.cpu_model = CPU_MODEL_PPC601;
    ppc_reset(P);
    P->msr = PPC_MSR_ME | PPC_MSR_FP;
    ppc_update_active_maps(P);
}

// Give every segment a T=1 memory-forced identity mapping (the HWInit
// state, $87F0000n) so MSR[DT] tests translate EA=PA — with zeroed SRs a
// DT=1 access would take the loud T=0 DSI instead.
static void identity_segments(void) {
    for (uint32_t i = 0; i < 16; i++)
        P->sr[i] = 0x87F00000u | i;
}

// === Tests ===

static void test_reset_state(void) {
    ppc_reset(P);
    CHECK_EQ(P->msr, 0x00001040u); // ME + EP (601UM Table 5-8)
    CHECK_EQ(P->pc, 0xFFF00100u);
    CHECK_EQ(P->pvr, 0x00010001u);
    CHECK_EQ(P->hid0, 0x80010080u);
    CHECK_EQ(P->cr, 0);
    CHECK_EQ(P->gpr[1], 0);
}

// addic/addc/adde carry and add/addo overflow matrices
static void test_add_carry_overflow(void) {
    static const struct {
        uint32_t a, b;
        uint32_t r;
        int ca, ov;
    } v[] = {
        {1,           2,           3,           0, 0},
        {0xFFFFFFFFu, 1,           0,           1, 0},
        {0x7FFFFFFFu, 1,           0x80000000u, 0, 1},
        {0x80000000u, 0x80000000u, 0,           1, 1},
        {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFEu, 1, 0},
    };
    for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        fresh();
        P->gpr[4] = v[i].a;
        P->gpr[5] = v[i].b;
        step1_valid(e_xo(3, 4, 5, 1, 10, 0)); // addco r3,r4,r5
        CHECK_EQ(P->gpr[3], v[i].r);
        CHECK_EQ((P->xer & PPC_XER_CA) != 0, v[i].ca);
        CHECK_EQ((P->xer & PPC_XER_OV) != 0, v[i].ov);
    }
    // adde chains the carry
    fresh();
    P->gpr[4] = 0xFFFFFFFFu;
    P->gpr[5] = 1;
    memory_write_uint32(0x1000, e_xo(3, 4, 5, 0, 10, 0)); // addc: CA=1
    memory_write_uint32(0x1004, e_xo(6, 4, 4, 0, 138, 0)); // adde r6,r4,r4 (+CA)
    run_at(0x1000, 2);
    CHECK_EQ(P->gpr[3], 0);
    CHECK_EQ(P->gpr[6], 0xFFFFFFFFu); // FFFFFFFF+FFFFFFFF+1
    CHECK(P->xer & PPC_XER_CA);
    // addze/addme
    fresh();
    P->xer = PPC_XER_CA;
    P->gpr[4] = 41;
    step1_valid(e_xo(3, 4, 0, 0, 202, 0)); // addze
    CHECK_EQ(P->gpr[3], 42);
    fresh();
    P->xer = 0;
    P->gpr[4] = 42;
    step1_valid(e_xo(3, 4, 0, 0, 234, 0)); // addme: 42 + (-1) + 0
    CHECK_EQ(P->gpr[3], 41);
    CHECK(P->xer & PPC_XER_CA); // 42 + FFFFFFFF carries
    // SO is sticky: a later non-overflowing op keeps it
    fresh();
    P->gpr[4] = 0x7FFFFFFFu;
    P->gpr[5] = 1;
    memory_write_uint32(0x1000, e_xo(3, 4, 5, 1, 10, 0)); // addco → OV+SO
    memory_write_uint32(0x1004, e_xo(3, 5, 5, 1, 10, 0)); // 1+1: OV clears, SO stays
    run_at(0x1000, 2);
    CHECK(!(P->xer & PPC_XER_OV));
    CHECK(P->xer & PPC_XER_SO);
}

static void test_subf_carry(void) {
    // subfc: CA = NOT borrow (~a + b + 1 carries)
    fresh();
    P->gpr[4] = 1;
    P->gpr[5] = 2;
    step1_valid(e_xo(3, 4, 5, 0, 8, 0)); // subfc r3,r4,r5 = 2-1
    CHECK_EQ(P->gpr[3], 1);
    CHECK(P->xer & PPC_XER_CA);
    fresh();
    P->gpr[4] = 2;
    P->gpr[5] = 1;
    step1_valid(e_xo(3, 4, 5, 0, 8, 0)); // 1-2 borrows
    CHECK_EQ(P->gpr[3], 0xFFFFFFFFu);
    CHECK(!(P->xer & PPC_XER_CA));
    // subfic
    fresh();
    P->gpr[4] = 3;
    step1_valid(e_d(8, 3, 4, 10)); // subfic r3,r4,10
    CHECK_EQ(P->gpr[3], 7);
    CHECK(P->xer & PPC_XER_CA);
    // neg of most-negative
    fresh();
    P->gpr[4] = 0x80000000u;
    step1_valid(e_xo(3, 4, 0, 1, 104, 0)); // nego
    CHECK_EQ(P->gpr[3], 0x80000000u);
    CHECK(P->xer & PPC_XER_OV);
}

static void test_record_and_compare(void) {
    fresh();
    P->gpr[4] = 0x80000000u;
    P->gpr[5] = 0;
    step1_valid(e_x(4, 3, 5, 444, 1)); // or. r3,r4,r5 (negative result)
    CHECK_EQ(P->cr >> 28, 8u); // LT
    fresh();
    P->gpr[4] = 0;
    step1_valid(e_d(28, 4, 3, 0xFF)); // andi. r3,r4,$FF → zero
    CHECK_EQ(P->cr >> 28, 2u); // EQ
    // cmpwi / cmplwi into cr5
    fresh();
    P->gpr[4] = 0xFFFFFFFFu; // -1 signed, huge unsigned
    step1_valid(e_d(11, 5 << 2, 4, 5)); // cmpwi cr5,r4,5
    CHECK_EQ((P->cr >> 8) & 0xFu, 8u); // LT signed
    step1_valid(e_d(10, 5 << 2, 4, 5)); // cmplwi cr5,r4,5
    CHECK_EQ((P->cr >> 8) & 0xFu, 4u); // GT unsigned
    // SO mirrors into the compare field
    fresh();
    P->xer = PPC_XER_SO;
    P->gpr[4] = 1;
    step1_valid(e_d(11, 0, 4, 1)); // cmpwi cr0,r4,1
    CHECK_EQ(P->cr >> 28, 3u); // EQ|SO
}

static void test_shifts(void) {
    fresh();
    P->gpr[4] = 0x80000001u;
    P->gpr[5] = 4;
    step1_valid(e_x(4, 3, 5, 24, 0)); // slw r3,r4,r5
    CHECK_EQ(P->gpr[3], 0x00000010u);
    P->gpr[5] = 32; // rb bit 26 set → zero
    step1_valid(e_x(4, 3, 5, 24, 0));
    CHECK_EQ(P->gpr[3], 0);
    // srawi: CA only when 1s shift out of a negative value
    fresh();
    P->gpr[4] = 0xFFFFFFF0u;
    step1_valid(e_x(4, 3, 4, 824, 0)); // srawi r3,r4,4 — no 1s lost
    CHECK_EQ(P->gpr[3], 0xFFFFFFFFu);
    CHECK(!(P->xer & PPC_XER_CA));
    P->gpr[4] = 0xFFFFFFF8u;
    step1_valid(e_x(4, 3, 4, 824, 0)); // srawi r3,r4,4 — a 1 shifts out
    CHECK_EQ(P->gpr[3], 0xFFFFFFFFu);
    CHECK(P->xer & PPC_XER_CA);
    P->gpr[4] = 0x00000008u; // positive: never CA
    step1_valid(e_x(4, 3, 4, 824, 0));
    CHECK(!(P->xer & PPC_XER_CA));
    // sraw with rb bit 26: fill with sign, CA if any 1 bits and negative
    fresh();
    P->gpr[4] = 0x80000000u;
    P->gpr[5] = 33;
    step1_valid(e_x(4, 3, 5, 792, 0));
    CHECK_EQ(P->gpr[3], 0xFFFFFFFFu);
    CHECK(P->xer & PPC_XER_CA);
    // -1 shifted by 32: every bit, all of them 1s, shifts out, so CA is set
    // although the result equals the source
    P->gpr[4] = 0xFFFFFFFFu;
    P->gpr[5] = 32;
    step1_valid(e_x(4, 3, 5, 792, 0));
    CHECK_EQ(P->gpr[3], 0xFFFFFFFFu);
    CHECK(P->xer & PPC_XER_CA);
    // positive, 32 or more: zero, no CA
    P->gpr[4] = 0x7FFFFFFFu;
    P->gpr[5] = 63;
    step1_valid(e_x(4, 3, 5, 792, 0));
    CHECK_EQ(P->gpr[3], 0);
    CHECK(!(P->xer & PPC_XER_CA));
}

static void test_rotates(void) {
    fresh();
    P->gpr[4] = 0x12345678u;
    step1_valid(e_rlw(21, 4, 3, 8, 0, 31, 0)); // rlwinm r3,r4,8,0,31
    CHECK_EQ(P->gpr[3], 0x34567812u);
    step1_valid(e_rlw(21, 4, 3, 0, 24, 31, 0)); // clrlwi 24 → low byte
    CHECK_EQ(P->gpr[3], 0x00000078u);
    // wrapping mask MB>ME
    step1_valid(e_rlw(21, 4, 3, 0, 28, 3, 0)); // mask = F000000F
    CHECK_EQ(P->gpr[3], 0x10000008u);
    // rlwimi inserts under mask
    fresh();
    P->gpr[4] = 0xAABBCCDDu;
    P->gpr[3] = 0x11223344u;
    step1_valid(e_rlw(20, 4, 3, 0, 0, 7, 0)); // insert top byte
    CHECK_EQ(P->gpr[3], 0xAA223344u);
    // rlwnm rotate by register
    fresh();
    P->gpr[4] = 0x000000FFu;
    P->gpr[5] = 8;
    step1_valid(e_rlw(23, 4, 3, 5, 0, 31, 0) | 0); // note: SH field = rb index
    CHECK_EQ(P->gpr[3], 0x0000FF00u);
}

static void test_mul_div(void) {
    fresh();
    P->gpr[4] = 0x10000u;
    P->gpr[5] = 0x10000u;
    step1_valid(e_x(3, 4, 5, 75, 0)); // mulhw
    CHECK_EQ(P->gpr[3], 1);
    step1_valid(e_xo(3, 4, 5, 1, 235, 0)); // mullwo — overflows
    CHECK_EQ(P->gpr[3], 0);
    CHECK(P->xer & PPC_XER_OV);
    fresh();
    P->gpr[4] = 0xFFFFFFFFu; // -1
    P->gpr[5] = 0xFFFFFFFFu;
    step1_valid(e_x(3, 4, 5, 11, 0)); // mulhwu: (2^32-1)^2 high
    CHECK_EQ(P->gpr[3], 0xFFFFFFFEu);
    step1_valid(e_d(7, 3, 4, 0xFFF9)); // mulli r3,r4,-7
    CHECK_EQ(P->gpr[3], 7);
    // divw signed + overflow determinism
    fresh();
    P->gpr[4] = 0xFFFFFFF9u; // -7
    P->gpr[5] = 2;
    step1_valid(e_xo(3, 4, 5, 0, 491, 0)); // divw
    CHECK_EQ(P->gpr[3], 0xFFFFFFFDu); // -3 (truncation toward zero)
    P->gpr[5] = 0;
    step1_valid(e_xo(3, 4, 5, 1, 491, 0)); // divwo by zero
    CHECK_EQ(P->gpr[3], 0); // deterministic undefined result
    CHECK(P->xer & PPC_XER_OV);
    fresh();
    P->gpr[4] = 0x80000000u;
    P->gpr[5] = 0xFFFFFFFFu;
    step1_valid(e_xo(3, 4, 5, 1, 491, 0)); // divwo INT_MIN/-1
    CHECK_EQ(P->gpr[3], 0);
    CHECK(P->xer & PPC_XER_OV);
    // divwu
    fresh();
    P->gpr[4] = 7;
    P->gpr[5] = 2;
    step1_valid(e_xo(3, 4, 5, 0, 459, 0));
    CHECK_EQ(P->gpr[3], 3);
}

// Two branches that fold to each other must not spin the sprint forever.
//
// ppc_record_fold excludes only a branch to its OWN address, so `A: b B` and
// `B: b A` both classify as folded, and the fold path consumed no budget slot.
// The sprint then never terminated: 100% host CPU, no timer, no interrupt and
// no debugger break, because ext_irq/dec_pending are only raised between
// sprints and emulated time stops at a sprint boundary.  Reachable from
// ordinary guest memory corruption -- two mutually-returning blrs after a
// smashed LR fold the same way.  ppc_run now allows a bounded number of folds
// per sprint (4x the initial budget, far above any real branch density, so
// ordinary code still folds at CPI 1.0).
//
// Without the bound this does not fail, it HANGS -- the honest shape for a
// liveness bug.
static void test_mutual_branch_fold_terminates(void) {
    fresh();
    memory_write_uint32(0x2000, e_bc(20, 0, 4, 0, 0)); // bc always, +4 -> $2004
    memory_write_uint32(0x2004, e_bc(20, 0, -4, 0, 0)); // bc always, -4 -> $2000
    uint32_t budget = 1000;
    P->pc = 0x2000;
    ppc_run(P, &budget);
    CHECK_EQ(budget, 0u); // ppc_run zeroes the budget on exit
    CHECK(P->pc == 0x2000u || P->pc == 0x2004u); // still inside the pair
}

// === Probed sprints (ppc_run_probed) ===

// Every PC the debugger's probe saw, and the one it stops at (1: none)
#define PROBE_LOG_MAX 4096
extern int (*stub_debug_probe)(void); // stub_debugger.c
static uint32_t s_probed[PROBE_LOG_MAX];
static uint32_t s_nprobed, s_probe_stop_pc;
static uint32_t s_probe_steps[8]; // times the instruction at $2000 + 4n was probed

static int log_probe(void) {
    if (s_nprobed < PROBE_LOG_MAX)
        s_probed[s_nprobed++] = P->pc;
    if (P->pc - 0x2000u < sizeof(s_probe_steps))
        s_probe_steps[(P->pc - 0x2000u) / 4]++;
    return P->pc == s_probe_stop_pc;
}

// A probed run from the current state, with the probe log cleared
static sched_probe_t run_probed(uint32_t slots, uint32_t stop_pc) {
    s_nprobed = 0;
    s_probe_stop_pc = stop_pc;
    memset(s_probe_steps, 0, sizeof(s_probe_steps));
    stub_debug_probe = log_probe;
    g_debug_sites = true;
    predecode_sites_changed();
    g_sprint_io.unrun_slots = 0;
    sched_probe_t probe = ppc_run_probed(P, &slots, P->pc);
    stub_debug_probe = NULL;
    g_debug_sites = false;
    predecode_sites_changed();
    CHECK_EQ(slots, 0u);
    return probe;
}

// A loop that folds two branches an iteration, one of them taken over an
// instruction that never runs:
//   $2000  addi r3,r3,1
//   $2004  b    $200C        (folds)
//   $2008  addi r4,r4,1      (never)
//   $200C  addi r5,r5,1
//   $2010  bdnz $2000        (folds)
//   $2014  addi r6,r6,1
//   $2018  b    $2018        (a branch to itself keeps its slot)
static void load_fold_loop(uint32_t ctr) {
    memory_write_uint32(0x2000, e_d(14, 3, 3, 1));
    memory_write_uint32(0x2004, e_bc(20, 0, 8, 0, 0));
    memory_write_uint32(0x2008, e_d(14, 4, 4, 1));
    memory_write_uint32(0x200C, e_d(14, 5, 5, 1));
    memory_write_uint32(0x2010, e_bc(16, 0, -16, 0, 0));
    memory_write_uint32(0x2014, e_d(14, 6, 6, 1));
    memory_write_uint32(0x2018, e_bc(20, 0, 0, 0, 0));
    P->ctr = ctr;
    P->pc = 0x2000;
}

// The debugger's probes leave the guest on the timeline it runs without
// them: the same slots end at the same instruction with the same registers,
// for every length of sprint, while every instruction is probed once --
// folded branches, their targets, and the ones after a branch not taken.
static void test_probed_sprint(void) {
    for (uint32_t slots = 1; slots <= 40; slots++) {
        fresh();
        load_fold_loop(10);
        uint32_t budget = slots;
        ppc_run(P, &budget);
        uint32_t pc = P->pc, ctr = P->ctr, r3 = P->gpr[3], r5 = P->gpr[5], r6 = P->gpr[6];

        fresh();
        load_fold_loop(10);
        CHECK_EQ(run_probed(slots, 1), SCHED_PROBE_DUE); // the last probe is the scheduler's
        CHECK_EQ(P->pc, pc);
        CHECK_EQ(P->ctr, ctr);
        CHECK_EQ(P->gpr[3], r3);
        CHECK_EQ(P->gpr[4], 0u);
        CHECK_EQ(P->gpr[5], r5);
        CHECK_EQ(P->gpr[6], r6);
    }
    // 20 slots: nine iterations of two, then the addi and the b, which on the
    // last slot does not fold.  The first instruction was probed before the
    // sprint, and the one it ends at is probed after it.
    fresh();
    load_fold_loop(10);
    run_probed(20, 1);
    CHECK_EQ(P->pc, 0x200Cu);
    CHECK_EQ(s_probe_steps[0], 9u);
    CHECK_EQ(s_probe_steps[1], 10u); // the folded branch
    CHECK_EQ(s_probe_steps[2], 0u); // jumped over
    CHECK_EQ(s_probe_steps[3], 9u); // its target
    CHECK_EQ(s_probe_steps[4], 9u); // the folded bdnz

    // A stop on a folded branch, and on a branch's target: before the
    // instruction there, with the rest of the sprint given back
    static const struct {
        uint32_t stop, r5, unrun;
    } stops[] = {
        {0x2004, 0, 19},
        {0x200C, 0, 19},
        {0x2010, 1, 18},
    };
    for (unsigned i = 0; i < sizeof(stops) / sizeof(stops[0]); i++) {
        fresh();
        load_fold_loop(10);
        CHECK_EQ(run_probed(20, stops[i].stop), SCHED_PROBE_STOP);
        CHECK_EQ(P->pc, stops[i].stop);
        CHECK_EQ(P->gpr[3], 1u);
        CHECK_EQ(P->gpr[5], stops[i].r5);
        CHECK_EQ(g_sprint_io.unrun_slots, stops[i].unrun);
    }
    g_sprint_io.unrun_slots = 0;

    // An interrupt at the sprint's entry: the handler's first instruction is
    // probed before it runs
    fresh();
    load_fold_loop(10);
    memory_write_uint32(0x500, 0x60000000u); // nop
    P->msr |= PPC_MSR_EE;
    P->dec_pending = 0;
    ppc_set_ext_irq(P, true);
    CHECK_EQ(run_probed(4, 0x500), SCHED_PROBE_STOP);
    CHECK_EQ(P->pc, 0x500u);
    CHECK_EQ(P->srr0, 0x2000u);
    CHECK_EQ(s_nprobed, 1u);
    ppc_set_ext_irq(P, false);

    // A fetch fault runs no instruction, and its handler is probed too
    fresh();
    memory_write_uint32(0x400, 0x60000000u); // nop
    P->msr |= PPC_MSR_IT;
    ppc_update_active_maps(P);
    ppc_context_sync(P); // no BAT maps $2000
    P->pc = 0x2000;
    CHECK_EQ(run_probed(4, 0x400), SCHED_PROBE_STOP);
    CHECK_EQ(P->pc, 0x400u);
    CHECK_EQ(g_sprint_io.unrun_slots, 4u);
    g_sprint_io.unrun_slots = 0;
    fresh();
}

// POWER holdovers against their 601UM RTL
static void test_power_arith(void) {
    fresh();
    P->gpr[4] = 0xFFFFFF00u;
    step1_valid(e_xo(3, 4, 0, 0, 360, 0)); // abs
    CHECK_EQ(P->gpr[3], 0x100u);
    P->gpr[4] = 0x80000000u;
    step1_valid(e_xo(3, 4, 0, 1, 360, 0)); // abso of INT_MIN
    CHECK_EQ(P->gpr[3], 0x80000000u);
    CHECK(P->xer & PPC_XER_OV);
    // nabs never overflows; OE=1 clears OV, keeps SO
    step1_valid(e_xo(3, 4, 0, 1, 488, 0)); // nabso
    CHECK_EQ(P->gpr[3], 0x80000000u);
    CHECK(!(P->xer & PPC_XER_OV));
    CHECK(P->xer & PPC_XER_SO); // sticky from the abso above
    // doz
    fresh();
    P->gpr[4] = 5;
    P->gpr[5] = 3;
    step1_valid(e_xo(3, 4, 5, 0, 264, 0)); // a > b → 0
    CHECK_EQ(P->gpr[3], 0);
    P->gpr[4] = 3;
    P->gpr[5] = 5;
    step1_valid(e_xo(3, 4, 5, 0, 264, 0));
    CHECK_EQ(P->gpr[3], 2);
    step1_valid(e_d(9, 3, 4, 10)); // dozi r3,r4,10
    CHECK_EQ(P->gpr[3], 7);
    step1_valid(e_d(9, 3, 4, 1)); // 3 > 1 → 0
    CHECK_EQ(P->gpr[3], 0);
    // mul: rD = high, MQ = low; Rc records on MQ
    fresh();
    P->gpr[4] = 0x10000u;
    P->gpr[5] = 0x12345u;
    step1_valid(e_xo(3, 4, 5, 0, 107, 1)); // mul. r3,r4,r5
    CHECK_EQ(P->gpr[3], 1);
    CHECK_EQ(P->mq, 0x23450000u);
    CHECK_EQ(P->cr >> 28, 4u); // CR0 reflects MQ (positive → GT)
    // div: (rA||MQ)/rB, remainder → MQ (sign follows dividend)
    fresh();
    P->gpr[4] = 0;
    P->mq = 100;
    P->gpr[5] = 7;
    step1_valid(e_xo(3, 4, 5, 0, 331, 0)); // div
    CHECK_EQ(P->gpr[3], 14);
    CHECK_EQ(P->mq, 2);
    fresh();
    P->gpr[4] = 0xFFFFFFFFu; // dividend -100 (64-bit sign through rA)
    P->mq = (uint32_t)-100;
    P->gpr[5] = 7;
    step1_valid(e_xo(3, 4, 5, 0, 331, 0));
    CHECK_EQ(P->gpr[3], (uint32_t)-14);
    CHECK_EQ(P->mq, (uint32_t)-2); // remainder sign follows dividend
    // div of INT64_MIN by -1: the quotient is unrepresentable, so the overflow
    // has to be recognised BEFORE the divide -- the shipping emcc/wasm build's
    // i64.div_s traps on this pair by specification rather than returning a
    // wrong answer.  The dividend is also assembled through unsigned, because
    // (int64_t)rA << 32 shifts into the sign bit for every rA >= $80000000,
    // which the -100 case just above already exercises.  Both show up under
    // MODE=sanitize; on native they are silent.
    fresh();
    P->gpr[4] = 0x80000000u; // rA||MQ = $8000000000000000
    P->mq = 0;
    P->gpr[5] = 0xFFFFFFFFu; // -1
    step1_valid(e_xo(3, 4, 5, 1, 331, 0)); // divo
    CHECK_EQ(P->gpr[3], 0x80000000u);
    CHECK_EQ(P->mq, 0u);
    CHECK(P->xer & PPC_XER_OV);
    // divs
    fresh();
    P->gpr[4] = (uint32_t)-100;
    P->gpr[5] = 7;
    step1_valid(e_xo(3, 4, 5, 0, 363, 0));
    CHECK_EQ(P->gpr[3], (uint32_t)-14);
    CHECK_EQ(P->mq, (uint32_t)-2);
    fresh();
    P->gpr[4] = 0x80000000u;
    P->gpr[5] = 0xFFFFFFFFu;
    step1_valid(e_xo(3, 4, 5, 1, 363, 0)); // divso INT_MIN/-1: documented values
    CHECK_EQ(P->gpr[3], 0x80000000u);
    CHECK_EQ(P->mq, 0);
    CHECK(P->xer & PPC_XER_OV);
}

static void test_power_masks_shifts(void) {
    // maskg: the three cases of the 601UM page
    fresh();
    P->gpr[4] = 8; // mstart
    P->gpr[5] = 15; // mstop
    step1_valid(e_x(4, 3, 5, 29, 0)); // maskg r3,r4,r5
    CHECK_EQ(P->gpr[3], 0x00FF0000u); // ones bits 8..15 (BE)
    P->gpr[4] = 16;
    P->gpr[5] = 15; // mstart = mstop+1 → all ones
    step1_valid(e_x(4, 3, 5, 29, 0));
    CHECK_EQ(P->gpr[3], 0xFFFFFFFFu);
    P->gpr[4] = 17;
    P->gpr[5] = 15; // mstart > mstop+1 → zeros in 16..16
    step1_valid(e_x(4, 3, 5, 29, 0));
    CHECK_EQ(P->gpr[3], 0xFFFF7FFFu);
    // maskir
    fresh();
    P->gpr[4] = 0xAAAAAAAAu; // rS
    P->gpr[3] = 0x11111111u; // rA
    P->gpr[5] = 0xFF00FF00u; // mask
    step1_valid(e_x(4, 3, 5, 541, 0));
    CHECK_EQ(P->gpr[3], 0xAA11AA11u);
    // rrib
    fresh();
    P->gpr[4] = 0x80000000u;
    P->gpr[3] = 0;
    P->gpr[5] = 4;
    step1_valid(e_x(4, 3, 5, 537, 0));
    CHECK_EQ(P->gpr[3], 0x08000000u);
    // sle / sleq
    fresh();
    P->gpr[4] = 0x12345678u;
    P->gpr[5] = 8;
    step1_valid(e_x(4, 3, 5, 153, 0)); // sle
    CHECK_EQ(P->gpr[3], 0x34567800u);
    CHECK_EQ(P->mq, 0x34567812u); // rotated word
    P->mq = 0x000000FFu;
    step1_valid(e_x(4, 3, 5, 217, 0)); // sleq merges old MQ under mask
    CHECK_EQ(P->gpr[3], 0x345678FFu);
    CHECK_EQ(P->mq, 0x34567812u);
    // sliq / slliq
    fresh();
    P->gpr[4] = 0x12345678u;
    step1_valid(e_x(4, 3, 4, 184, 0)); // sliq r3,r4,4
    CHECK_EQ(P->gpr[3], 0x23456780u);
    CHECK_EQ(P->mq, 0x23456781u);
    P->mq = 0x0000000Fu;
    step1_valid(e_x(4, 3, 4, 248, 0)); // slliq merges MQ
    CHECK_EQ(P->gpr[3], 0x2345678Fu);
    // sllq bit26 cases (64-bit shift second word)
    fresh();
    P->gpr[4] = 0xAABBCCDDu;
    P->gpr[5] = 8; // bit26 clear
    P->mq = 0x11223344u;
    step1_valid(e_x(4, 3, 5, 216, 0)); // sllq
    CHECK_EQ(P->gpr[3], 0xBBCCDD44u); // (rot & m) | (MQ & ~m)
    CHECK_EQ(P->mq, 0x11223344u); // MQ unaltered
    P->gpr[5] = 8 | 32; // bit26 set
    step1_valid(e_x(4, 3, 5, 216, 0));
    CHECK_EQ(P->gpr[3], 0x11223300u); // MQ & (ones<<8)
    // slq
    fresh();
    P->gpr[4] = 0x12345678u;
    P->gpr[5] = 8;
    step1_valid(e_x(4, 3, 5, 152, 0));
    CHECK_EQ(P->gpr[3], 0x34567800u);
    CHECK_EQ(P->mq, 0x34567812u);
    P->gpr[5] = 8 | 32;
    step1_valid(e_x(4, 3, 5, 152, 0)); // bit26 → zero result, MQ still set
    CHECK_EQ(P->gpr[3], 0);
    CHECK_EQ(P->mq, 0x34567812u);
    // sre / sreq / sriq / srliq / srq / srlq
    fresh();
    P->gpr[4] = 0x12345678u;
    P->gpr[5] = 8;
    step1_valid(e_x(4, 3, 5, 665, 0)); // sre
    CHECK_EQ(P->gpr[3], 0x00123456u);
    CHECK_EQ(P->mq, 0x78123456u);
    P->mq = 0xFF000000u;
    step1_valid(e_x(4, 3, 5, 729, 0)); // sreq merges MQ
    CHECK_EQ(P->gpr[3], 0xFF123456u);
    fresh();
    P->gpr[4] = 0x12345678u;
    step1_valid(e_x(4, 3, 8, 696, 0)); // sriq r3,r4,8
    CHECK_EQ(P->gpr[3], 0x00123456u);
    CHECK_EQ(P->mq, 0x78123456u);
    fresh();
    P->gpr[4] = 0x12345678u;
    P->gpr[5] = 8;
    P->mq = 0xAABBCCDDu;
    step1_valid(e_x(4, 3, 5, 728, 0)); // srlq bit26=0
    CHECK_EQ(P->gpr[3], 0xAA123456u); // (rot & ones>>8) | (MQ & ~..)
    CHECK_EQ(P->mq, 0xAABBCCDDu);
    P->gpr[5] = 8 | 32;
    step1_valid(e_x(4, 3, 5, 728, 0)); // bit26=1: MQ & (ones>>8)
    CHECK_EQ(P->gpr[3], 0x00BBCCDDu);
    // sraq / sraiq / srea CA
    fresh();
    P->gpr[4] = 0xFFFFFF01u; // negative, 1s in low byte
    P->gpr[5] = 8;
    step1_valid(e_x(4, 3, 5, 920, 0)); // sraq
    CHECK_EQ(P->gpr[3], 0xFFFFFFFFu);
    CHECK(P->xer & PPC_XER_CA); // 1s shifted out of a negative
    P->gpr[4] = 0xFFFFFF00u; // no 1s shifted out
    step1_valid(e_x(4, 3, 5, 920, 0));
    CHECK(!(P->xer & PPC_XER_CA));
    fresh();
    P->gpr[4] = 0xFFFFFF01u;
    step1_valid(e_x(4, 3, 8, 952, 0)); // sraiq r3,r4,8
    CHECK_EQ(P->gpr[3], 0xFFFFFFFFu);
    CHECK(P->xer & PPC_XER_CA);
    // rlmi
    fresh();
    P->gpr[4] = 0x000000FFu;
    P->gpr[5] = 8;
    P->gpr[3] = 0x11111111u;
    step1_valid(e_rlw(22, 4, 3, 5, 16, 23, 0)); // rlmi: insert rot<<8 under mask
    CHECK_EQ(P->gpr[3], 0x1111FF11u);
    // clcs returns 64
    fresh();
    P->gpr[4] = 12;
    step1_valid(e_x(3, 4, 0, 531, 0));
    CHECK_EQ(P->gpr[3], 64);
}

static void test_branches(void) {
    // b / bl
    fresh();
    memory_write_uint32(0x1000, (18u << 26) | 0x100 | 1); // bl +0x100
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1100u);
    CHECK_EQ(P->lr, 0x1004u);
    // bc: bdnz loop takes then falls through
    fresh();
    P->ctr = 2;
    memory_write_uint32(0x1000, e_bc(16, 0, 0, 0, 0)); // bdnz .
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1000u); // taken (ctr 2→1)
    CHECK_EQ(P->ctr, 1);
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1004u); // not taken (ctr 1→0)
    // beq on CR0
    fresh();
    P->cr = 0x20000000u; // CR0 = EQ
    memory_write_uint32(0x1000, e_bc(12, 2, 0x20, 0, 0)); // beq +0x20
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1020u);
    P->cr = 0;
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1004u);
    // bclr
    fresh();
    P->lr = 0x2000;
    memory_write_uint32(0x1000, (19u << 26) | (20u << 21) | (16u << 1)); // blr
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x2000u);
    // bcctr
    fresh();
    P->ctr = 0x3000;
    memory_write_uint32(0x1000, (19u << 26) | (20u << 21) | (528u << 1)); // bctr
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x3000u);
    // absolute branch
    fresh();
    memory_write_uint32(0x1000, (18u << 26) | 0x2000 | 2); // ba $2000
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x2000u);
}

static void test_cr_ops(void) {
    fresh();
    P->cr = 0;
    // crset bit 0 via creqv 0,0,0
    memory_write_uint32(0x1000, (19u << 26) | (0u << 21) | (0u << 16) | (0u << 11) | (289u << 1));
    run_at(0x1000, 1);
    CHECK_EQ(P->cr, 0x80000000u);
    // crxor clears
    memory_write_uint32(0x1000, (19u << 26) | (0u << 21) | (0u << 16) | (0u << 11) | (193u << 1));
    run_at(0x1000, 1);
    CHECK_EQ(P->cr, 0);
    // mtcrf field mask
    fresh();
    P->gpr[4] = 0xFFFFFFFFu;
    step1_valid((31u << 26) | (4u << 21) | (0x40u << 12) | (144u << 1)); // mtcrf $40 (field 1)
    CHECK_EQ(P->cr, 0x0F000000u);
    // mfcr
    step1_valid(e_x(3, 0, 0, 19, 0));
    CHECK_EQ(P->gpr[3], 0x0F000000u);
    // mcrf
    fresh();
    P->cr = 0x0A000000u; // field 1 = A
    memory_write_uint32(0x1000, (19u << 26) | (3u << 23) | (1u << 18)); // mcrf cr3,cr1
    run_at(0x1000, 1);
    CHECK_EQ((P->cr >> 16) & 0xFu, 0xAu);
    // mcrxr copies XER[0-3] and clears them
    fresh();
    P->xer = 0xE0000000u | 5;
    step1_valid((31u << 26) | (2u << 23) | (512u << 1)); // mcrxr cr2
    CHECK_EQ((P->cr >> 20) & 0xFu, 0xEu);
    CHECK_EQ(P->xer, 5u);
}

static void test_loads_stores(void) {
    fresh();
    memory_write_uint32(0x2000, 0x11223344u);
    P->gpr[4] = 0x2000;
    step1_valid(e_d(32, 3, 4, 0)); // lwz
    CHECK_EQ(P->gpr[3], 0x11223344u);
    step1_valid(e_d(34, 3, 4, 1)); // lbz +1
    CHECK_EQ(P->gpr[3], 0x22u);
    step1_valid(e_d(40, 3, 4, 2)); // lhz +2
    CHECK_EQ(P->gpr[3], 0x3344u);
    memory_write_uint16(0x2004, 0x8000u);
    step1_valid(e_d(42, 3, 4, 4)); // lha → sign extends
    CHECK_EQ(P->gpr[3], 0xFFFF8000u);
    // stores + update forms
    fresh();
    P->gpr[3] = 0xCAFEBABEu;
    P->gpr[4] = 0x2000;
    step1_valid(e_d(37, 3, 4, 0x10)); // stwu r3,16(r4)
    CHECK_EQ(P->gpr[4], 0x2010u);
    CHECK_EQ(memory_read_uint32(0x2010), 0xCAFEBABEu);
    // indexed + byte-reversed
    fresh();
    P->gpr[4] = 0x2000;
    P->gpr[5] = 4;
    memory_write_uint32(0x2004, 0x01020304u);
    step1_valid(e_x(3, 4, 5, 534, 0)); // lwbrx
    CHECK_EQ(P->gpr[3], 0x04030201u);
    step1_valid(e_x(3, 4, 5, 790, 0)); // lhbrx
    CHECK_EQ(P->gpr[3], 0x0201u);
    P->gpr[3] = 0x0A0B0C0Du;
    step1_valid(e_x(3, 4, 5, 662, 0)); // stwbrx
    CHECK_EQ(memory_read_uint32(0x2004), 0x0D0C0B0Au);
    // (rA|0): ra=0 reads as zero not r0
    fresh();
    P->gpr[0] = 0xDEAD0000u;
    memory_write_uint32(0x3000, 0x55667788u);
    step1_valid(e_d(32, 3, 0, 0x3000)); // lwz r3,0x3000(0)
    CHECK_EQ(P->gpr[3], 0x55667788u);
}

static void test_multiple_and_strings(void) {
    // lmw/stmw round trip
    fresh();
    for (int i = 0; i < 8; i++)
        P->gpr[24 + i] = 0x1010101u * (uint32_t)(i + 1);
    P->gpr[4] = 0x2400;
    step1_valid(e_d(47, 24, 4, 0)); // stmw r24,0(r4)
    for (int i = 0; i < 8; i++)
        P->gpr[24 + i] = 0;
    step1_valid(e_d(46, 24, 4, 0)); // lmw r24,0(r4)
    CHECK_EQ(P->gpr[24], 0x1010101u);
    CHECK_EQ(P->gpr[31], 0x8080808u);
    // lswi with partial last register (zero fill)
    fresh();
    memory_write_uint32(0x2500, 0xAABBCCDDu);
    memory_write_uint32(0x2504, 0xEE000000u);
    P->gpr[4] = 0x2500;
    P->gpr[6] = 0xFFFFFFFFu;
    step1_valid(e_x(5, 4, 5, 597, 0)); // lswi r5,r4,5
    CHECK_EQ(P->gpr[5], 0xAABBCCDDu);
    CHECK_EQ(P->gpr[6], 0xEE000000u); // 1 byte + zero fill
    // stswi
    fresh();
    P->gpr[5] = 0x11223344u;
    P->gpr[6] = 0x55000000u;
    P->gpr[4] = 0x2600;
    step1_valid(e_x(5, 4, 5, 725, 0)); // stswi r5,r4,5
    CHECK_EQ(memory_read_uint32(0x2600), 0x11223344u);
    CHECK_EQ(memory_read_uint8(0x2604), 0x55u);
    // lswx takes the count from XER[25-31]
    fresh();
    memory_write_uint32(0x2700, 0x99887766u);
    P->gpr[4] = 0x2700;
    P->gpr[5] = 0;
    P->xer = 4; // 4 bytes
    step1_valid(e_x(7, 4, 5, 533, 0)); // lswx r7,r4,r5
    CHECK_EQ(P->gpr[7], 0x99887766u);
    // lscbx: stops at the XER compare byte, updates the count
    fresh();
    memory_write_uint32(0x2800, 0x41424344u); // "ABCD"
    memory_write_uint32(0x2804, 0x45464748u); // "EFGH"
    P->gpr[4] = 0x2800;
    P->gpr[5] = 0;
    P->xer = (0x45u << 8) | 8; // compare byte 'E', count 8
    step1_valid(e_x(7, 4, 5, 277, 1)); // lscbx. r7,r4,r5
    CHECK_EQ(P->xer & PPC_XER_BYTES, 5u); // A,B,C,D,E
    CHECK_EQ(P->cr >> 28, 2u); // match found → EQ position
    CHECK_EQ(P->gpr[7], 0x41424344u);
    // no match: count unchanged
    fresh();
    P->gpr[4] = 0x2800;
    P->gpr[5] = 0;
    P->xer = (0xEEu << 8) | 4;
    step1_valid(e_x(7, 4, 5, 277, 1));
    CHECK_EQ(P->xer & PPC_XER_BYTES, 4u);
    CHECK_EQ((P->cr >> 28) & 2u, 0u);
}

static void test_atomics_and_dcbz(void) {
    fresh();
    P->gpr[4] = 0x2900;
    P->gpr[5] = 0;
    memory_write_uint32(0x2900, 123);
    step1_valid(e_x(3, 4, 5, 20, 0)); // lwarx
    CHECK_EQ(P->gpr[3], 123u);
    P->gpr[3] = 456;
    step1_valid(e_x(3, 4, 5, 150, 1)); // stwcx. — reservation held
    CHECK_EQ(memory_read_uint32(0x2900), 456u);
    CHECK_EQ(P->cr >> 28, 2u); // EQ = stored
    step1_valid(e_x(3, 4, 5, 150, 1)); // no reservation now
    CHECK_EQ(P->cr >> 28, 0u);
    // dcbz zeroes the aligned 32-byte block
    fresh();
    for (uint32_t a = 0x2A00; a < 0x2A40; a += 4)
        memory_write_uint32(a, 0xFFFFFFFFu);
    P->gpr[5] = 0x2A28; // inside the second block
    step1_valid(e_x(0, 0, 5, 1014, 0)); // dcbz 0,r5
    CHECK_EQ(memory_read_uint32(0x2A20), 0u);
    CHECK_EQ(memory_read_uint32(0x2A3C), 0u);
    CHECK_EQ(memory_read_uint32(0x2A1C), 0xFFFFFFFFu);
}

static void test_sprs(void) {
    fresh();
    P->gpr[4] = 0x12345678u;
    step1_valid(e_spr(4, 8, 1)); // mtlr
    CHECK_EQ(P->lr, 0x12345678u);
    step1_valid(e_spr(3, 8, 0)); // mflr
    CHECK_EQ(P->gpr[3], 0x12345678u);
    // XER reserved bits 3-15 and 24 read as zero on the 601 (601UM 2.2.5)
    fresh();
    P->gpr[4] = 0xFFFFFFFFu;
    step1_valid(e_spr(4, 1, 1)); // mtxer
    CHECK_EQ(P->xer, 0xE000FF7Fu);
    // RTC asymmetry: write via SPR 20/21, read via 4/5
    fresh();
    P->gpr[4] = 0x1234u;
    step1_valid(e_spr(4, 20, 1)); // mtspr rtcu
    P->gpr[4] = 0xFFFFFFFFu;
    step1_valid(e_spr(4, 21, 1)); // mtspr rtcl — masked
    step1_valid(e_spr(3, 4, 0)); // mfspr r3,rtcu (SPR 4!)
    CHECK_EQ(P->gpr[3], 0x1234u);
    step1_valid(e_spr(3, 5, 0)); // mfspr r3,rtcl (SPR 5)
    CHECK_EQ(P->gpr[3], 0x3FFFFF80u); // RTCL implemented-bits mask
    // PVR reads, writes are a no-op (invalid mtspr target)
    fresh();
    step1_valid(e_spr(3, 287, 0));
    CHECK_EQ(P->gpr[3], 0x00010001u);
    // sprg round trip + BATs
    fresh();
    P->gpr[4] = 0xAA55AA55u;
    step1_valid(e_spr(4, 273, 1));
    CHECK_EQ(P->sprg[1], 0xAA55AA55u);
    step1_valid(e_spr(4, 534, 1)); // IBAT3U
    CHECK_EQ(P->batu[3], 0xAA55AA55u);
    // segment registers
    fresh();
    P->gpr[4] = 0x87F00005u; // the HWInit T=1 SR value
    step1_valid((31u << 26) | (4u << 21) | (5u << 16) | (210u << 1)); // mtsr 5,r4
    CHECK_EQ(P->sr[5], 0x87F00005u);
    step1_valid((31u << 26) | (3u << 21) | (5u << 16) | (595u << 1)); // mfsr r3,5
    CHECK_EQ(P->gpr[3], 0x87F00005u);
    // mtsrin/mfsrin index from rB high nibble
    fresh();
    P->gpr[4] = 0xBEEF;
    P->gpr[5] = 0xA0000000u;
    step1_valid(e_x(4, 0, 5, 242, 0)); // mtsrin r4,r5 → SR10
    CHECK_EQ(P->sr[10], 0xBEEFu);
}

static void test_exceptions(void) {
    // sc: SRR0 = next instruction, MSR bits cleared, EP-relative vector
    fresh(); // EP=0 → vectors at $000xxxxx
    memory_write_uint32(0x1000, 0x44000002u);
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000C00u);
    CHECK_EQ(P->srr0, 0x1004u);
    CHECK_EQ(P->srr1 & 0xFFFFu, PPC_MSR_ME | PPC_MSR_FP); // saved low MSR
    CHECK_EQ(P->msr, PPC_MSR_ME); // EE/PR/FP/IT/DT cleared, ME kept
    // EP=1 prefixes the vector
    ppc_reset(P); // MSR = ME|EP
    P->msr |= PPC_MSR_FP;
    memory_write_uint32(0x1000, 0x44000002u);
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0xFFF00C00u);
    // illegal: mftb is not a 601 instruction
    fresh();
    memory_write_uint32(0x1000, e_spr(3, 268, 0) + (32u << 1)); // mftb encoding (xo 371)
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000700u);
    CHECK_EQ(P->srr0, 0x1000u); // faulting instruction
    CHECK(P->srr1 & PPC_SRR1_PROG_ILLEGAL);
    // trap
    fresh();
    P->gpr[4] = 0;
    step1(e_d(3, 31, 4, 0)); // twi 31,r4,0 — unconditional
    CHECK_EQ(P->pc, 0x00000700u);
    CHECK(P->srr1 & PPC_SRR1_PROG_TRAP);
    fresh();
    P->gpr[4] = 5;
    step1(e_d(3, 16, 4, 3)); // twi lt,r4,3 — 5 < 3 false
    CHECK_EQ(P->pc, 0x1004u); // fell through
    // privileged from user mode + SoA switch.  The user maps hold the
    // MMU's logical fills, so they are active only for TRANSLATED user
    // data (PR=1 AND DT=1); user mode with translation off runs on the
    // identity view like everything else.
    fresh();
    identity_segments();
    P->msr |= PPC_MSR_PR;
    ppc_update_active_maps(P);
    CHECK(g_active_read == g_supervisor_read); // PR alone: identity view
    P->msr |= PPC_MSR_DT;
    ppc_update_active_maps(P);
    CHECK(g_active_read == g_user_read); // PR+DT: the MMU's logical maps
    step1(e_x(3, 0, 0, 83, 0)); // mfmsr from user mode
    CHECK_EQ(P->pc, 0x00000700u);
    CHECK(P->srr1 & PPC_SRR1_PROG_PRIV);
    CHECK(g_active_read == g_supervisor_read); // exception entry restores
    // FP unavailable
    fresh();
    P->msr &= ~PPC_MSR_FP;
    step1(e_d(50, 3, 4, 0)); // lfd
    CHECK_EQ(P->pc, 0x00000800u);
    // rfi round trip (into translated user state — the L14 shape)
    fresh();
    identity_segments();
    P->srr0 = 0x2000;
    P->srr1 = PPC_MSR_ME | PPC_MSR_FP | PPC_MSR_EE | PPC_MSR_PR | PPC_MSR_DT;
    memory_write_uint32(0x1000, (19u << 26) | (50u << 1)); // rfi
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x2000u);
    CHECK_EQ(P->msr, PPC_MSR_ME | PPC_MSR_FP | PPC_MSR_EE | PPC_MSR_PR | PPC_MSR_DT);
    CHECK(g_active_read == g_user_read); // PR+DT restored the user maps
    // rfi is privileged
    step1((19u << 26) | (50u << 1));
    CHECK_EQ(P->pc, 0x00000700u);
    CHECK(P->srr1 & PPC_SRR1_PROG_PRIV);
}

static void test_external_interrupt(void) {
    // Level-sensitive: taken when EE=1, deferred while EE=0
    fresh();
    ppc_set_ext_irq(P, true);
    memory_write_uint32(0x1000, e_d(14, 3, 0, 1)); // li r3,1
    run_at(0x1000, 1); // EE=0: instruction executes
    CHECK_EQ(P->gpr[3], 1u);
    CHECK_EQ(P->pc, 0x1004u);
    // EE=1: the exception redirects, then the budget executes the
    // handler's first instruction (same sprint model as the 68K).
    memory_write_uint32(0x00000500u, e_d(14, 3, 0, 7)); // handler: li r3,7
    P->msr |= PPC_MSR_EE;
    run_at(0x1004, 1);
    CHECK_EQ(P->pc, 0x00000504u);
    CHECK_EQ(P->gpr[3], 7u);
    CHECK_EQ(P->srr0, 0x1004u); // resumes at the untaken instruction
    CHECK(!(P->msr & PPC_MSR_EE));
    // the line stays asserted (level-sensitive): re-enabling EE retakes
    ppc_poll_interrupt(P); // EE=0 → nothing
    CHECK_EQ(P->pc, 0x00000504u);
    P->msr |= PPC_MSR_EE;
    ppc_poll_interrupt(P);
    CHECK_EQ(P->pc, 0x00000500u); // re-entered; SRR0 holds the old pc
    CHECK_EQ(P->srr0, 0x00000504u);
    ppc_set_ext_irq(P, false);
}

static void test_alignment(void) {
    // Translation off: only 256 MB boundary crossings fault
    fresh();
    P->gpr[4] = 0x0FFFFFFEu;
    memory_write_uint32(0x1000, e_d(32, 3, 4, 0)); // lwz crossing 256MB
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000600u);
    CHECK_EQ(P->dar, 0x0FFFFFFEu);
    CHECK_EQ(P->srr0, 0x1000u);
    // unaligned page-crossing scalar is FINE with translation off
    fresh();
    memory_write_uint32(0x1FFC, 0x11111111u);
    memory_write_uint32(0x2000, 0x22222222u);
    P->gpr[4] = 0x1FFE;
    step1(e_d(32, 3, 4, 0));
    CHECK_EQ(P->gpr[3], 0x11112222u);
    // Translation on (MSR[DT]): page-crossing scalar faults...
    fresh();
    P->msr |= PPC_MSR_DT;
    identity_segments();
    P->gpr[4] = 0x1FFE;
    step1(e_d(32, 3, 4, 0));
    CHECK_EQ(P->pc, 0x00000600u);
    CHECK_EQ(P->dar, 0x1FFEu);
    // ...but a within-page unaligned scalar does not
    fresh();
    P->msr |= PPC_MSR_DT;
    identity_segments();
    P->gpr[4] = 0x2002;
    memory_write_uint32(0x2000, 0xAABBCCDDu);
    memory_write_uint32(0x2004, 0xEEFF0011u);
    step1(e_d(32, 3, 4, 0));
    CHECK_EQ(P->gpr[3], 0xCCDDEEFFu);
    // unaligned lmw crossing a page faults under DT
    fresh();
    P->msr |= PPC_MSR_DT;
    identity_segments();
    P->gpr[4] = 0x1FFE;
    step1(e_d(46, 30, 4, 0)); // lmw r30,0(r4): 8 bytes, unaligned, page-crossing
    CHECK_EQ(P->pc, 0x00000600u);
    // word-aligned lmw crossing a page is fine
    fresh();
    P->msr |= PPC_MSR_DT;
    identity_segments();
    P->gpr[4] = 0x1FFC;
    memory_write_uint32(0x1FFC, 0x11111111u);
    memory_write_uint32(0x2000, 0x22222222u);
    step1(e_d(46, 30, 4, 0));
    CHECK_EQ(P->gpr[30], 0x11111111u);
    CHECK_EQ(P->gpr[31], 0x22222222u);
    // lwarx: a misaligned EA is NOT an alignment exception by itself.
    // §5.4.6.1.1 faults a direct-translation access only on a 256 MB
    // crossing, and the chapter-3 lwarx page agrees ("the alignment
    // exception handler will be invoked if the word loaded crosses a page
    // boundary, or the results may be undefined").
    fresh();
    P->gpr[4] = 0x2002;
    P->gpr[5] = 0;
    memory_write_uint32(0x2002, 0x5A5A1234u);
    step1(e_x(3, 4, 5, 20, 0));
    CHECK_EQ(P->pc, 0x1004u);
    CHECK_EQ(P->gpr[3], 0x5A5A1234u);
    CHECK_EQ(P->reserve, 1u);
    // ...but crossing a 256 MB boundary with translation off does fault,
    // aligned or not, and faults before the access is attempted.
    fresh();
    P->gpr[4] = 0x0FFFFFFEu;
    P->gpr[5] = 0;
    step1(e_x(3, 4, 5, 20, 0));
    CHECK_EQ(P->pc, 0x00000600u);
}

// === powerpc-test conformance regressions ===
//
// Behaviors the third-party vector tier (tests/unit/suites/ppc_vectors/)
// caught, each restated against the 601UM passage that settles it so the
// rule stays pinned here whether or not that submodule is checked out.
static void test_conformance_regressions(void) {
    // §3.5.2: a load with update and rA = 0 performs the access but does
    // NOT update r0 -- the POWER-compatible reading of what the PowerPC
    // architecture calls an invalid form.
    fresh();
    P->gpr[0] = 0x2000;
    memory_write_uint32(0x2000, 0xAABBCCDDu);
    step1_valid(e_d(33, 5, 0, 0)); // lwzu r5,0(r0)
    CHECK_EQ(P->gpr[5], 0xAABBCCDDu);
    CHECK_EQ(P->gpr[0], 0x2000u);

    // §3.5.3 says the same for the stores, and §3.5.8 for the FP forms.
    fresh();
    P->gpr[0] = 0x2000;
    P->gpr[5] = 0x12345678u;
    step1_valid(e_d(37, 5, 0, 4)); // stwu r5,4(r0)
    CHECK_EQ(memory_read_uint32(0x2004), 0x12345678u);
    CHECK_EQ(P->gpr[0], 0x2000u);

    // A nonzero rA still updates, of course.
    fresh();
    P->gpr[4] = 0x2000;
    step1_valid(e_d(33, 5, 4, 8)); // lwzu r5,8(r4)
    CHECK_EQ(P->gpr[4], 0x2008u);

    // §3.5.10.1: the store-single conversion is a bit extraction
    // (WORD[2-31] <- frS[5-34]), not a rounding conversion.  Round-to-
    // nearest would make this $C2264889.
    fresh();
    P->fpr[3] = 0xC044C911174F7A54ull;
    P->gpr[4] = 0x2000;
    step1_valid(e_d(52, 3, 4, 0)); // stfs f3,0(r4)
    CHECK_EQ(memory_read_uint32(0x2000), 0xC2264888u);

    // Table 3-15: mffs fills frD[0-31] with $FFFFFFFF on the 601.
    fresh();
    P->fpscr = PPC_FPSCR_OX | PPC_FPSCR_XX;
    step1_valid(e_x63(3, 0, 0, 583, 0)); // mffs f3
    CHECK(P->fpr[3] == (0xFFFFFFFF00000000ull | (uint64_t)(PPC_FPSCR_OX | PPC_FPSCR_XX)));

    // fcmpu across signs: +1.0 is GREATER than -1.00390625.  (A bit-pattern
    // ordering trick inverts every mixed-sign compare, and same-sign
    // directed cases cannot see it.)
    fresh();
    P->fpr[3] = 0x3FF0000000000000ull;
    P->fpr[4] = 0xBFF0100000000002ull;
    step1_valid(e_x63(7u << 2, 3, 4, 0, 0)); // fcmpu cr7,f3,f4
    CHECK_EQ(P->cr & 0xFu, 4u); // GT
    fresh();
    P->fpr[3] = 0x3FF0000000000000ull;
    P->fpr[4] = 0xBFF0100000000002ull;
    step1_valid(e_x63(7u << 2, 4, 3, 0, 0)); // fcmpu cr7,f4,f3
    CHECK_EQ(P->cr & 0xFu, 8u); // LT

    // Table 2-1 bit 0: driving an exception condition bit 0 -> 1 sets FX,
    // and mtfsb1 is not exempt.  VX derives on top.
    fresh();
    P->fpscr = 0;
    step1_valid(e_x63(11, 0, 0, 38, 0)); // mtfsb1 11 (VXIMZ)
    CHECK_EQ(P->fpscr, PPC_FPSCR_FX | PPC_FPSCR_VX | PPC_FPSCR_VXIMZ);
    // An enable bit is not an exception condition, so FX stays put.
    fresh();
    P->fpscr = 0;
    step1_valid(e_x63(25, 0, 0, 38, 0)); // mtfsb1 25 (OE)
    CHECK_EQ(P->fpscr, PPC_FPSCR_OE);

    // Table 3-31: bcctr with BO[2] = 0 is an invalid form the 601 still
    // executes -- CTR is decremented and tested, but the fetch address is
    // the NON-decremented CTR (here: CTR 1 -> 0, so the branch is not
    // taken even though the CR condition holds).
    fresh();
    P->ctr = 1;
    P->cr = 0x00100000u; // CR bit 11 set
    step1(e_bcctr(8, 11, 1)); // bcctrl 8,11
    CHECK_EQ(P->pc, 0x1004u);
    CHECK_EQ(P->ctr, 0u);
    CHECK_EQ(P->lr, 0x1004u);
    // The ordinary branch-always form is untouched by that.
    fresh();
    P->ctr = 0x3000;
    step1(e_bcctr(20, 0, 0));
    CHECK_EQ(P->pc, 0x3000u);

    // Table 5-22: sc loads SRR1[0-15] from instruction bits 16-31 (the
    // POWER svc field) -- §5.4.11's prose calls those bits undefined, but
    // the table is the specific rule.
    fresh();
    step1(0x44000002u); // sc 2
    CHECK_EQ(P->pc, 0x00000C00u);
    CHECK_EQ(P->srr0, 0x1004u);
    CHECK_EQ(P->srr1, 0x00020000u | PPC_MSR_ME | PPC_MSR_FP);

    // sc page, POWER Compatibility Note: the 601 ignores bit 30 and, with
    // LK set, also loads LR with the next instruction's address.
    fresh();
    P->lr = 0;
    step1(0x44000000u); // bit 30 clear
    CHECK_EQ(P->pc, 0x00000C00u);
    CHECK_EQ(P->srr0, 0x1004u);
    CHECK_EQ(P->lr, 0u);
    fresh();
    step1(0x44000003u); // sc with LK
    CHECK_EQ(P->pc, 0x00000C00u);
    CHECK_EQ(P->lr, 0x1004u);
}

static void test_fp_surface(void) {
    // lfs single→double conversion
    fresh();
    memory_write_uint32(0x2000, 0x3F800000u); // 1.0f
    P->gpr[4] = 0x2000;
    step1_valid(e_d(48, 3, 4, 0)); // lfs f3
    CHECK(P->fpr[3] == 0x3FF0000000000000ull);
    // denormal single widens to a normal double
    memory_write_uint32(0x2000, 0x00000001u); // smallest denormal
    step1_valid(e_d(48, 3, 4, 0));
    CHECK(P->fpr[3] == 0x36A0000000000000ull); // 2^-149
    // NaN payload preserved both directions
    memory_write_uint32(0x2000, 0x7FC00001u);
    step1_valid(e_d(48, 3, 4, 0));
    CHECK(P->fpr[3] == 0x7FF8000020000000ull);
    step1_valid(e_d(52, 3, 4, 4)); // stfs f3 → +4
    CHECK_EQ(memory_read_uint32(0x2004), 0x7FC00001u);
    // -0 round trips
    memory_write_uint32(0x2000, 0x80000000u);
    step1_valid(e_d(48, 3, 4, 0));
    CHECK(P->fpr[3] == 0x8000000000000000ull);
    // lfd/stfd raw 64-bit
    fresh();
    memory_write_uint32(0x2000, 0x400921FBu);
    memory_write_uint32(0x2004, 0x54442D18u);
    P->gpr[4] = 0x2000;
    step1_valid(e_d(50, 5, 4, 0)); // lfd f5
    CHECK(P->fpr[5] == 0x400921FB54442D18ull);
    step1_valid(e_d(54, 5, 4, 8)); // stfd f5 → +8
    CHECK_EQ(memory_read_uint32(0x2008), 0x400921FBu);
    CHECK_EQ(memory_read_uint32(0x200C), 0x54442D18u);
    // moves are bit-exact
    fresh();
    P->fpr[4] = 0x7FF8000000000001ull; // NaN with payload
    memory_write_uint32(0x1000, (63u << 26) | (3u << 21) | (4u << 11) | (40u << 1)); // fneg f3,f4
    run_at(0x1000, 1);
    CHECK(P->fpr[3] == 0xFFF8000000000001ull);
    memory_write_uint32(0x1000, (63u << 26) | (3u << 21) | (3u << 11) | (264u << 1)); // fabs f3,f3
    run_at(0x1000, 1);
    CHECK(P->fpr[3] == 0x7FF8000000000001ull);
    // fcmpu: NaN → unordered; SNaN raises VXSNAN
    fresh();
    P->fpr[3] = 0x3FF0000000000000ull; // 1.0
    P->fpr[4] = 0x7FF0000000000001ull; // SNaN
    memory_write_uint32(0x1000, (63u << 26) | (0u << 23) | (3u << 16) | (4u << 11)); // fcmpu cr0
    run_at(0x1000, 1);
    CHECK_EQ(P->cr >> 28, 1u); // FU
    CHECK(P->fpscr & 0x01000000u); // VXSNAN
    // ordered compare
    fresh();
    P->fpr[3] = 0x3FF0000000000000ull; // 1.0
    P->fpr[4] = 0x4000000000000000ull; // 2.0
    memory_write_uint32(0x1000, (63u << 26) | (0u << 23) | (3u << 16) | (4u << 11));
    run_at(0x1000, 1);
    CHECK_EQ(P->cr >> 28, 8u); // LT
    // -0 == +0
    fresh();
    P->fpr[3] = 0x8000000000000000ull;
    P->fpr[4] = 0;
    memory_write_uint32(0x1000, (63u << 26) | (0u << 23) | (3u << 16) | (4u << 11));
    run_at(0x1000, 1);
    CHECK_EQ(P->cr >> 28, 2u); // EQ
    // FP arithmetic is live (the deep coverage lives in
    // tests/unit/suites/ppc_fpu; this is the integration smoke check)
    fresh();
    P->fpr[3] = 0x3FF0000000000000ull; // 1.0
    P->fpr[4] = 0x4000000000000000ull; // 2.0
    memory_write_uint32(0x1000, (63u << 26) | (3u << 21) | (3u << 16) | (4u << 11) | (21u << 1)); // fadd f3,f3,f4
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1004u);
    CHECK_EQ(P->fpr[3], 0x4008000000000000ull); // 3.0
    CHECK_EQ((P->fpscr >> 12) & 0x1Fu, 0x04u); // FPRF: +normal
}

// Translation subset: T=1 memory-forced segments (incl. the HWInit SR-toggle
// aliasing trick), the 601-format BATs, and the loud unimplemented T=0 path.
static void test_translation(void) {
    // T=1 memory-forced: SR low nibble selects the physical segment.  The
    // flash-probe pattern: sr[5] → segment 4 makes EA $50800000 read the
    // ROM at PA $40800000.
    fresh();
    identity_segments();
    P->msr |= PPC_MSR_DT;
    ppc_update_active_maps(P);
    P->sr[5] = 0x87F00004u;
    P->gpr[4] = 0x50800000u;
    step1(e_d(32, 3, 4, 0)); // lwz r3,0(r4)
    CHECK_EQ(P->gpr[3], memory_read_uint32(0x40800000u));
    // Identity T=1: EA=PA within the segment
    fresh();
    identity_segments();
    P->msr |= PPC_MSR_DT;
    memory_write_uint32(0x3000, 0xC0DEC0DEu);
    P->gpr[4] = 0x3000;
    step1(e_d(32, 3, 4, 0));
    CHECK_EQ(P->gpr[3], 0xC0DEC0DEu);
    // T=1 with a non-memory-forced BUID takes the 601 $00A00 exception
    fresh();
    identity_segments();
    P->msr |= PPC_MSR_DT;
    P->sr[0] = 0x80100000u; // T=1, BUID $001
    P->gpr[4] = 0x4000;
    step1(e_d(32, 3, 4, 0));
    CHECK_EQ(P->pc, 0x00000A00u);
    // T=0 is the hashed walk: loud DSI with DSISR "not found"
    fresh();
    P->msr |= PPC_MSR_DT; // SRs all zero → T=0
    P->gpr[4] = 0x5000;
    step1(e_d(36, 3, 4, 0)); // stw
    CHECK_EQ(P->pc, 0x00000300u);
    CHECK_EQ(P->dar, 0x5000u);
    CHECK(P->dsisr & PPC_DSISR_NOTFOUND);
    CHECK(P->dsisr & PPC_DSISR_STORE);
    // 601-format BAT beats the segment: 128 KB block EA $00700000 → PA
    // $00300000 (BATL: PBN | V; BSM 0 = 128 KB)
    fresh();
    P->msr |= PPC_MSR_DT; // deliberately NO identity segments: BAT must hit
    P->batu[0] = 0x00700000u;
    P->batl[0] = 0x00300000u | 0x40u;
    memory_write_uint32(0x00300010u, 0xBA7BA7u);
    P->gpr[4] = 0x00700010u;
    step1(e_d(32, 3, 4, 0));
    CHECK_EQ(P->gpr[3], 0xBA7BA7u);
    // ...and the block-size mask widens the match (BSM $7 = 1 MB)
    fresh();
    P->msr |= PPC_MSR_DT;
    P->batu[0] = 0x00400000u;
    P->batl[0] = 0x00000000u | 0x40u | 0x7u; // 1 MB block → PA base 0
    memory_write_uint32(0x000C0000u, 0x1234ABCDu);
    P->gpr[4] = 0x004C0000u;
    step1(e_d(32, 3, 4, 0));
    CHECK_EQ(P->gpr[3], 0x1234ABCDu);
    // Instruction translation: IBAT identity block covers the fetch; a
    // fetch outside every BAT raises ISI (translation-not-found SRR1 bit)
    fresh();
    P->batu[0] = 0x00000000u;
    P->batl[0] = 0x00000000u | 0x40u | 0x7u; // 1 MB identity at 0
    P->msr |= PPC_MSR_IT;
    ppc_update_active_maps(P);
    // A BAT write reaches INSTRUCTION FETCH only at context synchronization
    // (601UM §2.3.2.2): fetch reads a shadow of the pair that ppc_context_sync
    // refreshes, so the guest's mtspr/isync sequence is modelled honestly.
    // These cases poke the registers directly, which is not synchronizing on
    // its own -- ppc_update_active_maps() is the SoA-map/(PR,DT) obligation,
    // not an architectural event -- so they have to say so.
    ppc_context_sync(P);
    P->gpr[4] = 7;
    P->gpr[5] = 8;
    memory_write_uint32(0x1000, e_xo(3, 4, 5, 0, 266, 0)); // add r3,r4,r5
    run_at(0x1000, 1);
    CHECK_EQ(P->gpr[3], 15u);
    fresh();
    P->batu[0] = 0x00000000u;
    P->batl[0] = 0x00000000u | 0x40u; // 128 KB block: $120000 is outside
    P->msr |= PPC_MSR_IT;
    ppc_update_active_maps(P);
    // Synchronize here too, even though this case expects the fetch to MISS:
    // without it the miss would be produced by a stale fetch shadow rather
    // than by the block-size mask, and the check would pass for the wrong
    // reason.
    ppc_context_sync(P);
    // The redirect consumes the budget on the handler's first instruction
    // (68K-identical), so give the vector a real one to execute.
    memory_write_uint32(0x400, 0x60000000u); // nop at the ISI vector
    run_at(0x120000, 1);
    CHECK_EQ(P->pc & 0xFFFFFu, 0x00404u); // nop at the ISI vector ran
    CHECK_EQ(P->srr0, 0x120000u);
    CHECK(P->srr1 & 0x40000000u);
    CHECK(!(P->msr & PPC_MSR_IT)); // exception entry cleared IT
}

static void test_mq_spr(void) {
    fresh();
    P->gpr[4] = 0x13579BDFu;
    step1_valid(e_spr(4, 0, 1)); // mtspr mq
    CHECK_EQ(P->mq, 0x13579BDFu);
    step1_valid(e_spr(3, 0, 0)); // mfspr r3,mq
    CHECK_EQ(P->gpr[3], 0x13579BDFu);
}

// === Trace (MSR[SE]/[BE]) and the per-core state ============================

// Reset into `model` with EP cleared and FP on, then set the MSR's trace
// bits `trace` (SE and/or BE) the way an rfi or mtmsr would (the window
// follows the MSR).
static void fresh_traced(int model, uint32_t trace) {
    P->wire.cpu_model = model;
    ppc_reset(P);
    P->msr = PPC_MSR_ME | PPC_MSR_FP | trace;
    ppc_update_active_maps(P);
}

// Single-step trace (601UM §5.4.12.2, PEM §6.4.11): a trace exception after
// each instruction that completes without an exception, with SRR0 at the
// next instruction and SE cleared; the 601 vectors through $02000, the 604
// and 750 through $00D00.  Not traced: rfi, an instruction that took an
// exception, one that cleared SE (601UM §5.4.12.1), and the 750's isync.
static void test_trace(void) {
    // 601: addi traced, SRR1[0-15] clear, the old MSR in SRR1[16-31]
    fresh_traced(CPU_MODEL_PPC601, PPC_MSR_SE);
    memory_write_uint32(0x1000, e_d(14, 3, 3, 1)); // addi r3,r3,1
    memory_write_uint32(0x2000, e_d(14, 4, 4, 1)); // the handler: addi r4,r4,1
    P->gpr[3] = 0;
    run_at(0x1000, 1);
    CHECK_EQ(P->gpr[3], 1u); // the instruction completed
    CHECK_EQ(P->pc, 0x00002000u);
    CHECK_EQ(P->srr0, 0x1004u);
    CHECK_EQ(P->srr1 & 0xFFFF0000u, 0u);
    CHECK_EQ(P->srr1 & 0xFFFFu, PPC_MSR_ME | PPC_MSR_FP | PPC_MSR_SE);
    CHECK(!(P->msr & PPC_MSR_SE));
    // the handler's first instruction is not traced (SE is clear in it)
    P->gpr[4] = 0;
    run_at(0x2000, 1);
    CHECK_EQ(P->gpr[4], 1u);
    CHECK_EQ(P->pc, 0x2004u);
    // two traced instructions in one sprint: each ends in the vector, whose
    // handler returns with rfi (restoring SE), so the trace walks the code
    fresh_traced(CPU_MODEL_PPC601, PPC_MSR_SE);
    memory_write_uint32(0x1004, e_d(14, 3, 3, 1)); // addi r3,r3,1
    memory_write_uint32(0x2000, (19u << 26) | (50u << 1)); // handler: rfi
    P->gpr[3] = 0;
    run_at(0x1000, 4); // addi, rfi, addi, rfi
    CHECK_EQ(P->gpr[3], 2u);
    CHECK_EQ(P->pc, 0x1008u);
    CHECK(P->msr & PPC_MSR_SE);
    // an instruction that takes an exception is not traced: sc vectors to
    // $00C00 with SRR0 past it, and no trace follows
    fresh_traced(CPU_MODEL_PPC601, PPC_MSR_SE);
    memory_write_uint32(0x1000, 0x44000002u); // sc
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000C00u);
    CHECK_EQ(P->srr0, 0x1004u);
    // rfi is not traced, even into traced code; the instruction it returns to is
    fresh_traced(CPU_MODEL_PPC601, PPC_MSR_SE);
    P->srr0 = 0x1100;
    P->srr1 = PPC_MSR_ME | PPC_MSR_FP | PPC_MSR_SE;
    memory_write_uint32(0x1000, (19u << 26) | (50u << 1)); // rfi
    memory_write_uint32(0x1100, e_d(14, 3, 0, 5)); // li r3,5
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1100u);
    run_at(0x1100, 1);
    CHECK_EQ(P->gpr[3], 5u);
    CHECK_EQ(P->pc, 0x00002000u);
    CHECK_EQ(P->srr0, 0x1104u);
    // an mtmsr that clears SE ends trace mode at once: not traced itself
    fresh_traced(CPU_MODEL_PPC601, PPC_MSR_SE);
    P->gpr[5] = PPC_MSR_ME | PPC_MSR_FP;
    memory_write_uint32(0x1000, e_x(5, 0, 0, 146, 0)); // mtmsr r5
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1004u);
    // ...and one that sets it is not traced either; the next instruction is
    fresh_traced(CPU_MODEL_PPC601, 0);
    P->gpr[5] = PPC_MSR_ME | PPC_MSR_FP | PPC_MSR_SE;
    memory_write_uint32(0x1004, e_d(14, 3, 0, 9)); // li r3,9
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1004u);
    run_at(0x1004, 1);
    CHECK_EQ(P->gpr[3], 9u);
    CHECK_EQ(P->pc, 0x00002000u);
    // the 601 has no MSR[BE]: mtmsr drops it, and nothing traces
    fresh_traced(CPU_MODEL_PPC601, 0);
    P->gpr[5] = PPC_MSR_ME | PPC_MSR_FP | PPC_MSR_BE;
    memory_write_uint32(0x1000, e_x(5, 0, 0, 146, 0)); // mtmsr r5
    memory_write_uint32(0x1004, 0x48000008u); // b +8
    run_at(0x1000, 2);
    CHECK(!(P->msr & PPC_MSR_BE));
    CHECK_EQ(P->pc, 0x100Cu);

    // 604: $00D00, and SRR1[0-15] describes the instruction (604UM Table 4-10)
    fresh_traced(CPU_MODEL_PPC604, PPC_MSR_SE);
    P->gpr[4] = 0x3000;
    memory_write_uint32(0x1000, e_d(32, 3, 4, 0)); // lwz r3,0(r4)
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000D00u);
    CHECK_EQ(P->srr0, 0x1004u);
    CHECK_EQ(P->srr1 & 0xFFFF0000u, 0x40000000u | 0x10000000u); // 010, a load
    fresh_traced(CPU_MODEL_PPC604, PPC_MSR_SE);
    memory_write_uint32(0x1000, e_d(36, 3, 4, 0)); // stw r3,0(r4)
    run_at(0x1000, 1);
    CHECK_EQ(P->srr1 & 0xFFFF0000u, 0x40000000u | 0x08000000u); // 010, a store
    fresh_traced(CPU_MODEL_PPC604, PPC_MSR_SE);
    memory_write_uint32(0x1000, e_spr(3, 25, 1)); // mtspr SDR1,r3
    run_at(0x1000, 1);
    CHECK_EQ(P->srr1 & 0xFFFF0000u, 0x40000000u | 0x00100000u);
    // branch trace alone: every branch, taken (SRR1[12]) or not; nothing else
    fresh_traced(CPU_MODEL_PPC604, PPC_MSR_BE);
    memory_write_uint32(0x1000, e_d(14, 3, 0, 1)); // li r3,1
    memory_write_uint32(0x1004, 0x48000008u); // b +8
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1004u); // not a branch: not traced
    run_at(0x1004, 1);
    CHECK_EQ(P->pc, 0x00000D00u);
    CHECK_EQ(P->srr0, 0x100Cu);
    CHECK_EQ(P->srr1 & 0xFFFF0000u, 0x40000000u | 0x00080000u); // a taken branch
    CHECK(!(P->msr & (PPC_MSR_BE | PPC_MSR_SE)));
    fresh_traced(CPU_MODEL_PPC604, PPC_MSR_BE);
    P->cr = 0;
    memory_write_uint32(0x1000, e_bc(12, 2, 0x40, 0, 0)); // beq +0x40, not taken
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000D00u);
    CHECK_EQ(P->srr0, 0x1004u);
    CHECK_EQ(P->srr1 & 0xFFFF0000u, 0x40000000u);

    // 750: $00D00 with SRR1[0-15] clear (PEM Table 6-20); isync not traced
    fresh_traced(CPU_MODEL_PPC750, PPC_MSR_SE);
    memory_write_uint32(0x1000, 0x4C00012Cu); // isync
    memory_write_uint32(0x1004, e_d(14, 3, 0, 2)); // li r3,2
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1004u);
    run_at(0x1004, 1);
    CHECK_EQ(P->pc, 0x00000D00u);
    CHECK_EQ(P->srr1 & 0xFFFF0000u, 0u);
    // ...while the 604 traces its isync
    fresh_traced(CPU_MODEL_PPC604, PPC_MSR_SE);
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000D00u);
    CHECK_EQ(P->srr0, 0x1004u);
}

// The external-interrupt line is wiring, not processor state: a CPU reset
// with the line held keeps its level, so the interrupt is taken once the
// reset handler enables EE, as the board's controller (which reports only
// transitions) expects.
static void test_reset_keeps_ext_irq(void) {
    fresh();
    ppc_set_ext_irq(P, true);
    ppc_reset(P);
    CHECK(ppc_ext_irq(P));
    P->msr = PPC_MSR_ME | PPC_MSR_EE;
    ppc_update_active_maps(P);
    ppc_poll_interrupt(P);
    CHECK_EQ(P->pc, 0x00000500u);
    ppc_set_ext_irq(P, false);
}

// Two cores keep their own derived state: running one leaves the other's
// fetch window and MMU caches untouched (the running core's window is the
// hot alias, g_ppc_fetch; the other's is kept in its ppc_t), and deleting
// one leaves the survivor running.
static void test_two_cores(void) {
    fresh();
    memory_write_uint32(0x1000, e_d(14, 3, 0, 1)); // li r3,1
    run_at(0x1000, 1);
    CHECK_EQ(ppc_fetch_window_of(P)->span, (uint32_t)MEM_PAGE_SIZE); // P's window maps the page
    ppc_t *q = ppc_init(NULL, CPU_MODEL_PPC601);
    CHECK(q != NULL);
    if (!q)
        return;
    CHECK_EQ(ppc_fetch_window_of(q)->span, 0u); // a new core starts with none of P's
    CHECK(q->mmu_cache != P->mmu_cache);
    q->msr = PPC_MSR_ME;
    ppc_update_active_maps(q);
    q->pc = 0x1000;
    uint32_t budget = 1;
    ppc_run(q, &budget);
    CHECK_EQ(q->gpr[3], 1u);
    CHECK_EQ(ppc_fetch_window_of(q)->span, (uint32_t)MEM_PAGE_SIZE); // q runs on a window of its own now...
    CHECK_EQ(ppc_fetch_window_of(P)->span, (uint32_t)MEM_PAGE_SIZE); // ...and P's is kept for it
    ppc_mmu_invalidate_all(q);
    CHECK_EQ(ppc_fetch_window_of(q)->span, 0u);
    CHECK_EQ(ppc_fetch_window_of(P)->span, (uint32_t)MEM_PAGE_SIZE); // q's invalidation is q's
    ppc_delete(q);
    ppc_update_active_maps(P);
    memory_write_uint32(0x1004, e_d(14, 3, 3, 1)); // addi r3,r3,1
    run_at(0x1004, 1);
    CHECK_EQ(P->gpr[3], 2u);
}

// === The 604 model (604UM/PEM citations inline) ============================

// Reset into the 604 model with EP cleared (vectors at $000xxxxx) and FP
// on — the 604-side counterpart of fresh().  cpu_model survives ppc_reset.
static void fresh604(void) {
    P->wire.cpu_model = CPU_MODEL_PPC604;
    ppc_reset(P);
    P->msr = PPC_MSR_ME | PPC_MSR_FP;
    ppc_update_active_maps(P);
}

// Execute one word under the 604 and expect the illegal-instruction
// program exception at the low vector.  (No disassembler cross-check:
// SPR-number-level traps — undefined SPRs, bad TBR fields — still render
// as instructions; the model-validity view is pinned in suites/ppc_disasm.)
static void expect_illegal_604(uint32_t iw) {
    fresh604();
    memory_write_uint32(0x1000, iw);
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000700u);
    CHECK_EQ(P->srr0, 0x1000u);
    CHECK(P->srr1 & PPC_SRR1_PROG_ILLEGAL);
}

static void test_604_reset_state(void) {
    P->wire.cpu_model = CPU_MODEL_PPC604;
    ppc_reset(P);
    CHECK_EQ(P->msr, 0x00000040u); // IP alone (604UM §8.8.4)
    CHECK_EQ(P->pc, 0xFFF00100u);
    CHECK_EQ(P->pvr, 0x00040103u);
    CHECK_EQ(P->hid0, 0); // caches/BHT disabled at HRESET
}

// Every POWER holdover and 601-only SPR encoding takes the program
// exception on the 604 (604UM §4.5.7).
static void test_604_holdover_rejection(void) {
    // One representative per holdover family plus every MQ/RTC SPR move,
    // built from the encoders.
    expect_illegal_604(e_xo(3, 4, 5, 0, 360, 0)); // abs
    expect_illegal_604(0x44000000u); // sc, bit 30 clear (POWER svc form)
    expect_illegal_604(0x44000003u); // sc with LK
    expect_illegal_604(e_xo(3, 4, 5, 0, 488, 0)); // nabs
    expect_illegal_604(e_xo(3, 4, 5, 0, 264, 0)); // doz
    expect_illegal_604(e_d(9, 3, 4, 5)); // dozi
    expect_illegal_604(e_xo(3, 4, 5, 0, 107, 0)); // mul
    expect_illegal_604(e_xo(3, 4, 5, 0, 331, 0)); // div
    expect_illegal_604(e_xo(3, 4, 5, 0, 363, 0)); // divs
    expect_illegal_604(e_x(3, 4, 0, 531, 0)); // clcs
    expect_illegal_604(e_x(4, 3, 5, 29, 0)); // maskg
    expect_illegal_604(e_x(4, 3, 5, 541, 0)); // maskir
    expect_illegal_604(e_x(4, 3, 5, 537, 0)); // rrib
    expect_illegal_604(e_x(4, 3, 5, 153, 0)); // sle
    expect_illegal_604(e_x(4, 3, 5, 217, 0)); // sleq
    expect_illegal_604(e_x(4, 3, 5, 184, 0)); // sliq
    expect_illegal_604(e_x(4, 3, 5, 248, 0)); // slliq
    expect_illegal_604(e_x(4, 3, 5, 216, 0)); // sllq
    expect_illegal_604(e_x(4, 3, 5, 152, 0)); // slq
    expect_illegal_604(e_x(4, 3, 5, 664, 0)); // srq
    expect_illegal_604(e_x(4, 3, 5, 665, 0)); // sre
    expect_illegal_604(e_x(4, 3, 5, 696, 0)); // sriq
    expect_illegal_604(e_x(4, 3, 5, 728, 0)); // srlq
    expect_illegal_604(e_x(4, 3, 5, 729, 0)); // sreq
    expect_illegal_604(e_x(4, 3, 5, 760, 0)); // srliq
    expect_illegal_604(e_x(4, 3, 5, 920, 0)); // sraq
    expect_illegal_604(e_x(4, 3, 5, 952, 0)); // sraiq
    expect_illegal_604(e_x(4, 3, 5, 921, 0)); // srea
    expect_illegal_604(e_rlw(22, 4, 3, 5, 0, 31, 0)); // rlmi
    expect_illegal_604(e_x(3, 4, 5, 277, 0)); // lscbx
    // 601-only SPR encodings trap as illegal (supervisor mode)
    expect_illegal_604(e_spr(3, 0, 0)); // mfspr mq
    expect_illegal_604(e_spr(3, 0, 1)); // mtspr mq
    expect_illegal_604(e_spr(3, 4, 0)); // mfspr rtcu
    expect_illegal_604(e_spr(3, 5, 0)); // mfspr rtcl
    expect_illegal_604(e_spr(3, 6, 0)); // mfspr dec (POWER user encoding)
    expect_illegal_604(e_spr(3, 20, 1)); // mtspr rtcu
    expect_illegal_604(e_spr(3, 21, 1)); // mtspr rtcl
    expect_illegal_604(e_spr(3, 1009, 0)); // mfspr hid1 (601-only)
    expect_illegal_604(e_spr(3, 100, 0)); // fully-undefined SPR: the 604 decodes and traps
    // fsqrt stays illegal on both models (not implemented on the 604)
    expect_illegal_604(e_x63(3, 0, 4, 22, 0));
}

// MSR: the 604 mask admits POW/BE/PM/RI; exception entry clears POW/RI
// and keeps ME/EP/PM; rfi restores only MSR[16-31].
static void test_604_msr_bits(void) {
    // A 604-only bit set (keeping PR/IT/DT/EE clear so the test keeps
    // running untranslated in supervisor mode).
    const uint32_t v = PPC_MSR_POW | PPC_MSR_BE | PPC_MSR_PM | PPC_MSR_RI | PPC_MSR_ME | PPC_MSR_FP;
    fresh604();
    P->gpr[4] = v;
    step1_valid(e_x(4, 0, 0, 146, 0)); // mtmsr r4
    CHECK_EQ(P->msr, v); // every implemented bit stored (POW is a no-op hint)
    step1_valid(e_x(3, 0, 0, 83, 0)); // mfmsr r3
    CHECK_EQ(P->gpr[3], v);
    // sc from that state: POW/FP/BE/RI cleared, ME+PM kept (EP stays 0)
    memory_write_uint32(0x1000, 0x44000002u); // sc
    run_at(0x1000, 1);
    CHECK_EQ(P->msr, PPC_MSR_ME | PPC_MSR_PM);
    CHECK_EQ(P->pc, 0x00000C00u);
    // On the 601 the same mtmsr masks the 604-only bits away
    fresh();
    P->gpr[4] = v;
    step1_valid(e_x(4, 0, 0, 146, 0));
    CHECK_EQ(P->msr, PPC_MSR_ME | PPC_MSR_FP);
    // rfi on the 604 restores the low half only (POW outside it survives)
    fresh604();
    P->msr |= PPC_MSR_POW;
    ppc_update_active_maps(P);
    P->srr0 = 0x2000u;
    P->srr1 = PPC_MSR_ME | PPC_MSR_FP | PPC_MSR_RI;
    memory_write_uint32(0x1000, (19u << 26) | (50u << 1)); // rfi
    memory_write_uint32(0x2000, 0x60000000u); // nop at the target
    run_at(0x1000, 2);
    CHECK_EQ(P->pc, 0x2004u);
    CHECK_EQ(P->msr, PPC_MSR_POW | PPC_MSR_ME | PPC_MSR_FP | PPC_MSR_RI);
}

// Timebase: mftb/mftbu read the 64-bit counter (user-readable); TBL/TBU
// write via SPR 284/285 (supervisor); the rebase keeps the other half.
static void test_604_timebase(void) {
    fresh604();
    // Unbound (tick_mul = 0): the stored halves read back directly.
    P->rtcu = 0x00000012u; // TBU storage
    P->rtcl = 0x89ABCDEFu; // TBL storage
    step1_valid(e_spr(3, 268, 0) + (32u << 1)); // mftb r3 (xo 371 = 339+32)
    CHECK_EQ(P->gpr[3], 0x89ABCDEFu);
    step1_valid(e_spr(3, 269, 0) + (32u << 1)); // mftbu r3
    CHECK_EQ(P->gpr[3], 0x00000012u);
    // mftb is user-readable
    P->msr |= PPC_MSR_PR;
    ppc_update_active_maps(P);
    memory_write_uint32(0x1000, e_spr(4, 268, 0) + (32u << 1));
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1004u);
    CHECK_EQ(P->gpr[4], 0x89ABCDEFu);
    // TB writes are supervisor-only
    memory_write_uint32(0x1000, e_spr(4, 284, 1)); // mtspr tbl from user mode
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000700u);
    CHECK(P->srr1 & PPC_SRR1_PROG_PRIV);
    // Supervisor TB writes rebase one half, keeping the other
    fresh604();
    P->rtcu = 0x11111111u;
    P->rtcl = 0x22222222u;
    P->gpr[4] = 0xAAAAAAAAu;
    step1_valid(e_spr(4, 284, 1)); // mtspr tbl,r4
    CHECK_EQ(P->rtcl, 0xAAAAAAAAu);
    CHECK_EQ(P->rtcu, 0x11111111u);
    step1_valid(e_spr(4, 285, 1)); // mtspr tbu,r4
    CHECK_EQ(P->rtcu, 0xAAAAAAAAu);
    CHECK_EQ(P->rtcl, 0xAAAAAAAAu);
    // The mfspr form of the TB read encodings (268/269) is the same read on
    // the 60x: IBM's OS/2 PowerPC boot loader uses it.
    P->rtcl = 0x13579BDFu;
    step1_valid(e_spr(3, 268, 0)); // mfspr r3,268
    CHECK_EQ(P->gpr[3], 0x13579BDFu);
    step1_valid(e_spr(3, 269, 0)); // mfspr r3,269
    CHECK_EQ(P->gpr[3], 0xAAAAAAAAu);
    // mfspr of the TB write encodings is undefined → illegal (reads go
    // through mftb, or the read encodings above, PEM §2.3.1)
    expect_illegal_604(e_spr(3, 284, 0));
    // mftb with an undefined TBR field traps
    expect_illegal_604(e_spr(3, 270, 0) + (32u << 1));
    // The 601 rejects the whole mftb opcode (existing behavior, re-pinned)
    fresh();
    memory_write_uint32(0x1000, e_spr(3, 268, 0) + (32u << 1));
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000700u);
}

// The 604 SPR file: split BATs, PM stubs, PIR/DABR/IABR/HID0 survive.
static void test_604_sprs(void) {
    fresh604();
    P->gpr[4] = 0xAA55AA55u;
    step1_valid(e_spr(4, 534, 1)); // mtspr ibat3u
    CHECK_EQ(P->batu[3], 0xAA55AA55u);
    step1_valid(e_spr(4, 543, 1)); // mtspr dbat3l
    CHECK_EQ(P->dbatl[3], 0xAA55AA55u);
    step1_valid(e_spr(3, 543, 0)); // mfspr r3,dbat3l
    CHECK_EQ(P->gpr[3], 0xAA55AA55u);
    // Performance monitor group: read-zero / write-ignore stubs
    step1_valid(e_spr(4, 952, 1)); // mtspr mmcr0
    step1_valid(e_spr(3, 952, 0)); // mfspr r3,mmcr0
    CHECK_EQ(P->gpr[3], 0);
    step1_valid(e_spr(3, 953, 0)); // pmc1
    CHECK_EQ(P->gpr[3], 0);
    step1_valid(e_spr(3, 955, 0)); // sia
    CHECK_EQ(P->gpr[3], 0);
    // tlbsync: supervisor no-op; from user mode it is privileged
    step1_valid(e_x(0, 0, 0, 566, 0));
    CHECK_EQ(P->pc, 0x1004u);
    P->msr |= PPC_MSR_PR;
    ppc_update_active_maps(P);
    memory_write_uint32(0x1000, e_x(0, 0, 0, 566, 0));
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000700u);
    CHECK(P->srr1 & PPC_SRR1_PROG_PRIV);
    // DEC via SPR 22 works; the POWER user encoding (SPR 6) trapped above
    fresh604();
    P->gpr[4] = 0x00123456u;
    step1_valid(e_spr(4, 22, 1));
    CHECK_EQ(P->dec, 0x00123456u);
    step1_valid(e_spr(3, 22, 0));
    CHECK_EQ(P->gpr[3], 0x00123456u);
}

// 604 alignment rules (604UM §4.5.6): FP/lmw/stmw/lwarx/stwcx./eciwx
// not word-aligned → alignment exception; a misaligned integer access
// crossing a page with translation on is split by hardware.
static void test_604_alignment(void) {
    fresh604();
    P->gpr[4] = 0x2002u; // halfword-aligned only
    memory_write_uint32(0x1000, e_d(50, 3, 4, 0)); // lfd f3,0(r4)
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000600u);
    CHECK_EQ(P->dar, 0x2002u);
    fresh604();
    P->gpr[4] = 0x2001u;
    memory_write_uint32(0x1000, e_d(48, 3, 4, 0)); // lfs f3,0(r4)
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000600u);
    fresh604();
    P->gpr[4] = 0x2002u;
    memory_write_uint32(0x1000, e_d(46, 29, 4, 0)); // lmw r29,0(r4)
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000600u);
    fresh604();
    P->gpr[4] = 0x2002u;
    memory_write_uint32(0x1000, e_d(47, 29, 4, 0)); // stmw
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000600u);
    fresh604();
    P->gpr[4] = 0x2002u;
    P->gpr[5] = 0;
    memory_write_uint32(0x1000, e_x(3, 4, 5, 20, 0)); // lwarx
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000600u);
    fresh604();
    P->gpr[4] = 0x2002u;
    P->gpr[5] = 0;
    memory_write_uint32(0x1000, e_x(3, 4, 5, 150, 1)); // stwcx.
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000600u);
    // The 601 allows all of these when no page/segment boundary is crossed
    fresh();
    P->gpr[4] = 0x2002u;
    memory_write_uint32(0x2002, 0x40490FDBu);
    memory_write_uint32(0x2006, 0x54442D18u);
    memory_write_uint32(0x1000, e_d(50, 3, 4, 0)); // lfd on the 601
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1004u);
    // Misaligned word-aligned-integer accesses stay legal on the 604 and
    // read the straddling bytes (identity map: contiguous)
    fresh604();
    memory_write_uint32(0x2000, 0x11223344u);
    memory_write_uint32(0x2004, 0x55667788u);
    P->gpr[4] = 0x2002u;
    step1_valid(e_d(32, 3, 4, 0)); // lwz r3,0(r4)
    CHECK_EQ(P->gpr[3], 0x33445566u);
}

// Little-endian mode (604UM Table 4-3 ILE/LE; PEM §3.2.2).  The 60x does
// not reorder bytes in LE mode: it munges the low EA bits (XOR 7/6/4 for
// byte/halfword/word), so memory holds the LE program's image with every
// doubleword byte-reversed — and instruction fetch munges like a word load,
// so the two instructions of each doubleword swap places.  This is what
// Apple's NT-capable Open Firmware does to its own dictionary before it
// flips MSR[LE], and what the little-endian NT veneer expects of the CPU.
static void test_604_little_endian(void) {
    // Two LE instructions at LE addresses $1000/$1004 land physically at
    // $1004/$1000.  The LE program's view of $2000..$2007 is the bytes
    // 44 33 22 11 88 77 66 55 (words $11223344 then $55667788), which the
    // doubleword-reversed image stores as BE words $55667788, $11223344.
    fresh604();
    ppc_set_msr(P, PPC_MSR_ME | PPC_MSR_FP | PPC_MSR_LE);
    memory_write_uint32(0x2000, 0x55667788u);
    memory_write_uint32(0x2004, 0x11223344u);
    P->gpr[4] = 0x2000u;
    memory_write_uint32(0x1004, e_d(32, 3, 4, 0)); // lwz r3,0(r4)   (LE address $1000)
    memory_write_uint32(0x1000, e_d(40, 5, 4, 0)); // lhz r5,0(r4)   (LE address $1004)
    run_at(0x1000, 2);
    CHECK_EQ(P->pc, 0x1008u); // both fetched in LE order, no fault
    CHECK_EQ(P->gpr[3], 0x11223344u); // the LE word at $2000
    CHECK_EQ(P->gpr[5], 0x3344u); // the LE halfword at $2000
    // Bytes: LE $2000 is the LSB of $11223344; LE $2003 its MSB; LE $2007 = $55.
    memory_write_uint32(0x1004, e_d(34, 3, 4, 0)); // lbz r3,0(r4)
    memory_write_uint32(0x1000, e_d(34, 5, 4, 3)); // lbz r5,3(r4)
    run_at(0x1000, 2);
    CHECK_EQ(P->gpr[3], 0x44u);
    CHECK_EQ(P->gpr[5], 0x11u);
    memory_write_uint32(0x1004, e_d(34, 3, 4, 7)); // lbz r3,7(r4)
    memory_write_uint32(0x1000, e_d(42, 5, 4, 6)); // lha r5,6(r4) -> $5566 sign-extended
    run_at(0x1000, 2);
    CHECK_EQ(P->gpr[3], 0x55u);
    CHECK_EQ(P->gpr[5], 0x00005566u);
    // Stores munge the same way: stw to LE $2004 lands at physical $2000;
    // stb to LE $200B lands at physical $200C.
    P->gpr[6] = 0xAABBCCDDu;
    P->gpr[7] = 0xEEu;
    memory_write_uint32(0x200C, 0);
    memory_write_uint32(0x1004, e_d(36, 6, 4, 4)); // stw r6,4(r4)
    memory_write_uint32(0x1000, e_d(38, 7, 4, 0xB)); // stb r7,11(r4)
    run_at(0x1000, 2);
    CHECK_EQ(memory_read_uint32(0x2000), 0xAABBCCDDu);
    CHECK_EQ(memory_read_uint32(0x200C), 0xEE000000u);
    CHECK_EQ(memory_read_uint32(0x2004), 0x11223344u); // untouched
    // lwbrx reads big-endian data from the LE program's point of view.
    memory_write_uint32(0x1004, e_x(3, 0, 4, 534, 0)); // lwbrx r3,0,r4
    memory_write_uint32(0x1000, e_x(5, 0, 4, 790, 0)); // lhbrx r5,0,r4
    run_at(0x1000, 2);
    CHECK_EQ(P->gpr[3], 0x44332211u);
    CHECK_EQ(P->gpr[5], 0x4433u);
    // Update forms write back the ARCHITECTED (unmunged) EA.
    P->gpr[4] = 0x2000u;
    memory_write_uint32(0x1004, e_d(33, 3, 4, 4)); // lwzu r3,4(r4)
    memory_write_uint32(0x1000, e_d(35, 5, 4, 1)); // lbzu r5,1(r4)
    run_at(0x1000, 2);
    CHECK_EQ(P->gpr[3], 0xAABBCCDDu); // the LE word at $2004 (stored above)
    CHECK_EQ(P->gpr[4], 0x2005u);
    CHECK_EQ(P->gpr[5], 0xCCu); // LE byte $2005 = byte 1 (from the LSB) of $AABBCCDD
    // Doubleword FP: a doubleword-aligned lfd reads the BE image as-is
    // (hi word at LE $2004, lo at LE $2000); a word-aligned one is two
    // munged word accesses.
    P->gpr[4] = 0x2000u;
    memory_write_uint32(0x2000, 0x55667788u);
    memory_write_uint32(0x2004, 0x11223344u);
    memory_write_uint32(0x2008, 0xDDEEFF00u);
    memory_write_uint32(0x200C, 0x99AABBCCu);
    memory_write_uint32(0x1004, e_d(50, 3, 4, 0)); // lfd f3,0(r4)
    memory_write_uint32(0x1000, e_d(50, 4, 4, 4)); // lfd f4,4(r4)
    run_at(0x1000, 2);
    CHECK(P->fpr[3] == 0x5566778811223344ull);
    CHECK(P->fpr[4] == 0x99AABBCC55667788ull); // hi from LE $2008 (phys $200C), lo from LE $2004 (phys $2000)
    memory_write_uint32(0x1004,
                        e_d(54, 4, 4, 8)); // stfd f4,8(r4): hi -> LE $200C (phys $2008), lo -> LE $2008 (phys $200C)
    memory_write_uint32(0x1000, 0x60000000u); // nop
    run_at(0x1000, 2);
    CHECK_EQ(memory_read_uint32(0x2008), 0x99AABBCCu);
    CHECK_EQ(memory_read_uint32(0x200C), 0x55667788u);
    // Alignment (604UM §4.5.6): a misaligned scalar and any multiple/string
    // instruction take the alignment exception in LE mode, DAR = the EA.
    P->gpr[4] = 0x2002u;
    memory_write_uint32(0x1004, e_d(32, 3, 4, 0)); // lwz r3,0(r4) misaligned
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000600u);
    CHECK_EQ(P->dar, 0x2002u);
    CHECK_EQ(P->msr & PPC_MSR_LE, 0u); // ILE clear: the handler runs big-endian
    CHECK_EQ(P->srr1 & PPC_MSR_LE, PPC_MSR_LE); // ... and rfi will restore LE
    ppc_set_msr(P, PPC_MSR_ME | PPC_MSR_FP | PPC_MSR_LE);
    P->gpr[4] = 0x2000u;
    memory_write_uint32(0x1004, e_d(46, 29, 4, 0)); // lmw r29,0(r4), aligned
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000600u);
    ppc_set_msr(P, PPC_MSR_ME | PPC_MSR_FP | PPC_MSR_LE);
    memory_write_uint32(0x1004, e_x(3, 4, 4, 597, 0)); // lswi r3,r4,4
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000600u);
    // Exception entry copies ILE into LE; the handler's fetch is munged
    // accordingly (the vector's first two words swap).  rfi brings the
    // interrupted endianness back from SRR1.
    ppc_set_msr(P, PPC_MSR_ME | PPC_MSR_FP | PPC_MSR_ILE); // BE with LE handlers
    memory_write_uint32(0x1000, 0x44000002u); // sc (BE fetch)
    memory_write_uint32(0x0C04, e_d(14, 3, 0, 0x77)); // li r3,$77  at LE $0C00
    memory_write_uint32(0x0C00, 0x4C000064u); // rfi          at LE $0C04
    run_at(0x1000, 3); // sc, li, rfi
    CHECK_EQ(P->gpr[3], 0x77u); // the handler ran in LE
    CHECK_EQ(P->pc, 0x1004u); // rfi returned...
    CHECK_EQ(P->msr & (PPC_MSR_LE | PPC_MSR_ILE), PPC_MSR_ILE); // ...to BE, ILE kept
    // The 601 never leaves big-endian: LE/ILE are masked off its MSR.
    fresh();
    ppc_set_msr(P, PPC_MSR_ME | PPC_MSR_FP | PPC_MSR_LE | PPC_MSR_ILE);
    CHECK_EQ(P->msr, PPC_MSR_ME | PPC_MSR_FP);
}

// TEA machine check on the 604: SRR1[13] set, SRR1[30] cleared, MSR[ME]
// cleared on entry (604UM Tables 4-2/4-8).
static void test_604_machine_check(void) {
    fresh604();
    P->msr |= PPC_MSR_RI;
    ppc_update_active_maps(P);
    memory_write_uint32(0x1000, 0x60000000u); // nop
    g_bus_error_pending = true; // a device window signalled TEA
    g_bus_error_address = 0xF2000000u;
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000200u);
    CHECK(P->srr1 & 0x00040000u); // SRR1[13]: TEA
    CHECK(!(P->srr1 & PPC_MSR_RI)); // SRR1[30] reads zero
    CHECK(!(P->msr & PPC_MSR_ME)); // ME cleared (checkstop-on-repeat semantics)
    CHECK_EQ(P->dar, 0xF2000000u);
}

// The optional-FP group: fsel/fres/frsqrte/stfiwx execute on the 604 and
// trap on the 601 (PEM instruction pages).
static void test_604_optional_fp(void) {
    // fsel: frA >= 0 (incl. -0) picks frC; negative and NaN pick frB
    fresh604();
    P->fpr[10] = 0x3FF0000000000000ull; // 1.0
    P->fpr[11] = 0x4000000000000000ull; // 2.0 (frC)
    P->fpr[12] = 0x4008000000000000ull; // 3.0 (frB)
    memory_write_uint32(0x1000, (63u << 26) | (3u << 21) | (10u << 16) | (12u << 11) | (11u << 6) | (23u << 1));
    run_at(0x1000, 1); // fsel f3,f10,f11,f12
    CHECK_EQ((uint32_t)(P->fpr[3] >> 32), 0x40000000u); // 2.0: frA positive
    P->fpr[10] = 0x8000000000000000ull; // -0.0 counts as >= 0
    run_at(0x1000, 1);
    CHECK_EQ((uint32_t)(P->fpr[3] >> 32), 0x40000000u);
    P->fpr[10] = 0xBFF0000000000000ull; // -1.0
    run_at(0x1000, 1);
    CHECK_EQ((uint32_t)(P->fpr[3] >> 32), 0x40080000u); // 3.0: frB
    P->fpr[10] = 0x7FF8000000000000ull; // QNaN
    run_at(0x1000, 1);
    CHECK_EQ((uint32_t)(P->fpr[3] >> 32), 0x40080000u); // NaN → frB
    CHECK_EQ(P->fpscr, 0); // fsel never touches the FPSCR

    // fres: correctly-rounded single reciprocal (documented constant)
    fresh604();
    P->fpr[5] = 0x4000000000000000ull; // 2.0
    memory_write_uint32(0x1000, (59u << 26) | (3u << 21) | (5u << 11) | (24u << 1)); // fres f3,f5
    run_at(0x1000, 1);
    CHECK_EQ((uint32_t)(P->fpr[3] >> 32), 0x3FE00000u); // 0.5 exact
    CHECK_EQ((uint32_t)P->fpr[3], 0);
    CHECK(!(P->fpscr & PPC_FPSCR_XX)); // inexactness is never reported
    P->fpr[5] = 0x4008000000000000ull; // 3.0 → 1/3 rounded to single
    run_at(0x1000, 1);
    CHECK_EQ(P->fpr[3], 0x3FD5555560000000ull); // single 0x3EAAAAAB widened
    CHECK(!(P->fpscr & PPC_FPSCR_XX));
    P->fpr[5] = 0; // 1/+0 → +inf with ZX
    run_at(0x1000, 1);
    CHECK_EQ(P->fpr[3], 0x7FF0000000000000ull);
    CHECK(P->fpscr & PPC_FPSCR_ZX);

    // frsqrte: near-exact double reciprocal square root (documented)
    fresh604();
    P->fpr[5] = 0x4010000000000000ull; // 4.0
    memory_write_uint32(0x1000, (63u << 26) | (3u << 21) | (5u << 11) | (26u << 1)); // frsqrte f3,f5
    run_at(0x1000, 1);
    CHECK_EQ(P->fpr[3], 0x3FE0000000000000ull); // 0.5 exact
    P->fpr[5] = 0x3FF0000000000000ull; // 1.0
    run_at(0x1000, 1);
    CHECK_EQ(P->fpr[3], 0x3FF0000000000000ull);
    P->fpr[5] = 0x4000000000000000ull; // 2.0 → 1/sqrt(2)
    run_at(0x1000, 1);
    CHECK_EQ(P->fpr[3], 0x3FE6A09E667F3BCDull); // correctly-rounded double
    P->fpr[5] = 0xBFF0000000000000ull; // negative → default QNaN + VXSQRT
    run_at(0x1000, 1);
    CHECK_EQ(P->fpr[3], 0x7FF8000000000000ull);
    CHECK(P->fpscr & PPC_FPSCR_VXSQRT);
    fresh604();
    P->fpr[5] = 0x8000000000000000ull; // -0 → -inf with ZX
    memory_write_uint32(0x1000, (63u << 26) | (3u << 21) | (5u << 11) | (26u << 1));
    run_at(0x1000, 1);
    CHECK_EQ(P->fpr[3], 0xFFF0000000000000ull);
    CHECK(P->fpscr & PPC_FPSCR_ZX);
    P->fpr[5] = 0x7FF0000000000000ull; // +inf → +0
    run_at(0x1000, 1);
    CHECK_EQ(P->fpr[3], 0);

    // stfiwx stores the low FPR word verbatim
    fresh604();
    P->fpr[3] = 0x123456789ABCDEF0ull;
    P->gpr[4] = 0x2000u;
    P->gpr[5] = 4;
    step1_valid(e_x(3, 4, 5, 983, 0)); // stfiwx f3,r4,r5
    CHECK_EQ(memory_read_uint32(0x2004u), 0x9ABCDEF0u);

    // All four are illegal on the 601
    static const uint32_t group[] = {
        (63u << 26) | (3u << 21) | (10u << 16) | (12u << 11) | (11u << 6) | (23u << 1), // fsel
        (59u << 26) | (3u << 21) | (5u << 11) | (24u << 1), // fres
        (63u << 26) | (3u << 21) | (5u << 11) | (26u << 1), // frsqrte
    };
    for (unsigned i = 0; i < sizeof(group) / sizeof(group[0]); i++) {
        fresh();
        memory_write_uint32(0x1000, group[i]);
        run_at(0x1000, 1);
        CHECK_EQ(P->pc, 0x00000700u);
        CHECK(P->srr1 & PPC_SRR1_PROG_ILLEGAL);
    }
    fresh();
    P->gpr[4] = 0x2000u;
    P->gpr[5] = 4;
    memory_write_uint32(0x1000, e_x(3, 4, 5, 983, 0)); // stfiwx on the 601
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000700u);
}

// FPSCR bits with no storage (ppc_fpscr_nowrite): bit 20 is reserved on
// every model, bit 29 is reserved on the 601 but NI on the 604/750.  The
// vector format cannot name either bit, so they are pinned here.
static void test_fpscr_reserved_bits(void) {
    const uint32_t mtfsf_ff = (63u << 26) | (0xFFu << 17) | (2u << 11) | (711u << 1); // mtfsf 0xFF,f2
    for (int m = 0; m < 2; m++) {
        if (m)
            fresh604();
        else
            fresh();
        P->fpscr = 0;
        P->fpr[2] = 0xFFFFFFFFFFFFFFFFull;
        memory_write_uint32(0x1000, mtfsf_ff);
        run_at(0x1000, 1);
        memory_write_uint32(0x1000, e_x63(3, 0, 0, 583, 0)); // mffs f3
        run_at(0x1000, 1);
        uint32_t f = (uint32_t)P->fpr[3];
        CHECK(!(f & PPC_FPSCR_RSVD20)); // bit 20: never stored
        CHECK_EQ((f & PPC_FPSCR_NI) != 0, m != 0); // bit 29: NI on the 604 only
        // mtfsb1 of a bit with no storage is a no-op (FX unchanged)
        P->fpscr = 0;
        memory_write_uint32(0x1000, e_x63(20, 0, 0, 38, 0)); // mtfsb1 20
        run_at(0x1000, 1);
        CHECK_EQ(P->fpscr, 0u);
        memory_write_uint32(0x1000, e_x63(29, 0, 0, 38, 0)); // mtfsb1 29
        run_at(0x1000, 1);
        CHECK_EQ(P->fpscr, m ? PPC_FPSCR_NI : 0u);
    }
}

// sc's SRR1[0-15]: the instruction's low half on the 601 (601UM Table
// 5-22), cleared on the 604 (PEM Table 6-19).  And an mtmsr or rfi that
// enables FE0/FE1 with FPSCR[FEX] already set takes the FP-enabled program
// exception with SRR0 at the next instruction (PEM §6.4.7; 601UM Figure
// 5-1, footnote 2).  SRR1[15] (SRR0 holds a subsequent instruction) is set
// on the 604 (OEA) and clear on the 601 (601UM §5.4.7: every FP-enabled
// program exception clears it).
static void test_sc_srr1_and_fe_enable(void) {
    for (int m = 0; m < 2; m++) {
        if (m)
            fresh604();
        else
            fresh();
        memory_write_uint32(0x1000, 0x44000002u); // sc
        run_at(0x1000, 1);
        CHECK_EQ(P->pc, 0x00000C00u);
        CHECK_EQ(P->srr1 >> 16, m ? 0u : 0x0002u);
        // mtmsr r3 turning FE0 on with FEX set
        if (m)
            fresh604();
        else
            fresh();
        P->fpscr = ppc_fpscr_derive(PPC_FPSCR_FX | PPC_FPSCR_ZX | PPC_FPSCR_ZE);
        P->gpr[3] = P->msr | PPC_MSR_FE0;
        memory_write_uint32(0x1000, (31u << 26) | (3u << 21) | (146u << 1)); // mtmsr r3
        run_at(0x1000, 1);
        CHECK_EQ(P->pc, 0x00000700u);
        CHECK_EQ(P->srr0, 0x1004u); // the instruction that would have run next
        CHECK(P->srr1 & PPC_SRR1_PROG_FPENABLED);
        CHECK_EQ(P->srr1 & 0x00010000u, m ? 0x00010000u : 0u);
        CHECK(P->srr1 & PPC_MSR_FE0); // SRR1[16-31]: the MSR mtmsr wrote
        // rfi to $2000 with FE1 set in SRR1
        if (m)
            fresh604();
        else
            fresh();
        P->fpscr = ppc_fpscr_derive(PPC_FPSCR_FX | PPC_FPSCR_ZX | PPC_FPSCR_ZE);
        P->srr0 = 0x2000u;
        P->srr1 = P->msr | PPC_MSR_FE1;
        memory_write_uint32(0x1000, (19u << 26) | (50u << 1)); // rfi
        run_at(0x1000, 1);
        CHECK_EQ(P->pc, 0x00000700u);
        CHECK_EQ(P->srr0, 0x2000u);
        CHECK(P->srr1 & PPC_SRR1_PROG_FPENABLED);
        CHECK_EQ(P->srr1 & 0x00010000u, m ? 0x00010000u : 0u);
        // already enabled: no new exception from mtmsr
        if (m)
            fresh604();
        else
            fresh();
        P->msr |= PPC_MSR_FE0;
        P->fpscr = ppc_fpscr_derive(PPC_FPSCR_FX | PPC_FPSCR_ZX | PPC_FPSCR_ZE);
        P->gpr[3] = P->msr;
        memory_write_uint32(0x1000, (31u << 26) | (3u << 21) | (146u << 1)); // mtmsr r3
        run_at(0x1000, 1);
        CHECK_EQ(P->pc, 0x1004u);
        // FE0 on with FEX clear: nothing
        if (m)
            fresh604();
        else
            fresh();
        P->fpscr = ppc_fpscr_derive(PPC_FPSCR_FX | PPC_FPSCR_ZX); // ZE clear: FEX = 0
        P->gpr[3] = P->msr | PPC_MSR_FE0;
        memory_write_uint32(0x1000, (31u << 26) | (3u << 21) | (146u << 1)); // mtmsr r3
        run_at(0x1000, 1);
        CHECK_EQ(P->pc, 0x1004u);
    }
}

// Machine check entry clears MSR[ME] on the 601 too (601UM Table 5-9).  With
// ME already clear the 604 checkstops; the 601 only with HID0[CE] and
// HID0[EM] set (601UM Table 2-22), and takes the exception otherwise.
static void test_machine_check_me(void) {
    fresh();
    memory_write_uint32(0x1000, 0x60000000u); // nop
    g_bus_error_pending = true;
    g_bus_error_address = 0xF2000000u;
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000200u);
    CHECK(!(P->msr & PPC_MSR_ME));
    // 601, ME clear, EM off (the hard-reset HID0): still the exception
    fresh();
    P->msr &= ~PPC_MSR_ME;
    g_bus_error_pending = true;
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x00000200u);
    CHECK_EQ(P->dozing, 0u);
    // 601, ME clear, CE and EM on: checkstop
    fresh();
    P->msr &= ~PPC_MSR_ME;
    P->hid0 |= 0x80008000u;
    g_bus_error_pending = true;
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1004u);
    CHECK_EQ(P->dozing, PPC_CHECKSTOP);
    // 604, ME clear: checkstop, and no interrupt wakes it
    fresh604();
    P->msr &= ~PPC_MSR_ME;
    g_bus_error_pending = true;
    run_at(0x1000, 1);
    CHECK_EQ(P->pc, 0x1004u);
    CHECK_EQ(P->dozing, PPC_CHECKSTOP);
    P->msr |= PPC_MSR_EE;
    P->dec_pending = 1;
    ppc_poll_interrupt(P);
    CHECK_EQ(P->pc, 0x1004u);
    fresh604(); // a reset restarts it
    CHECK_EQ(P->dozing, 0u);
}

int main(void) {
    // 32-bit address space: 8 MB RAM at 0, 128 KB ROM at $40800000 (the
    // canonical OS base) — the harness's own init is Plus-shaped (24-bit),
    // so the context is built by hand here.
    test_context_t *ctx = calloc(1, sizeof(test_context_t));
    ctx->memory = memory_map_init(NULL, 32, 0x800000, 0x20000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(ctx->memory); // RAM comes up uncleared
    if (!ctx->memory) {
        printf("FAIL: memory_map_init\n");
        return 1;
    }
    memory_populate_pages(ctx->memory, 0x40800000u, 0x40820000u);
    test_set_active_context(ctx);

    // CPU_TEST_PREDECODE=1 routes the sprints through the predecoded loop.
    {
        const char *pd_env = getenv("CPU_TEST_PREDECODE");
        predecode_set_enabled(pd_env && pd_env[0] == '1');
    }
    P = ppc_init(NULL, CPU_MODEL_PPC601);
    if (!P) {
        printf("FAIL: ppc_init\n");
        return 1;
    }

    test_reset_state();
    test_add_carry_overflow();
    test_subf_carry();
    test_record_and_compare();
    test_shifts();
    test_rotates();
    test_mul_div();
    test_mutual_branch_fold_terminates();
    test_probed_sprint();
    test_power_arith();
    test_power_masks_shifts();
    test_branches();
    test_cr_ops();
    test_loads_stores();
    test_multiple_and_strings();
    test_atomics_and_dcbz();
    test_sprs();
    test_exceptions();
    test_external_interrupt();
    test_alignment();
    test_translation();
    test_fp_surface();
    test_mq_spr();
    test_conformance_regressions();

    // The 604 model matrix — these flip P's cpu_model
    // and run last so every 601 test above sees an untouched 601.
    test_604_reset_state();
    test_604_holdover_rejection();
    test_604_msr_bits();
    test_604_timebase();
    test_604_sprs();
    test_604_alignment();
    test_604_little_endian();
    test_604_machine_check();
    test_604_optional_fp();
    test_fpscr_reserved_bits();
    test_sc_srr1_and_fe_enable();
    test_machine_check_me();
    test_trace();
    test_reset_keeps_ext_irq();
    test_two_cores();

    ppc_delete(P);
    printf("ppc: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
