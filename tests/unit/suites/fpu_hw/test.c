// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// FPU edge cases pinned to the hardware's documented results.
//
// Each case executes a real 68030 F-line general operation through
// fpu_general_op() (register-to-register, or a store to memory) and checks
// the result register and FPSR against the MC68881/MC68882 User's Manual
// (2nd ed., 1989) and, for the 68040, the M68040 FPSP:
//
//  - unnormal operands are normalized before use, an unnormal zero being a
//    zero (UM §3.5.1): 0/0 is an operand error, sqrt(-0) is -0, FTST sees
//    a zero, FSCALE by an unnormal 1.0 scales by one, and a store converts
//    the value, never writing an unnormal (UM §3.5.2);
//  - FGETMAN of a denormal returns its normalized mantissa (FPSP sgetmand);
//  - FSCALE by an infinity is an operand error for any non-NaN destination,
//    and |scale| >= 2^14 always over/underflows (UM FSCALE; FPSP sscale);
//  - a single/double store of an exactly representable denormal sets UNFL
//    but not INEX2 (UM §6.1.5/§6.1.7, FPSP round);
//  - FCOS of a denormal is exactly 1.0 in every rounding mode (FPSP scosd)
//    and FATAN of a denormal is X with UNFL and INEX2 (FPSP satand);
//  - the other transcendentals of a denormal take their tiny paths too:
//    FETOX/FTWOTOX/FTENTOX/FCOSH give 1.0 and FACOS pi/2 with INEX2, and
//    FETOXM1/FSINH/FTANH/FASIN/FATANH give X with UNFL and INEX2 (FPSP
//    setoxd, stwotoxd, stentoxd, scoshd, sacosd, setoxm1d, ssinhd, stanhd,
//    sasind, satanhd) -- never an overflow or an operand error;
//  - the packed-decimal ILOG is exact next to the large powers of ten;
//  - a packed store writes the fourth exponent digit, with OPERR, when the
//    decimal exponent reaches 1000 (UM §4.3.3, Figure 3-11; FPSP bindec A15),
//    rounds a k <= 0 (F format) result at the k-th decimal place (FPSP
//    bindec A6/A7), and rounds its digits in the FPCR rounding mode (FPSP
//    bindec A12);
//  - a packed load rounds once to extended in the FPCR rounding mode,
//    signalling INEX1, and FMOVE then rounds to the rounding precision,
//    signalling INEX2 (UM §6.1.8; FPSP decbin);
//  - packed infinities and NaNs are SE, both y bits and exponent $FFF, on
//    store and as the only special strings on load; a NaN's fraction moves
//    bit for bit; digits $A-$F are not detected (UM Table 3-4; FPSP get_op,
//    res_func);
//  - FDIV is correctly rounded (UM §4.3.1), its sticky bit taking the whole
//    final remainder, and so is fpu_op_div for 128-bit internal divisors.

#include "cpu.h"
#include "cpu_internal.h"
#include "fpu.h"
#include "fpu_internal.h"
#include "harness.h"
#include "memory.h"
#include "test_assert.h"
#include "value.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define DATA_ADDR 0x002000u

// FPCR rounding modes (bits 5:4) and precisions (bits 7:6)
#define RN  0x00u
#define RZ  0x10u
#define RM  0x20u
#define RP  0x30u
#define SGL 0x40u
#define DBL 0x80u

#define OP_FTST    0x3Au
#define OP_FSQRT   0x04u
#define OP_FATAN   0x0Au
#define OP_FCOS    0x1Du
#define OP_FGETMAN 0x1Fu
#define OP_FDIV    0x20u
#define OP_FSCALE  0x26u
#define OP_FSINH   0x02u
#define OP_FETOXM1 0x08u
#define OP_FTANH   0x09u
#define OP_FASIN   0x0Cu
#define OP_FATANH  0x0Du
#define OP_FETOX   0x10u
#define OP_FTWOTOX 0x11u
#define OP_FTENTOX 0x12u
#define OP_FCOSH   0x19u
#define OP_FACOS   0x1Cu
#define OP_FSIN    0x0Eu
#define OP_FLOGN   0x14u
#define OP_FLOG10  0x15u
#define OP_FLOG2   0x16u

static cpu_t *g_cpu;
static fpu_state_t *g_fpu;

static float80_reg_t x80(uint16_t se, uint64_t mant) {
    float80_reg_t r = {se, mant};
    return r;
}

// Run `op` with FP1 = src and FP2 = dst; the result lands in FP2.
static float80_reg_t run_op(unsigned op, unsigned fpcr, float80_reg_t src, float80_reg_t dst) {
    g_fpu->fp[1] = src;
    g_fpu->fp[2] = dst;
    g_fpu->fpcr = fpcr;
    g_fpu->fpsr = 0;
    g_cpu->instruction_pc = 0x1000;
    g_cpu->pc = 0x1004;
    fpu_general_op(g_cpu, g_fpu, 0xF200, (uint16_t)((1u << 10) | (2u << 7) | op));
    return g_fpu->fp[2];
}

// FMOVE.<fmt> FP1,(A0); returns the first longword written
static uint32_t store_fp1(unsigned fmt, unsigned fpcr, float80_reg_t v) {
    g_fpu->fp[1] = v;
    g_fpu->fpcr = fpcr;
    g_fpu->fpsr = 0;
    g_cpu->a[0] = DATA_ADDR;
    g_cpu->instruction_pc = 0x1000;
    g_cpu->pc = 0x1004;
    fpu_general_op(g_cpu, g_fpu, 0xF210, (uint16_t)(0x6000u | (fmt << 10) | (1u << 7)));
    return memory_read_uint32(DATA_ADDR);
}

// FMOVE.P FP1,(A0){#k}; the three longwords land in w[]
static void store_packed(unsigned fpcr, float80_reg_t v, int k, uint32_t w[3]) {
    g_fpu->fp[1] = v;
    g_fpu->fpcr = fpcr;
    g_fpu->fpsr = 0;
    g_cpu->a[0] = DATA_ADDR;
    g_cpu->instruction_pc = 0x1000;
    g_cpu->pc = 0x1004;
    fpu_general_op(g_cpu, g_fpu, 0xF210, (uint16_t)(0x6000u | (3u << 10) | (1u << 7) | ((unsigned)k & 0x7Fu)));
    for (int i = 0; i < 3; i++)
        w[i] = memory_read_uint32(DATA_ADDR + 4u * (unsigned)i);
}

// FMOVE.P (A0),FP2 from the three longwords; returns FP2
static float80_reg_t load_packed(unsigned fpcr, uint32_t w0, uint32_t w1, uint32_t w2) {
    memory_write_uint32(DATA_ADDR, w0);
    memory_write_uint32(DATA_ADDR + 4, w1);
    memory_write_uint32(DATA_ADDR + 8, w2);
    g_fpu->fpcr = fpcr;
    g_fpu->fpsr = 0;
    g_cpu->a[0] = DATA_ADDR;
    g_cpu->instruction_pc = 0x1000;
    g_cpu->pc = 0x1004;
    fpu_general_op(g_cpu, g_fpu, 0xF210, (uint16_t)(0x4000u | (3u << 10) | (2u << 7)));
    return g_fpu->fp[2];
}

static uint32_t exc(void) {
    return g_fpu->fpsr & 0xFF00u;
}

static void assert_reg(float80_reg_t r, uint16_t se, uint64_t mant) {
    if (r.exponent != se || r.mantissa != mant) {
        fprintf(stderr, "got %04X:%016llX want %04X:%016llX\n", r.exponent, (unsigned long long)r.mantissa, se,
                (unsigned long long)mant);
        ASSERT_TRUE(0);
    }
}

static const float80_reg_t UNNORM_ZERO = {0x3FFF, 0}; // exponent of 1.0, mantissa 0
static const float80_reg_t NEG_UNNORM_ZERO = {0xBFFF, 0};
static const float80_reg_t UNNORM_ONE = {0x403E, 1}; // 1 * 2^(63-63)
static const float80_reg_t ONE = {0x3FFF, 0x8000000000000000ULL};
static const float80_reg_t PI = {0x4000, 0xC90FDAA22168C235ULL};

// The value of an extended register as a host double (finite values only)
static double to_double(float80_reg_t r) {
    double m = (double)r.mantissa;
    int e = (int)(r.exponent & 0x7FFF) - 16383 - 63;
    double v = __builtin_ldexp(m, e);
    return (r.exponent & 0x8000) ? -v : v;
}

static bool close_to(double got, double want, double tol) {
    double d = got - want;
    return (d < 0 ? -d : d) <= tol;
}

// ---------------------------------------------------------------------------
// Unnormal operands
// ---------------------------------------------------------------------------

TEST(fdiv_unnormal_zero_by_unnormal_zero_is_operr) {
    float80_reg_t r = run_op(OP_FDIV, RN, UNNORM_ZERO, UNNORM_ZERO);
    ASSERT_TRUE(fp80_is_nan(r));
    ASSERT_TRUE(exc() & FPEXC_OPERR);
    ASSERT_TRUE(!(exc() & FPEXC_DZ));
    // A true zero dividend over an unnormal-zero divisor, too
    r = run_op(OP_FDIV, RN, UNNORM_ZERO, FP80_ZERO);
    ASSERT_TRUE(fp80_is_nan(r));
    ASSERT_TRUE(exc() & FPEXC_OPERR);
}

TEST(fdiv_by_unnormal_zero_is_divide_by_zero) {
    float80_reg_t r = run_op(OP_FDIV, RN, UNNORM_ZERO, ONE);
    assert_reg(r, 0x7FFF, 0);
    ASSERT_EQ_INT(FPEXC_DZ, exc());
}

TEST(fdiv_unpacked_unnormal_zero_is_a_zero) {
    // Direct callers can hand fpu_op_div an unpacked unnormal zero
    fpu_unpacked_t z = {false, 0, 0, 0};
    g_fpu->fpsr = 0;
    fpu_unpacked_t r = fpu_op_div(g_fpu, z, z);
    ASSERT_TRUE(r.exponent == FPU_EXP_INF && r.mantissa_hi != 0);
    ASSERT_TRUE(g_fpu->fpsr & FPEXC_OPERR);
}

TEST(fsqrt_negative_unnormal_zero_is_negative_zero) {
    float80_reg_t r = run_op(OP_FSQRT, RN, NEG_UNNORM_ZERO, ONE);
    assert_reg(r, 0x8000, 0);
    ASSERT_EQ_INT(0, exc());
    // The unpacked form, directly
    fpu_unpacked_t z = {true, 5, 0, 0};
    g_fpu->fpsr = 0;
    fpu_unpacked_t u = fpu_op_sqrt(g_fpu, z);
    ASSERT_TRUE(u.exponent == FPU_EXP_ZERO && u.sign);
    ASSERT_EQ_INT(0, g_fpu->fpsr);
}

TEST(ftst_unnormal_zero_sets_z) {
    run_op(OP_FTST, RN, UNNORM_ZERO, ONE);
    ASSERT_TRUE(g_fpu->fpsr & FPCC_Z);
}

TEST(fscale_by_unnormal_one_doubles) {
    float80_reg_t r = run_op(OP_FSCALE, RN, UNNORM_ONE, PI);
    assert_reg(r, 0x4001, 0xC90FDAA22168C235ULL);
    ASSERT_EQ_INT(0, exc());
}

TEST(fgetman_of_denormal_is_normalized) {
    float80_reg_t r = run_op(OP_FGETMAN, RN, x80(0x0000, 0x0000123456789ABCULL), ONE);
    ASSERT_EQ_INT(0x3FFF, r.exponent);
    ASSERT_TRUE(r.mantissa & 0x8000000000000000ULL);
}

TEST(stores_convert_unnormals_by_value) {
    // FMOVE.L of an unnormal 1.0 is 1, not an integer overflow
    uint32_t w = store_fp1(0, RN, UNNORM_ONE);
    ASSERT_EQ_INT(1, (int)w);
    ASSERT_EQ_INT(0, exc());
    // FMOVE.X never writes an unnormal: 0.5 normalized, an unnormal zero a zero
    w = store_fp1(2, RN, x80(0x3FFF, 0x4000000000000000ULL));
    ASSERT_EQ_INT((int)0x3FFE0000u, (int)w);
    ASSERT_EQ_INT((int)0x80000000u, (int)memory_read_uint32(DATA_ADDR + 4));
    w = store_fp1(2, RN, NEG_UNNORM_ZERO);
    ASSERT_EQ_INT((int)0x80000000u, (int)w);
    ASSERT_EQ_INT(0, (int)memory_read_uint32(DATA_ADDR + 4));
    ASSERT_EQ_INT(0, exc());
}

// ---------------------------------------------------------------------------
// FSCALE operation table
// ---------------------------------------------------------------------------

TEST(fscale_by_infinity_is_operr) {
    const float80_reg_t dsts[] = {ONE, FP80_ZERO, FP80_INF, x80(0x0000, 1)};
    for (unsigned i = 0; i < sizeof(dsts) / sizeof(dsts[0]); i++) {
        float80_reg_t r = run_op(OP_FSCALE, RN, FP80_NEG_INF, dsts[i]);
        ASSERT_TRUE(fp80_is_nan(r));
        ASSERT_TRUE(exc() & FPEXC_OPERR);
        r = run_op(OP_FSCALE, RN, FP80_INF, dsts[i]);
        ASSERT_TRUE(fp80_is_nan(r));
        ASSERT_TRUE(exc() & FPEXC_OPERR);
    }
}

TEST(fscale_by_2_14_always_overflows) {
    // 2^-16400 * 2^16384 = 2^-16 would fit, but |src| >= 2^14 overflows
    float80_reg_t tiny = x80(0x0000, 0x0000800000000000ULL); // denormal
    float80_reg_t r = run_op(OP_FSCALE, RN, x80(0x400D, 0x8000000000000000ULL), tiny);
    assert_reg(r, 0x7FFF, 0);
    ASSERT_TRUE(exc() & FPEXC_OVFL);
    // ... and negative underflows even from the top of the range
    r = run_op(OP_FSCALE, RN, x80(0xC00D, 0x8000000000000000ULL), x80(0x7FFE, 0x8000000000000000ULL));
    ASSERT_TRUE(fp80_is_zero(r));
    ASSERT_TRUE(exc() & FPEXC_UNFL);
}

// ---------------------------------------------------------------------------
// Denormal stores
// ---------------------------------------------------------------------------

TEST(single_store_exact_denormal_is_unfl_only) {
    // 1.5 * 2^-127 = single denormal 0x00600000 exactly
    uint32_t w = store_fp1(1, RN, x80(0x3F80, 0xC000000000000000ULL));
    ASSERT_EQ_INT(0x00600000, (int)w);
    ASSERT_EQ_INT(FPEXC_UNFL, exc());
    ASSERT_TRUE(!(g_fpu->fpsr & FPACC_UNFL)); // accrued UNFL needs INEX2 too
}

TEST(single_store_inexact_denormal_is_unfl_and_inex2) {
    uint32_t w = store_fp1(1, RZ, x80(0x3F80, 0xC000000000000001ULL));
    ASSERT_EQ_INT(0x00600000, (int)w);
    ASSERT_EQ_INT(FPEXC_UNFL | FPEXC_INEX2, exc());
}

TEST(double_store_exact_denormal_is_unfl_only) {
    // 2^-1023 = double denormal 0x0008000000000000
    uint32_t w = store_fp1(5, RN, x80(0x3C00, 0x8000000000000000ULL));
    ASSERT_EQ_INT(0x00080000, (int)w);
    ASSERT_EQ_INT(0, (int)memory_read_uint32(DATA_ADDR + 4));
    ASSERT_EQ_INT(FPEXC_UNFL, exc());
}

// ---------------------------------------------------------------------------
// Transcendentals of denormals
// ---------------------------------------------------------------------------

TEST(fcos_of_denormal_is_exactly_one) {
    const unsigned modes[] = {RN, RZ, RM};
    for (unsigned i = 0; i < 3; i++) {
        float80_reg_t r = run_op(OP_FCOS, modes[i], x80(0x0000, 0x4000000000000000ULL), FP80_ZERO);
        assert_reg(r, 0x3FFF, 0x8000000000000000ULL);
        ASSERT_EQ_INT(FPEXC_INEX2, exc());
    }
    // A normalized tiny argument rounds 1 - 2^-126 toward zero instead
    float80_reg_t r = run_op(OP_FCOS, RZ, x80(0x3F00, 0x8000000000000000ULL), FP80_ZERO);
    assert_reg(r, 0x3FFE, 0xFFFFFFFFFFFFFFFFULL);
}

TEST(fsincos_of_denormal_gives_x_and_one) {
    float80_reg_t x = x80(0x0000, 0x4000000000000000ULL);
    float80_reg_t s = run_op(0x33, RZ, x, FP80_ZERO); // FSINCOS FP1,FP3:FP2
    assert_reg(s, 0x0000, 0x4000000000000000ULL);
    assert_reg(g_fpu->fp[3], 0x3FFF, 0x8000000000000000ULL);
    ASSERT_TRUE(exc() & FPEXC_UNFL);
    ASSERT_TRUE(exc() & FPEXC_INEX2);
}

TEST(fatan_of_denormal_is_x) {
    float80_reg_t x = x80(0x8000, 0x0000123456789ABCULL);
    float80_reg_t r = run_op(OP_FATAN, RN, x, FP80_ZERO);
    assert_reg(r, 0x8000, 0x0000123456789ABCULL);
    ASSERT_EQ_INT(FPEXC_UNFL | FPEXC_INEX2, exc());
}

// e^X, 2^X, 10^X and cosh X of a denormal are 1.0, inexact; acos X is pi/2
TEST(exp_family_of_denormal_is_one) {
    const unsigned ops[] = {OP_FETOX, OP_FTWOTOX, OP_FTENTOX, OP_FCOSH};
    const float80_reg_t xs[] = {x80(0x0000, 1), x80(0x8000, 0x4000000000000000ULL)};
    for (unsigned i = 0; i < 4; i++) {
        for (unsigned k = 0; k < 2; k++) {
            float80_reg_t r = run_op(ops[i], RN, xs[k], FP80_ZERO);
            if (r.exponent != 0x3FFF || r.mantissa != 0x8000000000000000ULL || exc() != FPEXC_INEX2)
                fprintf(stderr, "op %02X x%u: %04X:%016llX exc %04X\n", ops[i], k, r.exponent,
                        (unsigned long long)r.mantissa, exc());
            assert_reg(r, 0x3FFF, 0x8000000000000000ULL);
            ASSERT_EQ_INT(FPEXC_INEX2, exc());
        }
    }
    float80_reg_t r = run_op(OP_FACOS, RN, x80(0x0000, 1), FP80_ZERO);
    assert_reg(r, 0x3FFF, 0xC90FDAA22168C235ULL);
    ASSERT_EQ_INT(FPEXC_INEX2, exc());
}

// e^X - 1, sinh, tanh, asin and atanh of a denormal are X with UNFL and INEX2
TEST(odd_transcendentals_of_denormal_are_x) {
    const unsigned ops[] = {OP_FETOXM1, OP_FSINH, OP_FTANH, OP_FASIN, OP_FATANH};
    const float80_reg_t xs[] = {x80(0x0000, 1), x80(0x8000, 0x0000123456789ABCULL)};
    for (unsigned i = 0; i < 5; i++) {
        for (unsigned k = 0; k < 2; k++) {
            float80_reg_t r = run_op(ops[i], RN, xs[k], FP80_ZERO);
            if (r.exponent != xs[k].exponent || r.mantissa != xs[k].mantissa || exc() != (FPEXC_UNFL | FPEXC_INEX2))
                fprintf(stderr, "op %02X x%u: %04X:%016llX exc %04X\n", ops[i], k, r.exponent,
                        (unsigned long long)r.mantissa, exc());
            assert_reg(r, xs[k].exponent, xs[k].mantissa);
            ASSERT_EQ_INT(FPEXC_UNFL | FPEXC_INEX2, exc());
        }
    }
}

// ---------------------------------------------------------------------------
// Packed decimal ILOG
// ---------------------------------------------------------------------------

static int32_t flog(int32_t e, uint64_t m) {
    fpu_unpacked_t x = {false, e, m, 0};
    return fpu_floor_log10(g_fpu, x);
}

TEST(floor_log10_exact_next_to_powers_of_ten) {
    // 10^27 is exact in 64 bits; its neighbours either side
    ASSERT_EQ_INT(27, flog(89, 0xCECB8F27F4200F3AULL));
    ASSERT_EQ_INT(26, flog(89, 0xCECB8F27F4200F39ULL));
    // 10^28: 64-bit floor and ceiling of the 65-bit value
    ASSERT_EQ_INT(27, flog(93, 0x813F3978F8940984ULL));
    ASSERT_EQ_INT(28, flog(93, 0x813F3978F8940985ULL));
    // 10^4096: the 68882 ROM's 64-bit value is just below it
    ASSERT_EQ_INT(4095, flog(13606, 0xC46052028A20979AULL));
    ASSERT_EQ_INT(4096, flog(13606, 0xC46052028A20979BULL));
    // 10^-4950, at the bottom of the denormal range: ceiling and floor
    ASSERT_EQ_INT(-4950, flog(-16444, 0xAF92C8FC34030AD9ULL));
    ASSERT_EQ_INT(-4951, flog(-16444, 0xAF92C8FC34030AD8ULL));
    ASSERT_EQ_INT(0, flog(0, 0x8000000000000000ULL));
    ASSERT_EQ_INT(-1, flog(-1, 0xFFFFFFFFFFFFFFFFULL));
}

// ---------------------------------------------------------------------------
// Packed decimal store (FMOVE.P FPn,<ea>)
// ---------------------------------------------------------------------------

// Store v with k-factor k under fpcr; check the string and the FPSR exception byte
static void check_store(unsigned fpcr, float80_reg_t v, int k, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t ex) {
    uint32_t w[3];
    store_packed(fpcr, v, k, w);
    if (w[0] != w0 || w[1] != w1 || w[2] != w2 || exc() != ex) {
        fprintf(stderr,
                "FMOVE.P %04X:%016llX k=%d fpcr=%02X: got %08X %08X %08X exc %04X, want %08X %08X %08X exc %04X\n",
                v.exponent, (unsigned long long)v.mantissa, k, fpcr, w[0], w[1], w[2], exc(), w0, w1, w2, ex);
        ASSERT_TRUE(0);
    }
}

TEST(packed_store_writes_fourth_exponent_digit) {
    // 2^4000 = 1.3E1204: exponent digits 2,0,4 in bits 27:16 and 1 in 15:12
    check_store(RN, x80(0x4F9F, 0x8000000000000000ULL), 1, 0x02041001, 0, 0, FPEXC_OPERR | FPEXC_INEX2);
    // 2^-3936 = 1.38E-1185
    check_store(RN, x80(0x309F, 0x8000000000000000ULL), 1, 0x41851001, 0, 0, FPEXC_OPERR | FPEXC_INEX2);
    // 9.999999999E999 rounds to 1.E1000 at one digit; at 17 it stays below 1000
    float80_reg_t below = x80(0x4CF8, 0xF38DB1F974A2AE89ULL);
    check_store(RN, below, 1, 0x00001001, 0, 0, FPEXC_OPERR | FPEXC_INEX2);
    check_store(RZ, below, 1, 0x09990009, 0, 0, FPEXC_INEX2);
    check_store(RN, below, 17, 0x09990009, 0x99999999, 0x90000000, FPEXC_INEX2);
    // The ends of the extended range
    check_store(RN, x80(0x7FFE, 0xFFFFFFFFFFFFFFFFULL), 17, 0x09324001, 0x18973149, 0x53572318,
                FPEXC_OPERR | FPEXC_INEX2);
    check_store(RN, x80(0x0000, 1), 17, 0x49514001, 0x82259976, 0x59412373, FPEXC_OPERR | FPEXC_INEX2);
}

TEST(packed_store_f_format_rounds_at_kth_place) {
    // k <= 0 keeps -k digits right of the decimal point: 0.7 at k=0 is 1.
    float80_reg_t p7 = x80(0x3FFE, 0xB333333333333333ULL);
    check_store(RN, p7, 0, 0x00000001, 0, 0, FPEXC_INEX2);
    // ... and rounds down to a zero string, exponent 1 (FPSP bindec A15)
    check_store(RZ, p7, 0, 0x00010000, 0, 0, FPEXC_INEX2);
    check_store(RN, x80(0x3FFD, 0x999999999999999AULL), 0, 0x00010000, 0, 0, FPEXC_INEX2); // 0.3
    // 0.003 at k=-1: 0.0, or 0.1 rounding up; SE follows ILOG = k
    float80_reg_t p003 = x80(0x3FF6, 0xC49BA5E353F7CED9ULL);
    check_store(RN, p003, -1, 0x40010000, 0, 0, FPEXC_INEX2);
    check_store(RP, p003, -1, 0x40010001, 0, 0, FPEXC_INEX2);
    // 0.0005 (just below, in extended) at k=-3: 0.000, or 0.001 rounding up
    float80_reg_t p0005 = x80(0x3FF4, 0x83126E978D4FDF3BULL);
    check_store(RN, p0005, -3, 0x40010000, 0, 0, FPEXC_INEX2);
    check_store(RP, p0005, -3, 0x40030001, 0, 0, FPEXC_INEX2);
}

TEST(packed_store_honours_rounding_mode) {
    // 2/3 at one digit: 7 or 6 by mode and sign
    float80_reg_t two3 = x80(0x3FFE, 0xAAAAAAAAAAAAAAABULL);
    float80_reg_t neg = x80(0xBFFE, 0xAAAAAAAAAAAAAAABULL);
    check_store(RN, two3, 1, 0x40010007, 0, 0, FPEXC_INEX2);
    check_store(RN, neg, 1, 0xC0010007, 0, 0, FPEXC_INEX2);
    check_store(RZ, two3, 1, 0x40010006, 0, 0, FPEXC_INEX2);
    check_store(RZ, neg, 1, 0xC0010006, 0, 0, FPEXC_INEX2);
    check_store(RM, two3, 1, 0x40010006, 0, 0, FPEXC_INEX2);
    check_store(RM, neg, 1, 0xC0010007, 0, 0, FPEXC_INEX2);
    check_store(RP | DBL, two3, 1, 0x40010007, 0, 0, FPEXC_INEX2); // precision plays no part
    check_store(RP, neg, 1, 0xC0010006, 0, 0, FPEXC_INEX2);
}

TEST(packed_store_seventeen_digits_correctly_rounded) {
    // -2^-18 * 1.65625 = -6.3180923461914062 5E-6 exactly: a tie, to even
    check_store(RN, x80(0xBFED, 0xD400000000000000ULL), 17, 0xC0060006, 0x31809234, 0x61914062, FPEXC_INEX2);
    // k = 57 is cut to 17 digits, an operand error
    check_store(RN, x80(0xBFED, 0xD400000000000000ULL), 57, 0xC0060006, 0x31809234, 0x61914062,
                FPEXC_OPERR | FPEXC_INEX2);
}

// ---------------------------------------------------------------------------
// Packed decimal load (FMOVE.P <ea>,FPn)
// ---------------------------------------------------------------------------

TEST(packed_load_honours_rounding_mode) {
    // 1E-12 lies between ...88CB and ...88CC, nearer the latter
    assert_reg(load_packed(RN, 0x40120001, 0, 0), 0x3FD7, 0x8CBCCC096F5088CCULL);
    ASSERT_EQ_INT(FPEXC_INEX1, exc());
    assert_reg(load_packed(RZ, 0x40120001, 0, 0), 0x3FD7, 0x8CBCCC096F5088CBULL);
    ASSERT_EQ_INT(FPEXC_INEX1, exc());
    assert_reg(load_packed(RM, 0x40120001, 0, 0), 0x3FD7, 0x8CBCCC096F5088CBULL);
    assert_reg(load_packed(RM, 0xC0120001, 0, 0), 0xBFD7, 0x8CBCCC096F5088CCULL);
    assert_reg(load_packed(RP, 0x40120001, 0, 0), 0x3FD7, 0x8CBCCC096F5088CCULL);
}

TEST(packed_load_is_correctly_rounded) {
    // 5.6E-66: the nearest extended value, not one ulp above it
    assert_reg(load_packed(RN, 0x40660005, 0x60000000, 0), 0x3F26, 0x96F9C79010F87F6DULL);
    ASSERT_EQ_INT(FPEXC_INEX1, exc());
}

TEST(packed_load_rounds_to_extended_then_precision) {
    // 0.1 converts inexactly to extended (INEX1); FMOVE then rounds it to
    // double (INEX2)
    assert_reg(load_packed(DBL, 0x40010001, 0, 0), 0x3FFB, 0xCCCCCCCCCCCCD000ULL);
    ASSERT_EQ_INT(FPEXC_INEX1 | FPEXC_INEX2, exc());
    // An exact string signals neither
    assert_reg(load_packed(SGL, 0x00010002, 0x50000000, 0), 0x4003, 0xC800000000000000ULL); // 25
    ASSERT_EQ_INT(0, exc());
}

TEST(packed_store_infinity_and_nan_encoding) {
    // First word: sign, SE, y y and exponent $FFF; infinity's fraction zero
    check_store(RN, FP80_INF, 1, 0x7FFF0000, 0, 0, 0);
    check_store(RN, FP80_NEG_INF, 17, 0xFFFF0000, 0, 0, 0);
    // A NaN keeps its mantissa; a signaling one is quieted, with SNAN
    check_store(RN, x80(0xFFFF, 0xC000000000001234ULL), 1, 0xFFFF0000, 0xC0000000, 0x00001234, 0);
    check_store(RN, x80(0x7FFF, 0x8000000000001234ULL), 1, 0x7FFF0000, 0xC0000000, 0x00001234, FPEXC_SNAN);
}

TEST(packed_load_special_only_with_exponent_fff) {
    assert_reg(load_packed(RN, 0x7FFF0000, 0, 0), 0x7FFF, 0);
    assert_reg(load_packed(RN, 0xFFFF0000, 0, 0), 0xFFFF, 0);
    ASSERT_EQ_INT(0, exc());
    // The integer digit is a don't-care in a special string
    assert_reg(load_packed(RN, 0x7FFF0005, 0, 0), 0x7FFF, 0);
    // y bits without SE and exponent $FFF are ignored: these are 1.0
    assert_reg(load_packed(RN, 0x10000001, 0, 0), 0x3FFF, 0x8000000000000000ULL);
    assert_reg(load_packed(RN, 0x30000001, 0, 0), 0x3FFF, 0x8000000000000000ULL);
    ASSERT_EQ_INT(0, exc());
    // ... and SE with y y but exponent $FF0 is 1E-1650, a number
    float80_reg_t r = load_packed(RN, 0x7FF00001, 0, 0);
    ASSERT_TRUE(!fp80_is_nan(r) && !fp80_is_inf(r) && !fp80_is_zero(r));
    ASSERT_EQ_INT(FPEXC_INEX1, exc());
}

TEST(packed_load_nan_fraction_moves_bit_for_bit) {
    // Quiet bit set: a quiet NaN, payload intact, no exception
    assert_reg(load_packed(RN, 0x7FFF0000, 0x40000000, 0x00000001), 0x7FFF, 0x4000000000000001ULL);
    ASSERT_EQ_INT(0, exc());
    // Quiet bit clear: a signaling NaN, which FMOVE signals and quiets
    assert_reg(load_packed(RN, 0xFFFF0000, 0x00000000, 0x00000001), 0xFFFF, 0x4000000000000001ULL);
    ASSERT_EQ_INT(FPEXC_SNAN, exc());
}

TEST(packed_load_nondecimal_digits_not_detected) {
    // $A in the integer digit weighs ten: 10.0, exact, no OPERR
    assert_reg(load_packed(RN, 0x0000000A, 0, 0), 0x4002, 0xA000000000000000ULL);
    ASSERT_EQ_INT(0, exc());
    // $F in a fraction digit: 1.F = 2.5
    assert_reg(load_packed(RN, 0x00000001, 0xF0000000, 0), 0x4000, 0xA000000000000000ULL);
    ASSERT_EQ_INT(0, exc());
}

// ---------------------------------------------------------------------------
// Division
// ---------------------------------------------------------------------------

TEST(fdiv_final_remainder_bit_is_sticky) {
    // a / b with a < b whose last partial remainder is exactly 2^63: the
    // bit shifted out of the 64-bit remainder register is still a nonzero
    // remainder, so the quotient is inexact and rounds up toward +infinity
    float80_reg_t a = x80(0x3FFF, 0x87530C327018A704ULL);
    float80_reg_t b = x80(0x3FFF, 0x90B1B1B48B529B4BULL);
    float80_reg_t r = run_op(OP_FDIV, RN, b, a);
    assert_reg(r, 0x3FFE, 0xEF6C321E71CF699DULL);
    ASSERT_EQ_INT(FPEXC_INEX2, exc());
    r = run_op(OP_FDIV, RP, b, a);
    assert_reg(r, 0x3FFE, 0xEF6C321E71CF699EULL);
    ASSERT_EQ_INT(FPEXC_INEX2, exc());
}

TEST(fdiv_wide_divisor_is_correctly_rounded) {
    // Every divisor bit counts: the low 64 bits move the quotient by an ulp
    fpu_unpacked_t a = {true, -37, 0xFF33706A2787ABD4ULL, 0xC9D6178590AD5215ULL};
    fpu_unpacked_t b = {false, -51, 0xFFFFFFFFFFFFFFFEULL, 0x5D9266F9916B3594ULL};
    g_fpu->fpcr = RN;
    g_fpu->fpsr = 0;
    float80_reg_t r = fpu_pack(g_fpu, fpu_op_div(g_fpu, a, b));
    assert_reg(r, 0xC00C, 0xFF33706A2787ABD6ULL);
    ASSERT_EQ_INT(FPEXC_INEX2, exc());
}

// ---------------------------------------------------------------------------
// debug.frame's decimal rendering
// ---------------------------------------------------------------------------

// The "val" string debug.frame shows for FP1 holding `v`
static void frame_fp1_val(float80_reg_t v, char *out, size_t cap) {
    g_fpu->fp[1] = v;
    cpu_debug_if_t dif = cpu_debug_if(g_cpu);
    value_map_builder_t *b = val_map_new();
    ASSERT_TRUE(dif.fpu(dif.ctx, b));
    value_t m = val_map_finish(b);
    const value_t *fp = value_map_get(&m, "fp");
    ASSERT_TRUE(fp && fp->kind == VK_LIST && fp->list.len == 8);
    const value_t *val = value_map_get(&fp->list.items[1], "val");
    ASSERT_TRUE(val && val->kind == VK_STRING);
    snprintf(out, cap, "%s", val->s);
    value_free(&m);
}

TEST(frame_displays_unnormals_and_rounds_without_touching_fpsr) {
    char buf[64];
    // An unnormal 0.5 (exponent of 1.0, J bit clear) is 0.5, not 1.5
    frame_fp1_val(x80(0x3FFF, 0x4000000000000000ULL), buf, sizeof(buf));
    ASSERT_TRUE(strcmp(buf, "0.5") == 0);
    // Above the half-way point past the double's LSB rounds up to nearest
    // instead of truncating to 1
    frame_fp1_val(x80(0x3FFF, 0x8000000000000401ULL), buf, sizeof(buf));
    ASSERT_TRUE(strcmp(buf, "1.0000000000000002") == 0);
    // The conversion's inexact bit never reaches the live FPSR, and the
    // live rounding mode does not apply
    g_fpu->fpsr = 0;
    g_fpu->fpcr = RZ;
    frame_fp1_val(x80(0x3FFF, 0x8000000000000401ULL), buf, sizeof(buf));
    ASSERT_TRUE(strcmp(buf, "1.0000000000000002") == 0);
    ASSERT_EQ_INT(0, g_fpu->fpsr);
    g_fpu->fpcr = 0;
}

// ---------------------------------------------------------------------------
// Transcendentals: large-argument trig reduction, logarithms at the edges
// ---------------------------------------------------------------------------

// FSIN/FCOS of large arguments (|X| >= 2^29: REDUCEX runs several
// iterations). The reduction rounds N with the sign of the running
// remainder; references are sin/cos of X rem the FPSP's own 66-bit pi/2.
static const struct {
    uint16_t se;
    uint64_t mant;
    double sin_ref, cos_ref;
} TRIG_BIG[] = {
    {0xC07F, 0xA32FA1DFF37EA7EDULL, 1.39489141264503153e-01,  -9.90223600743433852e-01},
    {0x401C, 0xB504F333F9DE6484ULL, 3.91740978547712781e-01,  -9.20075543488946601e-01},
    {0x401C, 0xE1C2F8B6A4D30215ULL, -1.79989755255911599e-01, 9.83668484807212362e-01 },
    {0xC01C, 0xB504F333F9DE6484ULL, -3.91740978547712781e-01, -9.20075543488946601e-01},
    {0xC01C, 0xE1C2F8B6A4D30215ULL, 1.79989755255911599e-01,  9.83668484807212362e-01 },
    {0x403F, 0xB504F333F9DE6484ULL, -2.58061940190384941e-02, -9.99666964718876616e-01},
    {0x403F, 0xE1C2F8B6A4D30215ULL, 4.24174508722895638e-01,  -9.05580469174159131e-01},
    {0xC03F, 0xB504F333F9DE6484ULL, 2.58061940190384941e-02,  -9.99666964718876616e-01},
    {0xC03F, 0xE1C2F8B6A4D30215ULL, -4.24174508722895638e-01, -9.05580469174159131e-01},
    {0x40C7, 0xB504F333F9DE6484ULL, 9.90775763228961104e-01,  1.35511575144227514e-01 },
    {0x40C7, 0xE1C2F8B6A4D30215ULL, 2.29166515650012975e-01,  9.73387234406139279e-01 },
    {0xC0C7, 0xB504F333F9DE6484ULL, -9.90775763228961104e-01, 1.35511575144227514e-01 },
    {0xC0C7, 0xE1C2F8B6A4D30215ULL, -2.29166515650012975e-01, 9.73387234406139279e-01 },
    {0x7FFE, 0xB504F333F9DE6484ULL, -3.68306837879097626e-01, -9.29704293402746518e-01},
    {0x7FFE, 0xE1C2F8B6A4D30215ULL, -9.50517975464722276e-01, 3.10669564519033048e-01 },
    {0xFFFE, 0xB504F333F9DE6484ULL, 3.68306837879097626e-01,  -9.29704293402746518e-01},
    {0xFFFE, 0xE1C2F8B6A4D30215ULL, 9.50517975464722276e-01,  3.10669564519033048e-01 },
};

TEST(trig_of_large_arguments_reduces_with_remainder_sign) {
    for (size_t i = 0; i < sizeof(TRIG_BIG) / sizeof(TRIG_BIG[0]); i++) {
        float80_reg_t x = x80(TRIG_BIG[i].se, TRIG_BIG[i].mant);
        double s = to_double(run_op(OP_FSIN, RN, x, ONE));
        double c = to_double(run_op(OP_FCOS, RN, x, ONE));
        if (!close_to(s, TRIG_BIG[i].sin_ref, 1e-15) || !close_to(c, TRIG_BIG[i].cos_ref, 1e-15)) {
            fprintf(stderr, "case %zu: sin %.17g (want %.17g) cos %.17g (want %.17g)\n", i, s, TRIG_BIG[i].sin_ref, c,
                    TRIG_BIG[i].cos_ref);
            ASSERT_TRUE(0);
        }
    }
}

// FLOG2 of a negative power of two is an operand error (FPSP slog2), not
// the exponent.
TEST(flog2_of_negative_power_of_two_is_operr) {
    float80_reg_t r = run_op(OP_FLOG2, RN, x80(0xC002, 0x8000000000000000ULL), ONE); // -8
    ASSERT_TRUE((r.exponent & 0x7FFF) == 0x7FFF && r.mantissa != 0); // NaN
    ASSERT_TRUE(exc() & FPEXC_OPERR);
    r = run_op(OP_FLOG2, RN, x80(0x4002, 0x8000000000000000ULL), ONE); // +8
    assert_reg(r, 0x4000, 0xC000000000000000ULL); // 3
}

// The logarithms of a denormal: K is the unpacked exponent (FPSP slognd),
// so log(2^-16399) is -16399 ln 2, not -16400 ln 2.
TEST(logs_of_denormal_use_true_exponent) {
    float80_reg_t den = x80(0x0000, 0x0000800000000000ULL); // 2^-16399
    double ln = to_double(run_op(OP_FLOGN, RN, den, ONE));
    double l2 = to_double(run_op(OP_FLOG2, RN, den, ONE));
    double l10 = to_double(run_op(OP_FLOG10, RN, den, ONE));
    ASSERT_TRUE(close_to(ln, -11366.92061400254313, 1e-9));
    ASSERT_TRUE(close_to(l2, -16399.0, 1e-9));
    ASSERT_TRUE(close_to(l10, -4936.5908988936276205, 1e-9));
}

// FMOVE.L/W/B of a signalling NaN sets SNAN (not OPERR) and stores the top
// bits with the quiet bit set; a quiet NaN keeps OPERR (881UM 6.1.2,
// Table 6-2).
TEST(integer_store_of_snan_sets_snan_and_quiets) {
    float80_reg_t snan = x80(0x7FFF, 0x8000000000001234ULL);
    ASSERT_EQ_INT((int)0xC0000000u, (int)store_fp1(0, RN, snan)); // .L
    ASSERT_EQ_INT((int)FPEXC_SNAN, (int)(exc() & (FPEXC_SNAN | FPEXC_OPERR)));
    store_fp1(4, RN, snan); // .W
    ASSERT_EQ_INT(0xC000, (int)(memory_read_uint32(DATA_ADDR) >> 16));
    ASSERT_EQ_INT((int)FPEXC_SNAN, (int)(exc() & (FPEXC_SNAN | FPEXC_OPERR)));
    store_fp1(6, RN, snan); // .B
    ASSERT_EQ_INT(0xC0, (int)(memory_read_uint32(DATA_ADDR) >> 24));
    ASSERT_EQ_INT((int)FPEXC_SNAN, (int)(exc() & (FPEXC_SNAN | FPEXC_OPERR)));
    float80_reg_t qnan = x80(0x7FFF, 0xC000000000001234ULL);
    ASSERT_EQ_INT((int)0xC0000000u, (int)store_fp1(0, RN, qnan));
    ASSERT_EQ_INT((int)FPEXC_OPERR, (int)(exc() & (FPEXC_SNAN | FPEXC_OPERR)));
}

// Overflow of FETOX/FTWOTOX/FTENTOX/FSINH/FCOSH sets OVFL and INEX2 alike
// (FPSP t_ovfl): +inf in RN, the largest finite number in RZ.
TEST(exp_family_overflow_sets_ovfl_and_inex2) {
    static const struct {
        unsigned op;
        uint16_t se;
        uint64_t mant;
    } cases[] = {
        {OP_FETOX,   0x400D, 0xB27D000000000000ULL},
        {OP_FTWOTOX, 0x400E, 0x8100000000000000ULL},
        {OP_FTENTOX, 0x400E, 0x8100000000000000ULL},
        {OP_FSINH,   0x400E, 0x8100000000000000ULL},
        {OP_FCOSH,   0x400E, 0x8100000000000000ULL},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        float80_reg_t x = x80(cases[i].se, cases[i].mant);
        float80_reg_t r = run_op(cases[i].op, RN, x, ONE);
        assert_reg(r, 0x7FFF, 0);
        ASSERT_EQ_INT((int)(FPEXC_OVFL | FPEXC_INEX2), (int)(exc() & (FPEXC_OVFL | FPEXC_INEX2 | FPEXC_UNFL)));
        r = run_op(cases[i].op, RZ, x, ONE);
        assert_reg(r, 0x7FFE, 0xFFFFFFFFFFFFFFFFULL);
        ASSERT_EQ_INT((int)(FPEXC_OVFL | FPEXC_INEX2), (int)(exc() & (FPEXC_OVFL | FPEXC_INEX2 | FPEXC_UNFL)));
    }
}

// The FPSP's directed-rounding special cases: a tiny FETOXM1 adds -2^-16382,
// FACOS(-1) and FCOSH of a denormal add 2^-126, each in the user's mode.
TEST(fpsp_tiny_results_round_in_the_users_mode) {
    float80_reg_t r = run_op(OP_FETOXM1, RZ, x80(0x3FB9, 0x8000000000000000ULL), ONE); // 2^-70
    assert_reg(r, 0x3FB8, 0xFFFFFFFFFFFFFFFFULL); // its predecessor
    r = run_op(OP_FETOXM1, RN, x80(0x3FB9, 0x8000000000000000ULL), ONE);
    assert_reg(r, 0x3FB9, 0x8000000000000000ULL);
    r = run_op(OP_FACOS, RP, x80(0xBFFF, 0x8000000000000000ULL), ONE); // acos(-1)
    assert_reg(r, 0x4000, 0xC90FDAA22168C236ULL);
    r = run_op(OP_FCOSH, RP, x80(0x0000, 0x0000000000000001ULL), ONE);
    assert_reg(r, 0x3FFF, 0x8000000000000001ULL);
    r = run_op(OP_FCOSH, RN, x80(0x0000, 0x0000000000000001ULL), ONE);
    assert_reg(r, 0x3FFF, 0x8000000000000000ULL);
}

int main(void) {
    test_context_t *ctx = test_harness_init();
    if (!ctx) {
        fprintf(stderr, "Failed to initialize test harness\n");
        return 1;
    }
    g_cpu = ctx->cpu;
    g_cpu->cpu_model = CPU_MODEL_68030;
    if (!g_cpu->fpu)
        g_cpu->fpu = fpu_init();
    g_fpu = (fpu_state_t *)g_cpu->fpu;

    RUN(fdiv_unnormal_zero_by_unnormal_zero_is_operr);
    RUN(fdiv_by_unnormal_zero_is_divide_by_zero);
    RUN(fdiv_unpacked_unnormal_zero_is_a_zero);
    RUN(fsqrt_negative_unnormal_zero_is_negative_zero);
    RUN(ftst_unnormal_zero_sets_z);
    RUN(fscale_by_unnormal_one_doubles);
    RUN(fgetman_of_denormal_is_normalized);
    RUN(stores_convert_unnormals_by_value);
    RUN(fscale_by_infinity_is_operr);
    RUN(fscale_by_2_14_always_overflows);
    RUN(single_store_exact_denormal_is_unfl_only);
    RUN(single_store_inexact_denormal_is_unfl_and_inex2);
    RUN(double_store_exact_denormal_is_unfl_only);
    RUN(fcos_of_denormal_is_exactly_one);
    RUN(fsincos_of_denormal_gives_x_and_one);
    RUN(fatan_of_denormal_is_x);
    RUN(exp_family_of_denormal_is_one);
    RUN(odd_transcendentals_of_denormal_are_x);
    RUN(floor_log10_exact_next_to_powers_of_ten);
    RUN(packed_store_writes_fourth_exponent_digit);
    RUN(packed_store_f_format_rounds_at_kth_place);
    RUN(packed_store_honours_rounding_mode);
    RUN(packed_store_seventeen_digits_correctly_rounded);
    RUN(packed_load_honours_rounding_mode);
    RUN(packed_load_is_correctly_rounded);
    RUN(packed_load_rounds_to_extended_then_precision);
    RUN(packed_store_infinity_and_nan_encoding);
    RUN(packed_load_special_only_with_exponent_fff);
    RUN(packed_load_nan_fraction_moves_bit_for_bit);
    RUN(packed_load_nondecimal_digits_not_detected);
    RUN(fdiv_final_remainder_bit_is_sticky);
    RUN(fdiv_wide_divisor_is_correctly_rounded);
    RUN(frame_displays_unnormals_and_rounds_without_touching_fpsr);
    RUN(trig_of_large_arguments_reduces_with_remainder_sign);
    RUN(flog2_of_negative_power_of_two_is_operr);
    RUN(logs_of_denormal_use_true_exponent);
    RUN(integer_store_of_snan_sets_snan_and_quiets);
    RUN(exp_family_overflow_sets_ovfl_and_inex2);
    RUN(fpsp_tiny_results_round_in_the_users_mode);

    test_harness_destroy(ctx);
    printf("[fpu_hw] all tests passed\n");
    return 0;
}
