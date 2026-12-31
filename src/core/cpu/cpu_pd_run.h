// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cpu_pd_run.h
// The 68K predecoded sprint loop: one flat switch
// over specialized (T0), flattened-generic (T1) and generic (T2) entries of
// the block the PC is executing from.  A template included once per core
// file after that core's cpu_ops.h bindings and its switch executor, so
// every T1 case runs the body the core binds to the leaf and every T0
// handler uses the same condition-code macros as the switch core (the raw
// flag words must be bit-identical for checkpoint equality).
//
// Includer contract (defined by cpu_68000.c / cpu_68030.c / cpu_68040.c):
//   PD_RUN_NAME        the sprint function to define (cpu_pd_run_68030)
//   PD_STEP_NAME       the one-instruction executor (defined here from cpu_decode.h)
//   PD_TREE_NAME       the classifier's tree instantiation name
//   PD_CLASSIFY_NAME   the classifier entry point (cpu_pd_classify.h, included last)
// plus the model macros CPU_DECODER_IS_68030 / CPU_DECODER_IS_68040.

#include "cpu_pd_ids.h"
#include "debug.h"
#include "predecode.h"

// ============================================================================
// The one-instruction executor (tier 2): the unmodified decode tree wrapped
// in do { } while (0) so the bodies' `continue` still means "abandon".
// ============================================================================

#define CPU_DECODER_NAME        PD_STEP_NAME
#define CPU_DECODER_ARGS        cpu_t *restrict cpu, uint32_t *instructions, uint16_t opcode, uint16_t ext_word
#define CPU_DECODER_RETURN_TYPE static __attribute__((noinline)) void
#define CPU_DECODER_PROLOGUE                                                                                           \
    (void)instructions;                                                                                                \
    (void)ext_word;                                                                                                    \
    do {
#define CPU_DECODER_EPILOGUE                                                                                           \
    }                                                                                                                  \
    while (0)
#include "cpu_decode.h"
#undef CPU_DECODER_NAME
#undef CPU_DECODER_ARGS
#undef CPU_DECODER_RETURN_TYPE
#undef CPU_DECODER_PROLOGUE
#undef CPU_DECODER_EPILOGUE

// The classifier is instantiated after the loop (it rebinds the OP_ names).
static uint16_t PD_CLASSIFY_NAME(cpu_t *restrict cpu, const uint8_t *host, uint32_t idx, uint32_t avail,
                                 uint32_t page_lo, pd_entry_t *e, uint32_t *len);

// ============================================================================
// Decode one entry at first execution, with the flag-liveness pass (§5).
// ============================================================================

// Does the debugger probe the instruction at entry `i` of the page?
#undef PD_SITE_AT
#define PD_SITE_AT(i) debug_probe_site(page_lo + ((uint32_t)(i) << 1), blk->host + ((uint32_t)(i) << 1))

static __attribute__((noinline)) void PD_DECODE_NAME(cpu_t *restrict cpu, pd_block_t *blk, uint32_t idx,
                                                     uint32_t page_lo) {
    pd_entry_t e;
    uint32_t len = 0;
    uint16_t id = PD_CLASSIFY_NAME(cpu, blk->host, idx, PD_ENTRIES_68K - idx, page_lo, &e, &len);
#ifndef CPU_DECODER_IS_68030
    // The last instruction of a page runs on the generic tier, which latches
    // `ir`: the next page's fetch may fault, and the group-0 frame then
    // holds this opcode.  (Elsewhere `ir` is latched where it can be seen.)
    // So does one that can lead straight to an instruction the debugger
    // probes, in line or by an in-page branch: a stop there shows this one's.
    if (len != 0 && idx + len == PD_ENTRIES_68K)
        id = PD_CROSS;
    else if (__builtin_expect(g_debug_sites, 0)) {
        bool bra = id == PDF_BCC_B_IN || id == PDF_BCC_W_IN || id == PDF_BCC_B_OUT || id == PDF_BCC_W_OUT;
        bool in_page = (id >= PDF_BCC_B_IN && id <= PDF_BCC_B_IN_END) ||
                       (id >= PDF_BCC_W_IN && id <= PDF_BCC_W_IN_END) || id == PDF_DBF_IN || id == PDF_DBCC_IN;
        if ((len != 0 && !bra && PD_SITE_AT(idx + len)) || (in_page && PD_SITE_AT(e.c)))
            id = PD_CROSS;
    }
#endif
    e.id = id;
    // The words this entry was decoded from: the opcode and its extension
    // words, so the debug audit can check every word a handler consumes.
    // T1 entries carry the opcode and its first extension word; T0 shapes
    // carry `len` words.
    for (uint32_t w = 0; w < (len > 2 ? len : 2) && idx + w < PD_ENTRIES_68K; w++)
        blk->raw16[idx + w] = LOAD_BE16(blk->host + ((idx + w) << 1));
    if (__builtin_expect(g_debug_sites, 0) && PD_SITE_AT(idx)) {
        blk->e[idx].id = PD_PROBE; // the generic tier runs it, after the debugger's probe
        predecode_count_decode(PD_ARCH_68K, PD_PROBE);
        return;
    }
    // Elision: retarget a definer whose NZVC result is dead on the sequential
    // path — the successor writes all four unconditionally, reads none, and
    // cannot fault or trap before writing them (§5.3 rule 2).  Level 1 keeps
    // memory-form definers at full flags; level 2 lets their twins run with
    // the slow-path guard (§5.3 rule 3).  A successor the debugger probes may
    // stop the machine before it runs, so the flags in front of it are live.
    int level = predecode_elide_level();
    uint8_t prop = g_cpu_pd_prop[id];
    if (level > 0 && (prop & PD_P_ELIDABLE) && len != 0 && (level >= 2 || !(prop & PD_P_MEMDEF))) {
        uint32_t j = idx + len;
        if (j < PD_ENTRIES_68K) {
            pd_entry_t ej;
            uint32_t lj = 0;
            uint16_t jid = PD_CLASSIFY_NAME(cpu, blk->host, j, PD_ENTRIES_68K - j, page_lo, &ej, &lj);
            uint8_t pj = g_cpu_pd_prop[jid];
            if ((pj & PD_P_WNZVC) && !(pj & PD_P_CANFAULT) && !(g_debug_sites && PD_SITE_AT(j))) {
                e.id = (uint16_t)(id + 1);
                g_pd_stats.elided++;
            }
        }
    }
    // Fusion: a flag setter with an in-page BEQ or BNE behind it runs both
    // (cpu_pd_ids.h, PD_FUSED_*).  Its handler reads the branch's own entry,
    // so that is decoded here (a Bcc fuses with nothing: no recursion past
    // it).  The look-back that protects elision resets the pair when the
    // branch's words change; a branch the debugger probes stays separate.
    uint16_t fused = level > 0 ? g_cpu_pd_fused[e.id] : 0;
    if (fused != 0 && len != 0 && idx + len < PD_ENTRIES_68K) {
        uint32_t j = idx + len;
        pd_entry_t ej;
        uint32_t lj = 0;
        uint16_t jid = PD_CLASSIFY_NAME(cpu, blk->host, j, PD_ENTRIES_68K - j, page_lo, &ej, &lj);
        bool bne = jid == PDF_BCC_B_IN + 6 || jid == PDF_BCC_W_IN + 6;
        bool beq = jid == PDF_BCC_B_IN + 7 || jid == PDF_BCC_W_IN + 7;
        if (bne || beq) {
            if (blk->e[j].id == PD_UNDECODED)
                PD_DECODE_NAME(cpu, blk, j, page_lo);
            if (blk->e[j].id == jid) {
                e.id = (uint16_t)(fused + (beq ? 1 : 0));
                g_pd_stats.fused++;
            }
        }
    }
    blk->e[idx] = e;
    predecode_count_decode(PD_ARCH_68K, id);
}

// ============================================================================
// Operand access by entry field
// ============================================================================

// Register file access by byte offset (a/b fields).
#define PD_R(off)            (*(uint32_t *)((uint8_t *)cpu + (off)))
#define PD_RD(bits, off)     ((UINT(bits))PD_R(off))
#define PD_STD8(off, v)      (PD_R(off) = (PD_R(off) & 0xFFFFFF00u) | (uint8_t)(v))
#define PD_STD16(off, v)     (PD_R(off) = (PD_R(off) & 0xFFFF0000u) | (uint16_t)(v))
#define PD_STD32(off, v)     (PD_R(off) = (uint32_t)(v))
#define PD_STD(bits, off, v) PD_STD##bits(off, v)
#define PD_SP                PD_R(offsetof(cpu_t, a) + 28)

// Operand accesses of the T0 handlers: the core's own accessors (READ / WRITE)
// with their fast path in line, that also report, through the handler's local
// `_slow`, that it was left.  Only then can an access fault or end the
// sprint, so a handler whose accesses all took it need not test for either.
//
// On the 68000 an odd word or long address leaves it too, for cpu_dread* to
// raise the address error, and so does every access after one that did:
// nothing may reach memory once an address error is pending.
#ifdef CPU_DECODER_IS_68030
#define PD_ACCESS_OK(bits, addr, slow) true
#else
#define PD_ACCESS_OK(bits, addr, slow) ((bits) == 8 || (((addr) & 1u) == 0 && !(slow)))
#endif
#define PD_SLOW_READ8(addr)      memory_read_uint8(addr)
#define PD_SLOW_READ16(addr)     cpu_dread16(cpu, addr)
#define PD_SLOW_READ32(addr)     cpu_dread32(cpu, addr)
#define PD_SLOW_WRITE8(addr, v)  memory_write_uint8(addr, v)
#define PD_SLOW_WRITE16(addr, v) cpu_dwrite16(cpu, addr, v)
#define PD_SLOW_WRITE32(addr, v) cpu_dwrite32(cpu, addr, v)
#define PD_DEF_ACCESS(bits)                                                                                            \
    static __attribute__((noinline)) UINT(bits) pd_read_slow##bits(cpu_t *restrict cpu, uint32_t addr) {               \
        (void)cpu;                                                                                                     \
        return PD_SLOW_READ##bits(addr);                                                                               \
    }                                                                                                                  \
    static __attribute__((noinline)) void pd_write_slow##bits(cpu_t *restrict cpu, uint32_t addr, UINT(bits) v) {      \
        (void)cpu;                                                                                                     \
        PD_SLOW_WRITE##bits(addr, v);                                                                                  \
    }                                                                                                                  \
    static inline __attribute__((always_inline)) UINT(bits)                                                            \
        pd_read##bits(cpu_t *restrict cpu, uint32_t addr, bool *slow) {                                                \
        uint32_t masked = addr & g_address_mask;                                                                       \
        uintptr_t base = g_active_read[masked >> MEM_PAGE_SHIFT];                                                      \
        if (__builtin_expect(MEM_ENTRY_IS_RAM(base) && (masked & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - (bits) / 8 &&       \
                                 PD_ACCESS_OK(bits, addr, *slow),                                                      \
                             1))                                                                                       \
            return LOAD_BE##bits(MEM_ENTRY_HOST(base, masked));                                                        \
        *slow = true;                                                                                                  \
        return pd_read_slow##bits(cpu, addr);                                                                          \
    }                                                                                                                  \
    static inline __attribute__((always_inline)) void pd_write##bits(cpu_t *restrict cpu, uint32_t addr, UINT(bits) v, \
                                                                     bool *slow) {                                     \
        uint32_t masked = addr & g_address_mask;                                                                       \
        uintptr_t base = g_active_write[masked >> MEM_PAGE_SHIFT];                                                     \
        if (__builtin_expect(MEM_ENTRY_IS_RAM(base) && (masked & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - (bits) / 8 &&       \
                                 PD_ACCESS_OK(bits, addr, *slow),                                                      \
                             1)) {                                                                                     \
            STORE_BE##bits(MEM_ENTRY_HOST(base, masked), v);                                                           \
            return;                                                                                                    \
        }                                                                                                              \
        *slow = true;                                                                                                  \
        pd_write_slow##bits(cpu, addr, v);                                                                             \
    }
PD_DEF_ACCESS(8)
PD_DEF_ACCESS(16)
PD_DEF_ACCESS(32)

// (An)+ and -(An) loads (calculate_ea semantics: the register moves before
// the read; a faulting read leaves it moved, as read_ea_* does today).
#define PD_DEF_LD_INC_DEC(bits)                                                                                        \
    static inline __attribute__((always_inline)) UINT(bits)                                                            \
        pd_ld_inc##bits(cpu_t *restrict cpu, uint8_t off, bool *slow) {                                                \
        uint32_t ea = PD_R(off);                                                                                       \
        PD_R(off) = ea + (bits) / 8;                                                                                   \
        return pd_read##bits(cpu, ea, slow);                                                                           \
    }                                                                                                                  \
    static inline __attribute__((always_inline)) UINT(bits)                                                            \
        pd_ld_dec##bits(cpu_t *restrict cpu, uint8_t off, bool *slow) {                                                \
        uint32_t ea = PD_R(off) - (bits) / 8;                                                                          \
        PD_R(off) = ea;                                                                                                \
        return pd_read##bits(cpu, ea, slow);                                                                           \
    }
PD_DEF_LD_INC_DEC(8)
PD_DEF_LD_INC_DEC(16)
PD_DEF_LD_INC_DEC(32)

// Destination stores with write_ea_* semantics: a fault already pending
// (an earlier access of the same instruction) aborts before the data cycle
// and restores An; a fault in the write itself restores An too.
#define PD_DEF_ST_INC_DEC(bits)                                                                                        \
    static inline __attribute__((always_inline)) void pd_st_inc##bits(cpu_t *restrict cpu, uint8_t off, UINT(bits) v,  \
                                                                      bool *slow) {                                    \
        uint32_t saved = PD_R(off);                                                                                    \
        uint32_t ea = saved;                                                                                           \
        PD_R(off) = ea + (bits) / 8;                                                                                   \
        if (__builtin_expect(*slow && g_bus_error_pending, 0)) {                                                       \
            PD_R(off) = saved;                                                                                         \
            return;                                                                                                    \
        }                                                                                                              \
        pd_write##bits(cpu, ea, v, slow);                                                                              \
        if (__builtin_expect(*slow && g_bus_error_pending, 0))                                                         \
            PD_R(off) = saved;                                                                                         \
    }                                                                                                                  \
    static inline __attribute__((always_inline)) void pd_st_dec##bits(cpu_t *restrict cpu, uint8_t off, UINT(bits) v,  \
                                                                      bool *slow) {                                    \
        uint32_t saved = PD_R(off);                                                                                    \
        uint32_t ea = saved - (bits) / 8;                                                                              \
        PD_R(off) = ea;                                                                                                \
        if (__builtin_expect(*slow && g_bus_error_pending, 0)) {                                                       \
            PD_R(off) = saved;                                                                                         \
            return;                                                                                                    \
        }                                                                                                              \
        pd_write##bits(cpu, ea, v, slow);                                                                              \
        if (__builtin_expect(*slow && g_bus_error_pending, 0))                                                         \
            PD_R(off) = saved;                                                                                         \
    }
PD_DEF_ST_INC_DEC(8)
PD_DEF_ST_INC_DEC(16)
PD_DEF_ST_INC_DEC(32)

// Source loads by shape.  b = register offset for D/IND/INC/DEC/D16; c = the
// displacement (low 16 bits), the absolute address, or the immediate.
#define PD_LD_D(bits)   PD_RD(bits, e.b)
#define PD_LD_IND(bits) READ##bits(PD_R(e.b))
#define PD_LD_INC(bits) pd_ld_inc##bits(cpu, e.b, &_slow)
#define PD_LD_DEC(bits) pd_ld_dec##bits(cpu, e.b, &_slow)
#define PD_LD_D16(bits) READ##bits(PD_R(e.b) + (uint32_t)(int32_t)(int16_t)e.c)
#define PD_LD_ABS(bits) READ##bits(e.c)
#define PD_LD_IMM(bits) ((UINT(bits))e.c)

// Read-modify-write loads by destination shape (READ_EA without update).
#define PD_RMW_D(bits, DISP)   PD_RD(bits, e.a)
#define PD_RMW_IND(bits, DISP) READ##bits(PD_R(e.a))
#define PD_RMW_INC(bits, DISP) READ##bits(PD_R(e.a))
#define PD_RMW_DEC(bits, DISP) READ##bits(PD_R(e.a) - (bits) / 8)
#define PD_RMW_D16(bits, DISP) READ##bits(PD_R(e.a) + (uint32_t)(DISP))
#define PD_RMW_ABS(bits, DISP) READ##bits(e.c)

// Destination stores by shape (write_ea_* semantics).
#define PD_ST_D(bits, v, DISP) PD_STD(bits, e.a, v)
#define PD_ST_IND(bits, v, DISP)                                                                                       \
    do {                                                                                                               \
        if (__builtin_expect(!g_bus_error_pending, 1))                                                                 \
            WRITE##bits(PD_R(e.a), v);                                                                                 \
    } while (0)
#define PD_ST_INC(bits, v, DISP) pd_st_inc##bits(cpu, e.a, v, &_slow)
#define PD_ST_DEC(bits, v, DISP) pd_st_dec##bits(cpu, e.a, v, &_slow)
#define PD_ST_D16(bits, v, DISP)                                                                                       \
    do {                                                                                                               \
        if (__builtin_expect(!g_bus_error_pending, 1))                                                                 \
            WRITE##bits(PD_R(e.a) + (uint32_t)(DISP), v);                                                              \
    } while (0)
#define PD_ST_ABS(bits, v, DISP)                                                                                       \
    do {                                                                                                               \
        if (__builtin_expect(!g_bus_error_pending, 1))                                                                 \
            WRITE##bits(e.c, v);                                                                                       \
    } while (0)

// Shape facts: does it touch memory; extension words; length in a field.
#define PD_MEM_D   0
#define PD_MEM_IND 1
#define PD_MEM_INC 1
#define PD_MEM_DEC 1
#define PD_MEM_D16 1
#define PD_MEM_ABS 1
#define PD_MEM_IMM 0
#define PD_XW_D    0
#define PD_XW_IND  0
#define PD_XW_INC  0
#define PD_XW_DEC  0
#define PD_XW_D16  1
#define PD_XW_ABS  0 // length carried in the entry (PD_VLEN_*)
#define PD_XW_IMM  0
// Source shapes whose length lives in b (ABS/IMM), destination shapes whose
// length lives in a (ABS).
#define PD_VLEN_S_D   0
#define PD_VLEN_S_IND 0
#define PD_VLEN_S_INC 0
#define PD_VLEN_S_DEC 0
#define PD_VLEN_S_D16 0
#define PD_VLEN_S_ABS 1
#define PD_VLEN_S_IMM 1
#define PD_VLEN_D_D   0
#define PD_VLEN_D_IND 0
#define PD_VLEN_D_INC 0
#define PD_VLEN_D_DEC 0
#define PD_VLEN_D_D16 0
#define PD_VLEN_D_ABS 1

// Length of an ea,Dn form by source shape / of a Dn,ea form by destination shape.
#define PD_LEN_S(SH) (PD_VLEN_S_##SH ? (uint32_t)e.b : (1u + PD_XW_##SH))
#define PD_LEN_D(SH) (PD_VLEN_D_##SH ? (uint32_t)e.a : (1u + PD_XW_##SH))
// Length of a MOVE by both shapes.
#define PD_LEN_MV(S, D) (PD_VLEN_S_##S ? (uint32_t)e.b : PD_VLEN_D_##D ? (uint32_t)e.a : (1u + PD_XW_##S + PD_XW_##D))

// The displacement of a (d16,An) destination: the high half when the
// source also needed c (MOVE (d16,An),(d16,An); #imm.B/W,(d16,An)), else c.
#define PD_DISP_LO      (int32_t) e.c
#define PD_DISP_HI      (int32_t)(int16_t)(e.c >> 16)
#define PD_MV_DDISP_D   PD_DISP_LO
#define PD_MV_DDISP_IND PD_DISP_LO
#define PD_MV_DDISP_INC PD_DISP_LO
#define PD_MV_DDISP_DEC PD_DISP_LO
#define PD_MV_DDISP_D16 PD_DISP_HI
#define PD_MV_DDISP_ABS PD_DISP_LO
#define PD_MV_DDISP_IMM PD_DISP_HI

// Does the source shape step its An (MOVE's roll-back on a fault).
#define PD_MOVES_D   0
#define PD_MOVES_IND 0
#define PD_MOVES_INC 1
#define PD_MOVES_DEC 1
#define PD_MOVES_D16 0
#define PD_MOVES_ABS 0
#define PD_MOVES_IMM 0

// ============================================================================
// Handler plumbing
// ============================================================================

// Address of the instruction being dispatched, and PC materialization
// (§3.5): only handlers that can reach memory, raise, or branch store it.
// Only what a handler needs is computed: ipc comes from the cursor in one
// shift and add (entries are 8 bytes and instruction words 2, so
// page_lo + (cur - blk->e) * 2 = ((uintptr_t)cur >> 2) + ipc_bias).
#define PD_IPC ((uint32_t)((uintptr_t)cur >> 2) + ipc_bias)
#define PD_MAT(len)                                                                                                    \
    do {                                                                                                               \
        uint32_t _ipc = PD_IPC;                                                                                        \
        cpu->instruction_pc = _ipc;                                                                                    \
        cpu->pc = _ipc + 2u * (uint32_t)(len);                                                                         \
        PD_LATCH_IR(_ipc);                                                                                             \
    } while (0)
#define PD_MAT_IF(cond, len)                                                                                           \
    do {                                                                                                               \
        if (cond)                                                                                                      \
            PD_MAT(len);                                                                                               \
    } while (0)

// Sequential advance / branch to an in-page entry / re-derive from cpu->pc.
#define PD_NEXT(len)                                                                                                   \
    do {                                                                                                               \
        cur += (len);                                                                                                  \
        goto top;                                                                                                      \
    } while (0)
#define PD_JUMP_IN(index)                                                                                              \
    do {                                                                                                               \
        cur = blk->e + (index);                                                                                        \
        goto top;                                                                                                      \
    } while (0)
#define PD_JUMP_PC(target)                                                                                             \
    do {                                                                                                               \
        cpu->instruction_pc = PD_IPC;                                                                                  \
        PD_LATCH_IR(PD_IPC);                                                                                           \
        cpu->pc = (target);                                                                                            \
        goto relookup;                                                                                                 \
    } while (0)

// The 68000 latches the instruction register on every fetched instruction
// (the Lisa OS reads it from the group-0 frame; the checkpoint blob carries
// it).  Here it is latched only where it can be seen: before a memory access
// or an exception, before a jump out of the page, in the last slots of a
// sprint and in T1 bodies.  The raw shadow is the word the entry was decoded
// from.
#ifdef CPU_DECODER_IS_68030
#define PD_LATCH_IR(ipc_) ((void)0)
#else
#define PD_LATCH_IR(ipc_)                                                                                              \
    do {                                                                                                               \
        cpu->ir = blk->raw16[cur - blk->e];                                                                            \
        cpu->ir_pc = (ipc_);                                                                                           \
    } while (0)
#endif

// Every T0/T1 body starts here: load the entry, then the debug audit and the
// slow-path flag its accesses set.  PD_ENTER_LEN is for a length that is
// itself read from the entry `e`.
#define PD_LOAD() pd_entry_t e = *cur
#define PD_ENTER_LEN(words)                                                                                            \
    PD_AUDIT_68K(blk, (uint32_t)(cur - blk->e), (words));                                                              \
    bool _slow = false;                                                                                                \
    (void)_slow;                                                                                                       \
    (void)e
#define PD_ENTER(words)                                                                                                \
    PD_LOAD();                                                                                                         \
    PD_ENTER_LEN(words)
// The E2 guard: compute the flags after all if a slow path ran (§5.3 rule 3).
#define PD_FLM (__builtin_expect(_slow, 0))

// ============================================================================
// Operation bodies.  Each takes the loaded source and a flag-liveness
// expression FL (1 = full flags, 0 = elided, PD_FLM = E2 guard); X is
// written exactly where the architecture writes it.
// ============================================================================

// The ALU bodies are cpu_ops.h's: ADD_BODY, SUB_BODY, LOGIC_BODY, CMP_BODY.

// --- ea,Dn (S7P families): a = Dn, source by shape ---
#define PD_B_ADD_EA_DN(bits, SRC, FL)                                                                                  \
    UINT(bits) _d = PD_RD(bits, e.a);                                                                                  \
    UINT(bits) _s = SRC;                                                                                               \
    ADD_BODY(bits, _d, _s, FL, PD_STORE_A)
#define PD_B_SUB_EA_DN(bits, SRC, FL)                                                                                  \
    UINT(bits) _s = SRC;                                                                                               \
    UINT(bits) _d = PD_RD(bits, e.a);                                                                                  \
    SUB_BODY(bits, _d, _s, FL, PD_STORE_A)
#define PD_B_AND_EA_DN(bits, SRC, FL)                                                                                  \
    UINT(bits) _d = PD_RD(bits, e.a);                                                                                  \
    UINT(bits) _s = SRC;                                                                                               \
    LOGIC_BODY(bits, _d, _s, &, FL, PD_STORE_A)
#define PD_B_OR_EA_DN(bits, SRC, FL)                                                                                   \
    UINT(bits) _d = PD_RD(bits, e.a);                                                                                  \
    UINT(bits) _s = SRC;                                                                                               \
    LOGIC_BODY(bits, _d, _s, |, FL, PD_STORE_A)
#define PD_B_CMP_EA_DN(bits, SRC, FL)                                                                                  \
    UINT(bits) _s = SRC;                                                                                               \
    UINT(bits) _d = PD_RD(bits, e.a);                                                                                  \
    (void)_d;                                                                                                          \
    (void)_s;                                                                                                          \
    CMP_BODY(bits, _d, _s, FL)
#define PD_B_TST(bits, SRC, FL)                                                                                        \
    UINT(bits) _s = SRC;                                                                                               \
    (void)_s;                                                                                                          \
    TST_BODY(_s, FL)
#define PD_B_CMPA(bits, SRC, FL)                                                                                       \
    UINT(bits) _s = SRC;                                                                                               \
    (void)_s;                                                                                                          \
    CMP_BODY(32, PD_R(e.a), (uint32_t)(int32_t)(INT(bits))_s, FL)
#define PD_B_MULU(bits, SRC, FL) MUL_W_BODY(uint, SRC, PD_R(e.a), FL)
#define PD_B_MULS(bits, SRC, FL) MUL_W_BODY(int, SRC, PD_R(e.a), FL)
#define PD_STORE_A(bits, v)      PD_STD(bits, e.a, v)

// --- S7S singles ---
// MOVEA / ADDA / SUBA: cpu_ops.h's bodies, An by offset.
#define PD_B_MOVEA(bits, SRC) MOVEA_BODY(bits, SRC, PD_R(e.a))
#define PD_B_ADDA(bits, SRC)  ADDA_BODY(bits, SRC, PD_R(e.a))
#define PD_B_SUBA(bits, SRC)  SUBA_BODY(bits, SRC, PD_R(e.a))
// Division: cpu_ops.h's DIVU_W_BODY / DIVS_W_BODY, the divide-by-zero trap
// with PC materialized first.  The ids are never elided and count as
// faulting for their predecessor.
#define PD_DIV_ZERO                                                                                                    \
    do {                                                                                                               \
        PD_MAT(_len);                                                                                                  \
        EXC_DIVIDE_BY_ZERO();                                                                                          \
        goto relookup;                                                                                                 \
    } while (0)
#define PD_B_DIVU(bits, SRC) DIVU_W_BODY(SRC, PD_R(e.a), PD_DIV_ZERO)
#define PD_B_DIVS(bits, SRC) DIVS_W_BODY(SRC, PD_R(e.a), PD_DIV_ZERO)

// --- Dn,ea read-modify-write (D6P families): b = Dn, destination by shape ---
#define PD_B_ADD_DN_EA(bits, DST, FL)                                                                                  \
    UINT(bits) _d = PD_RMW_##DST(bits, PD_DISP_LO);                                                                    \
    UINT(bits) _s = PD_RD(bits, e.b);                                                                                  \
    ADD_BODY(bits, _d, _s, FL, PD_STORE_DST_##DST)
#define PD_B_SUB_DN_EA(bits, DST, FL)                                                                                  \
    UINT(bits) _d = PD_RMW_##DST(bits, PD_DISP_LO);                                                                    \
    UINT(bits) _s = PD_RD(bits, e.b);                                                                                  \
    SUB_BODY(bits, _d, _s, FL, PD_STORE_DST_##DST)
#define PD_B_AND_DN_EA(bits, DST, FL)                                                                                  \
    UINT(bits) _d = PD_RMW_##DST(bits, PD_DISP_LO);                                                                    \
    UINT(bits) _s = PD_RD(bits, e.b);                                                                                  \
    LOGIC_BODY(bits, _d, _s, &, FL, PD_STORE_DST_##DST)
#define PD_B_OR_DN_EA(bits, DST, FL)                                                                                   \
    UINT(bits) _d = PD_RMW_##DST(bits, PD_DISP_LO);                                                                    \
    UINT(bits) _s = PD_RD(bits, e.b);                                                                                  \
    LOGIC_BODY(bits, _d, _s, |, FL, PD_STORE_DST_##DST)
#define PD_B_EOR_DN_EA(bits, DST, FL)                                                                                  \
    UINT(bits) _d = PD_RMW_##DST(bits, PD_DISP_LO);                                                                    \
    UINT(bits) _s = PD_RD(bits, e.b);                                                                                  \
    LOGIC_BODY(bits, _d, _s, ^, FL, PD_STORE_DST_##DST)
// The stores by destination shape (displacement low/high per family).
#define PD_STORE_DST_D(bits, v)   PD_ST_D(bits, v, 0)
#define PD_STORE_DST_IND(bits, v) PD_ST_IND(bits, v, 0)
#define PD_STORE_DST_INC(bits, v) PD_ST_INC(bits, v, 0)
#define PD_STORE_DST_DEC(bits, v) PD_ST_DEC(bits, v, 0)
#define PD_STORE_DST_D16(bits, v) PD_ST_D16(bits, v, _disp)
#define PD_STORE_DST_ABS(bits, v) PD_ST_ABS(bits, v, 0)

// --- #imm,ea (D6P families): c = immediate (low 16 with the d16 above it) ---
#define PD_B_ADDI(bits, DST, FL)                                                                                       \
    UINT(bits) _s = (UINT(bits))e.c;                                                                                   \
    UINT(bits) _d = PD_RMW_##DST(bits, PD_DISP_HI);                                                                    \
    ADD_BODY(bits, _d, _s, FL, PD_STORE_DST_##DST)
#define PD_B_SUBI(bits, DST, FL)                                                                                       \
    UINT(bits) _s = (UINT(bits))e.c;                                                                                   \
    UINT(bits) _d = PD_RMW_##DST(bits, PD_DISP_HI);                                                                    \
    SUB_BODY(bits, _d, _s, FL, PD_STORE_DST_##DST)
#define PD_B_ANDI(bits, DST, FL)                                                                                       \
    UINT(bits) _s = (UINT(bits))e.c;                                                                                   \
    UINT(bits) _d = PD_RMW_##DST(bits, PD_DISP_HI);                                                                    \
    LOGIC_BODY(bits, _d, _s, &, FL, PD_STORE_DST_##DST)
#define PD_B_ORI(bits, DST, FL)                                                                                        \
    UINT(bits) _s = (UINT(bits))e.c;                                                                                   \
    UINT(bits) _d = PD_RMW_##DST(bits, PD_DISP_HI);                                                                    \
    LOGIC_BODY(bits, _d, _s, |, FL, PD_STORE_DST_##DST)
#define PD_B_EORI(bits, DST, FL)                                                                                       \
    UINT(bits) _s = (UINT(bits))e.c;                                                                                   \
    UINT(bits) _d = PD_RMW_##DST(bits, PD_DISP_HI);                                                                    \
    LOGIC_BODY(bits, _d, _s, ^, FL, PD_STORE_DST_##DST)
// CMPI reads its operand with update ((An)+ / -(An) move like a source).
#define PD_B_CMPI(bits, DST, FL)                                                                                       \
    UINT(bits) _s = (UINT(bits))e.c;                                                                                   \
    UINT(bits) _d = PD_CMPI_LD_##DST(bits);                                                                            \
    (void)_d;                                                                                                          \
    (void)_s;                                                                                                          \
    CMP_BODY(bits, _d, _s, FL)
#define PD_CMPI_LD_D(bits)   PD_RD(bits, e.a)
#define PD_CMPI_LD_IND(bits) READ##bits(PD_R(e.a))
#define PD_CMPI_LD_INC(bits) pd_ld_inc##bits(cpu, e.a, &_slow)
#define PD_CMPI_LD_DEC(bits) pd_ld_dec##bits(cpu, e.a, &_slow)
#define PD_CMPI_LD_D16(bits) READ##bits(PD_R(e.a) + (uint32_t)PD_DISP_HI)
#define PD_CMPI_LD_ABS(bits) READ##bits(e.c)

// --- ADDQ/SUBQ #q,ea (D6P): b = q ---
#define PD_B_ADDQ(bits, DST, FL)                                                                                       \
    UINT(bits) _s = (UINT(bits))e.b;                                                                                   \
    UINT(bits) _d = PD_RMW_##DST(bits, PD_DISP_LO);                                                                    \
    ADD_BODY(bits, _d, _s, FL, PD_STORE_DST_##DST)
#define PD_B_SUBQ(bits, DST, FL)                                                                                       \
    UINT(bits) _s = (UINT(bits))e.b;                                                                                   \
    UINT(bits) _d = PD_RMW_##DST(bits, PD_DISP_LO);                                                                    \
    SUB_BODY(bits, _d, _s, FL, PD_STORE_DST_##DST)
// --- CLR ea (D6P) and MOVE: cpu_ops.h's CLR_BODY / MOVE_BODY.  The E2 twin
//     sets the flags after the store (FLA = PD_FLM), the others before it ---
#define PD_B_CLR(bits, DST, FLB, FLA) CLR_BODY(bits, PD_STORE_DST_##DST, FLB, FLA)
// MOVE: one family per destination shape, 7 source shapes; _disp the
// destination's (d16,An) displacement (the high half when the source also
// needed c).
#define PD_B_MOVE(bits, SRC, DST, FLB, FLA)                                                                            \
    uint32_t _disp = (uint32_t)(PD_MV_DDISP_##SRC);                                                                    \
    (void)_disp;                                                                                                       \
    MOVE_BODY(bits, PD_MOVES_##SRC, PD_R(e.b), PD_LD_##SRC(bits), PD_STORE_DST_##DST, FLB, FLA)

// ============================================================================
// Case stamping
// ============================================================================

// One case: enter, materialize PC when memory is involved, run, advance.
#define PD_CASE(ID, MEM, LEN, BITS, BODY)                                                                              \
    case ID: {                                                                                                         \
        PD_LOAD();                                                                                                     \
        uint32_t _len = (LEN);                                                                                         \
        PD_ENTER_LEN(_len);                                                                                            \
        PD_MAT_IF(MEM, _len);                                                                                          \
        BODY;                                                                                                          \
        PD_NEXT(_len);                                                                                                 \
    }

// ea,Dn pairs: seven source shapes, full and no-flags twins.
#define PD_S7P_PAIR(FAM, SH, BITS, BODY)                                                                               \
    PD_CASE(PD_ID_S7P(FAM, PD_SH_##SH), PD_MEM_##SH, PD_LEN_S(SH), BITS, BODY(BITS, PD_LD_##SH(BITS), 1))              \
    PD_CASE(PD_ID_S7P(FAM, PD_SH_##SH) + 1, PD_MEM_##SH, PD_LEN_S(SH), BITS,                                           \
            BODY(BITS, PD_LD_##SH(BITS), PD_MEM_##SH ? PD_FLM : 0))
#define PD_S7P(FAM, BITS, BODY)                                                                                        \
    PD_S7P_PAIR(FAM, D, BITS, BODY)                                                                                    \
    PD_S7P_PAIR(FAM, IND, BITS, BODY)                                                                                  \
    PD_S7P_PAIR(FAM, INC, BITS, BODY)                                                                                  \
    PD_S7P_PAIR(FAM, DEC, BITS, BODY)                                                                                  \
    PD_S7P_PAIR(FAM, D16, BITS, BODY)                                                                                  \
    PD_S7P_PAIR(FAM, ABS, BITS, BODY)                                                                                  \
    PD_S7P_PAIR(FAM, IMM, BITS, BODY)

// ea,An singles.
#define PD_S7S_ONE(FAM, SH, BITS, BODY)                                                                                \
    PD_CASE(PD_ID_S7S(FAM, PD_SH_##SH), PD_MEM_##SH, PD_LEN_S(SH), BITS, BODY(BITS, PD_LD_##SH(BITS)))
#define PD_S7S(FAM, BITS, BODY)                                                                                        \
    PD_S7S_ONE(FAM, D, BITS, BODY)                                                                                     \
    PD_S7S_ONE(FAM, IND, BITS, BODY)                                                                                   \
    PD_S7S_ONE(FAM, INC, BITS, BODY)                                                                                   \
    PD_S7S_ONE(FAM, DEC, BITS, BODY)                                                                                   \
    PD_S7S_ONE(FAM, D16, BITS, BODY)                                                                                   \
    PD_S7S_ONE(FAM, ABS, BITS, BODY)                                                                                   \
    PD_S7S_ONE(FAM, IMM, BITS, BODY)

// Dn,ea / #imm,ea / ADDQ / CLR pairs: six destination shapes.  DISP names
// the (d16,An) displacement macro the family's stores use.
// LEN is the length expression: PD_LEN_D(SH) when it follows from the
// destination shape (Dn,ea / ADDQ / CLR), PD_LEN_B for the #imm,ea families
// whose classifier stores the total length in b.
#define PD_LEN_B(SH) ((uint32_t)e.b)
#define PD_D6P_PAIR(FAM, SH, BITS, BODY, DISP, LEN)                                                                    \
    PD_CASE(PD_ID_D6P(FAM, PD_SH_##SH), PD_MEM_##SH, LEN(SH), BITS, uint32_t _disp = (uint32_t)(DISP); (void)_disp;    \
            BODY(BITS, SH, 1))                                                                                         \
    PD_CASE(PD_ID_D6P(FAM, PD_SH_##SH) + 1, PD_MEM_##SH, LEN(SH), BITS, uint32_t _disp = (uint32_t)(DISP);             \
            (void)_disp; BODY(BITS, SH, PD_MEM_##SH ? PD_FLM : 0))
#define PD_D6P_LEN(FAM, BITS, BODY, DISP, LEN)                                                                         \
    PD_D6P_PAIR(FAM, D, BITS, BODY, DISP, LEN)                                                                         \
    PD_D6P_PAIR(FAM, IND, BITS, BODY, DISP, LEN)                                                                       \
    PD_D6P_PAIR(FAM, INC, BITS, BODY, DISP, LEN)                                                                       \
    PD_D6P_PAIR(FAM, DEC, BITS, BODY, DISP, LEN)                                                                       \
    PD_D6P_PAIR(FAM, D16, BITS, BODY, DISP, LEN)                                                                       \
    PD_D6P_PAIR(FAM, ABS, BITS, BODY, DISP, LEN)
#define PD_D6P(FAM, BITS, BODY, DISP) PD_D6P_LEN(FAM, BITS, BODY, DISP, PD_LEN_D)
#define PD_D6P_IMM(FAM, BITS, BODY)   PD_D6P_LEN(FAM, BITS, BODY, PD_DISP_HI, PD_LEN_B)

// CLR: a D6P family whose twin sets its flags after the store.
#define PD_CLR_PAIR(FAM, SH, BITS)                                                                                     \
    PD_CASE(PD_ID_D6P(FAM, PD_SH_##SH), PD_MEM_##SH, PD_LEN_D(SH), BITS, uint32_t _disp = (uint32_t)PD_DISP_LO;        \
            (void)_disp; PD_B_CLR(BITS, SH, 1, 0))                                                                     \
    PD_CASE(PD_ID_D6P(FAM, PD_SH_##SH) + 1, PD_MEM_##SH, PD_LEN_D(SH), BITS, uint32_t _disp = (uint32_t)PD_DISP_LO;    \
            (void)_disp; PD_B_CLR(BITS, SH, 0, PD_MEM_##SH ? PD_FLM : 0))
#define PD_CLR(FAM, BITS)                                                                                              \
    PD_CLR_PAIR(FAM, D, BITS)                                                                                          \
    PD_CLR_PAIR(FAM, IND, BITS)                                                                                        \
    PD_CLR_PAIR(FAM, INC, BITS)                                                                                        \
    PD_CLR_PAIR(FAM, DEC, BITS)                                                                                        \
    PD_CLR_PAIR(FAM, D16, BITS)                                                                                        \
    PD_CLR_PAIR(FAM, ABS, BITS)

// MOVE: 6 destination families × 7 source shapes × 2.
#define PD_MV_PAIR(FAMD, S, D, BITS)                                                                                   \
    PD_CASE(PD_ID_S7P(FAMD, PD_SH_##S), PD_MEM_##S || PD_MEM_##D, PD_LEN_MV(S, D), BITS, PD_B_MOVE(BITS, S, D, 1, 0))  \
    PD_CASE(PD_ID_S7P(FAMD, PD_SH_##S) + 1, PD_MEM_##S || PD_MEM_##D, PD_LEN_MV(S, D), BITS,                           \
            PD_B_MOVE(BITS, S, D, 0, (PD_MEM_##S || PD_MEM_##D) ? PD_FLM : 0))
#define PD_MV_DST(FAMD, DSH, BITS)                                                                                     \
    PD_MV_PAIR(FAMD, D, DSH, BITS)                                                                                     \
    PD_MV_PAIR(FAMD, IND, DSH, BITS)                                                                                   \
    PD_MV_PAIR(FAMD, INC, DSH, BITS)                                                                                   \
    PD_MV_PAIR(FAMD, DEC, DSH, BITS)                                                                                   \
    PD_MV_PAIR(FAMD, D16, DSH, BITS)                                                                                   \
    PD_MV_PAIR(FAMD, ABS, DSH, BITS)                                                                                   \
    PD_MV_PAIR(FAMD, IMM, DSH, BITS)
#define PD_MV_SIZE(SZ, BITS)                                                                                           \
    PD_MV_DST(MOVE_##SZ##_D, D, BITS)                                                                                  \
    PD_MV_DST(MOVE_##SZ##_IND, IND, BITS)                                                                              \
    PD_MV_DST(MOVE_##SZ##_INC, INC, BITS)                                                                              \
    PD_MV_DST(MOVE_##SZ##_DEC, DEC, BITS)                                                                              \
    PD_MV_DST(MOVE_##SZ##_D16, D16, BITS)                                                                              \
    PD_MV_DST(MOVE_##SZ##_ABS, ABS, BITS)

// Register-only pairs (a = Dn).
#define PD_PAIR(FAM, BITS, BODY)                                                                                       \
    PD_CASE(PDF_##FAM, 0, 1, BITS, BODY(BITS, 1))                                                                      \
    PD_CASE(PDF_##FAM + 1, 0, 1, BITS, BODY(BITS, 0))

// --- register-only unary bodies: cpu_ops.h's, the register by offset ---
#define PD_B_NEG(bits, FL)    NEG_BODY(bits, PD_RD(bits, e.a), PD_STORE_A, FL)
#define PD_B_NOT(bits, FL)    NOT_BODY(bits, PD_RD(bits, e.a), PD_STORE_A, FL)
#define PD_B_EXT_W(bits, FL)  EXT_BODY(16, S_EXT_8TO16(PD_R(e.a)), PD_STORE_A, FL)
#define PD_B_EXT_L(bits, FL)  EXT_BODY(32, S_EXT_16TO32(PD_R(e.a)), PD_STORE_A, FL)
#define PD_B_EXTB_L(bits, FL) EXT_BODY(32, (int32_t)(int8_t)PD_R(e.a), PD_STORE_A, FL)
#define PD_B_SWAP(bits, FL)   SWAP_BODY(PD_R(e.a), FL)
#define PD_B_MOVEQ(bits, FL)  EXT_BODY(32, e.c, PD_STORE_A, FL)

// --- shifts and rotates: the shared bodies of cpu_ops.h (SHIFT_R_BODY,
//     ASL_BODY, LSL_BODY, ROTATE_BODY) with the register by offset; the count
//     is the immediate in b or Dx & 63 through b ---
#define PD_CNT_I                     ((uint32_t)e.b)
#define PD_CNT_R                     (PD_R(e.b) & 0x3Fu)
#define PD_B_SHR(bits, CNT, OPX, FL) SHIFT_R_BODY(bits, PD_RD(bits, e.a), PD_STORE_A, CNT, OPX, FL)
#define PD_B_ASL(bits, CNT, OPX, FL) ASL_BODY(bits, PD_RD(bits, e.a), PD_STORE_A, CNT, OPX, FL)
#define PD_B_LSL(bits, CNT, OPX, FL) LSL_BODY(bits, PD_RD(bits, e.a), PD_STORE_A, CNT, OPX, FL)
#define PD_B_ROT(bits, CNT, SHIFT_EXPR, CARRY_EXPR, FL)                                                                \
    ROTATE_BODY(bits, PD_RD(bits, e.a), PD_STORE_A, CNT, SHIFT_EXPR, CARRY_EXPR, FL)
// The per-size shift expressions, as the switch core spells them.
#define PD_ASR_EXPR8  ((int8_t)d >> MIN(c, 7))
#define PD_ASR_EXPR16 ((int16_t)d >> MIN(c, 15))
#define PD_ASR_EXPR32 ((int32_t)d >> MIN(c, 31))
#define PD_LSR_EXPR8  (c > 7 ? 0 : d >> c)
#define PD_LSR_EXPR16 (c > 15 ? 0 : d >> c)
#define PD_LSR_EXPR32 (c > 31 ? 0 : d >> c)
#define PD_SL_EXPR8   (c < 8 ? d << c : 0)
#define PD_SL_EXPR16  (c < 16 ? d << c : 0)
#define PD_SL_EXPR32  (c < 32 ? d << c : 0)
#define PD_SHIFT_PAIRS(SZ, BITS)                                                                                       \
    PD_CASE(PDF_ASR_##SZ##_I, 0, 1, BITS, PD_B_SHR(BITS, PD_CNT_I, PD_ASR_EXPR##BITS, 1))                              \
    PD_CASE(PDF_ASR_##SZ##_I + 1, 0, 1, BITS, PD_B_SHR(BITS, PD_CNT_I, PD_ASR_EXPR##BITS, 0))                          \
    PD_CASE(PDF_ASR_##SZ##_R, 0, 1, BITS, PD_B_SHR(BITS, PD_CNT_R, PD_ASR_EXPR##BITS, 1))                              \
    PD_CASE(PDF_ASR_##SZ##_R + 1, 0, 1, BITS, PD_B_SHR(BITS, PD_CNT_R, PD_ASR_EXPR##BITS, 0))                          \
    PD_CASE(PDF_LSR_##SZ##_I, 0, 1, BITS, PD_B_SHR(BITS, PD_CNT_I, PD_LSR_EXPR##BITS, 1))                              \
    PD_CASE(PDF_LSR_##SZ##_I + 1, 0, 1, BITS, PD_B_SHR(BITS, PD_CNT_I, PD_LSR_EXPR##BITS, 0))                          \
    PD_CASE(PDF_LSR_##SZ##_R, 0, 1, BITS, PD_B_SHR(BITS, PD_CNT_R, PD_LSR_EXPR##BITS, 1))                              \
    PD_CASE(PDF_LSR_##SZ##_R + 1, 0, 1, BITS, PD_B_SHR(BITS, PD_CNT_R, PD_LSR_EXPR##BITS, 0))                          \
    PD_CASE(PDF_ASL_##SZ##_I, 0, 1, BITS, PD_B_ASL(BITS, PD_CNT_I, PD_SL_EXPR##BITS, 1))                               \
    PD_CASE(PDF_ASL_##SZ##_I + 1, 0, 1, BITS, PD_B_ASL(BITS, PD_CNT_I, PD_SL_EXPR##BITS, 0))                           \
    PD_CASE(PDF_ASL_##SZ##_R, 0, 1, BITS, PD_B_ASL(BITS, PD_CNT_R, PD_SL_EXPR##BITS, 1))                               \
    PD_CASE(PDF_ASL_##SZ##_R + 1, 0, 1, BITS, PD_B_ASL(BITS, PD_CNT_R, PD_SL_EXPR##BITS, 0))                           \
    PD_CASE(PDF_LSL_##SZ##_I, 0, 1, BITS, PD_B_LSL(BITS, PD_CNT_I, PD_SL_EXPR##BITS, 1))                               \
    PD_CASE(PDF_LSL_##SZ##_I + 1, 0, 1, BITS, PD_B_LSL(BITS, PD_CNT_I, PD_SL_EXPR##BITS, 0))                           \
    PD_CASE(PDF_LSL_##SZ##_R, 0, 1, BITS, PD_B_LSL(BITS, PD_CNT_R, PD_SL_EXPR##BITS, 1))                               \
    PD_CASE(PDF_LSL_##SZ##_R + 1, 0, 1, BITS, PD_B_LSL(BITS, PD_CNT_R, PD_SL_EXPR##BITS, 0))                           \
    PD_CASE(PDF_ROR_##SZ##_I, 0, 1, BITS, PD_B_ROT(BITS, PD_CNT_I, ROR_EXPR(BITS), ROR_CARRY(BITS), 1))                \
    PD_CASE(PDF_ROR_##SZ##_I + 1, 0, 1, BITS, PD_B_ROT(BITS, PD_CNT_I, ROR_EXPR(BITS), ROR_CARRY(BITS), 0))            \
    PD_CASE(PDF_ROR_##SZ##_R, 0, 1, BITS, PD_B_ROT(BITS, PD_CNT_R, ROR_EXPR(BITS), ROR_CARRY(BITS), 1))                \
    PD_CASE(PDF_ROR_##SZ##_R + 1, 0, 1, BITS, PD_B_ROT(BITS, PD_CNT_R, ROR_EXPR(BITS), ROR_CARRY(BITS), 0))            \
    PD_CASE(PDF_ROL_##SZ##_I, 0, 1, BITS, PD_B_ROT(BITS, PD_CNT_I, ROL_EXPR(BITS), ROL_CARRY(BITS), 1))                \
    PD_CASE(PDF_ROL_##SZ##_I + 1, 0, 1, BITS, PD_B_ROT(BITS, PD_CNT_I, ROL_EXPR(BITS), ROL_CARRY(BITS), 0))            \
    PD_CASE(PDF_ROL_##SZ##_R, 0, 1, BITS, PD_B_ROT(BITS, PD_CNT_R, ROL_EXPR(BITS), ROL_CARRY(BITS), 1))                \
    PD_CASE(PDF_ROL_##SZ##_R + 1, 0, 1, BITS, PD_B_ROT(BITS, PD_CNT_R, ROL_EXPR(BITS), ROL_CARRY(BITS), 0))

// --- bit operations on Dn: cpu_ops.h's BTST_BODY / BIT_BODY over the
//     register by offset (the bit number is already reduced to 0-31) ---
#define PD_B_BTST(bits, BIT, FL)                                                                                       \
    uint32_t mask = 1u << (BIT);                                                                                       \
    BTST_BODY(32, mask, PD_R(e.a), FL)
#define PD_B_BITOP(bits, BIT, OPX, FL)                                                                                 \
    uint32_t mask = 1u << (BIT);                                                                                       \
    BIT_BODY(32, mask, PD_R(e.a), OPX, PD_STORE_A, FL)
#define PD_BIT_I ((uint32_t)e.b)
#define PD_BIT_D (PD_R(e.b) & 0x1Fu)

// --- CMPM (Ay)+,(Ax)+: a = Ax, b = Ay ---
#define PD_B_CMPM(bits, FL)                                                                                            \
    uint32_t _sv_ay = PD_R(e.b), _sv_ax = PD_R(e.a);                                                                   \
    UINT(bits) _s = READ##bits(PD_R(e.b));                                                                             \
    PD_R(e.b) += (bits) / 8;                                                                                           \
    UINT(bits) _d = READ##bits(PD_R(e.a));                                                                             \
    PD_R(e.a) += (bits) / 8;                                                                                           \
    if (__builtin_expect(g_bus_error_pending, 0)) {                                                                    \
        PD_R(e.b) = _sv_ay;                                                                                            \
        PD_R(e.a) = _sv_ax;                                                                                            \
    }                                                                                                                  \
    (void)_d;                                                                                                          \
    (void)_s;                                                                                                          \
    CMP_BODY(bits, _d, _s, FL)

// --- MOVEM: cpu_internal.h's transfers (movem_load, movem_store,
//     movem_store_predec) with the mask and the resolved address ---
// Memory to registers; postinc_off >= 0 is (An)+'s register, which the
// caller has already stepped as calculate_ea does: a fault puts it back (the
// retry steps it), success leaves it past the last operand.
static inline void pd_movem_to_regs(cpu_t *restrict cpu, uint16_t mask, uint32_t ea, int bits, int postinc_off) {
    uint32_t ea0 = ea;
    bool ok = movem_load(cpu, mask, &ea, bits);
    if (postinc_off >= 0)
        PD_R((uint8_t)postinc_off) = ok ? ea : ea0;
}

// Program flow: cpu_ops.h's PUSH32_BODY, BCC_BODY, DBCC_BODY, CALL_BODY,
// JMP_BODY and RET_BODY with the entry's targets: an in-page entry index
// (_IN) or a guest address (_OUT).
#define PD_PUSH32(v)                                                                                                   \
    do {                                                                                                               \
        PUSH32_BODY(PD_SP, v)                                                                                          \
    } while (0)
#define PD_STORE_B(bits, v) PD_STD(bits, e.b, v)

// Bcc by condition: one _IN and one _OUT case each; cond 0 is BRA.
#define PD_BCC_CASES(SZ, COND)                                                                                         \
    case PDF_BCC_##SZ##_IN + (COND): {                                                                                 \
        PD_ENTER(e.a);                                                                                                 \
        BCC_BODY(conditional_test(cpu, (COND)), PD_JUMP_IN(e.c), PD_NEXT(e.a));                                        \
    }                                                                                                                  \
    case PDF_BCC_##SZ##_OUT + (COND): {                                                                                \
        PD_ENTER(e.a);                                                                                                 \
        BCC_BODY(conditional_test(cpu, (COND)), PD_JUMP_PC(e.c), PD_NEXT(e.a));                                        \
    }
#define PD_BCC_ALL(SZ)                                                                                                 \
    PD_BCC_CASES(SZ, 0)                                                                                                \
    PD_BCC_CASES(SZ, 2)                                                                                                \
    PD_BCC_CASES(SZ, 3)                                                                                                \
    PD_BCC_CASES(SZ, 4)                                                                                                \
    PD_BCC_CASES(SZ, 5)                                                                                                \
    PD_BCC_CASES(SZ, 6)                                                                                                \
    PD_BCC_CASES(SZ, 7)                                                                                                \
    PD_BCC_CASES(SZ, 8)                                                                                                \
    PD_BCC_CASES(SZ, 9)                                                                                                \
    PD_BCC_CASES(SZ, 10)                                                                                               \
    PD_BCC_CASES(SZ, 11)                                                                                               \
    PD_BCC_CASES(SZ, 12)                                                                                               \
    PD_BCC_CASES(SZ, 13)                                                                                               \
    PD_BCC_CASES(SZ, 14)                                                                                               \
    PD_BCC_CASES(SZ, 15)

// A flag setter and the in-page BNE (slot 2k) or BEQ (2k + 1) behind it: the
// setter's body, then the branch from its own entry without a dispatch.  The
// slots at the end of a sprint never get here (PD_LAST_SLOTS), so the second
// instruction always has its slot; after a slow path, which may have ended
// the sprint, the branch is left to the loop.
#define PD_FUSED_CASE(ID, MEM, LEN, BODY, COND)                                                                        \
    case ID: {                                                                                                         \
        PD_LOAD();                                                                                                     \
        uint32_t _len = (LEN);                                                                                         \
        PD_ENTER_LEN(_len);                                                                                            \
        PD_MAT_IF(MEM, _len);                                                                                          \
        BODY;                                                                                                          \
        cur += _len;                                                                                                   \
        if (__builtin_expect(_slow, 0))                                                                                \
            goto top;                                                                                                  \
        PD_AUDIT_68K(blk, (uint32_t)(cur - blk->e), cur->a);                                                           \
        *instructions = left - 2;                                                                                      \
        if (COND)                                                                                                      \
            cur = blk->e + cur->c;                                                                                     \
        else                                                                                                           \
            cur += cur->a;                                                                                             \
        goto top;                                                                                                      \
    }
#define PD_FUSED_PAIR(FAM, SH, LEN, BODY)                                                                              \
    PD_FUSED_CASE(PDF_FUSED_##FAM + 2 * PD_SH_##SH, PD_MEM_##SH, LEN, BODY, !CC_Z)                                     \
    PD_FUSED_CASE(PDF_FUSED_##FAM + 2 * PD_SH_##SH + 1, PD_MEM_##SH, LEN, BODY, CC_Z)
// The three layouts: ea,Dn sources; MOVE ea,Dn; #imm / #q to a destination.
#define PD_FUSED_S(FAM, SH, BITS, BODY) PD_FUSED_PAIR(FAM, SH, PD_LEN_S(SH), BODY(BITS, PD_LD_##SH(BITS), 1))
#define PD_FUSED_M(FAM, SH, BITS)       PD_FUSED_PAIR(FAM, SH, PD_LEN_MV(SH, D), PD_B_MOVE(BITS, SH, D, 1, 0))
#define PD_FUSED_D(FAM, SH, BITS, BODY, DISP, LEN)                                                                     \
    PD_FUSED_PAIR(FAM, SH, LEN(SH), uint32_t _disp = (uint32_t)(DISP); (void)_disp; BODY(BITS, SH, 1))
#define PD_FUSED_S7P_CASES(FAM, BITS, BODY)                                                                            \
    PD_FUSED_S(FAM, D, BITS, BODY)                                                                                     \
    PD_FUSED_S(FAM, IND, BITS, BODY)                                                                                   \
    PD_FUSED_S(FAM, INC, BITS, BODY)                                                                                   \
    PD_FUSED_S(FAM, DEC, BITS, BODY)                                                                                   \
    PD_FUSED_S(FAM, D16, BITS, BODY)                                                                                   \
    PD_FUSED_S(FAM, ABS, BITS, BODY)                                                                                   \
    PD_FUSED_S(FAM, IMM, BITS, BODY)
#define PD_FUSED_MOVE_CASES(FAM, BITS)                                                                                 \
    PD_FUSED_M(FAM, D, BITS)                                                                                           \
    PD_FUSED_M(FAM, IND, BITS)                                                                                         \
    PD_FUSED_M(FAM, INC, BITS)                                                                                         \
    PD_FUSED_M(FAM, DEC, BITS)                                                                                         \
    PD_FUSED_M(FAM, D16, BITS)                                                                                         \
    PD_FUSED_M(FAM, ABS, BITS)                                                                                         \
    PD_FUSED_M(FAM, IMM, BITS)
#define PD_FUSED_D6P_CASES(FAM, BITS, BODY, DISP, LEN)                                                                 \
    PD_FUSED_D(FAM, D, BITS, BODY, DISP, LEN)                                                                          \
    PD_FUSED_D(FAM, IND, BITS, BODY, DISP, LEN)                                                                        \
    PD_FUSED_D(FAM, INC, BITS, BODY, DISP, LEN)                                                                        \
    PD_FUSED_D(FAM, DEC, BITS, BODY, DISP, LEN)                                                                        \
    PD_FUSED_D(FAM, D16, BITS, BODY, DISP, LEN)                                                                        \
    PD_FUSED_D(FAM, ABS, BITS, BODY, DISP, LEN)
#define PD_FUSED_IMM_CASES(FAM, BITS, BODY) PD_FUSED_D6P_CASES(FAM, BITS, BODY, PD_DISP_HI, PD_LEN_B)
#define PD_FUSED_Q_CASES(FAM, BITS, BODY)   PD_FUSED_D6P_CASES(FAM, BITS, BODY, PD_DISP_LO, PD_LEN_D)

// The T1 case body: materialize PC, bind opcode/ext_word, run the leaf.
#define PD_T1_BODY(OPX)                                                                                                \
    do {                                                                                                               \
        PD_ENTER(2);                                                                                                   \
        uint32_t ipc = PD_IPC;                                                                                         \
        PD_LATCH_IR(ipc);                                                                                              \
        uint16_t opcode = (uint16_t)e.c;                                                                               \
        uint16_t ext_word = (uint16_t)(((uint16_t)e.a << 8) | e.b);                                                    \
        (void)ext_word;                                                                                                \
        (void)opcode;                                                                                                  \
        cpu->instruction_pc = ipc;                                                                                     \
        cpu->pc = ipc + 2;                                                                                             \
        OPX;                                                                                                           \
    } while (0)

// ============================================================================
// The sprint loop
// ============================================================================

// The PC as the fetch uses it: the 68000 drives 24 address bits
#undef PD_FETCH_PC
#ifdef CPU_DECODER_IS_68030
#define PD_FETCH_PC(pc) (pc)
#else
#define PD_FETCH_PC(pc) ((pc) & 0x00FFFFFFu)
#endif

// The slots at the end of a sprint that never run a twin or a fused pair.  The
// last must not elide (§5.3 rule 1), and a pair takes two slots, neither the
// last; with a margin of 3 one test covers both, and an ended sprint.
#define PD_LAST_SLOTS 3

// Clang's uninitialized-variable analysis costs (cases x locals), which on
// this one function is minutes per core; GCC's covers the same code in the
// native builds.
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wuninitialized"
#pragma clang diagnostic ignored "-Wsometimes-uninitialized"
#pragma clang diagnostic ignored "-Wconditional-uninitialized"
#endif
void PD_RUN_NAME(cpu_t *restrict cpu, uint32_t *instructions) {
    // --- sprint entry: the switch core's prologue minus the loop (cpu_sprint.h) ---
    m68k_sprint_enter(cpu, instructions);
    if (__builtin_expect(g_pd_probe.on, 0))
        predecode_probe_enter(PD_FETCH_PC(cpu->pc), *instructions, 0);
    pd_block_t *blk = NULL; // the block of the page being executed (NULL: generic tier)
    bool pd_held = false; // the current uncached page was declined by the pool (stay generic until it changes)
    pd_entry_t *cur = NULL; // the entry to dispatch next
    uint32_t page_lo = 1; // guest address of the page (odd: no page yet)
    // PD_IPC's shift turns entry addresses into guest ones (blocks are
    // calloc'd, so blk->e is 8-byte aligned); the bias is set with the block.
    _Static_assert(sizeof(pd_entry_t) == 8, "ipc_bias assumes 8-byte entries");
    uint32_t ipc_bias = 0;
    goto relookup;

top: {
    // Every instruction pays for what stands here, so: one test, the id, and
    // the budget.  Handlers load the rest of the entry themselves (PD_LOAD).
    uint32_t left = *instructions;
    uint16_t id = cur->id;
    if (__builtin_expect(left <= PD_LAST_SLOTS, 0)) {
        if (left == 0)
            goto done;
        // Leave exact state behind: the address and `ir` of an instruction
        // that may be the sprint's last, and full flags (§5.3 rule 1).
        cpu->instruction_pc = PD_IPC;
        if (id == PD_UNDECODED) {
            PD_DECODE_NAME(cpu, blk, (uint32_t)(cur - blk->e), page_lo);
            id = cur->id;
        }
        PD_LATCH_IR(PD_IPC); // after the decode, which fills the raw words
        id = PD_ID_UNFUSED(id);
        if (g_cpu_pd_prop[id] & PD_P_TWIN)
            id--;
    }
    *instructions = left - 1;
    {
    redispatch:
        switch (id) {
        case PD_UNDECODED:
            PD_DECODE_NAME(cpu, blk, (uint32_t)(cur - blk->e), page_lo);
            id = cur->id;
            goto redispatch;

        case PD_CROSS:
            g_pd_stats.generic_cross++;
            (*instructions)++;
            cpu->pc = PD_IPC;
            goto t2_step;
        case PD_GENERIC:
            // Generic tier: give the slot back, the T2 path takes it after its fetch.
            g_pd_stats.generic_declined++;
            (*instructions)++;
            cpu->pc = PD_IPC;
            goto t2_step;

        case PD_PROBE:
            // An instrument may fire here: probe at the boundary, the slot
            // given back, then run the instruction on the generic tier.
            (*instructions)++;
            cpu->pc = PD_IPC;
            cpu->instruction_pc = cpu->pc;
            if (predecode_probe(cpu->pc, instructions, 0))
                goto probe_leave;
            goto t2_step;

        case PD_PAGE_END:
            // Fell off the page (a one-word instruction in the last slot):
            // no instruction ran; continue on the next page.
            (*instructions)++;
            cpu->pc = PD_IPC;
            cpu->instruction_pc = cpu->pc;
            goto relookup;

            // ---- T0 ----
            // From here to the T1 cases the shared bodies' accesses report
            // slow paths in `_slow`, and a pending bus error is looked for
            // only when one ran: nothing else raises it inside a handler.
            // (MOVEM's helpers do their own accesses and their own tests.)
#pragma push_macro("READ8")
#pragma push_macro("READ16")
#pragma push_macro("READ32")
#pragma push_macro("WRITE8")
#pragma push_macro("WRITE16")
#pragma push_macro("WRITE32")
#undef READ8
#undef READ16
#undef READ32
#undef WRITE8
#undef WRITE16
#undef WRITE32
#define READ8(a)            pd_read8(cpu, a, &_slow)
#define READ16(a)           pd_read16(cpu, a, &_slow)
#define READ32(a)           pd_read32(cpu, a, &_slow)
#define WRITE8(a, v)        pd_write8(cpu, a, v, &_slow)
#define WRITE16(a, v)       pd_write16(cpu, a, v, &_slow)
#define WRITE32(a, v)       pd_write32(cpu, a, v, &_slow)
#define g_bus_error_pending (_slow && g_bus_error_pending)

            // ---- T0: MOVE ----
            PD_MV_SIZE(B, 8)
            PD_MV_SIZE(W, 16)
            PD_MV_SIZE(L, 32)
            PD_S7S(MOVEA_W, 16, PD_B_MOVEA)
            PD_S7S(MOVEA_L, 32, PD_B_MOVEA)
            PD_PAIR(MOVEQ, 32, PD_B_MOVEQ)

            // ---- T0: ea,Dn ----
            PD_S7P(ADD_B_EA_DN, 8, PD_B_ADD_EA_DN)
            PD_S7P(ADD_W_EA_DN, 16, PD_B_ADD_EA_DN)
            PD_S7P(ADD_L_EA_DN, 32, PD_B_ADD_EA_DN)
            PD_S7P(SUB_B_EA_DN, 8, PD_B_SUB_EA_DN)
            PD_S7P(SUB_W_EA_DN, 16, PD_B_SUB_EA_DN)
            PD_S7P(SUB_L_EA_DN, 32, PD_B_SUB_EA_DN)
            PD_S7P(AND_B_EA_DN, 8, PD_B_AND_EA_DN)
            PD_S7P(AND_W_EA_DN, 16, PD_B_AND_EA_DN)
            PD_S7P(AND_L_EA_DN, 32, PD_B_AND_EA_DN)
            PD_S7P(OR_B_EA_DN, 8, PD_B_OR_EA_DN)
            PD_S7P(OR_W_EA_DN, 16, PD_B_OR_EA_DN)
            PD_S7P(OR_L_EA_DN, 32, PD_B_OR_EA_DN)
            PD_S7P(CMP_B_EA_DN, 8, PD_B_CMP_EA_DN)
            PD_S7P(CMP_W_EA_DN, 16, PD_B_CMP_EA_DN)
            PD_S7P(CMP_L_EA_DN, 32, PD_B_CMP_EA_DN)

            // ---- T0: Dn,ea ----
            PD_D6P(ADD_B_DN_EA, 8, PD_B_ADD_DN_EA, PD_DISP_LO)
            PD_D6P(ADD_W_DN_EA, 16, PD_B_ADD_DN_EA, PD_DISP_LO)
            PD_D6P(ADD_L_DN_EA, 32, PD_B_ADD_DN_EA, PD_DISP_LO)
            PD_D6P(SUB_B_DN_EA, 8, PD_B_SUB_DN_EA, PD_DISP_LO)
            PD_D6P(SUB_W_DN_EA, 16, PD_B_SUB_DN_EA, PD_DISP_LO)
            PD_D6P(SUB_L_DN_EA, 32, PD_B_SUB_DN_EA, PD_DISP_LO)
            PD_D6P(AND_B_DN_EA, 8, PD_B_AND_DN_EA, PD_DISP_LO)
            PD_D6P(AND_W_DN_EA, 16, PD_B_AND_DN_EA, PD_DISP_LO)
            PD_D6P(AND_L_DN_EA, 32, PD_B_AND_DN_EA, PD_DISP_LO)
            PD_D6P(OR_B_DN_EA, 8, PD_B_OR_DN_EA, PD_DISP_LO)
            PD_D6P(OR_W_DN_EA, 16, PD_B_OR_DN_EA, PD_DISP_LO)
            PD_D6P(OR_L_DN_EA, 32, PD_B_OR_DN_EA, PD_DISP_LO)
            PD_D6P(EOR_B_DN_EA, 8, PD_B_EOR_DN_EA, PD_DISP_LO)
            PD_D6P(EOR_W_DN_EA, 16, PD_B_EOR_DN_EA, PD_DISP_LO)
            PD_D6P(EOR_L_DN_EA, 32, PD_B_EOR_DN_EA, PD_DISP_LO)

            // ---- T0: #imm,ea ----
            PD_D6P_IMM(ADDI_B, 8, PD_B_ADDI)
            PD_D6P_IMM(ADDI_W, 16, PD_B_ADDI)
            PD_D6P_IMM(ADDI_L, 32, PD_B_ADDI)
            PD_D6P_IMM(SUBI_B, 8, PD_B_SUBI)
            PD_D6P_IMM(SUBI_W, 16, PD_B_SUBI)
            PD_D6P_IMM(SUBI_L, 32, PD_B_SUBI)
            PD_D6P_IMM(ANDI_B, 8, PD_B_ANDI)
            PD_D6P_IMM(ANDI_W, 16, PD_B_ANDI)
            PD_D6P_IMM(ANDI_L, 32, PD_B_ANDI)
            PD_D6P_IMM(ORI_B, 8, PD_B_ORI)
            PD_D6P_IMM(ORI_W, 16, PD_B_ORI)
            PD_D6P_IMM(ORI_L, 32, PD_B_ORI)
            PD_D6P_IMM(EORI_B, 8, PD_B_EORI)
            PD_D6P_IMM(EORI_W, 16, PD_B_EORI)
            PD_D6P_IMM(EORI_L, 32, PD_B_EORI)
            PD_D6P_IMM(CMPI_B, 8, PD_B_CMPI)
            PD_D6P_IMM(CMPI_W, 16, PD_B_CMPI)
            PD_D6P_IMM(CMPI_L, 32, PD_B_CMPI)

            // ---- T0: ADDQ/SUBQ, ADDA/SUBA/CMPA ----
            PD_D6P(ADDQ_B, 8, PD_B_ADDQ, PD_DISP_LO)
            PD_D6P(ADDQ_W, 16, PD_B_ADDQ, PD_DISP_LO)
            PD_D6P(ADDQ_L, 32, PD_B_ADDQ, PD_DISP_LO)
            PD_D6P(SUBQ_B, 8, PD_B_SUBQ, PD_DISP_LO)
            PD_D6P(SUBQ_W, 16, PD_B_SUBQ, PD_DISP_LO)
            PD_D6P(SUBQ_L, 32, PD_B_SUBQ, PD_DISP_LO)
            PD_CASE(PDF_ADDQ_AN, 0, 1, 32, PD_R(e.a) += e.b)
            PD_CASE(PDF_SUBQ_AN, 0, 1, 32, PD_R(e.a) -= e.b)
            PD_S7S(ADDA_W, 16, PD_B_ADDA)
            PD_S7S(ADDA_L, 32, PD_B_ADDA)
            PD_S7S(SUBA_W, 16, PD_B_SUBA)
            PD_S7S(SUBA_L, 32, PD_B_SUBA)
            PD_S7P(CMPA_W, 16, PD_B_CMPA)
            PD_S7P(CMPA_L, 32, PD_B_CMPA)

            // ---- T0: TST, CLR, unaries ----
            PD_S7P(TST_B, 8, PD_B_TST)
            PD_S7P(TST_W, 16, PD_B_TST)
            PD_S7P(TST_L, 32, PD_B_TST)
            PD_CLR(CLR_B, 8)
            PD_CLR(CLR_W, 16)
            PD_CLR(CLR_L, 32)
            PD_PAIR(NEG_B_D, 8, PD_B_NEG)
            PD_PAIR(NEG_W_D, 16, PD_B_NEG)
            PD_PAIR(NEG_L_D, 32, PD_B_NEG)
            PD_PAIR(NOT_B_D, 8, PD_B_NOT)
            PD_PAIR(NOT_W_D, 16, PD_B_NOT)
            PD_PAIR(NOT_L_D, 32, PD_B_NOT)
            PD_PAIR(EXT_W, 16, PD_B_EXT_W)
            PD_PAIR(EXT_L, 32, PD_B_EXT_L)
            PD_PAIR(EXTB_L, 32, PD_B_EXTB_L)
            PD_PAIR(SWAP, 32, PD_B_SWAP)

            // ---- T0: shifts ----
            PD_SHIFT_PAIRS(B, 8)
            PD_SHIFT_PAIRS(W, 16)
            PD_SHIFT_PAIRS(L, 32)

            // ---- T0: multiply / divide ----
            PD_S7P(MULU_W, 16, PD_B_MULU)
            PD_S7P(MULS_W, 16, PD_B_MULS)
            PD_S7S(DIVU_W, 16, PD_B_DIVU)
            PD_S7S(DIVS_W, 16, PD_B_DIVS)

            // ---- T0: bit operations on Dn ----
            PD_CASE(PDF_BTST_I_D, 0, 2, 32, PD_B_BTST(32, PD_BIT_I, 1))
            PD_CASE(PDF_BTST_I_D + 1, 0, 2, 32, PD_B_BTST(32, PD_BIT_I, 0))
            PD_CASE(PDF_BCHG_I_D, 0, 2, 32, PD_B_BITOP(32, PD_BIT_I, dst ^ mask, 1))
            PD_CASE(PDF_BCHG_I_D + 1, 0, 2, 32, PD_B_BITOP(32, PD_BIT_I, dst ^ mask, 0))
            PD_CASE(PDF_BCLR_I_D, 0, 2, 32, PD_B_BITOP(32, PD_BIT_I, dst & ~mask, 1))
            PD_CASE(PDF_BCLR_I_D + 1, 0, 2, 32, PD_B_BITOP(32, PD_BIT_I, dst & ~mask, 0))
            PD_CASE(PDF_BSET_I_D, 0, 2, 32, PD_B_BITOP(32, PD_BIT_I, dst | mask, 1))
            PD_CASE(PDF_BSET_I_D + 1, 0, 2, 32, PD_B_BITOP(32, PD_BIT_I, dst | mask, 0))
            PD_CASE(PDF_BTST_D_D, 0, 1, 32, PD_B_BTST(32, PD_BIT_D, 1))
            PD_CASE(PDF_BTST_D_D + 1, 0, 1, 32, PD_B_BTST(32, PD_BIT_D, 0))
            PD_CASE(PDF_BCHG_D_D, 0, 1, 32, PD_B_BITOP(32, PD_BIT_D, dst ^ mask, 1))
            PD_CASE(PDF_BCHG_D_D + 1, 0, 1, 32, PD_B_BITOP(32, PD_BIT_D, dst ^ mask, 0))
            PD_CASE(PDF_BCLR_D_D, 0, 1, 32, PD_B_BITOP(32, PD_BIT_D, dst & ~mask, 1))
            PD_CASE(PDF_BCLR_D_D + 1, 0, 1, 32, PD_B_BITOP(32, PD_BIT_D, dst & ~mask, 0))
            PD_CASE(PDF_BSET_D_D, 0, 1, 32, PD_B_BITOP(32, PD_BIT_D, dst | mask, 1))
            PD_CASE(PDF_BSET_D_D + 1, 0, 1, 32, PD_B_BITOP(32, PD_BIT_D, dst | mask, 0))

            // ---- T0: CMPM, EXG, ABCD/SBCD ----
            PD_CASE(PDF_CMPM_B, 1, 1, 8, PD_B_CMPM(8, 1))
            PD_CASE(PDF_CMPM_B + 1, 1, 1, 8, PD_B_CMPM(8, PD_FLM))
            PD_CASE(PDF_CMPM_W, 1, 1, 16, PD_B_CMPM(16, 1))
            PD_CASE(PDF_CMPM_W + 1, 1, 1, 16, PD_B_CMPM(16, PD_FLM))
            PD_CASE(PDF_CMPM_L, 1, 1, 32, PD_B_CMPM(32, 1))
            PD_CASE(PDF_CMPM_L + 1, 1, 1, 32, PD_B_CMPM(32, PD_FLM))
            PD_CASE(PDF_EXG_DD, 0, 1, 32, EXG_BODY(PD_R(e.a), PD_R(e.b)))
            PD_CASE(PDF_EXG_AA, 0, 1, 32, EXG_BODY(PD_R(e.a), PD_R(e.b)))
            PD_CASE(PDF_EXG_DA, 0, 1, 32, EXG_BODY(PD_R(e.a), PD_R(e.b)))
            PD_CASE(PDF_ABCD_DD, 0, 1, 8, XBCD_BODY(ABCD, PD_R(e.a), PD_R(e.b), PD_STORE_A))
            PD_CASE(PDF_SBCD_DD, 0, 1, 8, XBCD_BODY(SBCD, PD_R(e.a), PD_R(e.b), PD_STORE_A))

            // ---- T0: branches ----
            PD_BCC_ALL(B)
            PD_BCC_ALL(W)
        case PDF_BSR_B_IN:
        case PDF_BSR_W_IN: {
            PD_ENTER(e.a);
            PD_MAT(e.a);
            CALL_BODY(e.c, cpu->pc, PD_PUSH32, PD_JUMP_IN); // the return address is the materialized PC
        }
        case PDF_BSR_B_OUT:
        case PDF_BSR_W_OUT: {
            PD_ENTER(e.a);
            PD_MAT(e.a);
            CALL_BODY(e.c, cpu->pc, PD_PUSH32, PD_JUMP_PC);
        }
        case PDF_DBF_IN: {
            PD_ENTER(2);
            DBCC_BODY(0, PD_R(e.b), PD_STORE_B, PD_JUMP_IN(e.c), PD_NEXT(2));
        }
        case PDF_DBF_OUT: {
            PD_ENTER(2);
            DBCC_BODY(0, PD_R(e.b), PD_STORE_B, PD_JUMP_PC(e.c), PD_NEXT(2));
        }
        case PDF_DBCC_IN: {
            PD_ENTER(2);
            DBCC_BODY(conditional_test(cpu, e.a), PD_R(e.b), PD_STORE_B, PD_JUMP_IN(e.c), PD_NEXT(2));
        }
        case PDF_DBCC_OUT: {
            PD_ENTER(2);
            DBCC_BODY(conditional_test(cpu, e.a), PD_R(e.b), PD_STORE_B, PD_JUMP_PC(e.c), PD_NEXT(2));
        }
        case PDF_JMP_IND: {
            PD_ENTER(1);
            JMP_BODY(PD_R(e.b), PD_JUMP_PC);
        }
        case PDF_JMP_D16: {
            PD_ENTER(2);
            JMP_BODY(PD_R(e.b) + (uint32_t)(int32_t)e.c, PD_JUMP_PC);
        }
        case PDF_JMP_ABS: {
            PD_ENTER(e.b);
            JMP_BODY(e.c, PD_JUMP_PC);
        }
        case PDF_JSR_IND: {
            PD_ENTER(1);
            PD_MAT(1);
            CALL_BODY(PD_R(e.b), cpu->pc, PD_PUSH32, PD_JUMP_PC);
        }
        case PDF_JSR_D16: {
            PD_ENTER(2);
            PD_MAT(2);
            CALL_BODY(PD_R(e.b) + (uint32_t)(int32_t)e.c, cpu->pc, PD_PUSH32, PD_JUMP_PC);
        }
        case PDF_JSR_ABS: {
            PD_ENTER(e.b);
            PD_MAT(e.b);
            CALL_BODY(e.c, cpu->pc, PD_PUSH32, PD_JUMP_PC);
        }
        case PDF_RTS: {
            PD_ENTER(1);
            PD_MAT(1);
            RET_BODY(PD_SP, 0, PD_JUMP_PC);
        }
        case PDF_RTD: {
            PD_ENTER(2);
            PD_MAT(2);
            RET_BODY(PD_SP, (uint32_t)(int32_t)e.c, PD_JUMP_PC);
        }
        case PDF_NOP: {
            PD_ENTER(1);
            PD_NEXT(1);
        }
        case PDF_UNLK: {
            PD_ENTER(1);
            PD_MAT(1);
            UNLK_BODY(PD_R(e.a), PD_SP);
            PD_NEXT(1);
        }
        case PDF_LINK_W: {
            PD_ENTER(2);
            PD_MAT(2);
            LINK_BODY(PD_R(e.a), PD_SP, (uint32_t)(int32_t)e.c);
            PD_NEXT(2);
        }
        case PDF_LINK_L: {
            PD_ENTER(3);
            PD_MAT(3);
            LINK_BODY(PD_R(e.a), PD_SP, e.c);
            PD_NEXT(3);
        }
        case PDF_PEA_IND: {
            PD_ENTER(1);
            PD_MAT(1);
            PEA_BODY(PD_R(e.b), PD_PUSH32);
            PD_NEXT(1);
        }
        case PDF_PEA_D16: {
            PD_ENTER(2);
            PD_MAT(2);
            PEA_BODY(PD_R(e.b) + (uint32_t)(int32_t)e.c, PD_PUSH32);
            PD_NEXT(2);
        }
        case PDF_PEA_ABS: {
            PD_ENTER(e.b);
            PD_MAT(e.b);
            PEA_BODY(e.c, PD_PUSH32);
            PD_NEXT(e.b);
        }
        case PDF_LEA_IND: {
            PD_ENTER(1);
            LEA_BODY(PD_R(e.b), PD_R(e.a));
            PD_NEXT(1);
        }
        case PDF_LEA_D16: {
            PD_ENTER(2);
            LEA_BODY(PD_R(e.b) + (uint32_t)(int32_t)e.c, PD_R(e.a));
            PD_NEXT(2);
        }
        case PDF_LEA_ABS: {
            PD_ENTER(e.b);
            LEA_BODY(e.c, PD_R(e.a));
            PD_NEXT(e.b);
        }

            // ---- T0: MOVEM ----
        case PDF_MOVEM_W_R_DEC: {
            PD_ENTER(2);
            PD_MAT(2);
            movem_store_predec(cpu, (uint16_t)e.c, (e.a - (int)offsetof(cpu_t, a)) / 4, 16);
            PD_NEXT(2);
        }
        case PDF_MOVEM_L_R_DEC: {
            PD_ENTER(2);
            PD_MAT(2);
            movem_store_predec(cpu, (uint16_t)e.c, (e.a - (int)offsetof(cpu_t, a)) / 4, 32);
            PD_NEXT(2);
        }
        case PDF_MOVEM_W_R_IND: {
            PD_ENTER(2);
            PD_MAT(2);
            movem_store(cpu, (uint16_t)e.c, PD_R(e.a), 16);
            PD_NEXT(2);
        }
        case PDF_MOVEM_L_R_IND: {
            PD_ENTER(2);
            PD_MAT(2);
            movem_store(cpu, (uint16_t)e.c, PD_R(e.a), 32);
            PD_NEXT(2);
        }
        case PDF_MOVEM_W_R_D16: {
            PD_ENTER(3);
            PD_MAT(3);
            movem_store(cpu, (uint16_t)e.c, PD_R(e.a) + (uint32_t)PD_DISP_HI, 16);
            PD_NEXT(3);
        }
        case PDF_MOVEM_L_R_D16: {
            PD_ENTER(3);
            PD_MAT(3);
            movem_store(cpu, (uint16_t)e.c, PD_R(e.a) + (uint32_t)PD_DISP_HI, 32);
            PD_NEXT(3);
        }
        case PDF_MOVEM_W_INC_R: {
            PD_ENTER(2);
            PD_MAT(2);
            uint32_t _ea = PD_R(e.a);
            PD_R(e.a) = _ea + 4; // calculate_ea(size 4) moves An first, as today
            pd_movem_to_regs(cpu, (uint16_t)e.c, _ea, 16, e.a);
            PD_NEXT(2);
        }
        case PDF_MOVEM_L_INC_R: {
            PD_ENTER(2);
            PD_MAT(2);
            uint32_t _ea = PD_R(e.a);
            PD_R(e.a) = _ea + 4;
            pd_movem_to_regs(cpu, (uint16_t)e.c, _ea, 32, e.a);
            PD_NEXT(2);
        }
        case PDF_MOVEM_W_IND_R: {
            PD_ENTER(2);
            PD_MAT(2);
            pd_movem_to_regs(cpu, (uint16_t)e.c, PD_R(e.a), 16, -1);
            PD_NEXT(2);
        }
        case PDF_MOVEM_L_IND_R: {
            PD_ENTER(2);
            PD_MAT(2);
            pd_movem_to_regs(cpu, (uint16_t)e.c, PD_R(e.a), 32, -1);
            PD_NEXT(2);
        }
        case PDF_MOVEM_W_D16_R: {
            PD_ENTER(3);
            PD_MAT(3);
            pd_movem_to_regs(cpu, (uint16_t)e.c, PD_R(e.a) + (uint32_t)PD_DISP_HI, 16, -1);
            PD_NEXT(3);
        }
        case PDF_MOVEM_L_D16_R: {
            PD_ENTER(3);
            PD_MAT(3);
            pd_movem_to_regs(cpu, (uint16_t)e.c, PD_R(e.a) + (uint32_t)PD_DISP_HI, 32, -1);
            PD_NEXT(3);
        }

            // ---- T0: Scc, traps ----
        case PDF_SCC_D: {
            PD_ENTER(1);
            SCC_BODY(conditional_test(cpu, e.b), PD_STORE_A);
            PD_NEXT(1);
        }
        case PDF_ATRAP: {
            PD_ENTER(1);
            PD_MAT(1);
            EXC_ATRAP();
            goto relookup;
        }
        case PDF_TRAP: {
            PD_ENTER(1);
            PD_MAT(1);
            EXC_TRAP(e.b);
            goto relookup;
        }

            // ---- T0: flag setter + BEQ/BNE ----
            PD_FUSED_S7P(PD_FUSED_S7P_CASES)
            PD_FUSED_MOVE(PD_FUSED_MOVE_CASES)
            PD_FUSED_IMM(PD_FUSED_IMM_CASES)
            PD_FUSED_Q(PD_FUSED_Q_CASES)

#undef g_bus_error_pending
#pragma pop_macro("READ8")
#pragma pop_macro("READ16")
#pragma pop_macro("READ32")
#pragma pop_macro("WRITE8")
#pragma pop_macro("WRITE16")
#pragma pop_macro("WRITE32")
            // ---- T1: every leaf of the decode tree, flattened ----
#include "cpu_pd_t1_cases.h"

        default:
            // An id the executor does not stamp (a family slot the classifier
            // never emits): treat as generic rather than trust it.
            (*instructions)++;
            cpu->pc = PD_IPC;
            goto t2_step;
        }
    }
}
    // T1 leaves fall out of the switch with cpu->pc set by their body.
    goto relookup;

t2_step:
    // Generic tier: the switch core's per-instruction prologue, the one-
    // instruction executor, and a relookup from wherever the PC went.
    g_pd_stats.generic_steps++;
    {
#ifndef CPU_DECODER_IS_68030
        cpu->pc &= 0x00FFFFFFu; // 24-bit address bus (see cpu_68000.c)
        if (__builtin_expect(cpu->pc & 1u, 0)) { // odd PC: address error, delivered at `done`
            m68k_fetch_address_error(cpu);
            goto done;
        }
#else
        if (__builtin_expect(cpu->pc & 1u, 0)) { // odd PC: address error before the instruction
            if (*instructions > 0)
                (*instructions)--;
            m68k_odd_pc_address_error(cpu);
            goto relookup;
        }
#endif
        // The switch core's fetch: the opcode, and its successor only while
        // in the page (no slow-path read of the next page's first word).
        uint32_t fetch = memory_read_prefetch32(cpu->pc);
        uint16_t opcode = fetch >> 16;
        uint16_t ext_word = fetch & 0xFFFF;
        cpu->instruction_pc = cpu->pc;
#ifndef CPU_DECODER_IS_68030
        if (__builtin_expect(!g_bus_error_pending, 1)) {
            cpu->ir = opcode;
            cpu->ir_pc = cpu->instruction_pc;
        }
#endif
        cpu->pc += 2;
        if (*instructions > 0)
            (*instructions)--;
        PD_STEP_NAME(cpu, instructions, opcode, ext_word);
    }
    goto relookup;

relookup:
    // The only place a block pointer is derived from an address (§3.4).
    {
#ifdef CPU_DECODER_IS_68030
        uint32_t pc = cpu->pc;
#else
        uint32_t pc = cpu->pc & 0x00FFFFFFu;
#endif
        // The bus address: the inline accessors apply g_address_mask to
        // every access, and the fast-path tables are sized to it — a PC
        // above the map (an exception through a stray vector, a 24-bit
        // map under a 32-bit core) must not index past them.
        uint32_t bus = pc & g_address_mask;
        // Same logical page: reuse the block only if the page still maps to
        // the host page it was found on.  The mapping can change under a
        // logical address without leaving the page: an RTE or MOVE to SR
        // that drops to user mode swaps the active table (A/UX maps the
        // same user page differently in the two spaces), and a PMOVE /
        // PFLUSH through the generic step can remap it.
        if (blk && (pc - page_lo) < MEM_PAGE_SIZE && !(pc & 1u) &&
            MEM_ENTRY_IS_RAM(g_active_read[bus >> MEM_PAGE_SHIFT]) &&
            MEM_ENTRY_HOST(g_active_read[bus >> MEM_PAGE_SHIFT], page_lo & g_address_mask) == blk->host) {
            cur = blk->e + ((pc - page_lo) >> 1);
            goto top; // same block, same mapping: no memory access
        }
        if (!blk && pd_held && ((pc ^ page_lo) & ~(uint32_t)MEM_PAGE_MASK) == 0)
            goto t2_loop; // still on a page the pool declined (demoted, held, no region)
        blk = NULL;
        pd_held = false;
        page_lo = pc & ~(uint32_t)MEM_PAGE_MASK;
        if (!(pc & 1u)) {
            uintptr_t base = g_active_read[bus >> MEM_PAGE_SHIFT];
            if (MEM_ENTRY_IS_RAM(base)) {
                blk = predecode_find(MEM_ENTRY_HOST(base, page_lo & g_address_mask), page_lo, PD_ARCH_68K);
                if (!blk) {
                    g_pd_stats.relookup_nopool++;
                    pd_held = true;
                }
            } else {
                // No fast-path read entry yet (MMU page not walked, or a
                // device window): the generic step's fetch fills it, and
                // the next relookup finds the page — so no t2_loop shortcut.
                g_pd_stats.relookup_nomap++;
            }
        }
        predecode_enter(blk, *instructions); // charge the page being left, open the new one
        if (blk) {
            ipc_bias = page_lo - (uint32_t)((uintptr_t)blk->e >> 2);
            cur = blk->e + ((pc & MEM_PAGE_MASK) >> 1);
            goto top;
        }
        // Uncached (device window, logpointed, demoted) or an odd PC: the
        // generic tier until the page changes.
    }
t2_loop:
    if (*instructions == 0)
        goto done;
    if (__builtin_expect(g_pd_probe.on, 0)) {
        cpu->pc = PD_FETCH_PC(cpu->pc); // (as the step does)
        if (predecode_probe_unmarked(cpu->pc, instructions, 0))
            goto probe_leave;
    }
    goto t2_step;

probe_leave:
    // The probe ended the sprint before the instruction at cpu->pc.  Nothing
    // the epilogue delivers is due: no instruction ran since the last
    // boundary, and an interrupt waits for the next sprint's entry.
    predecode_enter(NULL, *instructions);
    g_trace_armed = false; // (armed again when the instruction runs)
    return;

done:
    // Materialize the architectural PC from the cursor (§3.4 step 7).
    if (blk) {
        uint32_t pc = page_lo + ((uint32_t)(cur - blk->e) << 1);
#ifdef CPU_DECODER_IS_68030
        cpu->pc = pc;
#else
        // The 68000 masks PC to its 24 address bits at each instruction's
        // prologue, so the register keeps a control transfer's full 32-bit
        // target until the next instruction runs (the switch core's
        // observable order).  When the sprint ends on that transfer the
        // cursor already agrees with the register modulo the mask: keep
        // the register, as the switch core would.
        if ((cpu->pc & 0x00FFFFFFu) != pc)
            cpu->pc = pc;
#endif
    }
    predecode_enter(NULL, *instructions);
    // --- sprint exit: the switch core's epilogue (cpu_sprint.h) ---
    m68k_sprint_exit(cpu);
}
#ifdef __clang__
#pragma clang diagnostic pop
#endif

// ============================================================================
// The classifier (rebinds every OP_ name: nothing below may execute ops).
// ============================================================================
#include "cpu_pd_classify.h"
