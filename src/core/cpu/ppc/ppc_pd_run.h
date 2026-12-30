// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc_pd_run.h
// The PowerPC predecoded sprint loop: the same page-keyed
// block pool as the 68K, one entry per instruction word, specialized (T0)
// handlers for the register-only shapes, and the flattened decode tree
// (T1) for everything else with the raw word in the entry.  The fetch
// window (g_ppc_fetch) still decides where the PC executes from; a block
// hangs off the window's page.  Included by ppc_run.c after its executor
// and helpers, so the T1 cases run ppc_ops.h's bodies and the branch
// handlers use the same folding helpers as the switch loop.

#include "debug.h"
#include "ppc_jit.h"
#include "ppc_pd_ids.h"
#include "predecode.h"

// Forward: the classifier is instantiated after the loop.
static uint16_t PPC_PD_CLASSIFY_NAME(uint32_t iw, uint32_t ipc, uint32_t page_lo, pd_entry_t *e);

// Decode one entry at first execution.
static __attribute__((noinline)) void ppc_pd_decode(pd_block_t *blk, uint32_t idx, uint32_t page_lo) {
    uint32_t iw = LOAD_BE32(blk->host + (idx << 2));
    pd_entry_t e;
    e.id = PPC_PD_CLASSIFY_NAME(iw, page_lo + (idx << 2), page_lo, &e);
    if (__builtin_expect(g_debug_sites, 0) && debug_probe_site(page_lo + (idx << 2), blk->host + (idx << 2)))
        e.id = PD_PROBE; // the generic tier runs it, after the debugger's probe
    blk->raw32[idx] = iw;
    blk->e[idx] = e;
    predecode_count_decode(PD_ARCH_PPC, e.id);
}

// The dispatched entry's guest address, set by every entry that reads it or
// may end the sprint on it; the register-only T0 entries never read it, so
// they skip it (retire_plain sets it when the sprint ends on one).
#define PPD_SET_IPC() (ipc = (uint32_t)((uintptr_t)cur >> 1) + ipc_bias)

// Register access by byte offset.
#define PPD_R(off) (*(uint32_t *)((uint8_t *)p + (off)))

// Sequential advance / in-page branch / re-derive from p->pc, all through
// the retire tail (fold rule and budget) the switch loop applies.
#define PPD_NEXT()                                                                                                     \
    do {                                                                                                               \
        cur++;                                                                                                         \
        goto retire;                                                                                                   \
    } while (0)
// The same for an entry that is not a branch: nothing it does can fold, so
// it retires through retire_plain (no fold test).
#define PPD_ADVANCE()                                                                                                  \
    do {                                                                                                               \
        cur++;                                                                                                         \
        goto retire_plain;                                                                                             \
    } while (0)
#define PPD_JUMP_IN(index, fold_)                                                                                      \
    do {                                                                                                               \
        p->fold = (fold_);                                                                                             \
        cur = blk->e + (index);                                                                                        \
        goto retire;                                                                                                   \
    } while (0)
#define PPD_JUMP_PC(target)                                                                                            \
    do {                                                                                                               \
        p->fold = 1; /* out of the page: never the instruction itself */                                               \
        p->pc = (target);                                                                                              \
        goto retire_relookup;                                                                                          \
    } while (0)

// Result writeback with the optional CR0 record (the RECT/RECA shape).
#define PPD_REC(off, v, rc)                                                                                            \
    do {                                                                                                               \
        uint32_t _v = (v);                                                                                             \
        PPD_R(off) = _v;                                                                                               \
        if (rc)                                                                                                        \
            ppc_record_cr0(p, _v);                                                                                     \
    } while (0)

// One T0 case: audit, body, advance.  RC is 0/1 for the record twin.
#define PPD_CASE(ID, BODY)                                                                                             \
    case ID: {                                                                                                         \
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));                                                                   \
        BODY;                                                                                                          \
        PPD_ADVANCE();                                                                                                 \
    }
#define PPD_PAIR(ID, BODY)                                                                                             \
    PPD_CASE(ID, BODY(0))                                                                                              \
    PPD_CASE(ID##_RC, BODY(1))

// --- bodies (ppc_ops.h semantics, operands by entry field) ---
#define PPD_B_ADD(rc)    PPD_REC(e.a, ppc_add_body(p, PPD_R(e.b), PPD_R(e.c), 0, false, false), rc)
#define PPD_B_SUBF(rc)   PPD_REC(e.a, ppc_subf_body(p, PPD_R(e.b), PPD_R(e.c), 1, false, false), rc)
#define PPD_B_MULLW(rc)  PPD_REC(e.a, (uint32_t)((int64_t)(int32_t)PPD_R(e.b) * (int32_t)PPD_R(e.c)), rc)
#define PPD_B_NEG(rc)    PPD_REC(e.a, 0u - PPD_R(e.b), rc)
#define PPD_B_AND(rc)    PPD_REC(e.a, PPD_R(e.b) & PPD_R(e.c), rc)
#define PPD_B_ANDC(rc)   PPD_REC(e.a, PPD_R(e.b) & ~PPD_R(e.c), rc)
#define PPD_B_OR(rc)     PPD_REC(e.a, PPD_R(e.b) | PPD_R(e.c), rc)
#define PPD_B_NOR(rc)    PPD_REC(e.a, ~(PPD_R(e.b) | PPD_R(e.c)), rc)
#define PPD_B_XOR(rc)    PPD_REC(e.a, PPD_R(e.b) ^ PPD_R(e.c), rc)
#define PPD_B_SLW(rc)    PPD_REC(e.a, ppc_alu_slw(PPD_R(e.b), PPD_R(e.c)), rc)
#define PPD_B_SRW(rc)    PPD_REC(e.a, ppc_alu_srw(PPD_R(e.b), PPD_R(e.c)), rc)
#define PPD_B_EXTSB(rc)  PPD_REC(e.a, ppc_alu_extsb(PPD_R(e.b)), rc)
#define PPD_B_EXTSH(rc)  PPD_REC(e.a, ppc_alu_extsh(PPD_R(e.b)), rc)
#define PPD_B_CNTLZW(rc) PPD_REC(e.a, ppc_alu_cntlzw(PPD_R(e.b)), rc)
#define PPD_B_SRAWI(rc)  PPD_REC(e.a, ppc_alu_srawi(p, PPD_R(e.b), e.c), rc)
// The rotates re-derive their fields from the raw word (§6.2).
#define PPD_B_RLWINM(rc)                                                                                               \
    uint32_t iw = e.c;                                                                                                 \
    PPD_REC(PPD_GOFF(PPC_RA(iw)), ppc_alu_rlwinm(p->gpr[PPC_RT(iw)], PPC_RB(iw), PPC_MB(iw), PPC_ME(iw)), rc)
#define PPD_B_RLWIMI(rc)                                                                                               \
    uint32_t iw = e.c;                                                                                                 \
    PPD_REC(PPD_GOFF(PPC_RA(iw)),                                                                                      \
            ppc_alu_rlwimi(p->gpr[PPC_RT(iw)], p->gpr[PPC_RA(iw)], PPC_RB(iw), PPC_MB(iw), PPC_ME(iw)), rc)
#define PPD_B_RLWNM(rc)                                                                                                \
    uint32_t iw = e.c;                                                                                                 \
    PPD_REC(PPD_GOFF(PPC_RA(iw)),                                                                                      \
            ppc_alu_rlwinm(p->gpr[PPC_RT(iw)], p->gpr[PPC_RB(iw)] & 31u, PPC_MB(iw), PPC_ME(iw)), rc)

// CR logical: a = bT, b = bA, c = bB.
#define PPD_CROP(ID, EXPR)                                                                                             \
    PPD_CASE(ID, uint32_t a = ppc_cr_bit(p, e.b); uint32_t b = ppc_cr_bit(p, e.c); (void)a; (void)b;                   \
             ppc_set_cr_bit(p, e.a, (EXPR) & 1u))

// T0 loads and stores: the access, then the cursor advance (or the
// relookup a fault or a flushed window needs).  The fused fast path
// (ppc_fast_host) serves a RAM access with one table lookup and touches
// nothing but the registers: no exception or slow path can read the PC
// there, and a RAM store cannot flush the fetch window (code pages have no
// RAM write entry).  Only the slow side materializes instruction_pc/pc for
// the exceptions and slow paths, and re-checks the window after the access.
#define PPD_LS_BEGIN(ID)                                                                                               \
    case ID: {                                                                                                         \
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));                                                                   \
        PPD_SET_IPC();                                                                                                 \
        uint32_t ea = PPD_R(e.b) + e.c;
#define PPD_LS_FAST(SZ, STORE, INT_SPLIT, BODY)                                                                        \
    {                                                                                                                  \
        uint8_t *fh_ = ppc_fast_host(p, ea, SZ, STORE, INT_SPLIT);                                                     \
        if (__builtin_expect(fh_ != NULL, 1)) {                                                                        \
            BODY;                                                                                                      \
            cur++;                                                                                                     \
            goto retire_access;                                                                                        \
        }                                                                                                              \
    }                                                                                                                  \
    uint32_t xa = ea;                                                                                                  \
    uint32_t iw = blk->raw32[cur - blk->e];                                                                            \
    p->instruction_pc = ipc;                                                                                           \
    p->pc = ipc + 4;
#define PPD_LS_END()                                                                                                   \
    if (__builtin_expect(g_ppc_fetch.blk != blk || g_ppc_fetch.span != MEM_PAGE_SIZE, 0))                              \
        goto retire_relookup;                                                                                          \
    cur++;                                                                                                             \
    goto retire_access;                                                                                                \
    }
#define PPD_LOAD(ID, SZ, BITS, EXT, UPD)                                                                               \
    PPD_LS_BEGIN(ID)                                                                                                   \
    PPD_LS_FAST(SZ, false, true, uint32_t fv_ = EXT((uint##BITS##_t)ppc_host_load(fh_, SZ)); if (UPD) PPD_R(e.b) = ea; \
                PPD_R(e.a) = fv_)                                                                                      \
    uint64_t lv_ = 0;                                                                                                  \
    int lg_ = ppc_scalar_gate_int_inl(p, iw, &xa, SZ, false, &lv_);                                                    \
    if (lg_ < 0)                                                                                                       \
        goto retire_relookup;                                                                                          \
    uint32_t v_ = EXT(lg_ ? (uint##BITS##_t)lv_ : memory_read_uint##BITS(xa));                                         \
    if (UPD)                                                                                                           \
        PPD_R(e.b) = ea;                                                                                               \
    PPD_R(e.a) = v_;                                                                                                   \
    PPD_LS_END()
#define PPD_LOAD_BYTE(ID, UPD)                                                                                         \
    PPD_LS_BEGIN(ID)                                                                                                   \
    PPD_LS_FAST(1, false, false, uint32_t fv_ = LOAD_BE8(fh_); if (UPD) PPD_R(e.b) = ea; PPD_R(e.a) = fv_)             \
    xa = ppc_le_ea(p, ea, 1);                                                                                          \
    if (ppc_dxlate(p, iw, &xa, false))                                                                                 \
        goto retire_relookup;                                                                                          \
    uint32_t v_ = memory_read_uint8(xa);                                                                               \
    if (UPD)                                                                                                           \
        PPD_R(e.b) = ea;                                                                                               \
    PPD_R(e.a) = v_;                                                                                                   \
    PPD_LS_END()
#define PPD_STORE(ID, SZ, BITS, UPD)                                                                                   \
    PPD_LS_BEGIN(ID)                                                                                                   \
    PPD_LS_FAST(SZ, true, true, ppc_host_store(fh_, SZ, PPD_R(e.a)); if (UPD) PPD_R(e.b) = ea)                         \
    uint64_t sv_ = PPD_R(e.a);                                                                                         \
    int sg_ = ppc_scalar_gate_int_inl(p, iw, &xa, SZ, true, &sv_);                                                     \
    if (sg_ < 0)                                                                                                       \
        goto retire_relookup;                                                                                          \
    if (!sg_)                                                                                                          \
        memory_write_uint##BITS(xa, (uint##BITS##_t)sv_);                                                              \
    if (UPD)                                                                                                           \
        PPD_R(e.b) = ea; /* store before update: rS == rA stores the pre-update value */                               \
    PPD_LS_END()
#define PPD_STORE_BYTE(ID, UPD)                                                                                        \
    PPD_LS_BEGIN(ID)                                                                                                   \
    PPD_LS_FAST(1, true, false, STORE_BE8(fh_, PPD_R(e.a)); if (UPD) PPD_R(e.b) = ea)                                  \
    xa = ppc_le_ea(p, ea, 1);                                                                                          \
    if (ppc_dxlate(p, iw, &xa, true))                                                                                  \
        goto retire_relookup;                                                                                          \
    memory_write_uint8(xa, (uint8_t)PPD_R(e.a));                                                                       \
    if (UPD)                                                                                                           \
        PPD_R(e.b) = ea;                                                                                               \
    PPD_LS_END()

// The translation tier (ppc_jit.h), tried where the loop looks a page up
// and the fetch window maps p->pc's page.  When translated code ran, the
// state is committed at p->pc: a deopt exit runs that one instruction on
// the generic step (as the predecoded handler would), any other exit looks
// p->pc up again.  An exit that made no progress (the block cannot fit the
// budget, or it was invalidated) is not retried before the loop has run
// an instruction.
#ifdef __EMSCRIPTEN__
// (A page the dispatcher declined is declined again here, its heat counted,
// until the heat reaches the dispatcher's limit.)
#define PPD_JIT_COLD()                                                                                                 \
    (((pc & ~(uint32_t)MEM_PAGE_MASK) | 4u | ((p->msr & PPC_MSR_IT) ? 2u : 0u) | ((p->msr & PPC_MSR_PR) ? 1u : 0u)) == \
         g_ppc_jit_cold.key &&                                                                                         \
     (g_ppc_jit_cold.heat += g_ppc_jit_cold.budget > *instructions ? g_ppc_jit_cold.budget - *instructions : 0,        \
      g_ppc_jit_cold.budget = *instructions, g_ppc_jit_cold.heat < g_ppc_jit_cold.limit))
#define PPD_JIT_TRY()                                                                                                  \
    if (g_ppc_jit_on && !(pc == jit_skip_pc && *instructions == jit_skip_budget) &&                                    \
        g_ppc_jit_skip[(pc >> 2) & (PPC_JIT_SKIP - 1)] != PPC_JIT_SKIP_TAG(pc, p->msr) && !PPD_JIT_COLD()) {           \
        int jexit_;                                                                                                    \
        uint32_t before_ = *instructions;                                                                              \
        if (ppc_jit_enter(p, instructions, &folds_left, &jexit_)) {                                                    \
            blk = NULL;                                                                                                \
            page_lo = 1;                                                                                               \
            held_lo = 1;                                                                                               \
            if (jexit_ == PPC_JIT_EXIT_DEOPT && !g_pd_probe.on)                                                        \
                goto t2_step;                                                                                          \
            if (*instructions == before_ || jexit_ == PPC_JIT_EXIT_DEOPT) {                                            \
                jit_skip_pc = p->pc;                                                                                   \
                jit_skip_budget = *instructions;                                                                       \
            }                                                                                                          \
            goto relookup;                                                                                             \
        }                                                                                                              \
    }
#endif

// The T1 case body: bind the word, materialize PC, run the leaf.
#define PD_T1_BODY(OPX)                                                                                                \
    do {                                                                                                               \
        uint32_t iw = e.c;                                                                                             \
        (void)iw;                                                                                                      \
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));                                                                   \
        PPD_SET_IPC();                                                                                                 \
        p->instruction_pc = ipc;                                                                                       \
        p->pc = ipc + 4;                                                                                               \
        OPX;                                                                                                           \
    } while (0)

static void PPC_PD_RUN_NAME(ppc_t *restrict p, uint32_t *instructions) {
    g_bus_error_instr_ptr = instructions; // let memory slow paths force exit
#ifdef PD_PROFILE
    pd_prof_sprint(*instructions);
#endif
    p->fold = 0;
    // The switch loop's bound on branches folded without a budget slot (two
    // branches folding to each other must not spin a sprint forever).
    uint64_t folds_left = ppc_fold_allowance(*instructions);
    ppc_poll_interrupt(p);
    if (__builtin_expect(g_pd_probe.on, 0))
        predecode_probe_enter(p->pc, *instructions, folds_left);
    pd_block_t *blk = NULL; // block of the page being executed (NULL: generic tier)
    pd_entry_t *cur = NULL; // the entry to dispatch next
    uint32_t page_lo = 1; // guest address of that page (odd: none yet)
    uint32_t ipc = p->instruction_pc; // address of the instruction being dispatched
    // ipc from the cursor in one shift and add: entries are 8 bytes and
    // instructions 4, so ipc = page_lo + (cur - blk->e) * 4
    // = ((uintptr_t)cur >> 1) + ipc_bias, the bias set with the block.
    _Static_assert(sizeof(pd_entry_t) == 8, "ipc_bias assumes 8-byte entries");
    uint32_t ipc_bias = 0;
    // The page the pool last declined (demoted and held, no region): while
    // the PC stays on it under the same window, every instruction goes
    // straight to the generic step instead of asking the pool again (the
    // 68K loop's pd_held).  Odd: none.
    uint32_t held_lo = 1;
#ifdef __EMSCRIPTEN__
    uint32_t jit_skip_pc = 1, jit_skip_budget = 0; // PPD_JIT_TRY's no-progress latch (odd: none)
#endif
    g_ppc_fetch.blk = NULL; // re-validate the window's block once per sprint (demotions, logpoints)
    goto relookup;

top:
    if (*instructions == 0)
        goto done;
irq_check:
    // Level-sensitive interrupt inputs re-checked at the boundary (as the
    // switch loop does at every one); taking one redirects the PC.  The
    // condition is false at every boundary once checked (delivery clears
    // MSR[EE]), and the inputs change only between sprints or through an
    // instruction that writes the MSR or DEC or touches a device: a branch,
    // a T1 leaf, the generic tier, or a load or store.  So the register-only
    // T0 entries skip the test (retire_plain); every other entry gets it
    // (retire_access, and the paths through top).  An interrupt is taken on
    // exactly the boundary the switch loop takes it on.
    if (__builtin_expect(ppc_irq_deliverable(p), 0)) {
        p->pc = page_lo + ((uint32_t)(cur - blk->e) << 2);
        ppc_poll_interrupt(p);
        goto relookup;
    }
dispatch: {
    pd_entry_t e = *cur;
    uint16_t id = e.id;
redispatch:
#ifdef PD_PROFILE
    if (g_pd_prof_exec && id != PD_UNDECODED)
        g_pd_prof_exec[id]++;
#endif
    switch (id) {
    case PD_UNDECODED:
        ppc_pd_decode(blk, (uint32_t)(cur - blk->e), page_lo);
        e = *cur;
        id = e.id;
        goto redispatch;

    case PD_CROSS:
        PPD_SET_IPC();
        g_pd_stats.generic_cross++;
        p->pc = ipc;
        goto t2_step;
    case PD_GENERIC:
        PPD_SET_IPC();
        g_pd_stats.generic_declined++;
        p->pc = ipc;
        goto t2_step;

    case PD_PROBE: {
        // An instrument may fire here: probe, then run the instruction on
        // the generic tier.
        uint32_t pc = page_lo + ((uint32_t)(cur - blk->e) << 2);
        p->pc = pc;
        if (predecode_probe(pc, instructions, folds_left)) {
            p->instruction_pc = ipc;
            goto probe_leave;
        }
        goto t2_step;
    }

    case PD_PAGE_END:
        PPD_SET_IPC();
        // Fell off the page: no instruction ran; continue on the next page.
        p->pc = ipc;
        goto relookup;

        // ---- T0: register arithmetic and logic ----
        PPD_PAIR(PPD_ADD, PPD_B_ADD)
        PPD_PAIR(PPD_SUBF, PPD_B_SUBF)
        PPD_PAIR(PPD_MULLW, PPD_B_MULLW)
        PPD_PAIR(PPD_NEG, PPD_B_NEG)
        PPD_PAIR(PPD_AND, PPD_B_AND)
        PPD_PAIR(PPD_ANDC, PPD_B_ANDC)
        PPD_PAIR(PPD_OR, PPD_B_OR)
        PPD_PAIR(PPD_NOR, PPD_B_NOR)
        PPD_PAIR(PPD_XOR, PPD_B_XOR)
        PPD_PAIR(PPD_SLW, PPD_B_SLW)
        PPD_PAIR(PPD_SRW, PPD_B_SRW)
        PPD_PAIR(PPD_EXTSB, PPD_B_EXTSB)
        PPD_PAIR(PPD_EXTSH, PPD_B_EXTSH)
        PPD_PAIR(PPD_CNTLZW, PPD_B_CNTLZW)
        PPD_PAIR(PPD_SRAWI, PPD_B_SRAWI)
        PPD_PAIR(PPD_RLWINM, PPD_B_RLWINM)
        PPD_PAIR(PPD_RLWIMI, PPD_B_RLWIMI)
        PPD_PAIR(PPD_RLWNM, PPD_B_RLWNM)

        // ---- T0: immediates ----
        PPD_CASE(PPD_ADDI, PPD_R(e.a) = PPD_R(e.b) + e.c)
        PPD_CASE(PPD_LI, PPD_R(e.a) = e.c)
        PPD_CASE(PPD_MULLI, PPD_R(e.a) = (uint32_t)((int64_t)(int32_t)PPD_R(e.b) * (int32_t)e.c))
        PPD_CASE(PPD_ORI, PPD_R(e.a) = PPD_R(e.b) | e.c)
        PPD_CASE(PPD_XORI, PPD_R(e.a) = PPD_R(e.b) ^ e.c)
        PPD_CASE(PPD_ANDI_RC, PPD_REC(e.a, PPD_R(e.b) & e.c, 1))
        PPD_CASE(PPD_ADDIC, PPD_R(e.a) = ppc_add_body(p, PPD_R(e.b), e.c, 0, true, false))
        PPD_CASE(PPD_ADDIC_RC, PPD_REC(e.a, ppc_add_body(p, PPD_R(e.b), e.c, 0, true, false), 1))
        PPD_CASE(PPD_SUBFIC, PPD_R(e.a) = ppc_subf_body(p, PPD_R(e.b), e.c, 1, true, false))

        // ---- T0: compares ----
        PPD_CASE(PPD_CMPWI, ppc_cmp_signed(p, e.a, (int32_t)PPD_R(e.b), (int32_t)e.c))
        PPD_CASE(PPD_CMPLWI, ppc_cmp_unsigned(p, e.a, PPD_R(e.b), e.c))
        PPD_CASE(PPD_CMPW, ppc_cmp_signed(p, e.a, (int32_t)PPD_R(e.b), (int32_t)PPD_R(e.c)))
        PPD_CASE(PPD_CMPLW, ppc_cmp_unsigned(p, e.a, PPD_R(e.b), PPD_R(e.c)))

        // ---- T0: SPR / CR moves ----
        PPD_CASE(PPD_MFLR, PPD_R(e.a) = p->lr)
        PPD_CASE(PPD_MTLR, p->lr = PPD_R(e.a))
        PPD_CASE(PPD_MFCTR, PPD_R(e.a) = p->ctr)
        PPD_CASE(PPD_MTCTR, p->ctr = PPD_R(e.a))
        PPD_CASE(PPD_MFXER, PPD_R(e.a) = p->xer)
        // The 601 drops its XER reserved bits -- as ppc_mtspr.
        PPD_CASE(PPD_MTXER, p->xer = ppc_is_604(p) ? PPD_R(e.a) : (PPD_R(e.a) & PPC_XER_MASK_601))
        PPD_CASE(PPD_MFCR, PPD_R(e.a) = p->cr)
        PPD_CASE(PPD_MTCRF, p->cr = (PPD_R(e.a) & e.c) | (p->cr & ~e.c))
        PPD_CROP(PPD_CRAND, a & b)
        PPD_CROP(PPD_CRANDC, a & ~b)
        PPD_CROP(PPD_CROR, a | b)
        PPD_CROP(PPD_CRORC, a | ~b)
        PPD_CROP(PPD_CRXOR, a ^ b)
        PPD_CROP(PPD_CREQV, ~(a ^ b))
        PPD_CROP(PPD_CRNAND, ~(a & b))
        PPD_CROP(PPD_CRNOR, ~(a | b))
        PPD_CASE(PPD_MCRF, ppc_set_cr_field(p, e.a, ppc_get_cr_field(p, e.b)))
        PPD_CASE(PPD_NOP, (void)0)
    case PPD_ISYNC: {
        // Context synchronization may publish a BAT write to the fetch side
        // and flush the window: re-resolve the block, as every other path
        // that can change the mapping does (the relookup's same-page test
        // makes the unchanged case cheap).
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));
        PPD_SET_IPC();
        p->instruction_pc = ipc;
        p->pc = ipc + 4;
        ppc_context_sync(p);
        goto retire_relookup;
    }

        // ---- T0: D-form loads and stores (rA != 0) ----
        // The T1 bodies (CHKA gate, XLT for bytes, update order) with the
        // fields pre-extracted.  instruction_pc and pc are set as T1 does,
        // for the exceptions and slow paths the access may take; the raw
        // word (the DSISR and alignment images need it) comes from the
        // shadow.  A raised exception moved the PC: retire_relookup, as
        // T1.  An access with side effects (a device store remapping
        // memory) may have flushed the fetch window: then relookup too.
        PPD_LOAD(PPD_LWZ, 4, 32, (uint32_t), 0)
        PPD_LOAD(PPD_LWZU, 4, 32, (uint32_t), 1)
        PPD_LOAD(PPD_LHZ, 2, 16, (uint32_t), 0)
        PPD_LOAD(PPD_LHZU, 2, 16, (uint32_t), 1)
        PPD_LOAD(PPD_LHA, 2, 16, (uint32_t)(int32_t)(int16_t), 0)
        PPD_LOAD(PPD_LHAU, 2, 16, (uint32_t)(int32_t)(int16_t), 1)
        PPD_LOAD_BYTE(PPD_LBZ, 0)
        PPD_LOAD_BYTE(PPD_LBZU, 1)
        PPD_STORE(PPD_STW, 4, 32, 0)
        PPD_STORE(PPD_STWU, 4, 32, 1)
        PPD_STORE(PPD_STH, 2, 16, 0)
        PPD_STORE(PPD_STHU, 2, 16, 1)
        PPD_STORE_BYTE(PPD_STB, 0)
        PPD_STORE_BYTE(PPD_STBU, 1)

        // ---- T0: branches (the 601 fold rule: a taken branch to itself burns a slot) ----
    case PPD_B_IN: {
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));
        PPD_SET_IPC();
        PPD_JUMP_IN(e.c, e.c != (uint32_t)(cur - blk->e));
    }
    case PPD_B_OUT: {
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));
        PPD_SET_IPC();
        PPD_JUMP_PC(e.c);
    }
    case PPD_BL_IN: {
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));
        PPD_SET_IPC();
        p->lr = ipc + 4;
        PPD_JUMP_IN(e.c, e.c != (uint32_t)(cur - blk->e));
    }
    case PPD_BL_OUT: {
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));
        PPD_SET_IPC();
        p->lr = ipc + 4;
        PPD_JUMP_PC(e.c);
    }
    case PPD_BDNZ_IN: {
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));
        PPD_SET_IPC();
        p->ctr -= 1;
        if (p->ctr != 0)
            PPD_JUMP_IN(e.c, e.c != (uint32_t)(cur - blk->e));
        p->fold = 1; // not taken: falls through, still folds
        PPD_NEXT();
    }
    case PPD_BDNZ_OUT: {
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));
        PPD_SET_IPC();
        p->ctr -= 1;
        if (p->ctr != 0)
            PPD_JUMP_PC(e.c);
        p->fold = 1;
        PPD_NEXT();
    }
    case PPD_BC_T_IN: {
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));
        PPD_SET_IPC();
        if ((p->cr >> e.a) & 1u)
            PPD_JUMP_IN(e.c, e.c != (uint32_t)(cur - blk->e));
        p->fold = 1;
        PPD_NEXT();
    }
    case PPD_BC_T_OUT: {
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));
        PPD_SET_IPC();
        if ((p->cr >> e.a) & 1u)
            PPD_JUMP_PC(e.c);
        p->fold = 1;
        PPD_NEXT();
    }
    case PPD_BC_F_IN: {
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));
        PPD_SET_IPC();
        if (!((p->cr >> e.a) & 1u))
            PPD_JUMP_IN(e.c, e.c != (uint32_t)(cur - blk->e));
        p->fold = 1;
        PPD_NEXT();
    }
    case PPD_BC_F_OUT: {
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));
        PPD_SET_IPC();
        if (!((p->cr >> e.a) & 1u))
            PPD_JUMP_PC(e.c);
        p->fold = 1;
        PPD_NEXT();
    }
    case PPD_BLR: {
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));
        PPD_SET_IPC();
        uint32_t target = p->lr & ~3u;
        p->fold = (target != ipc);
        p->pc = target;
        goto retire_relookup;
    }
    case PPD_BCTR: {
        PD_AUDIT_PPC(blk, (uint32_t)(cur - blk->e));
        PPD_SET_IPC();
        uint32_t target = p->ctr & ~3u;
        p->fold = (target != ipc);
        p->pc = target;
        goto retire_relookup;
    }

    // ---- T1: every leaf of the decode tree, flattened ----
#include "ppc_pd_t1_cases.h"

    default:
        PPD_SET_IPC();
        p->pc = ipc;
        goto t2_step;
    }
}
    // T1 leaves: the body set p->pc (sequentially or by branching).
    goto retire_relookup;

retire_plain:
    // A register-only entry: one read of the budget for the saturating
    // decrement and the zero test, then straight past top's own tests (the
    // interrupt test too: irq_check).
    {
        uint32_t n_ = *instructions;
        if (__builtin_expect(n_ > 1, 1)) {
            *instructions = n_ - 1;
            goto dispatch;
        }
        *instructions = 0;
        cur--; // the sprint ends on this entry: done reports it
        PPD_SET_IPC();
        cur++;
        goto done;
    }

retire_access:
    // A load or store: as retire_plain, but a device access may have raised
    // an interrupt input, so the boundary's interrupt test runs.
    {
        uint32_t n_ = *instructions;
        if (__builtin_expect(n_ > 1, 1)) {
            *instructions = n_ - 1;
            goto irq_check;
        }
        *instructions = 0;
        goto done;
    }

retire:
    // The switch loop's tail (ppc_retire: the fold rule and the budget)
    ppc_retire(p, instructions, &folds_left);
    goto top;

retire_relookup:
    ppc_retire(p, instructions, &folds_left);
    goto relookup;

t2_unmarked:
    // A generic step with no block to hold the debugger's marks
    if (__builtin_expect(g_pd_probe.on, 0) && predecode_probe_unmarked(p->pc, instructions, folds_left)) {
        p->instruction_pc = ipc;
        goto probe_leave;
    }
t2_step:
    // Generic tier: the switch loop's iteration (ppc_step_generic).
    g_pd_stats.generic_steps++;
    ipc = p->pc;
    if (!ppc_step_generic(p)) { // ISI (pc at the vector), or a fetch fault (burndown zeroed)
        predecode_probe_redirected(*instructions, folds_left);
        goto relookup;
    }
    goto retire_relookup;

relookup:
    // The only place a block pointer is derived from an address: the
    // fetch window says where the PC executes from; the pool says
    // whether that page is decoded.
    {
        uint32_t pc = p->pc;
#ifdef __EMSCRIPTEN__
        if (!(pc & 3u) && g_ppc_fetch.span == MEM_PAGE_SIZE && (pc - g_ppc_fetch.lo) < MEM_PAGE_SIZE)
            PPD_JIT_TRY();
#endif
        // Same logical page: reuse the block only while the fetch window
        // still stands behind it.  An rfi or mtmsr that changes IR/PR, or a
        // TLB invalidation, flushes the window (ppc_mmu_flush_fetch) because
        // the same logical page may now fetch from another physical page —
        // the switch loop re-resolves on every fetch; this is its equivalent.
        if (blk && (pc - page_lo) < MEM_PAGE_SIZE && !(pc & 3u) && g_ppc_fetch.span == MEM_PAGE_SIZE &&
            g_ppc_fetch.lo == page_lo && g_ppc_fetch.blk == blk) {
            cur = blk->e + ((pc - page_lo) >> 2);
            goto top;
        }
        if (!blk && (pc - held_lo) < MEM_PAGE_SIZE && g_ppc_fetch.lo == held_lo && g_ppc_fetch.span == MEM_PAGE_SIZE) {
            // Still on the declined page: generic, with the boundary's
            // budget and interrupt checks.
            if (*instructions == 0)
                goto done;
            if (ppc_irq_deliverable(p))
                ppc_poll_interrupt(p);
            goto t2_unmarked;
        }
        // Leaving the block: from here p->pc is authoritative (the exit
        // materializes from the cursor only while a block is current).
        blk = NULL;
        page_lo = pc & ~(uint32_t)MEM_PAGE_MASK;
        predecode_enter(NULL, *instructions); // charge the page being left
        if (*instructions == 0)
            goto done;
        // Little-endian mode munges every fetch (XOR 4) and is rare: it runs
        // on the generic tier, whose fetch applies the munge.  So does traced
        // code (MSR[SE] or MSR[BE]): the generic step delivers the trace
        // exception.  Setting any of the three flushes the fetch window, so a
        // block never outlives the switch.
        if (!(pc & 3u) && !(p->msr & (PPC_MSR_LE | PPC_MSR_SE | PPC_MSR_BE))) {
            bool refilled = false;
            if ((pc - g_ppc_fetch.lo) >= g_ppc_fetch.span) {
                // The window belongs to the page being left: refill it here
                // rather than through a generic step — the transition is the
                // common case.  A page seen before refills inline from the
                // fetch TLB, which also hands over the page's last block.
                g_pd_stats.relookup_nomap++;
                refilled = true;
                if (!ppc_fetch_window_hit(p, p->msr, pc)) {
                    uint32_t iw;
                    p->instruction_pc = pc;
                    if (!ppc_fetch_fill(p, pc, &iw)) {
                        // ISI (pc now at the vector), or a fetch fault: the burndown
                        // was zeroed, and the next relookup reaches the epilogue.
                        predecode_probe_redirected(*instructions, folds_left);
                        ipc = pc;
                        goto relookup;
                    }
                }
            }
            if ((pc - g_ppc_fetch.lo) < g_ppc_fetch.span && g_ppc_fetch.span == MEM_PAGE_SIZE) {
                // The window's block (kept in the fetch TLB across sprints)
                // may have been recycled, demoted or reset since: trust it
                // only while predecode_block_ok holds.  Taking it on a
                // refill ticks the lookup clock as the lookup it replaces.
                uint8_t *host_page = (uint8_t *)(g_ppc_fetch.host_adjust + g_ppc_fetch.lo);
                if (!predecode_block_ok(g_ppc_fetch.blk, host_page, g_ppc_fetch.lo)) {
                    g_ppc_fetch.blk = predecode_find(host_page, g_ppc_fetch.lo, PD_ARCH_PPC);
                    if (g_ppc_fetch.fe)
                        g_ppc_fetch.fe->blk = g_ppc_fetch.blk;
                } else if (refilled) {
                    g_pd_stats.lookups++;
                }
#ifdef __EMSCRIPTEN__
                if (refilled) // (with the window already in place, the relookup's start tried)
                    PPD_JIT_TRY();
#endif
                blk = g_ppc_fetch.blk;
                page_lo = g_ppc_fetch.lo;
                if (blk) {
                    predecode_enter(blk, *instructions);
                    ipc_bias = page_lo - (uint32_t)((uintptr_t)blk->e >> 1);
                    cur = blk->e + ((pc - page_lo) >> 2);
                    held_lo = 1;
                    goto top;
                }
                g_pd_stats.relookup_nopool++;
                held_lo = g_ppc_fetch.lo;
            }
        }
        // No window for this page yet, a device window, a logpointed or
        // demoted page, or an unaligned PC: one generic instruction (whose
        // fetch fills the window), then look again.
    }
    if (ppc_irq_deliverable(p))
        ppc_poll_interrupt(p);
    goto t2_unmarked;

probe_leave:
    // The probe ended the sprint before the instruction at p->pc, with no
    // fault pending
    predecode_enter(NULL, *instructions);
    return;

done:
    if (blk)
        p->pc = page_lo + ((uint32_t)(cur - blk->e) << 2);
    p->instruction_pc = ipc;
    predecode_enter(NULL, *instructions);
    ppc_sprint_epilogue(p); // deferred data/fetch fault → machine check
    *instructions = 0;
}

// The classifier (rebinds every OP_ name: nothing below may execute ops).
#include "ppc_pd_classify.h"
