// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc_run.c
// The PPC (MPC601/MPC604/MPC750) interpreter: instantiates the shared decode tree
// (ppc_decode.h) with the execution OP_ table (ppc_ops.h) to generate
// ppc_execute(), and wraps it in the main-CPU sprint loop.  Fixed-width
// 32-bit fetch through the global fast-path memory accessors — this core
// is a MAIN CPU (cores.md main-vs-aux rule).
//
// The multi-statement instruction bodies the one-liner table delegates to
// (branches, divides, string transfers) live here; their semantics follow
// the MPC601 User's Manual chapter-10 pages, including the POWER holdovers
// the 601 retains.

#include "ppc_ops.h"

#include "debug.h" // the probes of ppc_run_probed
#include "log.h"
#include "predecode.h"
#include "scheduler.h"

LOG_USE_SHARED(ppc_cpu);

// 601 branch-folding flag for the sprint loop: the four branch handlers
// (and, for bit-exactness, illegal branch forms) record here whether the
// just-executed instruction folds — b/bc/bclr/bcctr issue to the branch
// unit in parallel and retire in zero cycles, EXCEPT a taken branch to
// itself (a pure spin must still burn budget slots).  Purely
// intra-instruction state (set in the handler, consumed by the loop right
// after ppc_execute returns): it lives in ppc_t as `fold` rather than as a
// file static because a static costs an anchor+load in each of ~300 inlined
// dispatch arms and pins a callee-saved register across the loop, where a
// struct field is one load off a pointer already live (measured: ppc_run
// 6019 -> 5756 aarch64 instructions).  ppc_run zeroes it at sprint entry, so
// a stale value restored from a checkpoint is self-healing.  Keeping the
// classification here instead of re-deriving `iw >> 26` + a compare chain in
// the loop takes the cost off the 100% path and puts it on the ~15% of
// instructions that are branches.

// The fold predicate shared by the handlers: everything except a redirect
// back onto the instruction's own address.
static inline void ppc_record_fold(ppc_t *p) {
    p->fold = (p->pc != p->instruction_pc);
}

// Illegal-instruction program exception (also the documented path for
// PowerPC instructions the 601 does not implement — mftb, tlbia, the
// 64-bit set (601UM §10.3 Tables 10-6/10-8) — and for invalid forms the
// shared decode tree routes to OP_ILLEGAL).
void ppc_illegal_op(ppc_t *p, uint32_t iw) {
    LOG_OBJ(p->wire.cpu_object, 5, "illegal instruction $%08X at $%08X", iw, p->instruction_pc);
    ppc_exception(p, PPC_VEC_PROGRAM, PPC_SRR1_PROG_ILLEGAL, p->instruction_pc);
    // Bit-exactness with the loop's former post-hoc opcode test: an illegal
    // FORM of a branch opcode (invalid BO) classified as folded there, so it
    // must keep doing so (pc now points at the program vector, != the
    // faulting address, so the predicate holds).
    uint32_t op = iw >> 26;
    if (op == 18 || op == 16 || (op == 19 && ((iw & 0x7FEu) == 0x20u || (iw & 0x7FEu) == 0x420u)))
        ppc_record_fold(p);
}

// === Branches ===============================================================

static inline void ppc_do_b(ppc_t *p, uint32_t iw) {
    uint32_t target = ppc_b_target(iw, p->instruction_pc);
    if (iw & 1u)
        p->lr = p->pc;
    p->pc = target;
    ppc_record_fold(p);
}

static inline void ppc_do_bc(ppc_t *p, uint32_t iw) {
    bool taken = ppc_branch_taken(p, PPC_RT(iw), PPC_RA(iw), true);
    uint32_t target = ppc_bc_target(iw, p->instruction_pc);
    if (iw & 1u)
        p->lr = p->pc;
    if (taken)
        p->pc = target;
    ppc_record_fold(p);
}

static inline void ppc_do_bclr(ppc_t *p, uint32_t iw) {
    bool taken = ppc_branch_taken(p, PPC_RT(iw), PPC_RA(iw), true);
    uint32_t target = p->lr & ~3u;
    if (PPC_RC(iw))
        p->lr = p->pc;
    if (taken)
        p->pc = target;
    ppc_record_fold(p);
}

// bcctr: BO[2] = 0 (decrement CTR) is an invalid form, and the 601's
// documented behavior for it (601UM Table 3-31) is peculiar enough to be
// worth spelling out — the count register IS decremented and tested, and
// the branch is resolved on that test, but instruction fetch is directed to
// the NON-decremented value.  Hence the target snapshot before the test.
static inline void ppc_do_bcctr(ppc_t *p, uint32_t iw) {
    uint32_t target = p->ctr & ~3u;
    bool taken = ppc_branch_taken(p, PPC_RT(iw), PPC_RA(iw), true);
    if (PPC_RC(iw))
        p->lr = p->pc;
    if (taken)
        p->pc = target;
    ppc_record_fold(p);
}

// === Divides (architecturally-undefined results fixed for determinism) ======

void ppc_do_divw(ppc_t *p, uint32_t iw) {
    uint32_t a = p->gpr[PPC_RA(iw)], b = p->gpr[PPC_RB(iw)], r;
    if (b == 0 || (a == 0x80000000u && b == 0xFFFFFFFFu)) {
        r = 0; // undefined; fixed
        if (PPC_OE(iw))
            ppc_set_ov(p, 1);
    } else {
        r = (uint32_t)((int32_t)a / (int32_t)b);
        if (PPC_OE(iw))
            ppc_set_ov(p, 0);
    }
    p->gpr[PPC_RT(iw)] = r;
    if (PPC_RC(iw))
        ppc_record_cr0(p, r);
}

void ppc_do_divwu(ppc_t *p, uint32_t iw) {
    uint32_t b = p->gpr[PPC_RB(iw)], r;
    if (b == 0) {
        r = 0;
        if (PPC_OE(iw))
            ppc_set_ov(p, 1);
    } else {
        r = p->gpr[PPC_RA(iw)] / b;
        if (PPC_OE(iw))
            ppc_set_ov(p, 0);
    }
    p->gpr[PPC_RT(iw)] = r;
    if (PPC_RC(iw))
        ppc_record_cr0(p, r);
}

// === POWER arithmetic holdovers =============================================

// doz: rD = 0 when rA > rB algebraically, else rB - rA; OV only on the
// positive overflows (601UM doz page).
void ppc_do_doz(ppc_t *p, uint32_t iw) {
    uint32_t a = p->gpr[PPC_RA(iw)], b = p->gpr[PPC_RB(iw)], r;
    if ((int32_t)a > (int32_t)b) {
        r = 0;
        if (PPC_OE(iw))
            ppc_set_ov(p, 0);
    } else {
        r = b - a;
        if (PPC_OE(iw))
            ppc_set_ov(p, (int)(((a ^ b) & (r ^ b)) >> 31));
    }
    p->gpr[PPC_RT(iw)] = r;
    if (PPC_RC(iw))
        ppc_record_cr0(p, r);
}

// mul: rD = high 32 of the product, MQ = low 32; CR0 reflects MQ.
void ppc_do_mul(ppc_t *p, uint32_t iw) {
    int64_t prod = (int64_t)(int32_t)p->gpr[PPC_RA(iw)] * (int32_t)p->gpr[PPC_RB(iw)];
    p->mq = (uint32_t)prod;
    p->gpr[PPC_RT(iw)] = (uint32_t)((uint64_t)prod >> 32);
    if (PPC_OE(iw))
        ppc_set_ov(p, prod != (int64_t)(int32_t)p->mq);
    if (PPC_RC(iw))
        ppc_record_cr0(p, p->mq);
}

// div: (rA||MQ) / rB → rD, remainder → MQ (sign follows the dividend);
// CR0 reflects the remainder.  The documented -2^31/-1 case yields
// rD=$80000000/MQ=0; the other unrepresentable quotients are undefined —
// the same deterministic values are chosen.
void ppc_do_div(ppc_t *p, uint32_t iw) {
    uint32_t a = p->gpr[PPC_RA(iw)], b = p->gpr[PPC_RB(iw)], r;
    // Assemble the 64-bit dividend through unsigned.  (int64_t)a << 32 shifts
    // into the sign bit for every rA >= $80000000 -- UB on its own, and hit by
    // ordinary div, not just the overflow case below.
    int64_t dd = (int64_t)(((uint64_t)a << 32) | p->mq);
    if (b == 0) {
        r = 0;
        p->mq = 0;
        if (PPC_OE(iw))
            ppc_set_ov(p, 1);
    } else if (dd == INT64_MIN && (int32_t)b == -1) {
        // No representable quotient.  The C division is UB and the shipping
        // wasm build's i64.div_s traps on it by specification, so the test has
        // to precede the divide.  Result matches the quotient-overflow arm.
        r = 0x80000000u;
        p->mq = 0;
        if (PPC_OE(iw))
            ppc_set_ov(p, 1);
    } else {
        int64_t q = dd / (int32_t)b; // C99: truncation toward zero,
        int64_t rem = dd % (int32_t)b; // remainder sign follows dividend
        if (q != (int64_t)(int32_t)q) {
            r = 0x80000000u;
            p->mq = 0;
            if (PPC_OE(iw))
                ppc_set_ov(p, 1);
        } else {
            r = (uint32_t)q;
            p->mq = (uint32_t)rem;
            if (PPC_OE(iw))
                ppc_set_ov(p, 0);
        }
    }
    p->gpr[PPC_RT(iw)] = r;
    if (PPC_RC(iw))
        ppc_record_cr0(p, p->mq);
}

// divs: rA / rB → rD, remainder → MQ; CR0 reflects the remainder.
void ppc_do_divs(ppc_t *p, uint32_t iw) {
    uint32_t a = p->gpr[PPC_RA(iw)], b = p->gpr[PPC_RB(iw)], r;
    if (b == 0 || (a == 0x80000000u && b == 0xFFFFFFFFu)) {
        r = (b != 0) ? 0x80000000u : 0u;
        p->mq = 0;
        if (PPC_OE(iw))
            ppc_set_ov(p, 1);
    } else {
        r = (uint32_t)((int32_t)a / (int32_t)b);
        p->mq = (uint32_t)((int32_t)a % (int32_t)b);
        if (PPC_OE(iw))
            ppc_set_ov(p, 0);
    }
    p->gpr[PPC_RT(iw)] = r;
    if (PPC_RC(iw))
        ppc_record_cr0(p, p->mq);
}

// sraw: rB bit 26 selects the >=32 case (fill with sign bits); CA set when
// 1-bits shift out of a negative value.  From 32 on every bit is shifted
// out, so CA is the sign (-1 included).
void ppc_do_sraw(ppc_t *p, uint32_t iw) {
    uint32_t s = p->gpr[PPC_RT(iw)], b = p->gpr[PPC_RB(iw)], n = b & 31u, r;
    if (b & 0x20u) {
        r = (uint32_t)((int32_t)s >> 31);
        ppc_set_ca(p, (int32_t)s < 0);
    } else {
        r = (uint32_t)((int32_t)s >> n);
        ppc_set_ca(p, ((int32_t)s < 0) && n != 0 && (s & ((1u << n) - 1u)) != 0);
    }
    p->gpr[PPC_RA(iw)] = r;
    if (PPC_RC(iw))
        ppc_record_cr0(p, r);
}

// === The scalar access gate =================================================

// 604UM §4.5.6 word-alignment classes routed through CHKA_*: the FP
// loads/stores and lwarx (stwcx./eciwx/ecowx check at their own sites).
static bool iw_requires_word_align_604(uint32_t iw) {
    if (ppc_iw_is_fp_ls(iw))
        return true;
    return PPC_OPCD(iw) == 31 && PPC_XO10(iw) == 20; // lwarx
}

// The 604's hardware-split page-crossing access, modeled byte-wise so
// discontiguously translated pages behave (the string-transfer precedent).
// A mid-transfer fault abandons with the store partially done — the 604UM
// documents exactly that ("the instruction may complete partially").
// Returns true when an exception was raised.
static bool ppc_split_access(ppc_t *p, uint32_t iw, uint32_t ea, uint32_t size, bool store, uint64_t *val) {
    if (store) {
        for (uint32_t i = 0; i < size; i++) {
            uint32_t xa = ea + i;
            if (ppc_dxlate(p, iw, &xa, true))
                return true;
            memory_write_uint8(xa, (uint8_t)(*val >> (8u * (size - 1u - i))));
        }
    } else {
        uint64_t v = 0;
        for (uint32_t i = 0; i < size; i++) {
            uint32_t xa = ea + i;
            if (ppc_dxlate(p, iw, &xa, false))
                return true;
            v = (v << 8) | memory_read_uint8(xa);
        }
        *val = v;
    }
    return false;
}

// See ppc_internal.h for the contract (PPC_GATE_EXCEPTION / 0 proceed at *addr /
// +1 completed byte-wise).  The 601 path is the classic §5.4.6 boundary
// check plus one translation; the 604 path is the word-alignment rule for
// its fault-prone classes plus the hardware split.
int ppc_scalar_gate(ppc_t *p, uint32_t iw, uint32_t *addr, uint32_t size, bool store, uint64_t *val) {
    uint32_t ea = *addr;
    if (!ppc_is_604(p)) {
        if (ppc_check_align_scalar(p, iw, ea, size))
            return PPC_GATE_EXCEPTION;
        return ppc_dxlate(p, iw, addr, store) ? -1 : 0;
    }
    if ((ea & 3u) && iw_requires_word_align_604(iw)) {
        ppc_align_exception(p, iw, ea);
        return PPC_GATE_EXCEPTION;
    }
    // Little-endian mode (604UM §4.5.6): any access that is not naturally
    // aligned takes the alignment exception, and an aligned one never
    // crosses a page — so the split path below is BE-only.  The address
    // handed on is the munged one (ppc_le_ea); `ea` itself stays the
    // architected EA the update forms write back.  (Doublewords arrive
    // here only in BE: LE routes them through ppc_le_ld64/st64.)
    if (p->msr & PPC_MSR_LE) {
        if (ea & (size - 1u)) {
            ppc_align_exception(p, iw, ea);
            return PPC_GATE_EXCEPTION;
        }
        *addr = ppc_le_ea(p, ea, size);
        return ppc_dxlate(p, iw, addr, store) ? -1 : 0;
    }
    // With translation off the identity map is contiguous and the normal
    // access handles any misalignment; translated page crossings go
    // byte-wise (pages need not be physically adjacent).
    if (size > 1 && (p->msr & PPC_MSR_DT) && ppc_crosses_page(ea, size))
        return ppc_split_access(p, iw, ea, size, store, val) ? -1 : 1;
    return ppc_dxlate(p, iw, addr, store) ? -1 : 0;
}

// === Multiples and strings ==================================================

void ppc_do_lmw(ppc_t *p, uint32_t iw) {
    uint32_t rt = PPC_RT(iw), ra = PPC_RA(iw);
    uint32_t ea = (ra ? p->gpr[ra] : 0u) + (uint32_t)PPC_SIMM(iw);
    // 604: multiples must be word-aligned (604UM §4.5.6); aligned ones are
    // split per word below, so no further boundary rule applies.
    if (ppc_is_604(p)) {
        // LE mode: every multiple/string instruction faults (604UM §4.5.6).
        if ((ea & 3u) || (p->msr & PPC_MSR_LE)) {
            ppc_align_exception(p, iw, ea);
            return;
        }
    } else if (ppc_check_align_string(p, iw, ea, 4u * (32u - rt), false))
        return;
    // Word-aligned multiples may cross pages, and HTAB pages need not be
    // physically contiguous: translate per word.  A mid-transfer fault
    // abandons with registers partially loaded (restartable — rA in
    // range is skipped, so the base survives for the re-execution).
    for (uint32_t reg = rt; reg < 32; reg++, ea += 4) {
        uint32_t xa = ea;
        if (ppc_dxlate(p, iw, &xa, false))
            return;
        if (reg != ra || ra == 0) // rA in range is skipped (kept as base)
            p->gpr[reg] = memory_read_uint32(xa);
    }
}

void ppc_do_stmw(ppc_t *p, uint32_t iw) {
    uint32_t rt = PPC_RT(iw), ra = PPC_RA(iw);
    uint32_t ea = (ra ? p->gpr[ra] : 0u) + (uint32_t)PPC_SIMM(iw);
    if (ppc_is_604(p)) {
        if ((ea & 3u) || (p->msr & PPC_MSR_LE)) {
            ppc_align_exception(p, iw, ea);
            return;
        }
    } else if (ppc_check_align_string(p, iw, ea, 4u * (32u - rt), false))
        return;
    for (uint32_t reg = rt; reg < 32; reg++, ea += 4) {
        uint32_t xa = ea;
        if (ppc_dxlate(p, iw, &xa, true))
            return;
        memory_write_uint32(xa, p->gpr[reg]);
    }
}

// Load n bytes at ea into registers rt.. (wrapping, left-to-right per
// register, partial last register zero-filled).  Registers named by the
// EA-forming fields are skipped (601UM lswx page).  skip_a/skip_b are -1
// when not applicable.  Byte-wise translation: unaligned strings that
// would cross a page have already taken the alignment exception, but
// aligned ones may span pages that translate discontiguously.
static void ppc_load_string(ppc_t *p, uint32_t iw, uint32_t ea, uint32_t rt, uint32_t n, int skip_a, int skip_b) {
    uint32_t r = rt;
    while (n > 0) {
        uint32_t word = 0;
        uint32_t take = n < 4 ? n : 4;
        for (uint32_t i = 0; i < take; i++) {
            uint32_t xa = ea + i;
            if (ppc_dxlate(p, iw, &xa, false))
                return;
            word |= (uint32_t)memory_read_uint8(xa) << (24 - 8 * i);
        }
        if ((int)r != skip_a && (int)r != skip_b)
            p->gpr[r] = word;
        ea += take;
        n -= take;
        r = (r + 1) & 31;
    }
}

static void ppc_store_string(ppc_t *p, uint32_t iw, uint32_t ea, uint32_t rs, uint32_t n) {
    uint32_t r = rs;
    while (n > 0) {
        uint32_t word = p->gpr[r];
        uint32_t take = n < 4 ? n : 4;
        for (uint32_t i = 0; i < take; i++) {
            uint32_t xa = ea + i;
            if (ppc_dxlate(p, iw, &xa, true))
                return;
            memory_write_uint8(xa, (uint8_t)(word >> (24 - 8 * i)));
        }
        ea += take;
        n -= take;
        r = (r + 1) & 31;
    }
}

// String instructions in LE mode take the alignment exception outright
// (604UM §4.5.6); the bit is never set on the 601.
static inline bool ppc_string_le_fault(ppc_t *p, uint32_t iw, uint32_t ea) {
    if (!(p->msr & PPC_MSR_LE))
        return false;
    ppc_align_exception(p, iw, ea);
    return true;
}

void ppc_do_lswi(ppc_t *p, uint32_t iw) {
    uint32_t ra = PPC_RA(iw);
    uint32_t n = PPC_RB(iw) ? PPC_RB(iw) : 32u;
    uint32_t ea = ra ? p->gpr[ra] : 0u;
    if (ppc_string_le_fault(p, iw, ea) || ppc_check_align_string(p, iw, ea, n, false))
        return;
    ppc_load_string(p, iw, ea, PPC_RT(iw), n, ra ? (int)ra : -1, -1);
}

void ppc_do_lswx(ppc_t *p, uint32_t iw) {
    uint32_t ra = PPC_RA(iw), rb = PPC_RB(iw);
    uint32_t n = p->xer & PPC_XER_BYTES;
    uint32_t ea = (ra ? p->gpr[ra] : 0u) + p->gpr[rb];
    if (ppc_string_le_fault(p, iw, ea))
        return;
    if (n == 0)
        return;
    if (ppc_check_align_string(p, iw, ea, n, false))
        return;
    ppc_load_string(p, iw, ea, PPC_RT(iw), n, ra ? (int)ra : -1, (int)rb);
}

void ppc_do_stswi(ppc_t *p, uint32_t iw) {
    uint32_t ra = PPC_RA(iw);
    uint32_t n = PPC_RB(iw) ? PPC_RB(iw) : 32u;
    uint32_t ea = ra ? p->gpr[ra] : 0u;
    if (ppc_string_le_fault(p, iw, ea) || ppc_check_align_string(p, iw, ea, n, false))
        return;
    ppc_store_string(p, iw, ea, PPC_RT(iw), n);
}

void ppc_do_stswx(ppc_t *p, uint32_t iw) {
    uint32_t ra = PPC_RA(iw);
    uint32_t n = p->xer & PPC_XER_BYTES;
    uint32_t ea = (ra ? p->gpr[ra] : 0u) + p->gpr[PPC_RB(iw)];
    if (ppc_string_le_fault(p, iw, ea))
        return;
    if (n == 0)
        return;
    if (ppc_check_align_string(p, iw, ea, n, false))
        return;
    ppc_store_string(p, iw, ea, PPC_RT(iw), n);
}

// lscbx: load string, stopping at the XER compare byte (601UM lscbx page).
// XER[25-31] is updated to the bytes-loaded count only when a match is
// found; CR0 (Rc=1) = 0b00 || match || SO.
void ppc_do_lscbx(ppc_t *p, uint32_t iw) {
    uint32_t rt = PPC_RT(iw), ra = PPC_RA(iw), rb = PPC_RB(iw);
    uint32_t n = p->xer & PPC_XER_BYTES;
    uint32_t match_byte = (p->xer >> 8) & 0xFFu;
    uint32_t ea = (ra ? p->gpr[ra] : 0u) + p->gpr[rb];
    if (n == 0)
        return; // rD undefined; leave untouched (deterministic)
    if (ppc_check_align_string(p, iw, ea, n, true))
        return;
    uint32_t reg = rt, word = 0, loaded = 0;
    int shift = 24;
    bool matched = false;
    for (uint32_t i = 0; i < n && !matched; i++) {
        uint32_t xa = ea + i;
        if (ppc_dxlate(p, iw, &xa, false))
            return;
        uint8_t byte = memory_read_uint8(xa);
        word |= (uint32_t)byte << shift;
        loaded++;
        matched = (byte == match_byte);
        shift -= 8;
        if (shift < 0 || matched || i + 1 == n) {
            bool skip = ((int)reg == (ra ? (int)ra : -1)) || (reg == rb);
            if (!skip)
                p->gpr[reg] = word;
            reg = (reg + 1) & 31;
            word = 0;
            shift = 24;
        }
    }
    if (matched) // count of bytes loaded incl. the match (else unchanged)
        p->xer = (p->xer & ~PPC_XER_BYTES) | loaded;
    if (PPC_RC(iw))
        ppc_set_cr_field(p, 0, (matched ? 2u : 0u) | ((p->xer & PPC_XER_SO) ? 1u : 0u));
}

// === Atomics / external control =============================================

void ppc_do_stwcx(ppc_t *p, uint32_t iw) {
    uint32_t ea = (PPC_RA(iw) ? p->gpr[PPC_RA(iw)] : 0u) + p->gpr[PPC_RB(iw)];
    if (ppc_is_604(p) && (ea & 3u)) { // 604: word alignment required (604UM §4.5.6)
        ppc_align_exception(p, iw, ea);
        return;
    }
    if (ppc_check_align_scalar(p, iw, ea, 4)) // 601: misalignment alone is not a fault; see OP_LWARX
        return;
    uint32_t xa = ppc_le_ea(p, ea, 4); // LE-mode word munge (a no-op with LE clear)
    if (ppc_dxlate(p, iw, &xa, true))
        return;
    // No address compare against reserve_addr, deliberately: MPC601UM 3.5.7
    // "The conditional store is performed based upon the existence of a
    // reservation established by the preceding lwarx regardless of whether
    // the address generated by the lwarx matches that generated by the
    // stwcx."  The PEM leaves a mismatched store undefined, so storing is
    // also a valid 604 implementation.
    if (p->reserve) {
        memory_write_uint32(xa, p->gpr[PPC_RT(iw)]);
        ppc_set_cr_field(p, 0, 2u | ((p->xer & PPC_XER_SO) ? 1u : 0u));
    } else {
        ppc_set_cr_field(p, 0, (p->xer & PPC_XER_SO) ? 1u : 0u);
    }
    p->reserve = 0;
}

// eciwx/ecowx with EAR[E]=0: DSI with DSISR[11] set (601UM Table 5-10).
void ppc_ecx_fault(ppc_t *p, uint32_t ea, bool store) {
    p->dar = ea;
    p->dsisr = 0x00100000u | (store ? PPC_DSISR_STORE : 0u);
    ppc_exception(p, PPC_VEC_DSI, 0, p->instruction_pc);
}

// === LE-mode doubleword FP access ===========================================

// PEM §3.2.2: in LE mode a doubleword transfer that is only word-aligned is
// performed as two word accesses, each munged (XOR 4) like any word; the
// high-order word of the double lives at the HIGHER little-endian address.
// A doubleword-aligned pair reduces to the BE layout (hi at ea, lo at ea+4),
// which is why the image in memory is "doubleword byte-reversed".  Both
// helpers run the words through the scalar gate, so an LE misalignment
// (ea & 3) faults there and each word translates on its own.
bool ppc_le_ld64(ppc_t *p, uint32_t iw, uint32_t ea, uint64_t *v) {
    uint64_t hv = 0, lv = 0;
    uint32_t xa = ea + 4; // high word: the higher LE address
    int g = ppc_scalar_gate(p, iw, &xa, 4, false, &hv);
    if (g < 0)
        return true;
    uint32_t hi = g ? (uint32_t)hv : memory_read_uint32(xa);
    xa = ea;
    g = ppc_scalar_gate(p, iw, &xa, 4, false, &lv);
    if (g < 0)
        return true;
    uint32_t lo = g ? (uint32_t)lv : memory_read_uint32(xa);
    *v = ((uint64_t)hi << 32) | lo;
    return false;
}

bool ppc_le_st64(ppc_t *p, uint32_t iw, uint32_t ea, uint64_t v) {
    uint64_t hv = v >> 32, lv = (uint32_t)v;
    uint32_t xa = ea + 4;
    int g = ppc_scalar_gate(p, iw, &xa, 4, true, &hv);
    if (g < 0)
        return true;
    if (!g)
        memory_write_uint32(xa, (uint32_t)hv);
    xa = ea;
    g = ppc_scalar_gate(p, iw, &xa, 4, true, &lv);
    if (g < 0)
        return true; // high word already stored: partial completion, as the 604UM allows
    if (!g)
        memory_write_uint32(xa, (uint32_t)lv);
    return false;
}

// === Instruction fetch ======================================================

// Fetch the instruction word at `pc` (p->pc) after a miss in the one-page
// window in g_ppc_fetch (the running core's), which caches the host mapping
// (identity or translated -- ppc_mmu.c owns the refill, including ISI
// delivery); fetch never goes through the mode-dependent g_active maps.  The
// window hit is tested in ppc_step_generic, where a miss is also where traced
// code is found.  Returns false when the fetch raised ISI (pc has been
// redirected to the vector) or bus-errored (the burndown is zeroed: the loop
// ends and the epilogue delivers it).  Not for traced code.
static inline bool ppc_fetch_miss(ppc_t *p, uint32_t pc, uint32_t *iw) {
    // A page seen before: refill the window from the fetch TLB inline.
    if (ppc_fetch_window_hit(p, p->msr, pc)) {
        *iw = LOAD_BE32((uint8_t *)(g_ppc_fetch.host_adjust + (pc ^ g_ppc_fetch.le_xor)));
        return true;
    }
    return ppc_fetch_fill(p, pc, iw);
}

// === The generated decoder ==================================================

// Single call site in the sprint loop below: force the dispatch switch
// inline into the loop (the function is past -O2's size heuristics, so a
// bare `static` stays out of line), dropping the per-instruction
// call/return and the register spills it forces.
#define PPC_DECODER_NAME        ppc_execute
#define PPC_DECODER_RETURN_TYPE static inline __attribute__((always_inline)) void
#define PPC_DECODER_ARGS        ppc_t *restrict p, uint32_t iw
#define PPC_DECODER_PROLOGUE    (void)0
#define PPC_DECODER_EPILOGUE    (void)0

#include "ppc_decode.h"

// === Sprint mechanics shared by the switch and predecoded loops ===========

// Bound on how many branches a sprint may fold without consuming a budget
// slot.  Two branches that fold to each other (A: b B / B: b A -- neither
// is a self-branch, so neither is excluded) otherwise spin a sprint forever:
// 100% host CPU with no timer, no interrupt and no debugger break, because
// ext_irq and dec_pending are only set BETWEEN sprints and scheduler.c
// stops emulated time at a sprint boundary.  Reachable from ordinary guest
// memory corruption -- two mutually-returning blrs after a smashed LR fold
// exactly the same way -- which is precisely when the debugger needs to
// answer.  The multiplier keeps the bound far above any real code: folds
// available = 4x budget, folds required = budget * f/(1-f), so it cannot
// bind below 80% sustained branch density, where 1x would bind at 50% and
// perturb the CPI of ordinary branch-dense loops.
static inline uint64_t ppc_fold_allowance(uint32_t instructions) {
    return (uint64_t)instructions * 4u;
}

// Retire one instruction.  601 branch folding: b/bc/bclr/bcctr issue to the
// branch unit in parallel and retire in zero cycles — the reason HWInit's
// timed 8-addi + bdnz measurement loop really runs at CPI 1.0.  The
// handlers record the classification in p->fold (self-branch excluded
// there), keeping the opcode test off the every-instruction path.  The last
// budget slot never folds — a folded branch there would run the branch AND
// its target in one nominal instruction, which breaks single-step.  (The
// debugger's probes need no such care: ppc_run_probed runs one before every
// instruction, folded or not.)  The budget decrement
// saturates (an I/O penalty may have zeroed it).
static inline __attribute__((always_inline)) void ppc_retire(ppc_t *restrict p, uint32_t *instructions,
                                                             uint64_t *folds_left) {
    if (__builtin_expect(p->fold != 0, 0)) {
        p->fold = 0;
        if (*instructions > 1 && *folds_left != 0) {
            (*folds_left)--;
            return; // folded: no budget slot consumed
        }
    }
    if (*instructions > 0)
        (*instructions)--;
}

// One generic step: fetch and execute the instruction at p->pc.  False when
// the fetch raised ISI (pc now at the vector) or bus-errored (the burndown
// was zeroed): no instruction ran, and the redirect deliberately consumes
// no slot -- the handler's first instruction does (the single-step
// semantics the ISI-vector test pins down).  The ISI cannot recur: MPC601UM
// Table 5-11 clears MSR[IT] on entry and the IT == 0 arm of ppc_fetch_fill
// always succeeds.
//
// With MSR[SE] or MSR[BE] set the fetch hands the instruction to
// ppc_step_traced, the one place the trace exception is delivered (which is
// why the predecoded loop runs traced code here and the translation tier
// declines it).  The window hit, the common case, never sees traced code,
// so the untraced step pays nothing for it.
static bool ppc_step_traced(ppc_t *restrict p);
static inline __attribute__((always_inline)) bool ppc_step_generic(ppc_t *restrict p) {
    uint32_t pc = p->pc;
    p->instruction_pc = pc;
    uint32_t iw;
    // One window test per instruction: the hit is the whole fetch
    if (__builtin_expect(pc - g_ppc_fetch.lo < g_ppc_fetch.span, 1)) {
        // LE mode munges the fetch like a word load (XOR 4); le_xor is 0
        // otherwise and is refreshed by every refill (an MSR write flushes
        // the window), so the BE path pays one XOR against a cached field.
        iw = LOAD_BE32((uint8_t *)(g_ppc_fetch.host_adjust + (pc ^ g_ppc_fetch.le_xor)));
    } else {
        // No fetch window is ever valid while MSR[SE] or MSR[BE] is set
        // (every MSR write flushes it, and the traced step leaves none), so
        // a window miss is where traced code is found
        if (p->msr & (PPC_MSR_SE | PPC_MSR_BE))
            return ppc_step_traced(p);
        if (!ppc_fetch_miss(p, pc, &iw))
            return false;
    }
    p->pc = pc + 4;
    ppc_execute(p, iw);
    return true;
}

// The generic step of an instruction that starts with MSR[SE] or MSR[BE]
// set, out of line: fetched without leaving a window behind, executed, and
// followed by the trace exception when it is due.
static __attribute__((noinline)) bool ppc_step_traced(ppc_t *restrict p) {
    uint32_t traced = p->msr & (PPC_MSR_SE | PPC_MSR_BE);
    uint32_t iw;
    bool ok = ppc_fetch_fill(p, p->pc, &iw);
    ppc_mmu_flush_fetch_window(p); // (traced code keeps no window)
    if (!ok)
        return false;
    p->pc += 4;
    ppc_execute(p, iw);
    ppc_trace_check(p, iw, traced);
    return true;
}

// The sprint epilogue: a deferred data or fetch fault becomes a machine
// check (601UM §5.4.2 / 604UM §4.5.2: the TEA path; the bus errors of the
// PDM family's AMIC/BART -- and the TNT family's Bandit windows -- arrive
// this way).  Entry clears MSR[ME] on every model (601UM Table 5-9; 604UM
// Table 4-8).  With ME already clear the core checkstops instead (604UM
// §4.5.2.2) -- on the 601 only while HID0's master checkstop enable (CE)
// and machine check checkstop enable (EM) are set (601UM Table 2-22; EM is
// off after a hard reset).
static void ppc_sprint_epilogue(ppc_t *restrict p) {
    if (__builtin_expect(!g_bus_error_pending, 1))
        return;
    g_bus_error_pending = false;
    p->dar = g_bus_error_address;
    LOG_OBJ(p->wire.cpu_object, 3, "machine check: addr $%08X pc $%08X r24 $%08X", g_bus_error_address,
            p->instruction_pc, p->gpr[24]);
    bool checkstop_enabled = ppc_is_604(p) || ((p->hid0 & 0x80000000u) && (p->hid0 & 0x00008000u));
    if (!(p->msr & PPC_MSR_ME) && checkstop_enabled) {
        LOG_OBJ(p->wire.cpu_object, 1, "checkstop: machine check with MSR[ME] clear at pc $%08X", p->instruction_pc);
        p->dozing = PPC_CHECKSTOP;
        return;
    }
    if (ppc_is_604(p)) {
        // 604UM Table 4-8: SRR1[13] flags the TEA cause and SRR1[30] (the
        // RI copy) reads zero.
        ppc_exception(p, PPC_VEC_MCHECK, 0x00040000u, p->instruction_pc);
        p->srr1 &= ~PPC_MSR_RI;
    } else {
        ppc_exception(p, PPC_VEC_MCHECK, 0, p->instruction_pc);
    }
    p->msr &= ~PPC_MSR_ME;
}

// === The sprint loop (main-CPU seam ABI) ====================================

// The predecoded loop (ppc_pd_run.h, instantiated at the end of this file).
static void ppc_pd_run(ppc_t *restrict p, uint32_t *instructions);

void ppc_run(ppc_t *restrict p, uint32_t *instructions) {
    if (__builtin_expect(g_ppc_fetch_cpu != p, 0))
        ppc_fetch_activate(p); // this core's window is the one the loops use
    if (predecode_enabled()) {
        ppc_pd_run(p, instructions);
        return;
    }
    // A memory-layer fault zeroes the burndown through this pointer so the
    // sprint exits and the epilogue delivers the machine check (the 68030
    // decoder precedent in cpu_68000.c/cpu_68030.c).
    g_bus_error_instr_ptr = instructions;
    p->fold = 0; // no stale classification from a prior sprint
    uint64_t folds_left = ppc_fold_allowance(*instructions);
    ppc_poll_interrupt(p);
    while (*instructions > 0) {
        // Level-sensitive interrupt inputs re-checked at every boundary —
        // this is what makes the "loop until all flags clear" dispatch and
        // post-rfi redelivery work.
        if (ppc_irq_deliverable(p))
            ppc_poll_interrupt(p);
        if (!ppc_step_generic(p))
            continue; // a fetch bus error zeroed the burndown: the loop ends here
        ppc_retire(p, instructions, &folds_left);
    }
    ppc_sprint_epilogue(p);
    *instructions = 0;
}

// The debugger's probe of the instruction at p->pc, from inside a sprint.
// Conditions and templates may read a device: that is an inspection, so it
// charges the guest no bus time.
static bool ppc_probe(void) {
    uint32_t cpi_x256 = g_sprint_io.cpi_x256;
    g_sprint_io.cpi_x256 = 0; // (memory_io_penalty: disabled)
    bool stop = debug_break_and_trace();
    g_sprint_io.cpi_x256 = cpi_x256;
    return stop;
}

// ppc_run's switch loop with the probe before each instruction (see ppc.h).
// It probes here rather than the scheduler cutting the sprint to one
// instruction: the last slot of a sprint never folds a branch, so in
// one-slot sprints none would, and a debugged guest would run on another
// timeline.
sched_probe_t ppc_run_probed(ppc_t *restrict p, uint32_t *instructions, uint32_t probed_pc) {
    if (g_ppc_fetch_cpu != p)
        ppc_fetch_activate(p);
    g_bus_error_instr_ptr = instructions;
    p->fold = 0;
    uint64_t folds_left = ppc_fold_allowance(*instructions);
    // What the instruction at the PC still needs: nothing at the start (the
    // scheduler probed it), unless an exception moves the PC
    sched_probe_t probe = SCHED_PROBE_DONE;
    bool redirected = p->pc != probed_pc; // by a reset
    bool ran = false; // an instruction completed since the last probe
    while (*instructions > 0) {
        if (ppc_irq_deliverable(p)) {
            uint32_t pc = p->pc;
            ppc_poll_interrupt(p);
            redirected |= p->pc != pc;
        }
        if (redirected) {
            // An exception moved the PC: the handler's first instruction is
            // probed, the one it interrupted when control comes back to it
            debug_note_pc(ran);
            probe = SCHED_PROBE_DUE;
            redirected = false;
        }
        if (probe == SCHED_PROBE_DUE) {
            probe = SCHED_PROBE_DONE;
            ran = false;
            if (ppc_probe()) {
                memory_end_sprint(instructions);
                probe = SCHED_PROBE_STOP;
            }
            if (*instructions == 0)
                break; // stopped by the breakpoint, or by what the probe ran
        }
        probe = SCHED_PROBE_DUE;
        if (!ppc_step_generic(p)) {
            redirected = *instructions > 0; // an ISI: on to its handler
            continue;
        }
        ppc_retire(p, instructions, &folds_left);
        ran = true;
    }
    if (g_bus_error_pending)
        probe = SCHED_PROBE_DUE; // the epilogue's machine check moves the PC
    ppc_sprint_epilogue(p);
    *instructions = 0;
    return probe;
}

// ============================================================================
// The predecoded executor (docs/internals/core/cpu/predecode.md):
// the sprint loop over predecoded entries and the decode tree in its
// classifier role — two more instantiations sharing this file's helpers.
// ============================================================================
#undef PPC_DECODER_NAME
#undef PPC_DECODER_RETURN_TYPE
#undef PPC_DECODER_ARGS
#undef PPC_DECODER_PROLOGUE
#undef PPC_DECODER_EPILOGUE
#define PPC_PD_RUN_NAME      ppc_pd_run
#define PPC_PD_TREE_NAME     ppc_pd_tree
#define PPC_PD_CLASSIFY_NAME ppc_pd_classify
#include "ppc_pd_run.h"

// The classifier for the translation tier (ppc_jit.c): it translates
// exactly the shapes the predecoded loop specializes.
uint16_t ppc_pd_classify_word(uint32_t iw, uint32_t ipc, uint32_t page_lo, pd_entry_t *e) {
    return ppc_pd_classify(iw, ipc, page_lo, e);
}

// ============================================================================
// The decode tree once more, for the translation tier's FP helper
// (ppc_jit_fp): every leaf returns its nonzero T1 id -- declined -- except
// the FP register-to-register ones (ppc_ops_fp.h), which run the
// interpreter's bodies and return 0.
// ============================================================================
#include "ppc_pd_t1_classify.h" // every OP_ → return T1_<leaf>

#include "ppc_ops_fp.h" // ...but these, after it: the interpreter's bodies

#define PPC_DECODER_NAME        ppc_execute_fp
#define PPC_DECODER_RETURN_TYPE int
#define PPC_DECODER_ARGS        ppc_t *restrict p, uint32_t iw
#define PPC_DECODER_PROLOGUE    (void)0
#define PPC_DECODER_EPILOGUE    return 0
#include "ppc_decode.h"
