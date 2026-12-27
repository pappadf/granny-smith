// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc_fpu.c
// PPC (MPC601/MPC604/MPC750) floating-point bodies: the FPR file's load/store format
// conversions, compares, the FPSCR-instruction semantics, and the arithmetic
// surface — thin wrappers over the integer-only kernel in ppc_softfp.c (values,
// rounding, and every status bit computed in integer code; see ppc_softfp.h for
// the determinism rationale) — and the `machine.cpu.fpu` node over the FPR file
// and FPSCR.
//
// Determinism rule: NaN bit patterns never pass through host floating-point
// arithmetic — WASM does not guarantee NaN payload/sign propagation, and
// checkpoints must be byte-identical across hosts.  The single<->double
// conversions below therefore handle NaN in integer code and use host
// conversion (exact or correctly-rounded IEEE, deterministic on both hosts)
// only for numeric values.

#include "ppc_ops.h"

#include "ppc_softfp.h"

#include "object.h"
#include "value.h"

#include <string.h>

// === single <-> double conversion ==========================================

// lfs/lfsx: 32-bit single to the FPR's double format.  Numeric values
// convert exactly (float→double is lossless); NaN payloads are widened in
// integer code (top 23 fraction bits become the top of the 52-bit field).
uint64_t ppc_f32_to_f64(uint32_t s) {
    uint32_t exp = (s >> 23) & 0xFFu;
    uint64_t sign = (uint64_t)(s >> 31) << 63;
    if (exp == 0xFFu) { // inf / NaN: rebuild the pattern bitwise
        return sign | 0x7FF0000000000000ull | ((uint64_t)(s & 0x7FFFFFu) << 29);
    }
    float f;
    double d;
    memcpy(&f, &s, 4);
    d = (double)f; // exact for every finite single incl. denormals
    uint64_t bits;
    memcpy(&bits, &d, 8);
    return bits;
}

// stfs/stfsu/stfsx/stfsux: the 601UM §3.5.10.1 store conversion, verbatim.
// This is NOT a rounding conversion and must not be written as one (the
// host (float) cast rounds to nearest, which is wrong at the last bit for
// any value the single format cannot hold exactly — powerpc-test's
// stfsx/stfsux vectors are what caught it).  The manual's algorithm:
//
//   no denormalization (frS[1-11] > 896, or the value is +-0):
//       WORD[0-1] <- frS[0-1];  WORD[2-31] <- frS[5-34]
//   denormalization (874 <= frS[1-11] <= 896):
//       shift the significand right until the exponent reaches -126, then
//       WORD[0] <- sign;  WORD[1-8] <- 0;  WORD[9-31] <- frac[1-23]
//
// The first case is a pure bit extraction, which is also why inf and NaN
// need no special case: exponent 2047 > 896, so the pattern and the top 23
// payload bits carry across unchanged.  The store raises no exceptions
// (§2.5.5), so no FPSCR argument.
uint32_t ppc_f64_to_f32_store(uint64_t d) {
    uint32_t expfield = (uint32_t)(d >> 52) & 0x7FFu;

    if (expfield > 896u || (d & 0x7FFFFFFFFFFFFFFFull) == 0)
        return (uint32_t)((d >> 32) & 0xC0000000u) | (uint32_t)((d >> 29) & 0x3FFFFFFFu);

    // Denormalize: frac carries the hidden bit at 52, and each step of the
    // manual's loop is one right shift.  Below the 874 floor the manual
    // specifies nothing; shifting out is the natural continuation and
    // lands on a signed zero, which is the value the single format has.
    uint64_t frac = (1ull << 52) | (d & 0x000FFFFFFFFFFFFFull);
    int32_t exp = (int32_t)expfield - 1023;
    uint32_t shift = (exp < -126) ? (uint32_t)(-126 - exp) : 0u;
    frac = (shift > 52u) ? 0u : (frac >> shift);

    return (uint32_t)((d >> 32) & 0x80000000u) | (uint32_t)((frac >> 29) & 0x007FFFFFu);
}

// === FP compares ============================================================

// Classify a double bit pattern for compare purposes without host FP.
static inline bool f64_is_nan(uint64_t d) {
    return ((d >> 52) & 0x7FFu) == 0x7FFu && (d & 0xFFFFFFFFFFFFFull) != 0;
}

static inline bool f64_is_snan(uint64_t d) {
    return f64_is_nan(d) && !(d & 0x0008000000000000ull); // quiet bit clear
}

// Map an IEEE double's bit pattern onto a signed key that orders the same
// way the values do: a positive pattern is already magnitude-ordered, and a
// negative one mirrors below zero.  Both operands are non-NaN here, and
// zeroes arrive normalized, so |x| never exceeds INT64_MAX.
static int64_t f64_order_key(uint64_t x) {
    return (x >> 63) ? -(int64_t)(x & 0x7FFFFFFFFFFFFFFFull) : (int64_t)x;
}

static int f64_compare(uint64_t a, uint64_t b) {
    // Normalize both zeroes to +0 so -0 == +0.
    if ((a & 0x7FFFFFFFFFFFFFFFull) == 0)
        a = 0;
    if ((b & 0x7FFFFFFFFFFFFFFFull) == 0)
        b = 0;
    int64_t ka = f64_order_key(a), kb = f64_order_key(b);
    return (ka < kb) ? -1 : (ka > kb) ? 1 : 0;
}

// Enabled-exception delivery (601UM §5.4.7): FEX & MSR[FE0|FE1] takes the
// program exception PRECISELY — SRR0 = the causing instruction, SRR1 bit
// 11 set (the 601 ORs FE0/FE1; either bit means precise mode).  Called
// after every FPSCR-updating instruction completes its register effects.
void ppc_fp_trap_check(ppc_t *p) {
    if ((p->fpscr & PPC_FPSCR_FEX) && (p->msr & (PPC_MSR_FE0 | PPC_MSR_FE1)))
        ppc_exception(p, PPC_VEC_PROGRAM, PPC_SRR1_PROG_FPENABLED, p->instruction_pc);
}

// The tail every FPSCR-updating arithmetic instruction shares: frD written
// unless the kernel suppressed the result, CR1 for the record form, then
// the enabled-exception check.
static void ppc_fp_finish(ppc_t *p, uint32_t iw, int wrote, uint64_t frt) {
    if (wrote)
        p->fpr[PPC_RT(iw)] = frt;
    if (PPC_RC(iw))
        ppc_set_cr_field(p, 1, p->fpscr >> 28);
    ppc_fp_trap_check(p);
}

// The A-form arithmetic surface: kernel call + writeback + CR1 + trap.
void ppc_fp_arith(ppc_t *p, uint32_t iw, int op, bool single) {
    uint64_t frt;
    int wrote = ppc_sf_arith((ppc_sf_op_t)op, p->fpr[PPC_RA(iw)], p->fpr[PPC_RB(iw)], p->fpr[PPC_FRC(iw)], single,
                             &p->fpscr, &frt);
    ppc_fp_finish(p, iw, wrote, frt);
}

void ppc_do_frsp(ppc_t *p, uint32_t iw) {
    uint64_t frt;
    int wrote = ppc_sf_frsp(p->fpr[PPC_RB(iw)], &p->fpscr, &frt);
    ppc_fp_finish(p, iw, wrote, frt);
}

// === The 604 optional-FP group (PEM fselx/fresx/frsqrtex pages) =============

// fsel: frD = (frA >= 0.0) ? frC : frB — the compare ignores the sign of
// zero, and a NaN frA selects frB.  No FPSCR effects at all.
void ppc_do_fsel(ppc_t *p, uint32_t iw) {
    uint64_t a = p->fpr[PPC_RA(iw)];
    bool ge_zero = !f64_is_nan(a) && (!(a >> 63) || (a & 0x7FFFFFFFFFFFFFFFull) == 0);
    p->fpr[PPC_RT(iw)] = ge_zero ? p->fpr[PPC_FRC(iw)] : p->fpr[PPC_RB(iw)];
    if (PPC_RC(iw))
        ppc_set_cr_field(p, 1, p->fpscr >> 28);
}

void ppc_do_fres(ppc_t *p, uint32_t iw) {
    uint64_t frt;
    int wrote = ppc_sf_fres(p->fpr[PPC_RB(iw)], &p->fpscr, &frt);
    ppc_fp_finish(p, iw, wrote, frt);
}

void ppc_do_frsqrte(ppc_t *p, uint32_t iw) {
    uint64_t frt;
    int wrote = ppc_sf_frsqrte(p->fpr[PPC_RB(iw)], &p->fpscr, &frt);
    ppc_fp_finish(p, iw, wrote, frt);
}

void ppc_do_fctiw(ppc_t *p, uint32_t iw, bool round_to_zero) {
    uint64_t frt;
    int wrote = ppc_sf_fctiw(p->fpr[PPC_RB(iw)], round_to_zero, &p->fpscr, &frt);
    ppc_fp_finish(p, iw, wrote, frt);
}

// fcmpu/fcmpo shared body (601UM folios 10-61/10-62): SNaN raises VXSNAN
// always, plus VXVC for the ordered compare only when VE=0; a QNaN with
// no SNaN raises VXVC for the ordered compare unconditionally.  FPCC is
// set to reflect the (un)ordered outcome in every case; FR/FI/C are
// untouched.
void ppc_fcmp(ppc_t *p, uint32_t iw, bool ordered) {
    uint64_t a = p->fpr[PPC_RA(iw)], b = p->fpr[PPC_RB(iw)];
    uint32_t f = p->fpscr;
    uint32_t c;
    if (f64_is_nan(a) || f64_is_nan(b)) {
        c = 1u; // unordered (FU)
        if (f64_is_snan(a) || f64_is_snan(b)) {
            uint32_t vx = PPC_FPSCR_VXSNAN;
            if (ordered && !(f & PPC_FPSCR_VE))
                vx |= PPC_FPSCR_VXVC;
            f = ppc_fpscr_raise(f, vx);
        } else if (ordered) {
            f = ppc_fpscr_raise(f, PPC_FPSCR_VXVC);
        }
    } else {
        int cmp = f64_compare(a, b);
        c = (cmp < 0) ? 8u : (cmp > 0) ? 4u : 2u;
    }
    p->fpscr = ppc_fpscr_derive((f & ~PPC_FPSCR_FPCC) | (c << 12));
    ppc_set_cr_field(p, PPC_CRFD(iw), c);
    ppc_fp_trap_check(p);
}

// mcrfs (601UM folio 10-120): copy FPSCR field crfS to CR crfD, then
// clear the EXCEPTION bits that were copied — and only those (field 3
// carries VXVC beside FR/FI/C, which are not exception bits; FEX/VX are
// derived and re-derived after the clear).
void ppc_do_mcrfs(ppc_t *p, uint32_t iw) {
    static const uint32_t clear_mask[8] = {
        PPC_FPSCR_FX | PPC_FPSCR_OX, // field 0 (FEX/VX re-derive)
        PPC_FPSCR_UX | PPC_FPSCR_ZX | PPC_FPSCR_XX | PPC_FPSCR_VXSNAN, // 1
        PPC_FPSCR_VXISI | PPC_FPSCR_VXIDI | PPC_FPSCR_VXZDZ | PPC_FPSCR_VXIMZ, // 2
        PPC_FPSCR_VXVC, // 3 (FR/FI/C copied, not cleared)
        0, // 4: FPCC
        PPC_FPSCR_VXSOFT | PPC_FPSCR_VXSQRT | PPC_FPSCR_VXCVI, // 5
        0, // 6: enables
        0, // 7: NI/RN
    };
    uint32_t crfs = PPC_CRFS(iw);
    uint32_t field = (p->fpscr >> (28 - 4 * crfs)) & 0xFu;
    ppc_set_cr_field(p, PPC_CRFD(iw), field);
    p->fpscr = ppc_fpscr_derive(p->fpscr & ~clear_mask[crfs]);
}

// mtfsf / mtfsfi (601UM folios 10-133/10-134): FX and OX come verbatim
// from the source (the 0->1 transition rule does NOT apply); FEX and VX
// are never writable and re-derive.  mtfsb0/mtfsb1 (folios 10-131/132):
// bits 1 and 2 cannot be explicitly written.
void ppc_do_mtfsf(ppc_t *p, uint32_t iw) {
    uint32_t m = ppc_crm_mask((iw >> 17) & 0xFFu) & ~ppc_fpscr_nowrite(p);
    p->fpscr = ppc_fpscr_derive(((uint32_t)p->fpr[PPC_RB(iw)] & m) | (p->fpscr & ~m));
    if (PPC_RC(iw))
        ppc_set_cr_field(p, 1, p->fpscr >> 28);
    ppc_fp_trap_check(p);
}

void ppc_do_mtfsfi(ppc_t *p, uint32_t iw) {
    uint32_t sh = 28 - 4 * PPC_CRFD(iw);
    uint32_t m = (0xFu << sh) & ~ppc_fpscr_nowrite(p);
    p->fpscr = ppc_fpscr_derive(((((iw >> 12) & 0xFu) << sh) & m) | (p->fpscr & ~m));
    if (PPC_RC(iw))
        ppc_set_cr_field(p, 1, p->fpscr >> 28);
    ppc_fp_trap_check(p);
}

// mtfsb1 of an exception condition bit also sets FX: Table 2-1 bit 0 says
// "every floating-point instruction implicitly sets FPSCR[FX] if that
// instruction causes any of the floating-point exception bits to transition
// from 0 to 1", and mtfsb1 is not carved out of it.  (Folio 10-132's "other
// registers altered" line names only FPSCR[crbD], but that list also omits
// the derived VX, so it reads as a summary rather than an exhaustive action
// list — unlike §5.4.7.4.1, which IS one and does override the same table
// for FR/FI on disabled overflow.)
//
// The transition rule is what makes this conditional: ppc_fpscr_raise sets
// FX only when the bit was previously 0.  And on the 601, VXSOFT and VXSQRT
// are not implemented at all (ppc_fpscr_nowrite), so mtfsb1 of either is a
// no-op there and sets nothing — FX included.
void ppc_do_mtfsb(ppc_t *p, uint32_t iw, bool set) {
    uint32_t bit = 0x80000000u >> PPC_RT(iw);
    if (!(bit & ppc_fpscr_nowrite(p))) {
        if (!set)
            p->fpscr &= ~bit;
        else if (bit & PPC_FPSCR_EXCEPTIONS)
            p->fpscr = ppc_fpscr_raise(p->fpscr, bit);
        else
            p->fpscr |= bit;
    }
    p->fpscr = ppc_fpscr_derive(p->fpscr);
    if (PPC_RC(iw))
        ppc_set_cr_field(p, 1, p->fpscr >> 28);
    ppc_fp_trap_check(p);
}

// An FPSCR poke (machine.cpu.fpscr, machine.cpu.fpu.fpscr): the bits the
// model has no storage for stay clear and FEX/VX are re-derived, so the
// trap check never trusts a summary inconsistent with its conditions.
void ppc_poke_fpscr(ppc_t *p, uint32_t v) {
    p->fpscr = ppc_fpscr_derive(v & ~(ppc_fpscr_nowrite(p) & ~PPC_FPSCR_UNWRITABLE));
}

// === machine.cpu.fpu — the FPR file and FPSCR ===============================
// Registered alongside the arithmetic datapath; its existence is
// also what flips the capability probe's `fpu` bit for the PDM machines.

static DEF_GETTER(attr_fpr_get) {
    ppc_t *p = (ppc_t *)object_data(self);
    if (!p)
        return val_err("cpu not initialised");
    if (p->reset_pending)
        ppc_reset(p); // a machine not yet run shows the registers it will start with
    int idx = (int)(uintptr_t)m->attr.user_data;
    value_t v = (idx == 32) ? val_uint(4, p->fpscr) : val_uint(8, p->fpr[idx]);
    v.flags |= VFLAG_HEX;
    return v;
}

static DEF_SETTER(attr_fpr_set) {
    ppc_t *p = (ppc_t *)object_data(self);
    if (!p)
        return val_err("cpu not initialised");
    if (p->reset_pending)
        ppc_reset(p); // a write to a machine not yet run: take its reset first
    int idx = (int)(uintptr_t)m->attr.user_data;
    if (idx == 32)
        ppc_poke_fpscr(p, (uint32_t)in.u); // FEX/VX stay derived
    else
        p->fpr[idx] = in.u;
    return val_none();
}

#define PPC_FPR_ATTR(name_, id_, doc_)                                                                                 \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = name_, .doc = doc_, .attr = {                                                         \
            .type = VK_UINT,                                                                                           \
            .presentation_flags = VFLAG_HEX,                                                                           \
            .get = attr_fpr_get,                                                                                       \
            .set = attr_fpr_set,                                                                                       \
            .user_data = (const void *)(uintptr_t)(id_)                                                                \
        }                                                                                                              \
    }
#define PPC_FPR(N) PPC_FPR_ATTR("fpr" #N, (N), "Floating-point register fpr" #N " — the raw 64-bit double")

// clang-format off
static const member_t ppc_fpu_members[] = {
    PPC_FPR_ATTR("fpscr", 32, "Floating-point status and control register, as the FPU node sees it"),
    PPC_FPR(0),  PPC_FPR(1),  PPC_FPR(2),  PPC_FPR(3),  PPC_FPR(4),  PPC_FPR(5),  PPC_FPR(6),  PPC_FPR(7),
    PPC_FPR(8),  PPC_FPR(9),  PPC_FPR(10), PPC_FPR(11), PPC_FPR(12), PPC_FPR(13), PPC_FPR(14), PPC_FPR(15),
    PPC_FPR(16), PPC_FPR(17), PPC_FPR(18), PPC_FPR(19), PPC_FPR(20), PPC_FPR(21), PPC_FPR(22), PPC_FPR(23),
    PPC_FPR(24), PPC_FPR(25), PPC_FPR(26), PPC_FPR(27), PPC_FPR(28), PPC_FPR(29), PPC_FPR(30), PPC_FPR(31),
};
// clang-format on

const class_desc_t ppc_fpu_class = {
    .name = "ppc_fpu",
    .doc = "The PowerPC floating-point registers and FPSCR",
    .members = ppc_fpu_members,
    .n_members = sizeof(ppc_fpu_members) / sizeof(ppc_fpu_members[0]),
};
