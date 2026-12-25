// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// FMOVEM.X (FPU data register list) direction and ordering tests.
//
// Validates fpu_movem_data() (src/core/cpu/fpu.c) by executing single
// 68030 FMOVEM.X instructions and checking which way data moved.
//
// The dr bit (extension word bit 13) selects the transfer direction:
// dr=1 is FPU→memory (save), dr=0 is memory→FPU (restore). Compilers
// emit stack forms (-(An)/(An)+), where the direction is implied by the
// EA mode — but A/UX cc emits frame-based control-mode forms
// (FMOVEM.X FP2/FP3,d16(A6)), which must honour the dr bit. A dr
// inversion in the control-mode path went unnoticed by all Mac-side
// software and broke every A/UX userland FP callee-save (see the
// 2026-07-19 iifx-aux3-x11 xclock note): the "restore" leaked libm's
// scratch FP3 into xclock's sinangle.
//
// The -(An) form additionally uses a reversed register list
// (bit i = FPi) versus bit 7 = FP0 everywhere else.
//
// Also hosts FMOVE.P packed-decimal special-value and FMOVE.L integer-range
// checks, which need the same single-instruction 68030+FPU setup.

#include "cpu.h"
#include "cpu_internal.h"
#include "fpu.h"
#include "harness.h"
#include "memory.h"
#include "test_assert.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CODE_ADDR 0x001000u
#define DATA_ADDR 0x002000u

// The 68030 decoder: cpu.c declares it for itself, no header exports it.
void cpu_run_68030(cpu_t *cpu, uint32_t *instructions);

// Run one 68030 instruction starting at cpu->pc.
static void run_one(cpu_t *cpu) {
    uint32_t one = 1;
    cpu_run_68030(cpu, &one);
}

static void make_68030(cpu_t *cpu) {
    cpu->cpu_model = CPU_MODEL_68030;
    if (!cpu->fpu)
        cpu->fpu = fpu_init();
}

static fpu_state_t *get_fpu(cpu_t *cpu) {
    return (fpu_state_t *)cpu->fpu;
}

// FMOVEM.X opcode: 1111 001 000 mmm rrr (F-line, CpID=1, type=0)
static uint16_t fmovem_opcode(int ea_mode, int ea_reg) {
    return (uint16_t)(0xF200 | (ea_mode << 3) | ea_reg);
}

// Write a 12-byte extended-precision image of an easy value: sign/exp
// word from fp80_make-style fields, mantissa 64 bits, 16 bits of zero
// padding between them (68882 in-memory extended format).
static void write_ext96(uint32_t addr, uint16_t sign_exp, uint64_t mant) {
    memory_write_uint32(addr, (uint32_t)sign_exp << 16);
    memory_write_uint32(addr + 4, (uint32_t)(mant >> 32));
    memory_write_uint32(addr + 8, (uint32_t)mant);
}

// Small pool of distinct, exactly-representable values: 1.0, 2.0, 3.0, ...
static float80_reg_t val(int n) {
    // n must be 1..15: exponent chosen so mantissa is exact
    // 1.0 = exp 0x3FFF mant 0x8000...; 2.0 = 0x4000/0x8000...; 3.0 = 0x4000/0xC000...
    switch (n) {
    case 1:
        return fp80_make(0, 0x3FFF, 0x8000000000000000ULL);
    case 2:
        return fp80_make(0, 0x4000, 0x8000000000000000ULL);
    case 3:
        return fp80_make(0, 0x4000, 0xC000000000000000ULL);
    case 4:
        return fp80_make(0, 0x4001, 0x8000000000000000ULL);
    default:
        return fp80_make(0, 0x4001, 0x8000000000000000ULL | ((uint64_t)n << 32));
    }
}

static bool fp80_eq(float80_reg_t a, float80_reg_t b) {
    return a.exponent == b.exponent && a.mantissa == b.mantissa;
}

// Read back a 12-byte extended image as a float80_reg_t.
static float80_reg_t read_ext96(uint32_t addr) {
    float80_reg_t r;
    r.exponent = (uint16_t)(memory_read_uint32(addr) >> 16);
    r.mantissa = ((uint64_t)memory_read_uint32(addr + 4) << 32) | memory_read_uint32(addr + 8);
    return r;
}

// Fill the data area with a sentinel pattern.
static void fill_sentinel(uint32_t addr, int bytes) {
    for (int i = 0; i < bytes; i += 4)
        memory_write_uint32(addr + i, 0xCAFED00D);
}

// Execute FMOVEM.X with the given opcode/ext (plus optional extra word).
static void exec_fmovem(cpu_t *cpu, uint16_t opcode, uint16_t ext, const uint16_t *extra, int n_extra) {
    memory_write_uint16(CODE_ADDR, opcode);
    memory_write_uint16(CODE_ADDR + 2, ext);
    for (int i = 0; i < n_extra; i++)
        memory_write_uint16(CODE_ADDR + 4 + i * 2, extra[i]);
    cpu->pc = CODE_ADDR;
    run_one(cpu);
}

// --- control mode d16(An): the A/UX compiler frame-save form ---------------

TEST(fmovem_control_d16_save) {
    // FMOVEM.X FP2/FP3,$100(A6)   ext = 111 1 0 000 | 0x30 = 0xF030
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    make_68030(cpu);
    fpu_state_t *fpu = get_fpu(cpu);

    fpu->fp[2] = val(2);
    fpu->fp[3] = val(3);
    fill_sentinel(DATA_ADDR + 0x100, 24);
    cpu->a[6] = DATA_ADDR;
    uint16_t disp[] = {0x0100};
    exec_fmovem(cpu, fmovem_opcode(5, 6), 0xF030, disp, 1);

    // Registers unchanged, memory holds FP2 then FP3 (ascending)
    ASSERT_TRUE(fp80_eq(fpu->fp[2], val(2)));
    ASSERT_TRUE(fp80_eq(fpu->fp[3], val(3)));
    ASSERT_TRUE(fp80_eq(read_ext96(DATA_ADDR + 0x100), val(2)));
    ASSERT_TRUE(fp80_eq(read_ext96(DATA_ADDR + 0x100 + 12), val(3)));
}

TEST(fmovem_control_d16_restore) {
    // FMOVEM.X $100(A6),FP2/FP3   ext = 110 1 0 000 | 0x30 = 0xD030
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    make_68030(cpu);
    fpu_state_t *fpu = get_fpu(cpu);

    write_ext96(DATA_ADDR + 0x100, val(2).exponent, val(2).mantissa);
    write_ext96(DATA_ADDR + 0x100 + 12, val(3).exponent, val(3).mantissa);
    fpu->fp[2] = val(9); // sentinels
    fpu->fp[3] = val(10);
    cpu->a[6] = DATA_ADDR;
    uint16_t disp[] = {0x0100};
    exec_fmovem(cpu, fmovem_opcode(5, 6), 0xD030, disp, 1);

    // Registers loaded from memory; memory unchanged
    ASSERT_TRUE(fp80_eq(fpu->fp[2], val(2)));
    ASSERT_TRUE(fp80_eq(fpu->fp[3], val(3)));
    ASSERT_TRUE(fp80_eq(read_ext96(DATA_ADDR + 0x100), val(2)));
}

TEST(fmovem_control_d16_save_restore_roundtrip) {
    // Save FP2/FP3, clobber them, restore: the callee-save pattern the
    // A/UX libm trig kernel uses (F030 prologue / D030 epilogue).
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    make_68030(cpu);
    fpu_state_t *fpu = get_fpu(cpu);

    fpu->fp[2] = val(4);
    fpu->fp[3] = val(5);
    cpu->a[6] = DATA_ADDR;
    uint16_t disp[] = {0x0040};
    exec_fmovem(cpu, fmovem_opcode(5, 6), 0xF030, disp, 1); // save

    fpu->fp[2] = val(11); // callee scratch
    fpu->fp[3] = val(12);
    exec_fmovem(cpu, fmovem_opcode(5, 6), 0xD030, disp, 1); // restore

    ASSERT_TRUE(fp80_eq(fpu->fp[2], val(4)));
    ASSERT_TRUE(fp80_eq(fpu->fp[3], val(5)));
}

// --- (An) indirect: the A/UX kernel context-switch form ---------------------

TEST(fmovem_an_indirect_save_all_restore_all) {
    // FMOVEM.X FP0-FP7,(A0) then FMOVEM.X (A0),FP0-FP7
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    make_68030(cpu);
    fpu_state_t *fpu = get_fpu(cpu);

    for (int i = 0; i < 8; i++)
        fpu->fp[i] = val(i + 1);
    cpu->a[0] = DATA_ADDR;
    exec_fmovem(cpu, fmovem_opcode(2, 0), 0xF0FF, NULL, 0); // save all

    for (int i = 0; i < 8; i++) {
        ASSERT_TRUE(fp80_eq(read_ext96(DATA_ADDR + i * 12), val(i + 1)));
        fpu->fp[i] = val(15); // clobber
    }
    exec_fmovem(cpu, fmovem_opcode(2, 0), 0xD0FF, NULL, 0); // restore all
    for (int i = 0; i < 8; i++)
        ASSERT_TRUE(fp80_eq(fpu->fp[i], val(i + 1)));
    ASSERT_EQ_INT((int)cpu->a[0], (int)DATA_ADDR); // (An): no increment
}

// --- stack forms: -(An) save / (An)+ restore ---------------------------------

TEST(fmovem_predec_save_postinc_restore) {
    // FMOVEM.X FP2/FP3,-(A7): ext = 111 0 0 000 | reversed list (bit i = FPi)
    // FP2/FP3 -> bits 2,3 = 0x0C -> ext 0xE00C
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    make_68030(cpu);
    fpu_state_t *fpu = get_fpu(cpu);

    fpu->fp[2] = val(6);
    fpu->fp[3] = val(7);
    cpu->a[7] = DATA_ADDR + 0x200;
    exec_fmovem(cpu, fmovem_opcode(4, 7), 0xE00C, NULL, 0);

    // A7 dropped by 24; memory: FP2 at lower address, FP3 above
    ASSERT_EQ_INT((int)cpu->a[7], (int)(DATA_ADDR + 0x200 - 24));
    ASSERT_TRUE(fp80_eq(read_ext96(DATA_ADDR + 0x200 - 24), val(6)));
    ASSERT_TRUE(fp80_eq(read_ext96(DATA_ADDR + 0x200 - 12), val(7)));

    // FMOVEM.X (A7)+,FP2/FP3: ext = 110 1 0 000 | 0x30 = 0xD030
    fpu->fp[2] = val(13);
    fpu->fp[3] = val(14);
    exec_fmovem(cpu, fmovem_opcode(3, 7), 0xD030, NULL, 0);
    ASSERT_EQ_INT((int)cpu->a[7], (int)(DATA_ADDR + 0x200));
    ASSERT_TRUE(fp80_eq(fpu->fp[2], val(6)));
    ASSERT_TRUE(fp80_eq(fpu->fp[3], val(7)));
}

// --- dynamic register list (Dn) ----------------------------------------------

TEST(fmovem_control_dynamic_list_save) {
    // FMOVEM.X D1,$40(A6) (dynamic list in D1) ext = 111 1 1 001 000 0000
    //   = 0xF000 | 0x800 | (1 << 4) = 0xF810; D1 holds the static-format mask
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    make_68030(cpu);
    fpu_state_t *fpu = get_fpu(cpu);

    fpu->fp[1] = val(8);
    cpu->d[1] = 0x40; // bit 6 = FP1
    cpu->a[6] = DATA_ADDR;
    fill_sentinel(DATA_ADDR + 0x40, 12);
    uint16_t disp[] = {0x0040};
    exec_fmovem(cpu, fmovem_opcode(5, 6), 0xF810, disp, 1);
    ASSERT_TRUE(fp80_eq(read_ext96(DATA_ADDR + 0x40), val(8)));
}

// --- packed decimal special values (FMOVE.P) --------------------------------
// MC68881UM Table 3-4: infinity/NaN is SE=1, YY=11, exponent $FFF; any other
// YY is an ordinary in-range string.

TEST(fmove_p_load_infinity_and_nan_pattern) {
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    make_68030(cpu);
    fpu_state_t *fpu = get_fpu(cpu);
    cpu->a[0] = DATA_ADDR;
    memory_write_uint32(DATA_ADDR, 0xFFFF0000u); // -inf
    memory_write_uint32(DATA_ADDR + 4, 0);
    memory_write_uint32(DATA_ADDR + 8, 0);
    exec_fmovem(cpu, 0xF210, 0x4C00, NULL, 0); // FMOVE.P (A0),FP0
    ASSERT_EQ_INT(fpu->fp[0].exponent, 0xFFFF);
    ASSERT_TRUE(fpu->fp[0].mantissa == 0);
    // A signalling NaN fraction lands bit-for-bit (not pre-quieted by the
    // conversion), so the FMOVE itself sees an SNAN and signals it.
    memory_write_uint32(DATA_ADDR, 0x7FFF0000u);
    memory_write_uint32(DATA_ADDR + 4, 0x80000001u);
    memory_write_uint32(DATA_ADDR + 8, 0);
    fpu->fpsr = 0;
    exec_fmovem(cpu, 0xF210, 0x4C00, NULL, 0);
    ASSERT_EQ_INT(fpu->fp[0].exponent & 0x7FFF, 0x7FFF);
    ASSERT_TRUE((fpu->fpsr & FPEXC_SNAN) != 0);
}

TEST(fmove_p_load_yy_nonzero_is_in_range) {
    // YY=01, exponent 000, d16=1: the value 1.0, not an infinity
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    make_68030(cpu);
    fpu_state_t *fpu = get_fpu(cpu);
    cpu->a[0] = DATA_ADDR;
    memory_write_uint32(DATA_ADDR, 0x10000001u);
    memory_write_uint32(DATA_ADDR + 4, 0);
    memory_write_uint32(DATA_ADDR + 8, 0);
    exec_fmovem(cpu, 0xF210, 0x4C00, NULL, 0);
    ASSERT_TRUE(fp80_eq(fpu->fp[0], val(1)));
}

TEST(fmove_p_store_infinity_pattern) {
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    make_68030(cpu);
    fpu_state_t *fpu = get_fpu(cpu);
    cpu->a[1] = DATA_ADDR;
    fpu->fp[0] = fp80_make(0, 0x7FFF, 0);
    exec_fmovem(cpu, 0xF211, 0x6C00, NULL, 0); // FMOVE.P FP0,(A1){#0}
    ASSERT_EQ_INT((int)memory_read_uint32(DATA_ADDR), 0x7FFF0000);
    ASSERT_EQ_INT((int)memory_read_uint32(DATA_ADDR + 4), 0);
    ASSERT_EQ_INT((int)memory_read_uint32(DATA_ADDR + 8), 0);
}

TEST(fmove_l_int32_min_is_exact) {
    // FMOVE.L FP0,D0 with FP0 = -2^31: INT32_MIN exactly, no OPERR
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    make_68030(cpu);
    fpu_state_t *fpu = get_fpu(cpu);
    fpu->fp[0] = fp80_make(1, 0x3FFF + 31, 0x8000000000000000ULL);
    fpu->fpsr = 0;
    cpu->d[0] = 0;
    exec_fmovem(cpu, 0xF200, 0x6000, NULL, 0);
    ASSERT_EQ_INT((int)cpu->d[0], (int)0x80000000u);
    ASSERT_TRUE((fpu->fpsr & FPEXC_OPERR) == 0);
    // +2^31 still overflows
    fpu->fp[0] = fp80_make(0, 0x3FFF + 31, 0x8000000000000000ULL);
    exec_fmovem(cpu, 0xF200, 0x6000, NULL, 0);
    ASSERT_EQ_INT((int)cpu->d[0], 0x7FFFFFFF);
    ASSERT_TRUE((fpu->fpsr & FPEXC_OPERR) != 0);
}

// --- FMOVE of a single control register to/from an address register -------

// Point vector 11 (F-line) at a recognisable handler address.
static void setup_fline_vector(cpu_t *cpu) {
    memory_write_uint32(11 * 4, 0x00004000);
    cpu->vbr = 0;
    cpu->a[7] = 0x00008000;
}

TEST(fmove_fpiar_to_and_from_an) {
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    make_68030(cpu);
    fpu_state_t *fpu = get_fpu(cpu);
    setup_fline_vector(cpu);
    fpu->fpiar = 0x00123456;
    cpu->a[0] = 0x12345678;
    exec_fmovem(cpu, 0xF208, 0xA400, NULL, 0); // FMOVE.L FPIAR,A0
    ASSERT_EQ_INT(0x00123456, (int)cpu->a[0]);
    ASSERT_EQ_INT((int)(CODE_ADDR + 4), (int)cpu->pc);
    cpu->a[1] = 0x00ABCDEF;
    exec_fmovem(cpu, 0xF209, 0x8400, NULL, 0); // FMOVE.L A1,FPIAR
    ASSERT_EQ_INT(0x00ABCDEF, (int)fpu->fpiar);
    // FPCR to An is not an encoding: F-line, A0 untouched
    cpu->a[0] = 0x11111111;
    exec_fmovem(cpu, 0xF208, 0xB000, NULL, 0); // FMOVE.L FPCR,A0
    ASSERT_EQ_INT(0x11111111, (int)cpu->a[0]);
    ASSERT_EQ_INT(0x4000, (int)cpu->pc);
}

// --- undefined command words and coprocessor EAs take the F-line exception ---

// Run one F-line instruction (opcode, extension words) in supervisor mode
// with the F-line vector at $4000 and the OPERR vector at $5000; returns
// the PC afterwards.
static uint32_t exec_fline(cpu_t *cpu, const uint16_t *w, int n) {
    setup_fline_vector(cpu);
    memory_write_uint32(52 * 4, 0x00005000);
    cpu->supervisor = 1;
    for (int i = 0; i < n; i++)
        memory_write_uint16(CODE_ADDR + 2 * (uint32_t)i, w[i]);
    cpu->pc = CODE_ADDR;
    run_one(cpu);
    return cpu->pc;
}

TEST(undefined_fpu_command_words_take_fline) {
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    make_68030(cpu);
    fpu_state_t *fpu = get_fpu(cpu);
    fpu->fpsr = 0;
    fpu->fpcr = 0;
    fpu->pre_exc_mask = 0;
    static const uint16_t undefined[][2] = {
        {0xF200, 0x0005}, // opmode $05
        {0xF200, 0x0040}, // FSMOVE: a 68040 opmode, undefined on the 68882
        {0xF200, 0x2000}, // class 001
    };
    for (size_t i = 0; i < sizeof(undefined) / sizeof(undefined[0]); i++) {
        ASSERT_EQ_INT(0x4000, (int)exec_fline(cpu, undefined[i], 2));
        ASSERT_EQ_INT(0, (int)(fpu->fpsr & FPEXC_OPERR)); // not an operand error
    }
    // FMOVECR #0,FP0 (class 010, source specifier 7) still loads pi
    static const uint16_t fmovecr[] = {0xF200, 0x5C00};
    ASSERT_EQ_INT((int)(CODE_ADDR + 4), (int)exec_fline(cpu, fmovecr, 2));
    ASSERT_EQ_INT(0x4000, (int)fpu->fp[0].exponent);
    // FSAVE D0 and FScc with a mode-7 register-5 EA are no encodings
    static const uint16_t fsave_dn[] = {0xF300};
    ASSERT_EQ_INT(0x4000, (int)exec_fline(cpu, fsave_dn, 1));
    static const uint16_t fscc_bad[] = {0xF27D, 0x0000};
    ASSERT_EQ_INT(0x4000, (int)exec_fline(cpu, fscc_bad, 2));
    // An undefined conditional predicate ($20-$3F)
    static const uint16_t fbcc_bad[] = {0xF2A0, 0x0010};
    ASSERT_EQ_INT(0x4000, (int)exec_fline(cpu, fbcc_bad, 2));
}

// A pending enabled exception is taken before every conditional, FBcc.L and
// FScc included, not only FBcc.W.
TEST(conditionals_take_pending_exception_first) {
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    make_68030(cpu);
    fpu_state_t *fpu = get_fpu(cpu);
    static const uint16_t fbf_l[] = {0xF2C0, 0x0000, 0x0010}; // FBF.L
    static const uint16_t fsf_d0[] = {0xF240, 0x0000}; // FSF D0
    static const uint16_t fbf_w[] = {0xF280, 0x0010}; // FBF.W
    const uint16_t *codes[] = {fbf_l, fsf_d0, fbf_w};
    const int lens[] = {3, 2, 2};
    for (int i = 0; i < 3; i++) {
        fpu->fpsr = FPEXC_OPERR;
        fpu->fpcr = FPEXC_OPERR;
        fpu->pre_exc_mask = 0;
        ASSERT_EQ_INT(0x5000, (int)exec_fline(cpu, codes[i], lens[i]));
    }
    fpu->fpsr = 0;
    fpu->fpcr = 0;
    fpu->pre_exc_mask = 0;
}

int main(void) {
    test_context_t *ctx = test_harness_init();
    if (!ctx) {
        fprintf(stderr, "Failed to initialize test harness\n");
        return 1;
    }

    RUN(fmovem_control_d16_save);
    RUN(fmovem_control_d16_restore);
    RUN(fmovem_control_d16_save_restore_roundtrip);
    RUN(fmovem_an_indirect_save_all_restore_all);
    RUN(fmovem_predec_save_postinc_restore);
    RUN(fmovem_control_dynamic_list_save);
    RUN(fmove_p_load_infinity_and_nan_pattern);
    RUN(fmove_p_load_yy_nonzero_is_in_range);
    RUN(fmove_p_store_infinity_pattern);
    RUN(fmove_l_int32_min_is_exact);
    RUN(fmove_fpiar_to_and_from_an);
    RUN(undefined_fpu_command_words_take_fline);
    RUN(conditionals_take_pending_exception_first);

    test_harness_destroy(ctx);
    return 0;
}
