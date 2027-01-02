// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// fpu.c
// Motorola 68882 FPU emulation — soft-float core using native 80-bit register
// type (float80_reg_t) and 128-bit mantissa unpacked format (fpu_unpacked_t).

#include "fpu.h"
#include "common.h"
#include "cpu_internal.h"
#include "fpu_internal.h"
#include "memory.h"
#include "object.h"
#include "value.h"

#include "log.h"
LOG_CLASS(fpu);

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// FPU exception vector offsets (vector_number * 4)
// ============================================================================

#define FPVEC_BSUN  0xC0 // vector 48: branch/set on unordered
#define FPVEC_INEX  0xC4 // vector 49: inexact result
#define FPVEC_DZ    0xC8 // vector 50: divide by zero
#define FPVEC_UNFL  0xCC // vector 51: underflow
#define FPVEC_OPERR 0xD0 // vector 52: operand error
#define FPVEC_OVFL  0xD4 // vector 53: overflow
#define FPVEC_SNAN  0xD8 // vector 54: signaling NaN

// ============================================================================
// Lifecycle
// ============================================================================

// Allocate and zero-init FPU state
fpu_state_t *fpu_init(void) {
    fpu_state_t *fpu = (fpu_state_t *)malloc(sizeof(fpu_state_t));
    if (!fpu)
        return NULL;
    memset(fpu, 0, sizeof(fpu_state_t));
    // Hardware reset: data registers are non-signaling NaNs (MC68882UM §2.2)
    for (int i = 0; i < 8; i++)
        fpu->fp[i] = FP80_QNAN;
    return fpu;
}

// Free FPU state
void fpu_free(fpu_state_t *fpu) {
    free(fpu);
}

// ============================================================================
// 128-bit integer primitives
// ============================================================================

// 128-bit unsigned add: (hi:lo) = (a_hi:a_lo) + (b_hi:b_lo)
static inline void uint128_add(uint64_t *hi, uint64_t *lo, uint64_t a_hi, uint64_t a_lo, uint64_t b_hi, uint64_t b_lo) {
    uint64_t lo_sum = a_lo + b_lo;
    uint64_t carry = (lo_sum < a_lo) ? 1 : 0;
    *lo = lo_sum;
    *hi = a_hi + b_hi + carry;
}

// 128-bit unsigned subtract: (hi:lo) = (a_hi:a_lo) - (b_hi:b_lo)
static inline void uint128_sub(uint64_t *hi, uint64_t *lo, uint64_t a_hi, uint64_t a_lo, uint64_t b_hi, uint64_t b_lo) {
    uint64_t borrow = (a_lo < b_lo) ? 1 : 0;
    *lo = a_lo - b_lo;
    *hi = a_hi - b_hi - borrow;
}

// The multiply, the divide and fpu_op_sqrt use native `__uint128_t`, which
// gcc, clang and emcc all provide; there is no portable fallback, so pin the
// assumption at compile time.
#ifndef __SIZEOF_INT128__
#error "fpu.c requires a compiler with __uint128_t (gcc/clang/emcc)"
#endif

// 64x64 -> 128 unsigned multiply
static inline void uint64_mul128(uint64_t a, uint64_t b, uint64_t *hi, uint64_t *lo) {
    __uint128_t r = (__uint128_t)a * b;
    *hi = (uint64_t)(r >> 64);
    *lo = (uint64_t)r;
}

// 128-bit right shift with sticky bit: shifted-out nonzero bits OR into lsb
static inline void uint128_shr_sticky(uint64_t *hi, uint64_t *lo, int n) {
    if (n == 0)
        return;
    if (n >= 128) {
        uint64_t sticky = (*hi | *lo) ? 1 : 0;
        *hi = 0;
        *lo = sticky;
        return;
    }
    // Compute sticky from bits that will be shifted out
    uint64_t sticky = 0;
    if (n >= 64) {
        // All of lo plus lower (n-64) bits of hi are lost
        sticky = *lo;
        if (n > 64)
            sticky |= *hi & ((1ULL << (n - 64)) - 1);
        *lo = *hi >> (n - 64);
        *hi = 0;
    } else {
        // Lower n bits of lo are lost
        sticky = *lo & ((1ULL << n) - 1);
        *lo = (*lo >> n) | (*hi << (64 - n));
        *hi >>= n;
    }
    if (sticky)
        *lo |= 1;
}

// ============================================================================
// Pack / Unpack conversions
// ============================================================================

// Unpack: float80_reg_t -> fpu_unpacked_t (lossless)
fpu_unpacked_t fpu_unpack(float80_reg_t reg) {
    fpu_unpacked_t r;
    r.sign = fp80_sign(reg) != 0;
    r.mantissa_lo = 0;
    uint16_t exp = fp80_exp(reg);

    if (exp == 0) {
        if (reg.mantissa == 0) {
            // Zero
            r.exponent = FPU_EXP_ZERO;
            r.mantissa_hi = 0;
        } else if (reg.mantissa & 0x8000000000000000ULL) {
            // Pseudo-denormal: j-bit set with biased exponent 0.
            // M68882 extended has explicit j-bit, so literal exponent = 0 - bias.
            r.exponent = -FPU_EXP_BIAS; // 0 - 16383 = -16383
            r.mantissa_hi = reg.mantissa;
        } else {
            // True denormalized: exponent = 0 - bias = -16383 (explicit j-bit)
            r.exponent = -FPU_EXP_BIAS;
            r.mantissa_hi = reg.mantissa;
            // Normalize it
            int shift = clz64(r.mantissa_hi);
            r.mantissa_hi <<= shift;
            r.exponent -= shift;
        }
    } else if (exp == 0x7FFF) {
        // Infinity or NaN
        r.exponent = FPU_EXP_INF;
        r.mantissa_hi = reg.mantissa;
    } else {
        // Normal number: unbiased exponent
        r.exponent = (int32_t)exp - FPU_EXP_BIAS;
        r.mantissa_hi = reg.mantissa;
        if (!(reg.mantissa & 0x8000000000000000ULL)) {
            // Unnormal (J-bit clear): the FPU normalizes it before use, and
            // an unnormal zero is a zero (MC68881/MC68882 UM §3.5.1).
            if (reg.mantissa == 0) {
                r.exponent = FPU_EXP_ZERO;
            } else {
                int shift = clz64(reg.mantissa);
                r.mantissa_hi <<= shift;
                r.exponent -= shift;
            }
        }
    }
    return r;
}

// Extended-register form of an operand with any unnormal (non-zero biased
// exponent, J-bit clear) normalized: shifted left until the J-bit is set or
// the biased exponent reaches 0 (a denormal), an all-zero mantissa becoming
// a signed zero.  The value is unchanged.  The FPU does this to every
// operand before an operation (MC68881/MC68882 UM §3.5.1; on the 68040 the
// FPSP's mk_norm), so operations that look at the raw register bits see
// what the hardware's arithmetic sees.
static float80_reg_t fp80_normalize_unnormal(float80_reg_t v) {
    uint16_t exp = fp80_exp(v);
    if (exp == 0 || exp == 0x7FFF || (v.mantissa & 0x8000000000000000ULL))
        return v;
    if (v.mantissa == 0)
        return fp80_make(fp80_sign(v), 0, 0);
    int shift = clz64(v.mantissa);
    if (shift > exp)
        shift = exp;
    return fp80_make(fp80_sign(v), (uint16_t)(exp - shift), v.mantissa << shift);
}

// Normalize: shift mantissa left until bit 63 of mantissa_hi is set
void fpu_normalize(fpu_unpacked_t *v) {
    if (v->mantissa_hi == 0 && v->mantissa_lo == 0) {
        v->exponent = FPU_EXP_ZERO;
        return;
    }
    if (v->mantissa_hi == 0) {
        // High word is empty, shift low into high
        int shift = clz64(v->mantissa_lo);
        v->mantissa_hi = (shift < 64) ? (v->mantissa_lo << shift) : 0;
        v->mantissa_lo = 0;
        v->exponent -= 64 + shift;
    } else {
        int shift = clz64(v->mantissa_hi);
        if (shift > 0) {
            v->mantissa_hi = (v->mantissa_hi << shift) | (v->mantissa_lo >> (64 - shift));
            v->mantissa_lo <<= shift;
            v->exponent -= shift;
        }
    }
}

// Normalize `v` if it is an unnormal: finite, non-zero class, J-bit clear.
// An all-zero mantissa becomes FPU_EXP_ZERO.  Values from fpu_unpack() are
// already normalized; this covers unpacked operands built elsewhere.
static void fpu_normalize_unnormal(fpu_unpacked_t *v) {
    if (v->exponent != FPU_EXP_INF && v->exponent != FPU_EXP_ZERO && !(v->mantissa_hi & 0x8000000000000000ULL))
        fpu_normalize(v);
}

// Round the 128-bit mantissa to `prec_bits` significant bits inside the
// exponent range [min_exp, max_exp] and pack into float80_reg_t.  The two
// are independent: FPCR's rounding precision moves both (fpu_pack below),
// while FSGLDIV/FSGLMUL round the mantissa to single and keep the extended
// exponent range (M68000PRM: "the result mantissa is rounded to single
// precision, and the result exponent is rounded to extended precision").
// `renormalize` says whether an underflowed result is stored normalized --
// true when the destination format is wider than the rounding precision.
static float80_reg_t fpu_pack_range(fpu_state_t *fpu, fpu_unpacked_t val, int prec_bits, int32_t min_exp,
                                    int32_t max_exp, bool renormalize) {
    // Handle special cases
    if (val.exponent == FPU_EXP_ZERO) {
        return fp80_make(val.sign, 0, 0);
    }
    if (val.exponent == FPU_EXP_INF) {
        if (val.mantissa_hi == 0)
            return fp80_make(val.sign, 0x7FFF, 0); // infinity
        // NaN: detect SNAN and set exception, then quiet
        if (!(val.mantissa_hi & 0x4000000000000000ULL))
            fpu->fpsr |= FPEXC_SNAN;
        uint64_t mant = val.mantissa_hi | 0x4000000000000000ULL;
        return fp80_make(val.sign, 0x7FFF, mant);
    }

    // Determine rounding mode from FPCR bits 5:4
    unsigned rmode = (fpu->fpcr >> 4) & 3;

    // Normalize mantissa so j-bit (bit 63) is set
    fpu_normalize(&val);
    if (val.exponent == FPU_EXP_ZERO) {
        return fp80_make(val.sign, 0, 0);
    }

    // Pre-denormalize if underflow (shift mantissa right before rounding)
    if (val.exponent < min_exp) {
        int32_t shift = min_exp - val.exponent;
        // Shift 128-bit mantissa right, preserving lost bits as sticky
        // (uint128_shr_sticky handles all shift amounts including >= 128)
        uint128_shr_sticky(&val.mantissa_hi, &val.mantissa_lo, shift);
        val.exponent = min_exp;
        // Signal underflow
        fpu->fpsr |= FPEXC_UNFL;
    }

    // Round mantissa to target precision
    if (prec_bits < 64) {
        // Bits to discard from mantissa_hi
        int discard = 64 - prec_bits;
        uint64_t half = 1ULL << (discard - 1);
        uint64_t mask = (half << 1) - 1; // mask for discarded bits
        uint64_t round_bits = val.mantissa_hi & mask;
        bool has_lo = (val.mantissa_lo != 0);

        // Check if any bits are lost
        if (round_bits != 0 || has_lo) {
            fpu->fpsr |= FPEXC_INEX2;
        }

        // Apply rounding
        bool round_up = false;
        switch (rmode) {
        case 0: // round to nearest (ties to even)
            if (round_bits > half || (round_bits == half && !has_lo && (val.mantissa_hi & (1ULL << discard)))) {
                round_up = true;
            } else if (round_bits == half && has_lo) {
                round_up = true;
            }
            break;
        case 1: // round to zero
            break;
        case 2: // round toward -inf
            if (val.sign && (round_bits || has_lo))
                round_up = true;
            break;
        case 3: // round toward +inf
            if (!val.sign && (round_bits || has_lo))
                round_up = true;
            break;
        }

        // Clear discarded bits and apply round
        val.mantissa_hi &= ~mask;
        val.mantissa_lo = 0;
        if (round_up) {
            val.mantissa_hi += (1ULL << discard);
            if (val.mantissa_hi == 0) {
                // Overflow from rounding: renormalize
                val.mantissa_hi = 0x8000000000000000ULL;
                val.exponent++;
            }
        }
    } else {
        // Extended precision: round based on mantissa_lo
        if (val.mantissa_lo != 0) {
            fpu->fpsr |= FPEXC_INEX2;

            bool round_up = false;
            uint64_t half_lo = 0x8000000000000000ULL;
            switch (rmode) {
            case 0: // nearest
                if (val.mantissa_lo > half_lo || (val.mantissa_lo == half_lo && (val.mantissa_hi & 1)))
                    round_up = true;
                break;
            case 1: // zero
                break;
            case 2: // -inf
                if (val.sign)
                    round_up = true;
                break;
            case 3: // +inf
                if (!val.sign)
                    round_up = true;
                break;
            }

            val.mantissa_lo = 0;
            if (round_up) {
                val.mantissa_hi++;
                if (val.mantissa_hi == 0) {
                    val.mantissa_hi = 0x8000000000000000ULL;
                    val.exponent++;
                }
            }
        }
    }

    // Check for overflow
    if (val.exponent > max_exp) {
        // Rounding mode determines overflow result
        bool to_inf = false;
        switch (rmode) {
        case 0:
            to_inf = true;
            break; // nearest → infinity
        case 1:
            to_inf = false;
            break; // toward zero → max finite
        case 2:
            to_inf = val.sign;
            break; // toward -inf: neg→-inf, pos→+max
        case 3:
            to_inf = !val.sign;
            break; // toward +inf: pos→+inf, neg→-max
        }
        // OVFL always set on overflow; INEX2 already set above if rounding lost bits
        fpu->fpsr |= FPEXC_OVFL;
        if (to_inf) {
            return fp80_make(val.sign, 0x7FFF, 0);
        }
        // Return max finite value for the target precision
        uint64_t max_mant = (prec_bits >= 64) ? 0xFFFFFFFFFFFFFFFFULL : ~((1ULL << (64 - prec_bits)) - 1);
        uint16_t max_biased = (uint16_t)(max_exp + FPU_EXP_BIAS);
        return fp80_make(val.sign, max_biased, max_mant);
    }

    // A result that denormalized away entirely is a zero, not an exponent
    // with an empty mantissa: the pre-denormalization above shifts the
    // mantissa right by however far the target precision's minimum exponent
    // is, and once every bit is gone the value IS zero (MC68881UM 3.2.3,
    // "the result is a zero of the same sign").  Signalled as underflow and
    // inexact by the paths above; only the encoding is settled here.
    if (val.mantissa_hi == 0 && val.mantissa_lo == 0)
        return fp80_make(val.sign, 0, 0);

    // An underflowed single- or double-precision result is still stored in
    // an extended register, whose exponent range is far wider: the rounding
    // above gave the value its target-precision significand (and signalled
    // UNFL/INEX2 against that precision's minimum, which is what the manual
    // asks of the rounding precision), and the register then holds it
    // normalized -- denormalizing is the destination format's business, and
    // this destination is extended.  Only when the extended minimum is
    // reached in turn does the stored value stay denormalized.
    if (renormalize && !(val.mantissa_hi & 0x8000000000000000ULL)) {
        int shift = clz64(val.mantissa_hi);
        int32_t room = val.exponent - (-16383);
        if ((int32_t)shift > room)
            shift = room > 0 ? (int)room : 0;
        val.mantissa_hi <<= shift;
        val.exponent -= shift;
    }

    int32_t biased = val.exponent + FPU_EXP_BIAS;
    return fp80_make(val.sign, (uint16_t)biased, val.mantissa_hi);
}

// Round and pack to the precision FPCR selects (bits 7:6), which moves the
// mantissa width and the exponent range together.
float80_reg_t fpu_pack(fpu_state_t *fpu, fpu_unpacked_t val) {
    switch ((fpu->fpcr >> 6) & 3) {
    case 1: // single
        return fpu_pack_range(fpu, val, 24, -126, 127, true);
    case 2: // double (11 acts as double on the 68882)
    case 3:
        return fpu_pack_range(fpu, val, 53, -1022, 1023, true);
    default: // extended (explicit j-bit, literal 0-bias)
        return fpu_pack_range(fpu, val, 64, -16383, 16383, false);
    }
}

// ============================================================================
// Condition code helpers
// ============================================================================

// Update FPSR condition codes from a float80 register value
static void fpu_update_cc(fpu_state_t *fpu, float80_reg_t val) {
    uint32_t cc = 0;
    if (fp80_is_nan(val))
        cc |= FPCC_NAN | (fp80_sign(val) ? FPCC_N : 0);
    else if (fp80_is_inf(val))
        cc |= FPCC_I | (fp80_sign(val) ? FPCC_N : 0);
    else if (fp80_is_zero(val))
        cc |= FPCC_Z | (fp80_sign(val) ? FPCC_N : 0);
    else if (fp80_sign(val))
        cc |= FPCC_N;
    fpu->fpsr = (fpu->fpsr & ~(FPCC_N | FPCC_Z | FPCC_I | FPCC_NAN)) | cc;
}

// Evaluate FPU condition predicate from FPSR condition codes
bool fpu_test_condition(fpu_state_t *fpu, unsigned predicate) {
    uint32_t cc = fpu->fpsr;
    bool n = (cc & FPCC_N) != 0;
    bool z = (cc & FPCC_Z) != 0;
    bool nan_bit = (cc & FPCC_NAN) != 0;

    // IEEE-aware predicates (0x10-0x1F) set BSUN if NaN.  Accrued IOP is set
    // here directly rather than through fpu_update_accrued(): that helper
    // re-derives every accrued bit from the whole exception byte, which
    // would also re-accrue stale status bits left by an earlier instruction.
    if ((predicate & 0x10) && nan_bit)
        fpu->fpsr |= FPEXC_BSUN | FPACC_IOP;

    switch (predicate & 0x0F) {
    case 0x00:
        return false; // F/SF
    case 0x01:
        return z; // EQ/SEQ
    case 0x02:
        return !(nan_bit || z || n); // OGT/GT
    case 0x03:
        return z || !(nan_bit || n); // OGE/GE
    case 0x04:
        return n && !(nan_bit || z); // OLT/LT
    case 0x05:
        return z || (n && !nan_bit); // OLE/LE
    case 0x06:
        return !(nan_bit || z); // OGL/GL
    case 0x07:
        return !nan_bit; // OR/GLE (MC68881UM Table 4-10: NAN-bar)
    case 0x08:
        return nan_bit; // UN/NGLE
    case 0x09:
        return nan_bit || z; // UEQ/NGL
    case 0x0A:
        return nan_bit || !(n || z); // UGT/NGE
    case 0x0B:
        return nan_bit || z || !n; // UGE/NLT
    case 0x0C:
        return nan_bit || (n && !z); // ULT/NGT
    case 0x0D:
        return nan_bit || z || n; // ULE/NLE
    case 0x0E:
        return !z; // NE/SNE (MC68881UM Table 4-10: Z-bar)
    case 0x0F:
        return true; // T/ST
    }
    return false;
}

// ============================================================================
// FSAVE / FRESTORE — coprocessor state frame save and restore
// ============================================================================

// MC68882 FSAVE/FRESTORE state frame constants (MC68882UM §6.4.2, Table 6-6)
//
// Format word layout: [version:8][size:8][reserved:16]
//   version = $1F for MC68882 initial production
//   size    = payload bytes (excluding format word itself)
//
// MC68882 idle frame layout (Figure 6-5, 56 bytes payload):
//   +$00: Format word ($1F380000)
//   +$04: Command/Condition register (4 bytes)
//   +$08: CU internal registers (32 bytes)
//   +$28: Exceptional operand (12 bytes, extended precision)
//   +$34: Operand register (4 bytes)
//   +$38: BIU flags (4 bytes)
//
// We store emulator-specific state in the CU internal registers area:
//   +$08: pre_exc_mask (4 bytes) — which exceptions already fired pre-instruction

// The MC68882's frame version byte.  Motorola never published the values.
// Mac OS treats the byte as meaningful (System 7.0.1's memory accounting
// changes by 1 KB between $1F and $20 on a IIci), and $1F is what this
// emulator has always written; m68k-sail assumes $20 for a 68882, so
// FRESTORE accepts either as this part's own frame.
#define FSAVE_VERSION     0x1F
#define FSAVE_VERSION_ALT 0x20
// FSAVE_IDLE_SIZE defined in fpu.h ($38 = 56 bytes)

// BIU flags bit definitions
#define BIU_EXC_PEND (1u << 0) // exception pending

// Write FSAVE state frame to memory. Returns total frame size in bytes.
int fpu_fsave(fpu_state_t *fpu, uint32_t addr) {
    if (!fpu->initialized) {
        // Null frame: FPU has not been used since reset (§6.4.2.1)
        memory_write_uint32(addr, 0x00000000);
        return 4;
    }

    // +$00: Format word — version (FSAVE_VERSION), size=$38 (MC68882 idle)
    uint32_t header = ((uint32_t)FSAVE_VERSION << 24) | ((uint32_t)FSAVE_IDLE_SIZE << 16);
    memory_write_uint32(addr, header);

    // +$04: Command/Condition register (internal, reserved bits — zero for idle)
    memory_write_uint32(addr + 0x04, 0x00000000);

    // +$08: CU internal registers (32 bytes)
    // Store pre_exc_mask at the start; remainder is zero
    memory_write_uint32(addr + 0x08, fpu->pre_exc_mask);
    for (uint32_t off = addr + 0x0C; off < addr + 0x28; off += 4)
        memory_write_uint32(off, 0x00000000);

    // +$28: Exceptional operand (12 bytes, extended precision)
    // Store the last exceptional operand for exception handler use
    uint32_t w0, w1, w2;
    fpu_to_extended(fpu->exceptional_operand, &w0, &w1, &w2);
    memory_write_uint32(addr + 0x28, w0);
    memory_write_uint32(addr + 0x2C, w1);
    memory_write_uint32(addr + 0x30, w2);

    // +$34: Operand register (internal — zero for idle)
    memory_write_uint32(addr + 0x34, 0x00000000);

    // +$38: BIU flags
    uint32_t biu = 0;
    uint32_t exc = fpu->fpsr & 0xFF00; // exception status bits
    uint32_t ena = fpu->fpcr & 0xFF00; // exception enable bits
    if (exc & ena)
        biu |= BIU_EXC_PEND;
    memory_write_uint32(addr + 0x38, biu);

    // After FSAVE, the FPU transitions to null state (§6.4.3.2)
    // The programmer model is NOT affected — it remains valid for FMOVEM
    fpu->initialized = false;
    fpu->pre_exc_mask = 0;

    return 4 + FSAVE_IDLE_SIZE;
}

// A FRESTORE of the null frame: the reset function (MC68882UM §6.4.2.1),
// from the idle/busy phase only.  Once the FPU is in the reset phase
// (hardware reset, a null restore, or an FSAVE) the programmer's model is
// left alone (see fpu_frestore); the 68040 path follows the same discipline.
static void fpu_null_reset(fpu_state_t *fpu) {
    if (fpu->initialized) {
        for (int i = 0; i < 8; i++)
            fpu->fp[i] = FP80_QNAN;
        fpu->fpcr = 0;
        fpu->fpsr = 0;
        fpu->fpiar = 0;
    }
    fpu->pre_exc_mask = 0;
    fpu->exceptional_operand = FP80_ZERO;
    fpu->initialized = false;
}

// Read FRESTORE state frame from memory. Returns total frame size in bytes,
// or a negative errno for a frame that is not this part's (the caller's format error).
int fpu_frestore(fpu_state_t *fpu, uint32_t addr) {
    uint32_t header = memory_read_uint32(addr);
    uint32_t version = header >> 24;
    uint32_t size = (header >> 16) & 0xFF;

    // "The FPCP checks the version number and frame size values for
    // validity and signals a format exception if they are not valid for
    // this particular device" (§6.4.2): only the null frame (version 0, a
    // wild card; its size byte is undefined, §6.4.2.1) and this part's own
    // idle frame restore.  -1 tells the caller to raise the format error.
    if (version != 0 && !((version == FSAVE_VERSION || version == FSAVE_VERSION_ALT) && size == FSAVE_IDLE_SIZE))
        return -EINVAL;
    if (version == 0) {
        // Null frame: "a restore of the null state performs the reset
        // function" (§6.4.2.1) -- but only from the idle/busy phase.  Once
        // the FPCP is in the reset phase (hardware reset, a null restore, or
        // an FSAVE, which leaves no instruction state behind) a null restore
        // leaves the programmer's model alone: Apple's MacTest diagnostic
        // (IIcx/IIci) does FREM; FSAVE; FRESTORE <null>; FRESTORE <idle
        // frame> and expects FP0 to still hold the FREM result on a real
        // 68882, and the 68882 idle frame carries no data registers to bring
        // it back.  The m68k-sail model resets unconditionally (its FSAVE
        // always writes a null frame); see the m68k_vectors exclusions.
        fpu_null_reset(fpu);
        return 4;
    }

    if (size == FSAVE_IDLE_SIZE) {
        // MC68882 idle frame ($38 = 56 bytes payload)
        // Restore emulator state from CU internal registers area
        fpu->pre_exc_mask = memory_read_uint32(addr + 0x08);

        // Restore exceptional operand
        uint32_t w0 = memory_read_uint32(addr + 0x28);
        uint32_t w1 = memory_read_uint32(addr + 0x2C);
        uint32_t w2 = memory_read_uint32(addr + 0x30);
        fpu->exceptional_operand = fpu_from_extended(w0, w1, w2);
    }

    // Idle or busy frame: mark FPU as initialized
    fpu->initialized = true;
    return 4 + size;
}

// MC68040 FSAVE: the on-chip FPU's frames are a single status longword — NULL
// (version $00) when the FPU is in the reset state, IDLE (version $41, size
// byte $00) otherwise.  The larger UNIMP/BUSY frames only exist mid-exception
// on real silicon; this functional model completes every FP operation
// synchronously, so there is never a mid-instruction state to dump.  Frame
// sizes cross-checked against the FPSP equates (fpsp.h: IDLE_SIZE=4,
// UNIMP_41_SIZE=52, BUSY_SIZE=100).
int fpu_fsave040(fpu_state_t *fpu, uint32_t addr) {
    memory_write_uint32(addr, fpu->initialized ? 0x41000000u : 0x00000000u);
    // After FSAVE the FPU is in the null state; the programmer model
    // (FP0-FP7, control registers) is preserved, as on the 6888x path.
    fpu->initialized = false;
    fpu->pre_exc_mask = 0;
    return 4;
}

// MC68040 FRESTORE: a NULL frame resets the FPU; IDLE/UNIMP/BUSY frames
// are consumed by their size byte (bits 23:16 = $00/$30/$60; total frame
// is size+4) and re-arm the idle state.  Any other frame returns a negative errno (the
// caller's format error).
int fpu_frestore040(fpu_state_t *fpu, uint32_t addr) {
    uint32_t header = memory_read_uint32(addr);
    uint32_t version = header >> 24;
    uint32_t size = (header >> 16) & 0xFF;

    // Valid frames: null (version 0), and the $41 frames the FPSP builds —
    // idle ($00), unimplemented ($30) and busy ($60).  Anything else is a
    // format error (-1 to the caller).
    if (version != 0 && !(version == 0x41 && (size == 0x00 || size == 0x30 || size == 0x60)))
        return -EINVAL;
    if (version == 0) {
        // Null frame: the reset state, from the idle/busy phase only (same
        // discipline and evidence as the 6888x path above).
        fpu_null_reset(fpu);
        return 4;
    }

    fpu->initialized = true;
    return 4 + (int)size;
}

// ============================================================================
// FMOVECR - load FPU ROM constant
// ============================================================================

// FMOVECR ROM constants, indexed by offset.  Transcendental constants and
// the large powers of ten carry extra bits in mantissa_lo, so fpu_pack can
// round them per FPCR mode.  Offsets with no entry (mantissa_hi == 0) are
// undefined ROM locations and read as +0.0, as does 0x0F (zero by design).
static const fpu_unpacked_t fpu_rom_table[0x40] = {
    [0x00] = {false, 1,     0xC90FDAA22168C234ULL, 0xC4C6628B80DC1CD1ULL}, // pi
    [0x01] = {false, 2,     0xFE00068200000000ULL, 0                    }, // undocumented 68882 ROM offset 0x01
    [0x0B] = {false, -2,    0x9A209A84FBCFF798ULL, 0x8F8959AC0B7C9178ULL}, // log10(2)
    [0x0C] = {false, 1,     0xADF85458A2BB4A9AULL, 0                    }, // e (68882 RN value; math lo would over-round)
    [0x0D] = {false, 0,     0xB8AA3B295C17F0BBULL, 0xBE87FED0691D3E88ULL}, // log2(e)
    [0x0E] = {false, -2,    0xDE5BD8A937287195ULL, 0x355BAAAFAD33DC32ULL}, // log10(e)
    [0x30] = {false, -1,    0xB17217F7D1CF79ABULL, 0xC9E3B39803F2F6AFULL}, // ln(2)
    [0x31] = {false, 1,     0x935D8DDDAAA8AC16ULL, 0xEA56D62B82D30A28ULL}, // ln(10)
    [0x32] = {false, 0,     0x8000000000000000ULL, 0                    }, // 10^0 = 1.0
    [0x33] = {false, 3,     0xA000000000000000ULL, 0                    }, // 10^1
    [0x34] = {false, 6,     0xC800000000000000ULL, 0                    }, // 10^2
    [0x35] = {false, 13,    0x9C40000000000000ULL, 0                    }, // 10^4
    [0x36] = {false, 26,    0xBEBC200000000000ULL, 0                    }, // 10^8
    [0x37] = {false, 53,    0x8E1BC9BF04000000ULL, 0                    }, // 10^16
    [0x38] = {false, 106,   0x9DC5ADA82B70B59DULL, 0xF020000000000000ULL}, // 10^32
    [0x39] = {false, 212,   0xC2781F49FFCFA6D5ULL, 0x3CBF6B71C76B25FBULL}, // 10^64
    [0x3A] = {false, 425,   0x93BA47C980E98CDFULL, 0xC66F336C36B10137ULL}, // 10^128
    [0x3B] = {false, 850,   0xAA7EEBFB9DF9DE8DULL, 0xDDBB901B98FEEAB7ULL}, // 10^256
    [0x3C] = {false, 1700,  0xE319A0AEA60E91C6ULL, 0xCC655C54BC5058F8ULL}, // 10^512
    [0x3D] = {false, 3401,  0xC976758681750C17ULL, 0x650D3D28F18B50CEULL}, // 10^1024
    [0x3E] = {false, 6803,  0x9E8B3B5DC53D5DE4ULL, 0xA74D28CE329ACE52ULL}, // 10^2048
    [0x3F] = {false, 13606, 0xC46052028A20979AULL, 0                    }, // 10^4096 (68882 RN value; math lo would over-round)
};

fpu_unpacked_t fpu_rom_constant(unsigned offset) {
    if (offset < 0x40 && fpu_rom_table[offset].mantissa_hi != 0)
        return fpu_rom_table[offset];
    return (fpu_unpacked_t){false, FPU_EXP_ZERO, 0, 0};
}

// ============================================================================
// Source operand loading from EA
// ============================================================================

// A PMMU fault on an FPU operand restarts the instruction (Format $B / $7
// retry), so an (An)+ / -(An) the effective address already stepped goes back
// -- as read_ea_* / write_ea_* do for the integer unit.  FMOVEM's register
// lists commit An only once every transfer has succeeded, for the same
// reason: glib's `FMOVEM.X FP2,-(SP)` prologue faulting on a new stack page
// pushed twice, left every frame offset 12 bytes off, and xfce4-terminal
// died in libfontconfig on a pointer read out of the wrong slot.
static inline void fpu_ea_fault_rollback(cpu_t *cpu, unsigned ea_mode, unsigned ea_reg, uint32_t an) {
    if (__builtin_expect(g_bus_error_pending, 0) && (ea_mode == 3 || ea_mode == 4))
        cpu->a[ea_reg] = an;
}

// Store three longs (an extended or packed operand) unless the fetch of the
// operand's address word faulted: the address is then the fill value's, and
// the Format $B retry would not repair what a store there overwrote.
static inline void fpu_store_96(uint32_t ea, uint32_t w0, uint32_t w1, uint32_t w2) {
    if (__builtin_expect(g_bus_error_pending, 0))
        return;
    memory_write_uint32(ea, w0);
    memory_write_uint32(ea + 4, w1);
    memory_write_uint32(ea + 8, w2);
}

// Load a value from the effective address in the given format
static float80_reg_t fpu_load_ea(cpu_t *cpu, uint16_t opcode, unsigned format) {
    unsigned ea_mode = (opcode >> 3) & 7;
    unsigned ea_reg = opcode & 7;

    switch (format) {
    case 0: { // Long integer (4 bytes)
        int32_t v = (int32_t)read_ea_32(cpu, opcode, true);
        return fpu_from_int32(v);
    }
    case 1: { // Single (4 bytes)
        uint32_t bits = read_ea_32(cpu, opcode, true);
        return fpu_from_single(bits);
    }
    case 2: { // Extended (12 bytes)
        uint32_t an = cpu->a[ea_reg];
        uint32_t ea = calculate_ea(cpu, 12, ea_mode, ea_reg, true);
        uint32_t w0 = memory_read_uint32(ea);
        uint32_t w1 = memory_read_uint32(ea + 4);
        uint32_t w2 = memory_read_uint32(ea + 8);
        fpu_ea_fault_rollback(cpu, ea_mode, ea_reg, an);
        return fpu_from_extended(w0, w1, w2);
    }
    case 4: { // Word integer (2 bytes)
        int16_t v = (int16_t)read_ea_16(cpu, opcode, true);
        return fpu_from_int16(v);
    }
    case 5: { // Double (8 bytes)
        uint32_t an = cpu->a[ea_reg];
        uint32_t ea = calculate_ea(cpu, 8, ea_mode, ea_reg, true);
        uint64_t bits = ((uint64_t)memory_read_uint32(ea) << 32) | memory_read_uint32(ea + 4);
        fpu_ea_fault_rollback(cpu, ea_mode, ea_reg, an);
        return fpu_from_double(bits);
    }
    case 6: { // Byte integer (1 byte)
        int8_t v = (int8_t)read_ea_8(cpu, opcode, true);
        return fpu_from_int8(v);
    }
    case 3: // Packed decimal (12 bytes)
    case 7: {
        uint32_t an = cpu->a[ea_reg];
        uint32_t ea = calculate_ea(cpu, 12, ea_mode, ea_reg, true);
        uint32_t w0 = memory_read_uint32(ea);
        uint32_t w1 = memory_read_uint32(ea + 4);
        uint32_t w2 = memory_read_uint32(ea + 8);
        fpu_ea_fault_rollback(cpu, ea_mode, ea_reg, an);
        return fpu_from_packed(cpu->fpu, w0, w1, w2);
    }
    default:
        return FP80_ZERO;
    }
}

// ============================================================================
// Store result to EA (FMOVE FPn -> memory)
// ============================================================================

// Store an FP register value to the EA in the given format
static void fpu_store_ea(cpu_t *cpu, fpu_state_t *fpu, uint16_t opcode, float80_reg_t val, unsigned format) {
    unsigned ea_mode = (opcode >> 3) & 7;
    unsigned ea_reg = opcode & 7;

    // A register can hold an unnormal (FMOVEM, FRESTORE, single/double range
    // control); the store converts it as the value it is, never writing an
    // unnormal (MC68881/MC68882 UM §3.5.2) nor reading its biased exponent
    // as the magnitude (an unnormal 1.0 is not an integer overflow).
    val = fp80_normalize_unnormal(val);

    switch (format) {
    case 0: { // Long integer
        int32_t v = fpu_to_int32(fpu, val);
        write_ea_32(cpu, ea_mode, ea_reg, (uint32_t)v);
        break;
    }
    case 1: { // Single
        uint32_t bits = fpu_to_single(fpu, val);
        write_ea_32(cpu, ea_mode, ea_reg, bits);
        break;
    }
    case 2: { // Extended (12 bytes)
        // For FMOVE.X to memory, the 68882 normalizes a pseudo-denormal
        // through the internal pipeline, applying FPCR precision/rounding
        // (unnormals were normalized above).  Other values are written
        // directly.
        float80_reg_t store_val = val;
        if (fp80_exp(val) == 0 && (val.mantissa >> 63))
            store_val = fpu_pack(fpu, fpu_unpack(val));
        uint32_t w0, w1, w2;
        fpu_to_extended(store_val, &w0, &w1, &w2);
        uint32_t an = cpu->a[ea_reg];
        uint32_t ea = calculate_ea(cpu, 12, ea_mode, ea_reg, true);
        fpu_store_96(ea, w0, w1, w2);
        fpu_ea_fault_rollback(cpu, ea_mode, ea_reg, an);
        break;
    }
    case 4: { // Word integer
        int16_t v = fpu_to_int16(fpu, val);
        write_ea_16(cpu, ea_mode, ea_reg, (uint16_t)v);
        break;
    }
    case 5: { // Double (8 bytes)
        uint64_t bits = fpu_to_double(fpu, val);
        uint32_t an = cpu->a[ea_reg];
        uint32_t ea = calculate_ea(cpu, 8, ea_mode, ea_reg, true);
        if (!g_bus_error_pending) { // as in fpu_store_96
            memory_write_uint32(ea, (uint32_t)(bits >> 32));
            memory_write_uint32(ea + 4, (uint32_t)(bits & 0xFFFFFFFF));
        }
        fpu_ea_fault_rollback(cpu, ea_mode, ea_reg, an);
        break;
    }
    case 6: { // Byte integer
        int8_t v = fpu_to_int8(fpu, val);
        write_ea_8(cpu, ea_mode, ea_reg, (uint8_t)v);
        break;
    }
    default: // Packed decimal handled separately in fpu_general_op case 3
        break;
    }
}

// ============================================================================
// FMOVEM - save/restore FP data registers
// ============================================================================

// Size of each FP register in memory (extended = 12 bytes)
#define FP_REG_SIZE 12

// Check if EA mode/reg is valid for FMOVEM data register save or restore.
// Returns true if valid, false if the instruction should take an F-line exception.
static bool fpu_movem_data_ea_valid(unsigned ea_mode, unsigned ea_reg, unsigned dir) {
    if (dir) {
        // Restore (mem→reg): (An)+, or control modes
        if (ea_mode == 3)
            return true; // (An)+ postincrement
        if (ea_mode == 2)
            return true; // (An) indirect
        if (ea_mode == 5)
            return true; // d16(An)
        if (ea_mode == 6)
            return true; // d8(An,Xn)
        if (ea_mode == 7 && ea_reg <= 3)
            return true; // abs.W, abs.L, d16(PC), d8(PC,Xn)
        return false;
    }
    // Save (reg→mem): -(An), or control alterable modes
    if (ea_mode == 4)
        return true; // -(An) predecrement
    if (ea_mode == 2)
        return true; // (An) indirect
    if (ea_mode == 5)
        return true; // d16(An)
    if (ea_mode == 6)
        return true; // d8(An,Xn)
    if (ea_mode == 7 && ea_reg <= 1)
        return true; // abs.W, abs.L
    return false;
}

// FMOVEM data register list save/restore.
// Returns false if the EA mode is invalid (caller should take F-line exception).
static bool fpu_movem_data(cpu_t *cpu, fpu_state_t *fpu, uint16_t opcode, uint16_t ext) {
    unsigned ea_mode = (opcode >> 3) & 7;
    unsigned ea_reg = opcode & 7;

    // 68882 FMOVEM data register encoding (MC68882 User Manual §6.1.5):
    //   Bits 15-13 encode type: 110 (dr=0) = memory→register (restore),
    //   111 (dr=1) = register→memory (save)
    //   Bit 11 encodes mode: 0 = static register list (bits 7-0), 1 = dynamic (Dn in bits 6-4)
    // For (An)+ and -(An) addressing, the direction is implicit from the EA mode.
    unsigned dir;
    if (ea_mode == 3) // (An)+: always restore (memory → register)
        dir = 1;
    else if (ea_mode == 4) // -(An): always save (register → memory)
        dir = 0;
    else
        dir = ((ext >> 13) & 1) ^ 1; // control modes: dr=1 is save, so dir(restore)=1 when dr=0

    // Validate EA mode before decoding register list
    if (!fpu_movem_data_ea_valid(ea_mode, ea_reg, dir))
        return false;

    unsigned mode_d = (ext >> 11) & 1; // bit 11: 0=static list, 1=dynamic (Dn)
    uint8_t reglist;

    // Get register list: static from ext word, or dynamic from Dn
    if (mode_d)
        reglist = (uint8_t)cpu->d[(ext >> 4) & 7];
    else
        reglist = (uint8_t)(ext & 0xFF);

    if (dir) {
        // Direction: memory -> FPn (restore)
        if (ea_mode == 3) {
            // (An)+ postincrement
            uint32_t addr = cpu->a[ea_reg];
            for (int i = 0; i < 8; i++) {
                if (reglist & (1 << (7 - i))) {
                    uint32_t w0 = memory_read_uint32(addr);
                    uint32_t w1 = memory_read_uint32(addr + 4);
                    uint32_t w2 = memory_read_uint32(addr + 8);
                    fpu->fp[i] = fpu_from_extended(w0, w1, w2);
                    addr += FP_REG_SIZE;
                }
            }
            if (!g_bus_error_pending) // a fault restarts the instruction: An unmoved
                cpu->a[ea_reg] = addr;
        } else {
            // Other EA modes (control alterable)
            uint32_t addr = calculate_ea(cpu, 0, ea_mode, ea_reg, true);
            for (int i = 0; i < 8; i++) {
                if (reglist & (1 << (7 - i))) {
                    uint32_t w0 = memory_read_uint32(addr);
                    uint32_t w1 = memory_read_uint32(addr + 4);
                    uint32_t w2 = memory_read_uint32(addr + 8);
                    fpu->fp[i] = fpu_from_extended(w0, w1, w2);
                    addr += FP_REG_SIZE;
                }
            }
        }
    } else {
        // Direction: FPn -> memory (save)
        if (ea_mode == 4) {
            // -(An) predecrement: reversed bit order (bit i = FPi)
            uint32_t addr = cpu->a[ea_reg];
            for (int i = 7; i >= 0; i--) {
                if (reglist & (1 << i)) {
                    addr -= FP_REG_SIZE;
                    uint32_t w0, w1, w2;
                    fpu_to_extended(fpu->fp[i], &w0, &w1, &w2);
                    memory_write_uint32(addr, w0);
                    memory_write_uint32(addr + 4, w1);
                    memory_write_uint32(addr + 8, w2);
                }
            }
            if (!g_bus_error_pending) // a fault restarts the instruction: An unmoved
                cpu->a[ea_reg] = addr;
        } else {
            // Other EA modes (control alterable)
            uint32_t addr = calculate_ea(cpu, 0, ea_mode, ea_reg, true);
            for (int i = 0; i < 8; i++) {
                if (reglist & (1 << (7 - i))) {
                    uint32_t w0, w1, w2;
                    fpu_to_extended(fpu->fp[i], &w0, &w1, &w2);
                    fpu_store_96(addr, w0, w1, w2);
                    addr += FP_REG_SIZE;
                }
            }
        }
    }
    return true;
}

// FMOVEM control register save/restore.
// The 68882 masks undefined bits on write to FPCR and FPSR.
// Returns false if the encoding is invalid (caller takes F-line exception).
#define FPCR_MASK 0x0000FFF0 // bits 15:4 are defined
#define FPSR_MASK 0x0FFFFFF8 // bits 27:3 are defined

// Control register by its list bit (4 = FPCR, 2 = FPSR, 1 = FPIAR).
static uint32_t fpu_ctl_get(const fpu_state_t *fpu, unsigned bit) {
    return bit == 4 ? fpu->fpcr : bit == 2 ? fpu->fpsr : fpu->fpiar;
}
static void fpu_ctl_set(fpu_state_t *fpu, unsigned bit, uint32_t val) {
    if (bit == 4)
        fpu->fpcr = val & FPCR_MASK;
    else if (bit == 2)
        fpu->fpsr = val & FPSR_MASK;
    else
        fpu->fpiar = val;
}

// Move the selected registers to or from memory at addr, in the order
// FPCR, FPSR, FPIAR (lowest address first, for every addressing mode).
static void fpu_ctl_transfer_mem(fpu_state_t *fpu, unsigned regsel, uint32_t addr, bool to_mem) {
    for (unsigned bit = 4; bit; bit >>= 1) {
        if (!(regsel & bit))
            continue;
        if (to_mem)
            memory_write_uint32(addr, fpu_ctl_get(fpu, bit));
        else
            fpu_ctl_set(fpu, bit, memory_read_uint32(addr));
        addr += 4;
    }
}

// Legal effective addresses for FMOVEM of control registers: Dn for a single
// register, An for FPIAR alone, every memory mode (memory alterable when
// storing; any, including #imm and PC-relative, when loading).
static bool fpu_movem_control_ea_valid(unsigned ea_mode, unsigned ea_reg, unsigned regsel, int count, bool to_mem) {
    switch (ea_mode) {
    case 0:
        return count == 1;
    case 1:
        return regsel == 1;
    case 7:
        return to_mem ? ea_reg <= 1 : ea_reg <= 4;
    default:
        return true;
    }
}

static bool fpu_movem_control(cpu_t *cpu, fpu_state_t *fpu, uint16_t opcode, uint16_t ext) {
    unsigned ea_mode = (opcode >> 3) & 7;
    unsigned ea_reg = opcode & 7;
    unsigned regsel = (ext >> 10) & 7; // bits 12:10: which control regs
    bool to_mem = (ext >> 13) & 1; // control registers -> EA (save)

    // 68882: regsel=0 defaults to FPIAR transfer
    if (regsel == 0)
        regsel = 1;

    // Count how many control registers are in the list
    int count = ((regsel >> 2) & 1) + ((regsel >> 1) & 1) + (regsel & 1);
    uint32_t total_size = (uint32_t)count * 4;

    if (!fpu_movem_control_ea_valid(ea_mode, ea_reg, regsel, count, to_mem))
        return false;

    if (ea_mode <= 1) {
        // Dn or An (FPIAR alone): a single register
        uint32_t *r = ea_mode == 0 ? &cpu->d[ea_reg] : &cpu->a[ea_reg];
        if (to_mem)
            *r = fpu_ctl_get(fpu, regsel);
        else
            fpu_ctl_set(fpu, regsel, *r);
    } else if (to_mem && ea_mode == 4) {
        // -(An): the block ends at An; a fault restarts the instruction with An unmoved
        uint32_t addr = cpu->a[ea_reg] - total_size;
        fpu_ctl_transfer_mem(fpu, regsel, addr, true);
        if (!g_bus_error_pending)
            cpu->a[ea_reg] = addr;
    } else if (!to_mem && ea_mode == 3) {
        // (An)+: a fault restarts the instruction with An unmoved
        uint32_t addr = cpu->a[ea_reg];
        fpu_ctl_transfer_mem(fpu, regsel, addr, false);
        if (!g_bus_error_pending)
            cpu->a[ea_reg] = addr + total_size;
    } else {
        uint32_t addr = calculate_ea(cpu, total_size, ea_mode, ea_reg, true);
        if (!g_bus_error_pending) // the address word's fetch may have faulted
            fpu_ctl_transfer_mem(fpu, regsel, addr, to_mem);
    }
    return true;
}

// ============================================================================
// Soft-float arithmetic operations
// ============================================================================

// NaN propagation helper: return appropriate NaN for dyadic ops
static fpu_unpacked_t fpu_propagate_nan(fpu_state_t *fpu, fpu_unpacked_t a, fpu_unpacked_t b) {
    // Check for SNaN first
    bool a_snan = (a.exponent == FPU_EXP_INF && a.mantissa_hi != 0 && !(a.mantissa_hi & 0x4000000000000000ULL));
    bool b_snan = (b.exponent == FPU_EXP_INF && b.mantissa_hi != 0 && !(b.mantissa_hi & 0x4000000000000000ULL));
    if (a_snan || b_snan)
        fpu->fpsr |= FPEXC_SNAN;

    // 68882 rule: propagate destination NaN if both are NaN
    bool a_nan = (a.exponent == FPU_EXP_INF && a.mantissa_hi != 0);
    bool b_nan = (b.exponent == FPU_EXP_INF && b.mantissa_hi != 0);

    fpu_unpacked_t result;
    if (a_nan && b_nan)
        result = a; // propagate destination
    else if (a_nan)
        result = a;
    else
        result = b;
    // Ensure quiet NaN
    result.mantissa_hi |= 0x4000000000000000ULL;
    return result;
}

// Add magnitudes |a| + |b| (operands of the same sign); result has a's sign.
// Post-condition: the only possible denormalization is a carry out of the
// 128-bit sum, which is shifted back in here, so the result is normalized
// whenever both inputs were — no fpu_normalize() pass needed.
static fpu_unpacked_t fpu_op_add_mag(fpu_unpacked_t a, fpu_unpacked_t b) {
    // Align exponents: shift the smaller one right (sticky preserves lost bits)
    int32_t diff = a.exponent - b.exponent;
    if (diff > 0) {
        uint128_shr_sticky(&b.mantissa_hi, &b.mantissa_lo, diff);
        b.exponent = a.exponent;
    } else if (diff < 0) {
        diff = -diff;
        uint128_shr_sticky(&a.mantissa_hi, &a.mantissa_lo, diff);
        a.exponent = b.exponent;
    }

    fpu_unpacked_t r;
    r.sign = a.sign;
    r.exponent = a.exponent;
    uint128_add(&r.mantissa_hi, &r.mantissa_lo, a.mantissa_hi, a.mantissa_lo, b.mantissa_hi, b.mantissa_lo);

    // Check for carry (mantissa overflowed 128 bits)
    if (r.mantissa_hi < a.mantissa_hi || (r.mantissa_hi == a.mantissa_hi && r.mantissa_lo < a.mantissa_lo)) {
        r.mantissa_lo = (r.mantissa_lo >> 1) | (r.mantissa_hi << 63);
        r.mantissa_hi = (r.mantissa_hi >> 1) | 0x8000000000000000ULL;
        r.exponent++;
    }
    return r;
}

// Subtract magnitudes: |a| - |b| (assumes |a| > |b|), signed `result_sign`.
// Post-condition: cancellation can clear any number of leading bits, so the
// difference is always passed through fpu_normalize() before returning.
static fpu_unpacked_t fpu_op_sub_mag(fpu_unpacked_t a, fpu_unpacked_t b, bool result_sign) {
    // Align exponents (sticky preserves lost bits)
    int32_t diff = a.exponent - b.exponent;
    if (diff > 0) {
        uint128_shr_sticky(&b.mantissa_hi, &b.mantissa_lo, diff);
        b.exponent = a.exponent;
    }

    fpu_unpacked_t r;
    r.sign = result_sign;
    r.exponent = a.exponent;
    uint128_sub(&r.mantissa_hi, &r.mantissa_lo, a.mantissa_hi, a.mantissa_lo, b.mantissa_hi, b.mantissa_lo);

    // Normalize result
    fpu_normalize(&r);
    return r;
}

// Compare 128-bit magnitudes: 1 if a>b, -1 if a<b, 0 if equal
static int cmp128(uint64_t a_hi, uint64_t a_lo, uint64_t b_hi, uint64_t b_lo) {
    if (a_hi > b_hi)
        return 1;
    if (a_hi < b_hi)
        return -1; // lint-ok: return-status: a three-way comparison
    if (a_lo > b_lo)
        return 1;
    if (a_lo < b_lo)
        return -1; // lint-ok: return-status: a three-way comparison
    return 0;
}

// Core add operation (handles signs)
fpu_unpacked_t fpu_op_add(fpu_state_t *fpu, fpu_unpacked_t a, fpu_unpacked_t b) {
    // Handle special cases
    bool a_nan = (a.exponent == FPU_EXP_INF && a.mantissa_hi != 0);
    bool b_nan = (b.exponent == FPU_EXP_INF && b.mantissa_hi != 0);
    if (a_nan || b_nan)
        return fpu_propagate_nan(fpu, a, b);

    bool a_inf = (a.exponent == FPU_EXP_INF && a.mantissa_hi == 0);
    bool b_inf = (b.exponent == FPU_EXP_INF && b.mantissa_hi == 0);
    if (a_inf && b_inf) {
        if (a.sign != b.sign) {
            // +inf + (-inf) = NaN (OPERR)
            fpu->fpsr |= FPEXC_OPERR;
            fpu_unpacked_t nan = {false, FPU_EXP_INF, 0xFFFFFFFFFFFFFFFFULL, 0};
            return nan;
        }
        return a; // inf + inf = inf
    }
    if (a_inf)
        return a;
    if (b_inf)
        return b;

    bool a_zero = (a.exponent == FPU_EXP_ZERO);
    bool b_zero = (b.exponent == FPU_EXP_ZERO);
    if (a_zero && b_zero) {
        // 0 + 0: IEEE 754 sign rules
        fpu_unpacked_t r = {false, FPU_EXP_ZERO, 0, 0};
        if (a.sign && b.sign)
            r.sign = true; // both negative -> negative zero
        else if (a.sign != b.sign) {
            // Different signs: +0 unless round toward -inf
            unsigned rmode = (fpu->fpcr >> 4) & 3;
            if (rmode == 2)
                r.sign = true; // round toward -inf -> -0
        }
        return r;
    }
    if (a_zero)
        return b;
    if (b_zero)
        return a;

    // Normal addition/subtraction
    if (a.sign == b.sign) {
        return fpu_op_add_mag(a, b);
    } else {
        // Different signs: subtract magnitudes
        int cmp = (a.exponent > b.exponent)   ? 1
                  : (a.exponent < b.exponent) ? -1
                                              : cmp128(a.mantissa_hi, a.mantissa_lo, b.mantissa_hi, b.mantissa_lo);
        if (cmp == 0) {
            // Equal magnitudes, different signs: result is zero
            unsigned rmode = (fpu->fpcr >> 4) & 3;
            fpu_unpacked_t r = {false, FPU_EXP_ZERO, 0, 0};
            if (rmode == 2)
                r.sign = true; // round toward -inf -> -0
            return r;
        }
        // The result takes the sign of the larger magnitude
        if (cmp > 0)
            return fpu_op_sub_mag(a, b, a.sign);
        return fpu_op_sub_mag(b, a, b.sign);
    }
}

// Subtract: a - b = a + (-b)
fpu_unpacked_t fpu_op_sub(fpu_state_t *fpu, fpu_unpacked_t a, fpu_unpacked_t b) {
    // Propagate NaN before sign negation to preserve original NaN sign
    bool a_nan = (a.exponent == FPU_EXP_INF && a.mantissa_hi != 0);
    bool b_nan = (b.exponent == FPU_EXP_INF && b.mantissa_hi != 0);
    if (a_nan || b_nan)
        return fpu_propagate_nan(fpu, a, b);
    b.sign = !b.sign;
    return fpu_op_add(fpu, a, b);
}

// Multiply
fpu_unpacked_t fpu_op_mul(fpu_state_t *fpu, fpu_unpacked_t a, fpu_unpacked_t b) {
    bool a_nan = (a.exponent == FPU_EXP_INF && a.mantissa_hi != 0);
    bool b_nan = (b.exponent == FPU_EXP_INF && b.mantissa_hi != 0);
    if (a_nan || b_nan)
        return fpu_propagate_nan(fpu, a, b);

    bool result_sign = a.sign ^ b.sign;
    bool a_inf = (a.exponent == FPU_EXP_INF);
    bool b_inf = (b.exponent == FPU_EXP_INF);
    bool a_zero = (a.exponent == FPU_EXP_ZERO);
    bool b_zero = (b.exponent == FPU_EXP_ZERO);

    if ((a_inf && b_zero) || (b_inf && a_zero)) {
        // inf * 0 = NaN (OPERR)
        fpu->fpsr |= FPEXC_OPERR;
        fpu_unpacked_t nan = {false, FPU_EXP_INF, 0xFFFFFFFFFFFFFFFFULL, 0};
        return nan;
    }
    if (a_inf || b_inf) {
        fpu_unpacked_t r = {result_sign, FPU_EXP_INF, 0, 0};
        return r;
    }
    if (a_zero || b_zero) {
        fpu_unpacked_t r = {result_sign, FPU_EXP_ZERO, 0, 0};
        return r;
    }

    // Normal multiply: 64x64 -> 128
    fpu_unpacked_t r;
    r.sign = result_sign;
    r.exponent = a.exponent + b.exponent;

    // Full 128x128 -> 256-bit product of {mantissa_hi, mantissa_lo}, as four
    // limbs w3:w2:w1:w0 (w3 most significant):
    //   HH*2^128 + (HL + LH)*2^64 + LL
    // The top 128 bits become the result; the bottom 128 fold into sticky.
    // A partial product with a zero low half is zero: skip it (every operand
    // unpacked from a register has mantissa_lo == 0).
    uint64_t hh_hi, hh_lo, hl_hi = 0, hl_lo = 0, lh_hi = 0, lh_lo = 0, ll_hi = 0, ll_lo = 0;
    uint64_mul128(a.mantissa_hi, b.mantissa_hi, &hh_hi, &hh_lo);
    if (b.mantissa_lo)
        uint64_mul128(a.mantissa_hi, b.mantissa_lo, &hl_hi, &hl_lo);
    if (a.mantissa_lo)
        uint64_mul128(a.mantissa_lo, b.mantissa_hi, &lh_hi, &lh_lo);
    if (a.mantissa_lo && b.mantissa_lo)
        uint64_mul128(a.mantissa_lo, b.mantissa_lo, &ll_hi, &ll_lo);

    uint64_t w0 = ll_lo;
    uint64_t w1 = ll_hi;
    uint64_t w2 = hh_lo;
    uint64_t w3 = hh_hi;
    // Add HL and LH (each spanning w2:w1) with carries into w3:w2.  The
    // full product is below 2^256, so w3 never overflows.
    w1 += hl_lo;
    uint128_add(&w3, &w2, w3, w2, 0, w1 < hl_lo);
    uint128_add(&w3, &w2, w3, w2, 0, hl_hi);
    w1 += lh_lo;
    uint128_add(&w3, &w2, w3, w2, 0, w1 < lh_lo);
    uint128_add(&w3, &w2, w3, w2, 0, lh_hi);

    r.mantissa_hi = w3;
    r.mantissa_lo = w2;
    if (w1 || w0)
        r.mantissa_lo |= 1; // sticky

    // Normalize and adjust exponent for implicit integer bit
    if (r.mantissa_hi == 0 && r.mantissa_lo == 0) {
        r.exponent = FPU_EXP_ZERO;
    } else {
        fpu_normalize(&r);
        r.exponent += 1; // account for double-counting of integer bit
    }

    return r;
}

// Divide: a / b, correctly rounded from the full 128-bit mantissas, with
// native `__uint128_t` divisions (see the guard at uint64_mul128).
fpu_unpacked_t fpu_op_div(fpu_state_t *fpu, fpu_unpacked_t a, fpu_unpacked_t b) {
    bool a_nan = (a.exponent == FPU_EXP_INF && a.mantissa_hi != 0);
    bool b_nan = (b.exponent == FPU_EXP_INF && b.mantissa_hi != 0);
    if (a_nan || b_nan)
        return fpu_propagate_nan(fpu, a, b);

    // Normalize unnormal operands first, so an unnormal zero is classified
    // as a zero below (0/0 is an operand error, not a quotient of 0), and
    // the long division sees J-bit-set mantissas (an unnormal divisor would
    // overflow the 64-bit quotient).  MC68881/MC68882 UM §3.5.1.
    fpu_normalize_unnormal(&a);
    fpu_normalize_unnormal(&b);

    bool result_sign = a.sign ^ b.sign;
    bool a_inf = (a.exponent == FPU_EXP_INF);
    bool b_inf = (b.exponent == FPU_EXP_INF);
    bool a_zero = (a.exponent == FPU_EXP_ZERO);
    bool b_zero = (b.exponent == FPU_EXP_ZERO);

    if (a_inf && b_inf) {
        fpu->fpsr |= FPEXC_OPERR;
        fpu_unpacked_t nan = {false, FPU_EXP_INF, 0xFFFFFFFFFFFFFFFFULL, 0};
        return nan;
    }
    if (a_zero && b_zero) {
        // 0 / 0 = NaN (OPERR)
        fpu->fpsr |= FPEXC_OPERR;
        fpu_unpacked_t nan = {false, FPU_EXP_INF, 0xFFFFFFFFFFFFFFFFULL, 0};
        return nan;
    }
    if (a_inf) {
        fpu_unpacked_t r = {result_sign, FPU_EXP_INF, 0, 0};
        return r;
    }
    if (b_zero) {
        // x / 0 = infinity (DZ exception)
        fpu->fpsr |= FPEXC_DZ;
        fpu_unpacked_t r = {result_sign, FPU_EXP_INF, 0, 0};
        return r;
    }
    if (a_zero || b_inf) {
        fpu_unpacked_t r = {result_sign, FPU_EXP_ZERO, 0, 0};
        return r;
    }

    // Long division for 64+64 quotient bits
    fpu_unpacked_t r;
    r.sign = result_sign;
    r.exponent = a.exponent - b.exponent;

    uint64_t q_hi = 0;
    uint64_t q_lo = 0;
    if (b.mantissa_lo == 0) {
        // 64-bit divisor (every register operand).  Both mantissas have the
        // J bit set, so the 128-bit quotient is floor(A * 2^63 / d) for the
        // 128-bit dividend A = hi:lo: two 128/64 divisions in base 2^64 of
        // the 192-bit numerator A << 63 = n2:n1:n0, with n2 < d so neither
        // quotient digit overflows.  The final remainder is the sticky bit.
        uint64_t d = b.mantissa_hi;
        uint64_t n2 = a.mantissa_hi >> 1;
        uint64_t n1 = (a.mantissa_hi << 63) | (a.mantissa_lo >> 1);
        uint64_t n0 = a.mantissa_lo << 63;
        __uint128_t num = ((__uint128_t)n2 << 64) | n1;
        q_hi = (uint64_t)(num / d);
        uint64_t rem = (uint64_t)(num % d);
        num = ((__uint128_t)rem << 64) | n0;
        q_lo = (uint64_t)(num / d);
        if ((uint64_t)(num % d) != 0)
            q_lo |= 1; // sticky bit for the remainder
    } else {
        // 128-bit divisor (internal callers' wide operands): the same
        // restoring division on a 128-bit partial remainder plus a carry, so
        // every divisor bit takes part and the sticky bit is exact
        __uint128_t divisor = ((__uint128_t)b.mantissa_hi << 64) | b.mantissa_lo;
        __uint128_t rem = ((__uint128_t)a.mantissa_hi << 64) | a.mantissa_lo;
        bool carry = false;
        for (int i = 127; i >= 0; i--) {
            if (carry || rem >= divisor) {
                if (i >= 64)
                    q_hi |= 1ULL << (i - 64);
                else
                    q_lo |= 1ULL << i;
                rem -= divisor;
            }
            carry = (rem >> 127) != 0;
            rem <<= 1;
        }
        // Sticky bit for remainder
        if (carry || rem != 0)
            q_lo |= 1;
    }

    r.mantissa_hi = q_hi;
    r.mantissa_lo = q_lo;

    fpu_normalize(&r);
    return r;
}

// Square root.
//
// Uses native `__uint128_t` arithmetic for the Newton-Raphson refinement
// loops below (the guard above fpu_op_div pins the compiler support).
fpu_unpacked_t fpu_op_sqrt(fpu_state_t *fpu, fpu_unpacked_t a) {
    // Handle specials
    if (a.exponent == FPU_EXP_INF && a.mantissa_hi != 0) {
        // NaN: propagate (make quiet)
        if (!(a.mantissa_hi & 0x4000000000000000ULL))
            fpu->fpsr |= FPEXC_SNAN;
        a.mantissa_hi |= 0x4000000000000000ULL;
        return a;
    }
    // Unnormal: normalize before classifying, so an unnormal zero (of either
    // sign) is a zero, not a negative operand (MC68881/MC68882 UM §3.5.1)
    fpu_normalize_unnormal(&a);
    if (a.exponent == FPU_EXP_ZERO)
        return a; // sqrt(+-0) = +-0
    if (a.sign) {
        // sqrt(negative) = NaN (OPERR)
        fpu->fpsr |= FPEXC_OPERR;
        fpu_unpacked_t nan = {false, FPU_EXP_INF, 0xFFFFFFFFFFFFFFFFULL, 0};
        return nan;
    }
    if (a.exponent == FPU_EXP_INF)
        return a; // sqrt(+inf) = +inf

    // Compute sqrt using exact integer arithmetic for IEEE 754 correct rounding.
    // For even exp: sqrt(M * 2^exp) = sqrt(M) * 2^(exp/2), where q²=S/2
    // For odd exp:  sqrt(M * 2^exp) = sqrt(2M) * 2^((exp-1)/2), where q²=S
    // S = {mantissa_hi, mantissa_lo} as 128-bit integer.
    int32_t exp = a.exponent;
    bool odd_exp = (exp & 1) != 0;
    if (odd_exp)
        exp -= 1;
    int32_t result_exp = exp / 2;

    // q = floor(sqrt(target)) by integer Newton-Raphson, where target = S
    // (odd exponent) or S/2 (even), S = {mantissa_hi, mantissa_lo} as a
    // 128-bit integer.  Pure integer arithmetic keeps the result independent
    // of the host libm.  The seed 2^ceil(bits/2) is >= sqrt(target), and from
    // above the iteration x' = (x + target/x) / 2 decreases monotonically to
    // floor(sqrt(target)); it stops at the first step that does not decrease.
    // target >= 2^126 (normalized mantissa), so q lands in [2^63, 2^64).
    __uint128_t S = ((__uint128_t)a.mantissa_hi << 64) | a.mantissa_lo;
    __uint128_t target = odd_exp ? S : (S >> 1);
    uint64_t target_hi = (uint64_t)(target >> 64);
    int target_bits = target_hi ? 128 - clz64(target_hi) : 64 - clz64((uint64_t)target);
    __uint128_t q128 = (__uint128_t)1 << ((target_bits + 1) / 2);
    for (;;) {
        __uint128_t next = (q128 + target / q128) >> 1;
        if (next >= q128)
            break;
        q128 = next;
    }
    uint64_t q = (uint64_t)q128;

    // Check if result is exact; encode remainder for correct rounding.
    // The true sqrt lies between q and q+1. The rounding "halfway" point
    // corresponds to sqrt(S) = q + 0.5, i.e. S = q² + q + 0.25.
    // Since S is always integer, this can never be exact:
    //   remainder = q   → sqrt < q+0.5 (just below halfway)
    //   remainder = q+1 → sqrt > q+0.5 (just above halfway)
    __uint128_t q_sq = q128 * q128;
    __uint128_t remainder = target - q_sq;

    fpu_unpacked_t r;
    r.sign = false;
    r.exponent = result_exp;
    r.mantissa_hi = q;
    if (remainder == 0) {
        // Exact: check for lost bit from S>>1 for even exponent
        r.mantissa_lo = (!odd_exp && (S & 1)) ? 1 : 0;
    } else if (remainder > q128) {
        // Above halfway: encode > 0.5 ULP for round-up
        r.mantissa_lo = 0xC000000000000000ULL;
    } else {
        // Below halfway (includes remainder == q): sticky bit only
        r.mantissa_lo = 1;
    }

    fpu_normalize(&r);
    return r;
}

// ============================================================================
// Arithmetic operation dispatch
// ============================================================================

// Clear per-operation exception status bits (bits 15:8), preserve accrued (bits 7:3)
// Also clear the pre-instruction exception mask since a new operation is starting.
static void fpu_clear_status(fpu_state_t *fpu) {
    fpu->fpsr &= ~0xFF00u;
    fpu->pre_exc_mask = 0;
}

// Propagate exception status bits (15:8) to accrued exception bits (7:3)
// Per MC68881/68882 manual:
// - OVFL always sets accrued OVFL and accrued INEX
// - UNFL sets accrued UNFL only when INEX2 is also set
// - INEX1/INEX2 set accrued INEX
static void fpu_update_accrued(fpu_state_t *fpu) {
    uint32_t exc = fpu->fpsr & 0xFF00u;
    if (exc & (FPEXC_BSUN | FPEXC_SNAN | FPEXC_OPERR))
        fpu->fpsr |= FPACC_IOP;
    if (exc & FPEXC_OVFL)
        fpu->fpsr |= FPACC_OVFL | FPACC_INEX;
    if ((exc & FPEXC_UNFL) && (exc & FPEXC_INEX2))
        fpu->fpsr |= FPACC_UNFL;
    if (exc & FPEXC_DZ)
        fpu->fpsr |= FPACC_DZ;
    if (exc & (FPEXC_INEX2 | FPEXC_INEX1))
        fpu->fpsr |= FPACC_INEX;
}

// The vector of the highest-priority enabled exception (MC68882UM §6.1:
// BSUN > SNAN > OPERR > OVFL > UNFL > DZ > INEX); `enabled` is non-zero
static uint32_t fpu_exc_vector(uint32_t enabled) {
    if (enabled & FPEXC_BSUN)
        return FPVEC_BSUN;
    if (enabled & FPEXC_SNAN)
        return FPVEC_SNAN;
    if (enabled & FPEXC_OPERR)
        return FPVEC_OPERR;
    if (enabled & FPEXC_OVFL)
        return FPVEC_OVFL;
    if (enabled & FPEXC_UNFL)
        return FPVEC_UNFL;
    if (enabled & FPEXC_DZ)
        return FPVEC_DZ;
    return FPVEC_INEX;
}

// Check FPSR exception status against FPCR enables; take exception if match
bool fpu_check_exceptions(cpu_t *cpu, fpu_state_t *fpu) {
    // FPCR bits 15:8 enable; FPSR bits 15:8 status — same positions
    uint32_t enabled = fpu->fpsr & fpu->fpcr & 0xFF00u;
    if (!enabled)
        return false;

    // MC68882UM §6.1.2: UNFL post-instruction exception only fires if INEX2
    // is also set. If UNFL is enabled but result is exact, UNFL status stays
    // in FPSR but no post-instruction trap occurs (deferred to pre-instruction).
    if (enabled == FPEXC_UNFL && !(fpu->fpsr & FPEXC_INEX2))
        return false;

    // Select highest-priority exception vector
    uint32_t vector = fpu_exc_vector(enabled);

    LOG(3, "fpu exception: vector=$%02X fpsr=$%08X fpcr=$%08X", vector, fpu->fpsr, fpu->fpcr);

    // Post-instruction exception: PC already points to next instruction
    exception(cpu, vector, cpu->pc, cpu_get_sr(cpu));
    return true;
}

// Pre-instruction exception check (MC68882UM §6.1.4):
// Fires before any FPU instruction (except FSAVE/FRESTORE) if FPSR & FPCR
// have matching enabled exception bits that haven't already been handled.
// On real 68882, the handler acknowledges the exception via FSAVE/BSET/FRESTORE;
// we track this with pre_exc_mask to prevent re-firing on the instruction retry.
// FPSR status bits are NOT cleared — they remain set for the retried instruction.
bool fpu_pre_instruction_check(cpu_t *cpu, fpu_state_t *fpu, bool conditional) {
    // Exclude exceptions already acknowledged (prevented from re-firing)
    uint32_t enabled = (fpu->fpsr & fpu->fpcr & 0xFF00u) & ~fpu->pre_exc_mask;
    if (!enabled)
        return false;

    // For non-conditional instructions (operational, system-control), UNFL
    // without INEX2 does not generate a pre-instruction exception — matching
    // the post-instruction UNFL+INEX2 rule. Conditional instructions (FBcc,
    // FScc, etc.) always trigger UNFL pre-instruction regardless of INEX2.
    if (!conditional && enabled == FPEXC_UNFL && !(fpu->fpsr & FPEXC_INEX2))
        return false;

    // Select highest-priority exception vector
    uint32_t vector = fpu_exc_vector(enabled);

    LOG(3, "fpu pre-instruction exception: vector=$%02X fpsr=$%08X fpcr=$%08X", vector, fpu->fpsr, fpu->fpcr);

    // Mark these exception bits as acknowledged so the retried instruction
    // after the handler's RTE won't re-trigger the same exception.
    fpu->pre_exc_mask |= enabled;

    // Pre-instruction exception: PC points to the FPU instruction itself.
    // The instruction is not executed, so it is not traced (cpu_sprint.h).
    g_trace_cancel = true;
    exception(cpu, vector, cpu->instruction_pc, cpu_get_sr(cpu));
    return true;
}

// The shared front of the FPU conditional instructions (FBcc, FScc, FDBcc,
// FTRAPcc).  In order: a pending enabled exception is taken as a
// pre-instruction exception (for a conditional, UNFL fires even without
// INEX2); FPIAR is set; the predicate is evaluated (bit 5 of the 6-bit field
// is ignored: $20-$3F act as $00-$1F, as the m68k-test conformance vectors
// pin), and a BSUN it raises with BSUN enabled replaces the operation.  Returns a negative errno
// when the instruction ends in one of those exceptions, otherwise the
// predicate's value (0 or 1).
int fpu_conditional_begin(cpu_t *cpu, fpu_state_t *fpu, unsigned cond) {
    fpu->initialized = true;
    if (fpu_pre_instruction_check(cpu, fpu, true))
        return -EINVAL;
    fpu->fpiar = cpu->instruction_pc;
    bool bsun = (cond & 0x10) && (fpu->fpsr & FPCC_NAN);
    bool cc = fpu_test_condition(fpu, cond);
    if (bsun && (fpu->fpcr & FPEXC_BSUN)) {
        // A stale BSUN bit does not re-trap: only one this predicate raised.
        fpu->fpsr |= FPACC_IOP;
        fpu_check_exceptions(cpu, fpu);
        return -EINVAL;
    }
    return cc ? 1 : 0;
}

// The 68040's single- and double-rounded opcodes (M68000PRM, the opmode
// tables of FMOVE/FSQRT/FABS/FNEG/FDIV/FADD/FMUL/FSUB): each pairs with a
// base operation and rounds "to single or double precision, regardless of
// the rounding precision selected in the floating-point control register"
// (PRM §3, FSADD/FDADD).  The rounding precision governs the exponent range
// as well as the mantissa, so forcing FPCR[PREC] around the base operation
// is the whole implementation -- unlike FSGLDIV/FSGLMUL, which round the
// mantissa to single but keep the extended exponent range and therefore
// stay hand-written.
//
// Returns false for every other opmode, leaving `op` alone.
static bool fpu_op_rounded_040(unsigned op, unsigned *base_out, unsigned *prec_out) {
    unsigned base;
    switch (op & ~0x04u) { // the double form is the single form + 4
    case 0x40:
        base = 0x00;
        break; // FSMOVE / FDMOVE
    case 0x41:
        base = 0x04;
        break; // FSSQRT / FDSQRT
    case 0x58:
        base = 0x18;
        break; // FSABS  / FDABS
    case 0x5A:
        base = 0x1A;
        break; // FSNEG  / FDNEG
    case 0x60:
        base = 0x20;
        break; // FSDIV  / FDDIV
    case 0x62:
        base = 0x22;
        break; // FSADD  / FDADD
    case 0x63:
        base = 0x23;
        break; // FSMUL  / FDMUL
    case 0x68:
        base = 0x28;
        break; // FSSUB  / FDSUB
    default:
        return false;
    }
    *base_out = base;
    *prec_out = (op & 0x04u) ? 2u : 1u; // FPCR[PREC]: 1 = single, 2 = double
    return true;
}

// FSGLDIV/FSGLMUL operand truncation: drop every mantissa bit below the
// 24th, in the extended encoding as stored.  NaNs and infinities keep their
// mantissa -- truncating a NaN's payload could turn it into an infinity.
static float80_reg_t fsgl_truncate(float80_reg_t v) {
    if (fp80_exp(v) != 0x7FFF)
        v.mantissa &= 0xFFFFFF0000000000ULL;
    return v;
}

// Execute an FPU operation with source and destination register
// The monadic transcendentals (fpu_transc.c), by opmode: each unpacks the
// source, computes, packs into FPd under FPCR and sets the condition codes
// the same way.  FSINCOS ($30-$37) writes two registers and stays a case.
typedef fpu_unpacked_t (*fpu_transc_fn)(fpu_state_t *fpu, fpu_unpacked_t src, float80_reg_t raw);
static const fpu_transc_fn FPU_TRANSC[0x20] = {
    [0x02] = fpu_op_sinh,   [0x06] = fpu_op_lognp1, [0x08] = fpu_op_etoxm1, [0x09] = fpu_op_tanh,  [0x0A] = fpu_op_atan,
    [0x0C] = fpu_op_asin,   [0x0D] = fpu_op_atanh,  [0x0E] = fpu_op_sin,    [0x0F] = fpu_op_tan,   [0x10] = fpu_op_etox,
    [0x11] = fpu_op_twotox, [0x12] = fpu_op_tentox, [0x14] = fpu_op_logn,   [0x15] = fpu_op_log10, [0x16] = fpu_op_log2,
    [0x19] = fpu_op_cosh,   [0x1C] = fpu_op_acos,   [0x1D] = fpu_op_cos,
};

static void fpu_execute_op(fpu_state_t *fpu, unsigned op, float80_reg_t src, unsigned dst) {
    fpu_unpacked_t a, b, result;

    // SNAN detection (MC68882UM §3.2.1): FPSR SNAN status bit is ALWAYS set
    // when a signaling NaN is encountered, regardless of FPCR enable bit.
    // If SNAN exception is enabled, abort the operation without storing result.
    // If not enabled, quiet the NaN and continue (except FMOVE to extended).
    // Dyadic operations also check the destination register.  Opcodes
    // (MC68882UM table 4-5): FDIV (0x20), FMOD (0x21), FADD (0x22),
    // FMUL (0x23), FSGLDIV (0x24), FREM (0x25), FSCALE (0x26),
    // FSGLMUL (0x27), FSUB (0x28), FCMP (0x38).
    // FPIAR has already been set by the caller: that is intended, an enabled
    // SNAN trap reports this instruction's address in FPIAR.
    {
        bool dyadic = (op >= 0x20 && op <= 0x28) || op == 0x38;
        bool src_snan = fp80_is_snan(src);
        bool dst_snan = dyadic && fp80_is_snan(fpu->fp[dst]);
        if (src_snan || dst_snan) {
            fpu->fpsr |= FPEXC_SNAN;
            if (fpu->fpcr & FPEXC_SNAN) {
                fpu_update_cc(fpu, src_snan ? src : fpu->fp[dst]);
                return;
            }
        }
    }

    // An unnormal source is normalized (an unnormal zero becomes a zero)
    // before any operation sees it, including the ones that read its raw
    // bits (FTST, FGETMAN, the transcendentals' compact form).  Destination
    // register operands are normalized by fpu_unpack().
    src = fp80_normalize_unnormal(src);

    if (op < 0x20 && FPU_TRANSC[op]) {
        result = FPU_TRANSC[op](fpu, fpu_unpack(src), src);
        fpu->fp[dst] = fpu_pack(fpu, result);
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;
    }

    switch (op) {
    case 0x00: // FMOVE
    {
        // NaN: detect SNaN, quieten, and pass through
        if (fp80_is_nan(src)) {
            if (fp80_is_snan(src)) {
                fpu->fpsr |= FPEXC_SNAN;
                src.mantissa |= 0x4000000000000000ULL;
            }
            fpu->fp[dst] = src;
            fpu_update_cc(fpu, fpu->fp[dst]);
            return;
        }
        // Round to FPCR-specified precision
        fpu_unpacked_t uv = fpu_unpack(src);
        fpu->fp[dst] = fpu_pack(fpu, uv);
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;
    }

    case 0x01: // FINT (round to integer per FPCR mode)
    case 0x03: // FINTRZ (round to integer toward zero)
    {
        fpu_unpacked_t uv = fpu_unpack(src);
        // NaN: detect SNaN, quieten, and pass through
        if (uv.exponent == FPU_EXP_INF && uv.mantissa_hi != 0) {
            if (!(uv.mantissa_hi & 0x4000000000000000ULL)) {
                // SNaN → QNaN: set quiet bit, raise SNAN + IOP
                src.mantissa |= 0x4000000000000000ULL;
                fpu->fpsr |= FPEXC_SNAN | FPACC_IOP;
            }
            fpu->fp[dst] = src;
            fpu_update_cc(fpu, src);
            return;
        }
        // Infinity and zero pass through unchanged
        if (uv.exponent == FPU_EXP_INF || uv.exponent == FPU_EXP_ZERO) {
            fpu->fp[dst] = src;
            fpu_update_cc(fpu, src);
            return;
        }
        // Normalize unnormal inputs (J=0 with non-zero exponent) so every
        // path below sees, and stores, a normalized value.  An unnormal with
        // an all-zero mantissa is a zero.
        if (!(uv.mantissa_hi & 0x8000000000000000ULL)) {
            fpu_normalize(&uv);
            if (uv.exponent == FPU_EXP_ZERO) {
                fpu->fp[dst] = uv.sign ? FP80_NEG_ZERO : FP80_ZERO;
                fpu_update_cc(fpu, fpu->fp[dst]);
                return;
            }
        }
        // Already an integer if exponent >= 63 (all mantissa bits are integer)
        if (uv.exponent >= 63) {
            // Store directly without precision rounding
            int32_t biased = uv.exponent + FPU_EXP_BIAS;
            fpu->fp[dst] = fp80_make(uv.sign, (uint16_t)biased, uv.mantissa_hi);
            fpu_update_cc(fpu, fpu->fp[dst]);
            return;
        }
        // If exponent < 0, |value| < 1 — result depends on rounding mode
        if (uv.exponent < 0) {
            unsigned rmode = (op == 0x03) ? 1 : ((fpu->fpcr >> 4) & 3);
            bool round_up = false;
            if (uv.mantissa_hi != 0)
                fpu->fpsr |= FPEXC_INEX2;
            switch (rmode) {
            case 0: // nearest: round up if |val| > 0.5 or exactly 0.5 with odd
                if (uv.exponent == -1 && uv.mantissa_hi > 0x8000000000000000ULL)
                    round_up = true;
                else if (uv.exponent == -1 && uv.mantissa_hi == 0x8000000000000000ULL && uv.mantissa_lo != 0)
                    round_up = true;
                // ties: round to even -> 0 (even) is correct here
                break;
            case 1:
                break; // toward zero: always 0
            case 2: // toward -inf: round up if negative
                if (uv.sign && uv.mantissa_hi != 0)
                    round_up = true;
                break;
            case 3: // toward +inf: round up if positive
                if (!uv.sign && uv.mantissa_hi != 0)
                    round_up = true;
                break;
            }
            if (round_up) {
                // Result is +-1.0 (directly, no FPCR precision rounding)
                fpu->fp[dst] = fp80_make(uv.sign, FPU_EXP_BIAS, 0x8000000000000000ULL);
            } else {
                fpu->fp[dst] = uv.sign ? FP80_NEG_ZERO : FP80_ZERO;
            }
            fpu_update_cc(fpu, fpu->fp[dst]);
            return;
        }
        // 0 <= exponent < 63: mask off fractional bits
        int frac_bits = 63 - uv.exponent; // bits to discard (1..63)
        uint64_t frac_mask = (1ULL << frac_bits) - 1;
        uint64_t frac = uv.mantissa_hi & frac_mask;
        bool has_lo = (uv.mantissa_lo != 0);
        if (frac != 0 || has_lo)
            fpu->fpsr |= FPEXC_INEX2;
        // Truncate fractional bits
        uv.mantissa_hi &= ~frac_mask;
        uv.mantissa_lo = 0;
        // Apply rounding
        unsigned rmode = (op == 0x03) ? 1 : ((fpu->fpcr >> 4) & 3);
        bool round_up = false;
        uint64_t half = 1ULL << (frac_bits - 1);
        switch (rmode) {
        case 0: // nearest (ties to even)
            if (frac > half || (frac == half && has_lo))
                round_up = true;
            else if (frac == half && !has_lo && (uv.mantissa_hi & (1ULL << frac_bits)))
                round_up = true; // tie: round to even
            break;
        case 1:
            break; // toward zero
        case 2: // toward -inf
            if (uv.sign && (frac || has_lo))
                round_up = true;
            break;
        case 3: // toward +inf
            if (!uv.sign && (frac || has_lo))
                round_up = true;
            break;
        }
        if (round_up) {
            uv.mantissa_hi += (1ULL << frac_bits);
            if (uv.mantissa_hi == 0) {
                // Carry: mantissa wrapped around
                uv.mantissa_hi = 0x8000000000000000ULL;
                uv.exponent++;
            }
        }
        // Store result directly — FINT/FINTRZ bypass FPCR precision rounding
        if (uv.mantissa_hi == 0) {
            fpu->fp[dst] = uv.sign ? FP80_NEG_ZERO : FP80_ZERO;
        } else {
            int32_t biased = uv.exponent + FPU_EXP_BIAS;
            fpu->fp[dst] = fp80_make(uv.sign, (uint16_t)biased, uv.mantissa_hi);
        }
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;
    }

    case 0x04: // FSQRT
        a = fpu_unpack(src);
        result = fpu_op_sqrt(fpu, a);
        fpu->fp[dst] = fpu_pack(fpu, result);
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;

    case 0x18: // FABS
    case 0x1A: // FNEG
    {
        // NaN: propagate with sign preserved per 68882
        if (fp80_is_nan(src)) {
            if (fp80_is_snan(src)) {
                src.mantissa |= 0x4000000000000000ULL;
                fpu->fpsr |= FPEXC_SNAN;
            }
            fpu->fp[dst] = src;
            fpu_update_cc(fpu, fpu->fp[dst]);
            return;
        }
        // Non-NaN: clear (FABS) or flip (FNEG) the sign and round to the
        // FPCR-specified precision
        fpu_unpacked_t uv = fpu_unpack(src);
        uv.sign = op == 0x18 ? false : !uv.sign;
        fpu->fp[dst] = fpu_pack(fpu, uv);
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;
    }

    case 0x1E: // FGETEXP: extract unbiased exponent as FP value
    case 0x1F: // FGETMAN: extract mantissa with exponent = 0
    {
        fpu_unpacked_t uv = fpu_unpack(src);
        if (uv.exponent == FPU_EXP_INF && uv.mantissa_hi != 0) {
            // NaN: propagate
            if (!(uv.mantissa_hi & 0x4000000000000000ULL))
                fpu->fpsr |= FPEXC_SNAN;
            uv.mantissa_hi |= 0x4000000000000000ULL;
            fpu->fp[dst] = fpu_pack(fpu, uv);
        } else if (uv.exponent == FPU_EXP_INF) {
            // Infinity: OPERR, return NaN
            fpu->fpsr |= FPEXC_OPERR;
            fpu->fp[dst] = FP80_QNAN;
        } else if (uv.exponent == FPU_EXP_ZERO) {
            // Zero: result is zero (preserve sign)
            fpu->fp[dst] = fp80_sign(src) ? FP80_NEG_ZERO : FP80_ZERO;
        } else if (op == 0x1E) {
            // FGETEXP: the unbiased exponent as an FP integer.  |exponent| is
            // below 2^15, so the conversion is exact in every FPCR precision
            // and needs no rounding pass through fpu_pack.
            fpu->fp[dst] = fpu_from_int32(uv.exponent);
        } else {
            // FGETMAN: the normalized mantissa with biased exponent 3FFF, so
            // the result lies in [1, 2); a denormal source is normalized
            // first, as the FPSP's sgetmand does.
            fpu->fp[dst] = fp80_make(fp80_sign(src), 0x3FFF, uv.mantissa_hi);
        }
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;
    }

    // Binary operations: FPd OP src -> FPd
    case 0x20: // FDIV: FPd / src
        a = fpu_unpack(fpu->fp[dst]);
        b = fpu_unpack(src);
        result = fpu_op_div(fpu, a, b);
        fpu->fp[dst] = fpu_pack(fpu, result);
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;

    case 0x21: // FMOD: FPd mod src (IEEE modulo, quotient toward zero)
    case 0x25: // FREM: FPd rem src (IEEE remainder, quotient to nearest)
    {
        a = fpu_unpack(fpu->fp[dst]);
        b = fpu_unpack(src);
        // Handle special cases
        bool a_nan = (a.exponent == FPU_EXP_INF && a.mantissa_hi != 0);
        bool b_nan = (b.exponent == FPU_EXP_INF && b.mantissa_hi != 0);
        if (a_nan || b_nan) {
            result = fpu_propagate_nan(fpu, a, b);
            fpu->fp[dst] = fpu_pack(fpu, result);
            fpu_update_cc(fpu, fpu->fp[dst]);
            return;
        }
        bool a_inf = (a.exponent == FPU_EXP_INF);
        bool b_zero = (b.exponent == FPU_EXP_ZERO);
        if (a_inf || b_zero) {
            // Inf rem x or x rem 0: OPERR, return NaN
            fpu->fpsr |= FPEXC_OPERR;
            fpu->fp[dst] = FP80_QNAN;
            fpu_update_cc(fpu, fpu->fp[dst]);
            return;
        }
        bool a_zero = (a.exponent == FPU_EXP_ZERO);
        bool b_inf = (b.exponent == FPU_EXP_INF);
        if (a_zero || b_inf) {
            // 0 rem x = 0, x rem inf = x
            fpu->fp[dst] = fpu_pack(fpu, a);
            // Set quotient to 0 with correct sign (sign of dividend XOR divisor)
            unsigned q_sign_bit = (a.sign ^ b.sign) ? 0x80u : 0;
            fpu->fpsr = (fpu->fpsr & ~0x00FF0000u) | ((uint32_t)q_sign_bit << 16);
            fpu_update_cc(fpu, fpu->fp[dst]);
            return;
        }
        // FPSP iterative shift-and-subtract algorithm for FMOD/FREM
        // Step 1: strip signs
        bool sign_x = a.sign;
        bool sign_q = a.sign ^ b.sign;
        fpu_unpacked_t R = a;
        R.sign = false;
        fpu_unpacked_t Y = b;
        Y.sign = false;

        // Step 2: L = expo(X) - expo(Y), iterate to compute Q and R
        int32_t L = R.exponent - Y.exponent;
        uint32_t Q = 0;

        if (L >= 0) {
            // Work with 128-bit integer mantissas at the same exponent
            __uint128_t r_m = ((__uint128_t)R.mantissa_hi << 64) | R.mantissa_lo;
            __uint128_t y_m = ((__uint128_t)Y.mantissa_hi << 64) | Y.mantissa_lo;

            // Step 3: iterative MOD (shift-and-subtract)
            // Track a carry bit for when r_m <<= 1 overflows 128 bits,
            // following the same approach as Motorola's FPSP (srem_mod.S).
            bool carry = false;
            for (int32_t j = L; j >= 0; j--) {
                Q <<= 1;
                // carry means real R = r_m + 2^128 > y_m, so always subtract
                if (carry || r_m >= y_m) {
                    Q++;
                    r_m -= y_m; // unsigned wrap gives correct result when carry set
                    carry = false;
                    if (r_m == 0) {
                        R.exponent = FPU_EXP_ZERO;
                        R.mantissa_hi = 0;
                        R.mantissa_lo = 0;
                        // Account for remaining j iterations (each would Q <<= 1).
                        // Cap the shift at 32 since `j` can be much larger and
                        // `uint32_t <<= 32+` is UB. After 32 shifts Q is already
                        // zero, and the 7-bit mask further down preserves that.
                        Q = (j >= 32) ? 0u : (Q << j);
                        break;
                    }
                }
                if (j > 0) {
                    carry = (r_m >> 127) != 0; // MSB set means shift will overflow
                    r_m <<= 1; // R = 2R (may truncate, carry tracks overflow)
                }
            }

            // Convert back to unpacked and normalize
            if (R.exponent != FPU_EXP_ZERO) {
                R.mantissa_hi = (uint64_t)(r_m >> 64);
                R.mantissa_lo = (uint64_t)r_m;
                R.exponent = Y.exponent;
                if (R.mantissa_hi == 0 && R.mantissa_lo == 0) {
                    R.exponent = FPU_EXP_ZERO;
                } else {
                    // Normalize
                    if (R.mantissa_hi == 0) {
                        R.mantissa_hi = R.mantissa_lo;
                        R.mantissa_lo = 0;
                        R.exponent -= 64;
                    }
                    int lz = clz64(R.mantissa_hi);
                    if (lz > 0) {
                        R.mantissa_hi = (R.mantissa_hi << lz) | (R.mantissa_lo >> (64 - lz));
                        R.mantissa_lo <<= lz;
                        R.exponent -= lz;
                    }
                }
            }
        }
        // else: L < 0 means |X| < |Y|, R = X, Q = 0

        // Step 5: FREM adjustment (round quotient to nearest)
        bool last_subtract = false;
        if (op == 0x25 && R.exponent != FPU_EXP_ZERO) {
            // Compare R with Y/2. Y/2 = Y with exponent decremented by 1.
            int cmp;
            int32_t yhalf_exp = Y.exponent - 1;
            if (R.exponent > yhalf_exp)
                cmp = 1;
            else if (R.exponent < yhalf_exp)
                cmp = -1;
            else {
                // Same exponent: compare mantissas directly
                if (R.mantissa_hi > Y.mantissa_hi)
                    cmp = 1;
                else if (R.mantissa_hi < Y.mantissa_hi)
                    cmp = -1;
                else if (R.mantissa_lo > Y.mantissa_lo)
                    cmp = 1;
                else if (R.mantissa_lo < Y.mantissa_lo)
                    cmp = -1;
                else
                    cmp = 0;
            }
            if (cmp > 0) {
                // R > Y/2: adjust
                last_subtract = true;
                Q++;
            } else if (cmp == 0 && (Q & 1)) {
                // R == Y/2 and Q is odd: round to even
                last_subtract = true;
                Q++;
            }
        }

        // Step 7: subtract |Y| if last_subtract (before sign application)
        // Following FPSP: first adjust the unsigned remainder, then apply sign.
        if (last_subtract) {
            // Y.sign stays false from step 1 — subtract unsigned |Y|.  The
            // subtraction is an internal step, so its own exception bits are
            // dropped -- but only its own: INEX1 from converting a packed
            // operand was raised before the instruction started and must
            // survive.
            uint32_t exc_before = fpu->fpsr & 0xFF00u;
            R = fpu_op_sub(fpu, R, Y);
            fpu->fpsr = (fpu->fpsr & ~0xFF00u) | exc_before;
        }

        // Step 6: apply sign of dividend (FPSP fnegx if sign_x negative)
        if (sign_x)
            R.sign = !R.sign;

        // Special: if result is zero, sign = sign of dividend
        if (R.exponent == FPU_EXP_ZERO)
            R.sign = sign_x;

        // Step 8: set quotient byte
        unsigned q_abs = Q & 0x7F;
        unsigned q_sign_val = sign_q ? 0x80u : 0;
        fpu->fpsr = (fpu->fpsr & ~0x00FF0000u) | ((uint32_t)(q_sign_val | q_abs) << 16);
        fpu->fp[dst] = fpu_pack(fpu, R);
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;
    }

    case 0x22: // FADD: FPd + src
        a = fpu_unpack(fpu->fp[dst]);
        b = fpu_unpack(src);
        result = fpu_op_add(fpu, a, b);
        fpu->fp[dst] = fpu_pack(fpu, result);
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;

    case 0x23: // FMUL: FPd * src
        a = fpu_unpack(fpu->fp[dst]);
        b = fpu_unpack(src);
        result = fpu_op_mul(fpu, a, b);
        fpu->fp[dst] = fpu_pack(fpu, result);
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;

    case 0x24: // FSGLDIV: FPd / src, result rounded to single precision
    {
        // "Both the source and destination operands are assumed to be
        // representable in the single-precision format.  If either operand
        // requires more than 24 bits of mantissa ... the extraneous mantissa
        // bits are truncated prior to the division" (M68000PRM, FSGLDIV --
        // the paragraph after it, claiming the accuracy is unaffected,
        // contradicts it; the model sides with truncation: 1 / (1 + 2^-63) is
        // exactly 1.0 there, INEX2 clear).  The truncation is of the operand
        // AS STORED, not of a normalized significand, so a denormal whose
        // bits all lie below bit 40 truncates to zero -- which is why
        // dividing by one gives infinity and multiplying by one gives an
        // exact zero.  The result then narrows in mantissa alone: the
        // exponent keeps the extended range, so an out-of-single-range
        // quotient is delivered, not clamped.
        a = fpu_unpack(fsgl_truncate(fpu->fp[dst]));
        b = fpu_unpack(fsgl_truncate(src));
        result = fpu_op_div(fpu, a, b);
        fpu->fp[dst] = fpu_pack_range(fpu, result, 24, -16383, 16383, false);
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;
    }

    case 0x26: // FSCALE: FPd * 2^(integer part of src)
    {
        a = fpu_unpack(fpu->fp[dst]);
        b = fpu_unpack(src);
        // Handle specials
        if (a.exponent == FPU_EXP_INF && a.mantissa_hi != 0) {
            // dst is NaN
            if (b.exponent == FPU_EXP_INF && b.mantissa_hi != 0) {
                result = fpu_propagate_nan(fpu, a, b);
            } else {
                if (!(a.mantissa_hi & 0x4000000000000000ULL))
                    fpu->fpsr |= FPEXC_SNAN;
                a.mantissa_hi |= 0x4000000000000000ULL;
                result = a;
            }
            fpu->fp[dst] = fpu_pack(fpu, result);
            fpu_update_cc(fpu, fpu->fp[dst]);
            return;
        }
        if (b.exponent == FPU_EXP_INF && b.mantissa_hi != 0) {
            // src is NaN (dst is not NaN)
            if (!(b.mantissa_hi & 0x4000000000000000ULL))
                fpu->fpsr |= FPEXC_SNAN;
            b.mantissa_hi |= 0x4000000000000000ULL;
            fpu->fp[dst] = fpu_pack(fpu, b);
            fpu_update_cc(fpu, fpu->fp[dst]);
            return;
        }
        if (b.exponent == FPU_EXP_INF) {
            // An infinite scale factor is an operand error whatever the
            // (non-NaN) destination: MC68881/MC68882 UM FSCALE operation
            // table; the FPSP's pscalet sends every <x>,inf pair to t_operr.
            fpu->fpsr |= FPEXC_OPERR;
            fpu->fp[dst] = FP80_QNAN;
            fpu_update_cc(fpu, fpu->fp[dst]);
            return;
        }
        if (a.exponent == FPU_EXP_ZERO || a.exponent == FPU_EXP_INF) {
            // 0 * 2^n = 0, inf * 2^n = inf
            fpu->fp[dst] = fpu_pack(fpu, a);
            fpu_update_cc(fpu, fpu->fp[dst]);
            return;
        }
        if (b.exponent == FPU_EXP_ZERO) {
            // scale by 0: no change
            fpu->fp[dst] = fpu_pack(fpu, a);
            fpu_update_cc(fpu, fpu->fp[dst]);
            return;
        }
        // |src| >= 2^14 always overflows (positive) or underflows (negative),
        // whatever the destination (MC68881/MC68882 UM FSCALE; the FPSP's
        // sscale src_out), so the exponent is forced past that end of the
        // range.  Below 2^14 the source is chopped to an integer and added.
        // Either way the exponent is clamped to +-20000: beyond that fpu_pack
        // over/underflows all the same, and the clamp keeps the sum clear of
        // the FPU_EXP_ZERO/FPU_EXP_INF sentinels (a denormal destination
        // scaled by -(2^14-1) would otherwise reach -32768).
        int32_t new_exp;
        if (b.exponent >= 14) {
            new_exp = b.sign ? -20000 : 20000;
        } else {
            int32_t scale = 0;
            if (b.exponent >= 0) {
                int32_t magnitude = (int32_t)(b.mantissa_hi >> (63 - b.exponent));
                scale = b.sign ? -magnitude : magnitude;
            }
            new_exp = a.exponent + scale;
            if (new_exp > 20000)
                new_exp = 20000;
            else if (new_exp < -20000)
                new_exp = -20000;
        }
        a.exponent = new_exp;
        fpu->fp[dst] = fpu_pack(fpu, a);
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;
    }

    case 0x27: // FSGLMUL: FPd * src, result rounded to single precision
    {
        // As FSGLDIV: operands truncated as stored to a single-precision
        // mantissa, result narrowed in mantissa alone.
        a = fpu_unpack(fsgl_truncate(fpu->fp[dst]));
        b = fpu_unpack(fsgl_truncate(src));
        result = fpu_op_mul(fpu, a, b);
        fpu->fp[dst] = fpu_pack_range(fpu, result, 24, -16383, 16383, false);
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;
    }

    case 0x28: // FSUB: FPd - src
        a = fpu_unpack(fpu->fp[dst]);
        b = fpu_unpack(src);
        result = fpu_op_sub(fpu, a, b);
        fpu->fp[dst] = fpu_pack(fpu, result);
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;

    // Comparison: FCMP sets condition codes only, no write-back
    // Does not set any exception status bits per 68882; rounding mode not applied
    case 0x38: {
        a = fpu_unpack(fpu->fp[dst]);
        b = fpu_unpack(src);
        // NaN: 68882 FCMP always sets just NAN=1 (N=Z=I=0) when unordered
        bool a_nan = (a.exponent == FPU_EXP_INF && a.mantissa_hi != 0);
        bool b_nan = (b.exponent == FPU_EXP_INF && b.mantissa_hi != 0);
        if (a_nan || b_nan) {
            uint32_t saved_exc = fpu->fpsr & 0xFF00u;
            fpu_propagate_nan(fpu, a, b);
            // Preserve only SNAN exception, restore the rest
            uint32_t snan_bit = fpu->fpsr & FPEXC_SNAN;
            fpu->fpsr = (fpu->fpsr & ~0xFF00u) | saved_exc | snan_bit;
            // Unordered: NAN=1, clear N/Z/I
            fpu->fpsr = (fpu->fpsr & ~(FPCC_N | FPCC_Z | FPCC_I | FPCC_NAN)) | FPCC_NAN;
            return;
        }
        // The condition codes come from the comparison, not from an actual
        // difference: "the infinity bit is always cleared by the FCMP
        // instruction since it is not used by any of the conditional
        // predicate equations" (M68000PRM, FCMP's operation table), and
        // equal operands set N when the DESTINATION is negative -- which is
        // how -0 vs -0, -1 vs -1 and -inf vs -inf all come out NZ.  Verified
        // against the model over the whole zero/infinity/finite matrix.
        bool equal, less;
        bool a_inf = (a.exponent == FPU_EXP_INF);
        bool b_inf = (b.exponent == FPU_EXP_INF);
        if (a_inf || b_inf) {
            // An infinity is decided by the signs alone: inf - inf would be
            // an operand error, not the "equal" the comparison means
            equal = a_inf && b_inf && a.sign == b.sign;
            less = !equal && (a_inf ? a.sign : !b.sign);
        } else {
            uint32_t saved_exc = fpu->fpsr & 0xFF00u;
            uint32_t saved_fpcr = fpu->fpcr;
            fpu->fpcr = (fpu->fpcr & ~0x00F0u); // RN, extended precision
            fpu_unpacked_t diff = fpu_op_sub(fpu, a, b);
            fpu->fpcr = saved_fpcr;
            // Restore exception status (FCMP must not modify exception bits)
            fpu->fpsr = (fpu->fpsr & ~0xFF00u) | saved_exc;
            equal = (diff.exponent == FPU_EXP_ZERO);
            less = !equal && diff.sign;
        }
        uint32_t cc = 0;
        if (equal)
            cc |= FPCC_Z;
        if (less || (equal && a.sign))
            cc |= FPCC_N;
        fpu->fpsr = (fpu->fpsr & ~(FPCC_N | FPCC_Z | FPCC_I | FPCC_NAN)) | cc;
        return;
    }

    // Test: FTST sets condition codes from source, no write-back
    case 0x3A:
        // SNaN: signal but do not quieten (no writeback)
        if (fp80_is_snan(src))
            fpu->fpsr |= FPEXC_SNAN;
        fpu_update_cc(fpu, src);
        return;

        // === FSINCOS (the other transcendentals dispatch through FPU_TRANSC) ===

    case 0x30:
    case 0x31:
    case 0x32:
    case 0x33: // FSINCOS
    case 0x34:
    case 0x35:
    case 0x36:
    case 0x37: {
        int cos_reg = op & 7;
        a = fpu_unpack(src);
        result = fpu_op_sincos(fpu, a, src, cos_reg);
        fpu->fp[dst] = fpu_pack(fpu, result);
        fpu_update_cc(fpu, fpu->fp[dst]);
        return;
    }

    default:
        // Unreachable: fpu_general_op takes the F-line exception for every
        // opmode fpu_opmode_defined rejects, before touching any state.
        LOG(1, "fpu: unimplemented op $%02X", op);
        return;
    }
}

// The 6888x opmodes fpu_execute_op implements: every defined command word
// of the 68881/68882 general set (the 68040's FSxxx/FDxxx are remapped onto
// their base opmodes first). Anything else is an undefined command word,
// which the FPU reports as an F-line pre-instruction exception
// (MC68881/MC68882UM 4.7.1.7, 6.1.11).
static bool fpu_opmode_defined(unsigned op) {
    switch (op) {
    case 0x00:
    case 0x01:
    case 0x02:
    case 0x03:
    case 0x04:
    case 0x06: // FMOVE FINT FSINH FINTRZ FSQRT FLOGNP1
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0C:
    case 0x0D:
    case 0x0E:
    case 0x0F: // FETOXM1 FTANH FATAN FASIN FATANH FSIN FTAN
    case 0x10:
    case 0x11:
    case 0x12:
    case 0x14:
    case 0x15:
    case 0x16: // FETOX FTWOTOX FTENTOX FLOGN FLOG10 FLOG2
    case 0x18:
    case 0x19:
    case 0x1A:
    case 0x1C:
    case 0x1D:
    case 0x1E:
    case 0x1F: // FABS FCOSH FNEG FACOS FCOS FGETEXP FGETMAN
    case 0x20:
    case 0x21:
    case 0x22:
    case 0x23:
    case 0x24:
    case 0x25:
    case 0x26:
    case 0x27:
    case 0x28: // FDIV..FSUB
    case 0x30:
    case 0x31:
    case 0x32:
    case 0x33:
    case 0x34:
    case 0x35:
    case 0x36:
    case 0x37: // FSINCOS
    case 0x38:
    case 0x3A: // FCMP FTST
        return true;
    default:
        return false;
    }
}

// Run one operation with the rounding precision an opcode forces, if any:
// `prec` is 0 for "whatever FPCR says" and otherwise an FPCR[PREC] value.
static void fpu_execute_op_prec(fpu_state_t *fpu, unsigned op, float80_reg_t src, unsigned dst, unsigned prec) {
    if (prec == 0) {
        fpu_execute_op(fpu, op, src, dst);
        return;
    }
    uint32_t saved_fpcr = fpu->fpcr;
    fpu->fpcr = (fpu->fpcr & ~0x00C0u) | ((prec & 3u) << 6);
    fpu_execute_op(fpu, op, src, dst);
    fpu->fpcr = saved_fpcr;
}

// ============================================================================
// General FPU operation dispatcher (type=0)
// ============================================================================

void fpu_general_op(cpu_t *cpu, fpu_state_t *fpu, uint16_t opcode, uint16_t ext_word) {
    LOG(4, "fpu op PC=%08X opcode=%04X ext=%04X", cpu->instruction_pc, opcode, ext_word);

    // Mark FPU as initialized (for FSAVE idle vs null frame)
    fpu->initialized = true;

    // Decode the top 3 bits of the extension word
    unsigned top3 = (ext_word >> 13) & 7;

    // Pre-instruction exception check (MC68882UM §6.1.4):
    // Fires before any FPU instruction except FSAVE/FRESTORE (handled in
    // cpu_ops.h). Uses pre_exc_mask to avoid re-firing after handler acks.
    if (fpu_pre_instruction_check(cpu, fpu, false))
        return;

    unsigned src_spec = (ext_word >> 10) & 7;
    unsigned dst_reg = (ext_word >> 7) & 7;
    unsigned op = ext_word & 0x7F;

    // FSxxx/FDxxx are 68040 additions; on the 68881/68882 those opmodes are
    // not defined and take the F-line exception below.
    // FMOVECR (top3 = 2, source specifier 7) keeps its 7-bit ROM offset.
    bool arith = top3 == 0 || (top3 == 2 && src_spec != 7);
    unsigned op_prec = 0;
    if (CPU_IS_68040(cpu) && arith) {
        unsigned base;
        if (fpu_op_rounded_040(op, &base, &op_prec))
            op = base;
    }

    // An undefined command word -- an opmode outside the defined set, or the
    // unused class 001 -- is an F-line pre-instruction exception: nothing
    // (FPIAR, the status byte, the operand) is touched.
    if ((arith && !fpu_opmode_defined(op)) || top3 == 1) {
        f_trap(cpu, opcode);
        return;
    }

    // Update FPIAR for exception-generating operations (top3 < 4)
    // FMOVEM (top3 4-7) and FSAVE/FRESTORE do not update FPIAR
    if (top3 < 4)
        fpu->fpiar = cpu->instruction_pc;

    // Clear per-operation exception status bits (MC68882UM §3.3.1):
    // exception status byte is cleared before each arithmetic/data instruction.
    // System control instructions (FMOVEM control regs, top3=4/5) and
    // FMOVEM data registers (top3=6/7) do NOT clear the exception status.
    if (top3 < 4)
        fpu_clear_status(fpu);

    switch (top3) {
    case 0: // 000: FPn->FPn operation (register to register)
    {
        float80_reg_t src_val = fpu->fp[src_spec];
        fpu_execute_op_prec(fpu, op, src_val, dst_reg, op_prec);
        break;
    }

    case 2: // 010: EA->FPn operation (memory source) OR FMOVECR
    {
        // FMOVECR: ext_word bits [15:10] = 010111
        if (src_spec == 7) {
            // FMOVECR: load ROM constant, apply FPCR rounding
            fpu_unpacked_t val = fpu_rom_constant(op);
            fpu->fp[dst_reg] = fpu_pack(fpu, val);
            fpu_update_cc(fpu, fpu->fp[dst_reg]);
            // Transcendental and large-power constants are inexact in extended
            if (op == 0x00 || (op >= 0x0B && op <= 0x0E) || op == 0x30 || op == 0x31 || op >= 0x38)
                fpu->fpsr |= FPEXC_INEX2;
        } else {
            // An direct (mode 1) is never valid for FPU data operations
            unsigned ea_mode = (opcode >> 3) & 7;
            if (ea_mode == 1) {
                cpu->pc = cpu->instruction_pc + 2;
                f_trap(cpu, opcode);
                return;
            }
            // Multi-word formats (extended/packed/double) with Dn:
            // the 68882 protocol can't transfer >4 bytes from Dn, so trap
            if ((src_spec == 2 || src_spec == 3 || src_spec == 5 || src_spec == 7) && ea_mode == 0) {
                cpu->pc = cpu->instruction_pc + 2;
                f_trap(cpu, opcode);
                return;
            }
            float80_reg_t src_val = fpu_load_ea(cpu, opcode, src_spec);
            // A faulted operand read stops the instruction here: the retry
            // computes from the real operand, and must find FPn unchanged.
            if (__builtin_expect(g_bus_error_pending, 0))
                return;
            fpu_execute_op_prec(fpu, op, src_val, dst_reg, op_prec);
        }
        break;
    }

    case 3: // 011: FMOVE FPn->EA (register to memory)
    {
        unsigned format = src_spec;
        unsigned src_fpn = dst_reg;
        // An direct (mode 1) is never valid for FPU store operations
        unsigned ea_mode_w = (opcode >> 3) & 7;
        if (ea_mode_w == 1) {
            cpu->pc = cpu->instruction_pc + 2;
            f_trap(cpu, opcode);
            return;
        }
        // Multi-word formats with Dn: can't transfer >4 bytes, so trap
        if ((format == 2 || format == 3 || format == 5 || format == 7) && ea_mode_w == 0) {
            cpu->pc = cpu->instruction_pc + 2;
            f_trap(cpu, opcode);
            return;
        }
        if (format == 3 || format == 7) {
            // Packed decimal: extract k-factor and write 12-byte BCD
            int k_factor;
            if (format == 3) {
                // Static k-factor from ext_word bits 6:0 (signed 7-bit)
                int raw = ext_word & 0x7F;
                k_factor = (raw & 0x40) ? (raw | ~0x7F) : raw;
            } else {
                // Dynamic k-factor from Dn (register in ext_word bits 6:4)
                unsigned dn = (ext_word >> 4) & 7;
                int raw = cpu->d[dn] & 0x7F;
                k_factor = (raw & 0x40) ? (raw | ~0x7F) : raw;
            }
            unsigned ea_mode = (opcode >> 3) & 7;
            unsigned ea_reg = opcode & 7;
            uint32_t w0, w1, w2;
            fpu_to_packed(fpu, fpu->fp[src_fpn], k_factor, &w0, &w1, &w2);
            uint32_t an = cpu->a[ea_reg];
            uint32_t ea = calculate_ea(cpu, 12, ea_mode, ea_reg, true);
            fpu_store_96(ea, w0, w1, w2);
            fpu_ea_fault_rollback(cpu, ea_mode, ea_reg, an);
        } else {
            fpu_store_ea(cpu, fpu, opcode, fpu->fp[src_fpn], format);
        }
        break;
    }

    case 4: // 100: FMOVEM control registers (EA -> CR)
    case 5: // 101: FMOVEM control registers (CR -> EA)
        if (!fpu_movem_control(cpu, fpu, opcode, ext_word)) {
            // Invalid encoding (e.g. multi-register with Dn) → F-line exception
            f_trap(cpu, opcode); // a pending fetch fault on ext_word wins (f_trap)
            return;
        }
        // FMOVEM does not update FPIAR or accrued exception bits
        return;

    case 6: // 110: FMOVEM data registers
    case 7: // 111: FMOVEM data registers
        if (!fpu_movem_data(cpu, fpu, opcode, ext_word)) {
            // Invalid EA mode for FMOVEM data → F-line exception
            f_trap(cpu, opcode); // a pending fetch fault on ext_word wins (f_trap)
            return;
        }
        // FMOVEM does not update FPIAR or accrued exception bits
        return;
    }

    // Propagate exception status to accrued exception bits
    fpu_update_accrued(fpu);

    // Post-instruction exception check: only FMOVE to memory (top3=3) fires
    // post-instruction exceptions. Arithmetic/register operations (top3=0-2)
    // defer exceptions to pre-instruction check of the NEXT FPU instruction.
    if (top3 == 3)
        fpu_check_exceptions(cpu, fpu);
}

// ============================================================================
// The machine.cpu.fpu inspector and the debugger's view of the registers
// ============================================================================
//
// instance_data on the fpu node is the fpu_state_t* itself; lifetime
// is tied to cpu_init / cpu_delete (the parent cpu owns the fpu).

static fpu_state_t *fpu_from(struct object *self) {
    return (fpu_state_t *)object_data(self);
}

// FP0..FP7: 80-bit extended precision. Expose the raw register bytes
// as VK_BYTES (10 bytes) so the formatter can hex-dump it and tests
// can compare bit-for-bit. Conversion to a host double is lossy and
// belongs in a future helper; this keeps the raw payload visible.
static DEF_GETTER(attr_fpu_fpN) {
    fpu_state_t *fpu = fpu_from(self);
    if (!fpu)
        return val_err("fpu not present");
    int n = (int)(uintptr_t)m->attr.user_data;
    if (n < 0 || n > 7)
        return val_err("invalid fp register index %d", n);
    return val_bytes(&fpu->fp[n], sizeof(fpu->fp[n]));
}

#define FP_REG(idx)                                                                                                    \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = "fp" #idx,                                                                            \
        .doc = "Floating-point data register FP" #idx " — 80-bit extended precision, as raw bytes", .attr = {          \
            .type = VK_BYTES,                                                                                          \
            .get = attr_fpu_fpN,                                                                                       \
            .set = NULL,                                                                                               \
            .user_data = (const void *)(uintptr_t)idx                                                                  \
        }                                                                                                              \
    }

static const member_t fpu_members[] = {
    FP_REG(0),
    FP_REG(1),
    FP_REG(2),
    FP_REG(3),
    FP_REG(4),
    FP_REG(5),
    FP_REG(6),
    FP_REG(7),
    {.kind = MK_ATTR,
         .name = "fpcr",
         .flags = M_CAT_ADVANCED,
         .doc = "Floating-point control register: rounding mode, rounding precision, and the exception enables",
         .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(fpu_state_t, fpcr), .set = NULL}                                                                                                                   },
    {.kind = MK_ATTR,
         .name = "fpsr",
         .flags = M_CAT_ADVANCED,
         .doc = "Floating-point status register: condition codes, quotient byte, and the accrued/current exception bytes",
         .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(fpu_state_t, fpsr), .set = NULL}                                                                                                                   },
    {.kind = MK_ATTR,
         .name = "fpiar",
         .flags = M_CAT_ADVANCED,
         .doc =
         "Address of the last floating-point instruction that could take an exception — where a trap handler resumes",   .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(fpu_state_t, fpiar), .set = NULL}},
};

const class_desc_t fpu_class = {
    .name = "fpu",
    .doc = "The 68881/68882 floating-point unit registers",
    .members = fpu_members,
    .n_members = GS_ARRAY_LEN(fpu_members),
};

// Side-effect-free conversion of an 80-bit extended-precision register to
// a host double for display: the FPU's own fpu_to_double (which normalizes
// unnormals and rounds), run on a zeroed scratch state so it rounds to
// nearest whatever the live FPCR says, and the inexact / SNaN bits it sets
// land in the scratch FPSR, not the observed one.
static double fp80_to_display_double(float80_reg_t f) {
    fpu_state_t scratch = {0};
    uint64_t bits = fpu_to_double(&scratch, f);
    double result;
    memcpy(&result, &bits, sizeof(result));
    return result;
}

// The 68881/68882/68040 register file for debug.frame: fp0-fp7 as the raw
// 80-bit value in hex plus a decimal rendering, and FPCR/FPSR/FPIAR.
bool fpu_debug_registers(const fpu_state_t *fpu, struct value_map_builder *fb) {
    value_t *fps = NULL;
    size_t n_fps = 0, cap_fps = 0;
    char hexbuf[24];
    char valbuf[40];
    for (int i = 0; i < 8; i++) {
        value_map_builder_t *fpb = val_map_new();
        // 4 hex digits of exponent (with sign bit) + underscore + 16 hex
        // digits of mantissa. Underscore makes scanning easier.
        snprintf(hexbuf, sizeof(hexbuf), "%04X_%016llX", fpu->fp[i].exponent, (unsigned long long)fpu->fp[i].mantissa);
        val_map_put(fpb, "hex", val_str(hexbuf));
        // Decimal display — handle special values explicitly and keep the
        // value a string (Inf/NaN aren't legal JSON numbers).
        uint16_t e = fp80_exp(fpu->fp[i]);
        int sign = fp80_sign(fpu->fp[i]);
        if (e == 0 && fpu->fp[i].mantissa == 0)
            snprintf(valbuf, sizeof(valbuf), sign ? "-0" : "0");
        else if (e == 0x7FFF)
            snprintf(valbuf, sizeof(valbuf), "%s",
                     (fpu->fp[i].mantissa == 0 || (fpu->fp[i].mantissa & ~(1ULL << 63)) == 0) ? (sign ? "-Inf" : "Inf")
                                                                                              : "NaN");
        else
            snprintf(valbuf, sizeof(valbuf), "%.17g", fp80_to_display_double(fpu->fp[i]));
        val_map_put(fpb, "val", val_str(valbuf));
        val_list_push(&fps, &n_fps, &cap_fps, val_map_finish(fpb));
    }
    val_map_put(fb, "fp", val_list(fps, n_fps));
    val_map_put(fb, "fpcr", val_int((int64_t)fpu->fpcr));
    val_map_put(fb, "fpsr", val_int((int64_t)fpu->fpsr));
    val_map_put(fb, "fpiar", val_int((int64_t)fpu->fpiar));
    return true;
}
