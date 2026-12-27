// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc.c
// PPC (MPC601/MPC604/MPC750) core: lifecycle, exception machinery, SPR file,
// scheduler and debugger adapters, object class.  The interpreter lives in
// ppc_run.c; model-specific behavior is discriminated on ppc_t.cpu_model.

#include "description.h"
#include "ppc_internal.h"
#include "ppc_jit.h" // g_ppc_decode_gen
#include "ppc_softfp.h"
#include "ppc_spr.h"

#include <stddef.h> // offsetof
#include <stdio.h>
#include <stdlib.h> // malloc / free

#include "alias.h"
#include "checkpoint.h"
#include "debug.h"
#include "debug_mmu.h"
#include "log.h"
#include "machine_profile.h"
#include "object.h"
#include "object_order.h"
#include "ppc_disasm.h"
#include "predecode.h"
#include "scheduler.h"
#include "status.h"
#include "system.h"
#include "system_internal.h" // config_t: the machine a build constructs into
#include "value.h"

LOG_SHARED(ppc_cpu, .classes = {"ppc601", "ppc604", "ppc750"});

// Forward declarations — the class descriptors are at the bottom of the file.
// These must stay at file scope: a block-scope `static const class_desc_t x;`
// is not a declaration of the file-scope object, it is a *new* zero-filled
// one that shadows it, so object_new() would bind an empty member table.
const class_desc_t *ppc_class_for(int model);
static const class_desc_t ppc_mmu_class;
static const class_desc_t ppc_fpu_class;

// === Exception machinery ====================================================

// Publish the BAT registers to the fetch side (ppc_t.ibatu_cs).
//
// A BAT write does not steer instruction fetching until the processor
// context-synchronizes: the instructions after the mtspr were fetched and
// translated before it retired.  Software depends on that.  MkLinux DR3's
// start.s is the case that forced the model — on the 601 it writes
//
//     mtibatu 0,r7    ; BLPI=0, PP=2
//     mtibatl 0,r8    ; PBN=0, V=1, BSM=8M
//
// with only a trailing sync/isync.  Between the two writes the pair reads
// as "EA 0-8 MB -> the PBN the MacOS loader left behind", which relocates
// the kernel's own text off the end of RAM; applying that to the fetch of
// the very next instruction executes whatever the fill pattern decodes to.
// Data accesses are NOT deferred: they issue after the mtspr retires, so
// they legitimately see the new value.
void ppc_context_sync(ppc_t *p) {
    bool changed = false;
    for (int i = 0; i < 4; i++) {
        if (p->ibatu_cs[i] != p->batu[i] || p->ibatl_cs[i] != p->batl[i])
            changed = true;
        p->ibatu_cs[i] = p->batu[i];
        p->ibatl_cs[i] = p->batl[i];
    }
    // Only a real change costs a fetch-cache flush; guests re-write
    // identical BAT values constantly (the nanokernel's SetSpace).
    if (changed)
        ppc_mmu_flush_fetch();
}

// Raise an exception (601UM §5.4 / 604UM §4.3, per-exception Register
// Settings tables): SRR0 = resume_pc; SRR1 = exception-specific high bits
// | MSR[16-31]; MSR keeps ME/EP (+PM on the 604) and clears everything
// else — which covers the 604's POW/BE/RI-cleared rows too; PC = vector,
// prefixed $FFF00000 when MSR[EP] is set.
void ppc_exception(ppc_t *p, uint32_t vector, uint32_t srr1_hi, uint32_t resume_pc) {
    ppc_context_sync(p); // taking an exception is context-synchronizing
    // MPC601UM 3.5.7 lists what clears an lwarx reservation, including
    // "execution of an instruction that causes an exception" and "occurrence
    // of an asynchronous exception"; 5.2.2 step 6 repeats it.  Without this a
    // DEC or external interrupt arriving between lwarx and stwcx. leaves the
    // reservation live across the handler and the rfi, so the conditional
    // store succeeds where hardware fails it -- the exact atomicity break the
    // pair exists to prevent.  reserve_addr is left alone; nothing compares
    // it (see ppc_do_stwcx).
    p->reserve = 0;
    p->dozing = 0; // an interrupt is what ends nap/doze (604UM §1.4, 750UM §10.2)
    p->srr0 = resume_pc;
    p->srr1 = (srr1_hi & 0xFFFF0000u) | (p->msr & 0x0000FFFFu);
    // LE is replaced by a copy of ILE (PEM Table 6-x "MSR settings on
    // exception"): the handler runs in the endianness the OS asked for.
    // ILE is masked to zero on the 601, so this is a no-op there.
    uint32_t le = (p->msr & PPC_MSR_ILE) ? PPC_MSR_LE : 0u;
    p->msr = (p->msr & ppc_msr_exception_keep(p)) | le;
    ppc_update_active_maps(p);
    p->pc = ((p->msr & PPC_MSR_EP) ? 0xFFF00000u : 0u) + vector;
    // Record in the shared exception trace ring (as a PPC entry)
    exc_trace_record_ppc(vector, resume_pc, p->dar, p->msr);
}

// Take a pending external/decrementer interrupt when MSR[EE] allows.
// Level-sensitive: called before each instruction and from the sched-if
// poll hook (the just-re-enabled case after rfi/mtmsr).
void ppc_poll_interrupt(ppc_t *p) {
    if (!(p->msr & PPC_MSR_EE) || p->dozing == PPC_CHECKSTOP)
        return;
    if (p->ext_irq) {
        ppc_exception(p, PPC_VEC_EXTERNAL, 0, p->pc);
    } else if (p->dec_pending) {
        p->dec_pending = 0;
        ppc_exception(p, PPC_VEC_DEC, 0, p->pc);
    }
}

bool ppc_ext_irq(const ppc_t *p) {
    return p && p->ext_irq != 0;
}

void ppc_set_ext_irq(ppc_t *p, bool level) {
    uint32_t next = level ? 1u : 0u;
    if (next != p->ext_irq) {
        debug_irq_level_ppc(p->cpu_object, next);
        LOG_OBJ(p->cpu_object, 4, "ext_irq %u->%u pc=$%08X msr=$%08X", p->ext_irq, next, p->pc, p->msr);
    }
    p->ext_irq = next;
}

// === RTC/TB/DEC time derivation =============================================

// Exact rational cycles→ticks: q*mul + r*mul/div never overflows (r < div,
// both 32-bit after reduction) and is exact over any interval.
//
// The guest polls the timebase in tight loops (mftb), so consecutive reads
// are usually less than tick_div cycles apart: the quotient and remainder of
// the last read carry forward without a 64-bit division.  The cache is pure
// arithmetic on (cycles, tick_div), so any CPU, a restore or a reset may use
// it; anything else recomputes.
static struct {
    uint64_t cycles, q;
    uint32_t r, div;
} g_tick_cache;

uint64_t ppc_ticks_now(ppc_t *p) {
    if (!p->tick_mul || !p->scheduler)
        return 0;
    uint64_t cycles = scheduler_cpu_cycles(p->scheduler);
    uint32_t div = p->tick_div;
    uint64_t q, d = cycles - g_tick_cache.cycles;
    uint32_t r;
    if (g_tick_cache.div == div && cycles >= g_tick_cache.cycles && d < div && div <= 0x80000000u) {
        q = g_tick_cache.q; // the last read's division, advanced by under one divisor
        r = g_tick_cache.r + (uint32_t)d;
        if (r >= div) {
            r -= div;
            q++;
        }
    } else {
        q = cycles / div;
        r = (uint32_t)(cycles % div);
    }
    g_tick_cache.cycles = cycles;
    g_tick_cache.q = q;
    g_tick_cache.r = r;
    g_tick_cache.div = div;
    // q*mul + r*mul/div: the remainder's share is zero when mul is 1 (r < div)
    return q * p->tick_mul + (p->tick_mul == 1 ? 0 : (uint64_t)r * p->tick_mul / div);
}

// RTCL advances 128 units per 7.8336 MHz tick and rolls into RTCU at 10^9
// (601UM §2.3.3.4); RTCU/RTCL hold their rebase-instant values.
static void ppc_rtc_now(ppc_t *p, uint32_t *rtcu, uint32_t *rtcl) {
    if (!p->tick_mul) {
        *rtcu = p->rtcu;
        *rtcl = p->rtcl;
        return;
    }
    uint64_t elapsed = ppc_ticks_now(p) - p->rtc_base_ticks;
    uint64_t units = p->rtcl + elapsed * 128u;
    *rtcu = p->rtcu + (uint32_t)(units / 1000000000u);
    *rtcl = (uint32_t)(units % 1000000000u) & 0x3FFFFF80u;
}

uint32_t ppc_rtcu_now(ppc_t *p) {
    uint32_t u, l;
    ppc_rtc_now(p, &u, &l);
    return u;
}

uint32_t ppc_rtcl_now(ppc_t *p) {
    uint32_t u, l;
    ppc_rtc_now(p, &u, &l);
    return l;
}

// 604 timebase: a plain 64-bit counter advancing one unit per tick (604UM
// §1.3.2.2 — the tick rate is bus/4, bound by ppc_bind_time).  rtcu/rtcl
// hold TBU/TBL at the rebase instant.
uint64_t ppc_tb_now(ppc_t *p) {
    uint64_t base = ((uint64_t)p->rtcu << 32) | p->rtcl;
    if (!p->tick_mul)
        return base;
    return base + (ppc_ticks_now(p) - p->rtc_base_ticks);
}

// DEC units per tick, as a shift: the 601 decrements 128 RTCL-units per
// 7.8336 MHz tick (DecClockRateHz = 1,002,700,800 — the constant HWInit
// hard-codes); the 604 decrements once per timebase tick (604UM §4.5.9).
static inline int ppc_dec_shift(const ppc_t *p) {
    return ppc_is_604(p) ? 0 : 7;
}

uint32_t ppc_dec_now(ppc_t *p) {
    if (!p->tick_mul)
        return p->dec;
    uint64_t elapsed = ppc_ticks_now(p) - p->dec_base_ticks;
    return p->dec - (uint32_t)(elapsed << ppc_dec_shift(p));
}

// DEC expiry event: latch the exception request (taken when MSR[EE] allows)
// and re-arm for the next wrap-around transition (~4.3 s away).
static void ppc_dec_event(void *source, uint64_t data) {
    (void)data;
    ppc_t *p = (ppc_t *)source;
    p->dec_pending = 1;
    ppc_dec_arm(p);
}

// Schedule the next 0→negative transition of DEC as a scheduler event.
void ppc_dec_arm(ppc_t *p) {
    if (!p->tick_mul || !p->scheduler)
        return;
    remove_event(p->scheduler, p->ev_dec);
    uint32_t dec = ppc_dec_now(p);
    // Ticks until the sign transition: a non-negative DEC crosses below zero
    // after floor(dec/units_per_tick)+1 ticks; an already-negative DEC
    // transitions again only after wrapping through zero.
    int shift = ppc_dec_shift(p);
    uint64_t ticks_until;
    if ((int32_t)dec >= 0)
        ticks_until = (dec >> shift) + 1u;
    else
        ticks_until = (((uint64_t)dec + 0x100000000ull) >> shift) + 1u;
    // ticks→cycles, rounded up so the event never fires early.
    uint64_t cycles = (ticks_until * p->tick_div + p->tick_mul - 1) / p->tick_mul;
    scheduler_new_cpu_event(p->scheduler, p->ev_dec, 0, cycles, 0);
}

void ppc_bind_time(ppc_t *p, struct scheduler *s, uint32_t freq_hz, uint32_t tick_hz) {
    // Reduce tick_hz/freq_hz once; all derivations use the reduced pair.
    uint32_t a = tick_hz, b = freq_hz;
    while (b) {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    p->scheduler = s;
    p->tick_mul = tick_hz / a;
    p->tick_div = freq_hz / a;
    p->ev_dec = scheduler_new_event_type(s, p, "dec", ppc_dec_event);
    // No rebase: the stored base ticks are in the scheduler-cycle-derived
    // tick domain, which checkpoint restore reproduces exactly (cold init
    // starts both at zero).  The expiry event is armed by power_on, or is
    // the checkpoint's.
}

// === Time-derived SPR writes ================================================
// Shared by mtspr and the `machine.cpu` register pokes: each stores the
// written value as the register's rebase-instant value and restarts its
// tick base, so a read right after returns what was written.

// DEC write (mtdec; the dec poke).  On the 601 the seven low-order bits are
// not implemented (601UM §2.3.3.5.1: "Bit 24 changes every 128 nS").
static void ppc_write_dec(ppc_t *p, uint32_t v) {
    uint32_t old = ppc_dec_now(p);
    p->dec = ppc_is_604(p) ? v : (v & ~0x7Fu);
    p->dec_base_ticks = ppc_ticks_now(p);
    // A write never cancels a latched request: it stays pending until
    // the decrementer exception is taken (PEM §6.4.9; 601UM §2.3.3.5.1),
    // and only delivery (ppc_poll_interrupt) clears it.  A write that
    // itself turns bit 0 from 0 to 1 signals the request, as the
    // counter's own transition does (PEM §6.4.9).  The Mac OS 9
    // NanoKernel's idle path counts on that: it reads an expired
    // (negative) DEC, writes $7FFF0000, and writes the old value back to
    // re-post the expiry; without the signal its timer queue never fires
    // again and the boot hangs at the first timed wait.
    p->dec_pending |= (!(old & 0x80000000u) && (p->dec & 0x80000000u)) ? 1u : 0u;
    ppc_dec_arm(p);
}

// 601 RTCU write (SPR 20): RTCL keeps its live phase across the rebase.
static void ppc_write_rtcu(ppc_t *p, uint32_t v) {
    p->rtcl = ppc_rtcl_now(p);
    p->rtcu = v;
    p->rtc_base_ticks = ppc_ticks_now(p);
}

// 601 RTCL write (SPR 21): bits 25-31 and 0-1 read as zero.
static void ppc_write_rtcl(ppc_t *p, uint32_t v) {
    p->rtcu = ppc_rtcu_now(p);
    p->rtcl = v & 0x3FFFFF80u;
    p->rtc_base_ticks = ppc_ticks_now(p);
}

// 604/750 TBL write (SPR 284): TBU keeps counting across the rebase.
static void ppc_write_tbl(ppc_t *p, uint32_t v) {
    p->rtcu = (uint32_t)(ppc_tb_now(p) >> 32);
    p->rtcl = v;
    p->rtc_base_ticks = ppc_ticks_now(p);
}

// 604/750 TBU write (SPR 285).
static void ppc_write_tbu(ppc_t *p, uint32_t v) {
    p->rtcl = (uint32_t)ppc_tb_now(p);
    p->rtcu = v;
    p->rtc_base_ticks = ppc_ticks_now(p);
}

// === SPR file (mfspr/mtspr Tables 10-4/10-5) ================================

// The BAT register a BAT SPR number names (U/L interleaved): 528-535 are
// the 601's unified BATs / the 604's IBATs, 536-543 the 604's DBATs.
static uint32_t *ppc_bat_slot(ppc_t *p, uint32_t n) {
    uint32_t pair = ((n - 528) >> 1) & 3u;
    if (n >= 536)
        return (n & 1) ? &p->dbatl[pair] : &p->dbatu[pair];
    return (n & 1) ? &p->batl[pair] : &p->batu[pair];
}

// Whether the active model has an SPR of the table's `models` (ppc_spr.h);
// constant-folds away for the every-model rows
static inline bool ppc_spr_on(const ppc_t *p, uint32_t models) {
    if (models == PPC_SPR_MALL)
        return true;
    uint32_t m = ppc_is_750(p) ? PPC_SPR_M750 : ppc_is_604(p) ? PPC_SPR_M604 : PPC_SPR_M601;
    return (models & m) != 0;
}

// SPR number not defined for the active model.  Both models: SPR[0]=1 from
// user mode is the privileged program exception (bit 4 of the swapped `n`).
// Past that they diverge: the 601 treats the access as a no-op (601UM
// mfspr page "treated as a no-op"); the 604 fully decodes the SPR field
// and raises the illegal-instruction program exception (604UM §4.5.7).
// Returns true when an exception was raised.
static bool spr_undefined(ppc_t *p, uint32_t n, bool is_read) {
    (void)is_read; // only the (compiled-out-in-tests) log consumes it
    if ((n & 0x10u) && (p->msr & PPC_MSR_PR)) {
        ppc_exception(p, PPC_VEC_PROGRAM, PPC_SRR1_PROG_PRIV, p->instruction_pc);
        return true;
    }
    if (ppc_is_604(p)) {
        ppc_exception(p, PPC_VEC_PROGRAM, PPC_SRR1_PROG_ILLEGAL, p->instruction_pc);
        return true;
    }
    LOG_OBJ(p->cpu_object, 5, "%s %u: unimplemented SPR (no-op)", is_read ? "mfspr" : "mtspr", n);
    return false;
}

// === 750 implementation registers (750UM §2.1.2, §9.1, §10.3) ============

#define PPC750_L2CR_L2E  0x80000000u // L2 enable
#define PPC750_L2CR_L2I  0x00200000u // global invalidate
#define PPC750_L2CR_L2IP 0x00000001u // invalidate in progress (read-only)
// "Approximately 32K core clock cycles" for a global invalidate (750UM
// §9.1.5); the scheduler's cycle domain is the core clock.
#define PPC750_L2_INVAL_CYCLES 32768u
// Synthetic junction temperature the thermal assist unit compares against
// (°C).  Any fixed value works: Linux's TAU driver only needs TIV to go
// valid after it programs a threshold (750UM §10.3.2.1).
#define PPC750_TAU_TEMP_C 40u

// L2CR as software reads it: the stored bits with L2IP derived from the
// invalidate timer.  Bound to a scheduler, L2IP stays 1 until the timer
// runs out; unbound (unit tests), it reads 1 exactly once.
static uint32_t ppc_l2cr_read(ppc_t *p) {
    uint32_t v = p->l2cr & ~PPC750_L2CR_L2IP;
    if (p->scheduler && p->tick_mul) {
        if (scheduler_cpu_cycles(p->scheduler) < p->l2_inval_end)
            v |= PPC750_L2CR_L2IP;
    } else if (p->l2_inval_reads) {
        p->l2_inval_reads--;
        v |= PPC750_L2CR_L2IP;
    }
    return v;
}

// L2CR write: every bit but L2IP is stored.  A 0->1 transition of L2I
// starts a global invalidate — the handshake the Gossamer boot program
// polls on before any I/O (750UM §9.1.5).  The manual says software
// should clear L2E first, but the Gossamer ROM sets L2I together with
// L2E and still polls L2IP, so the invalidate runs either way.
static void ppc_l2cr_write(ppc_t *p, uint32_t v) {
    bool start = (v & PPC750_L2CR_L2I) && !(p->l2cr & PPC750_L2CR_L2I);
    p->l2cr = v & ~PPC750_L2CR_L2IP;
    if (start) {
        if (p->scheduler && p->tick_mul)
            p->l2_inval_end = scheduler_cpu_cycles(p->scheduler) + PPC750_L2_INVAL_CYCLES;
        else
            p->l2_inval_reads = 1;
    }
}

// THRM1/THRM2 as read: TIV (bit 1) is valid whenever the register holds a
// valid threshold (V, bit 31) and THRM3[E] enables comparison; TIN (bit 0)
// then reports the compare against the synthetic temperature — above the
// threshold with TID = 0, below it with TID = 1 (750UM Table 2-15).  The
// thermal-management interrupt ($01700) is not delivered.
static uint32_t ppc_thrm_read(ppc_t *p, int n) {
    uint32_t v = p->thrm[n] & 0x3FFFFFFFu; // TIN/TIV are never stored
    if (n < 2 && (v & 1u) && (p->thrm[2] & 1u)) {
        uint32_t threshold = (v >> 23) & 0x7Fu;
        bool below = (v & 0x4u) != 0; // TID
        bool tin = below ? (PPC750_TAU_TEMP_C < threshold) : (PPC750_TAU_TEMP_C > threshold);
        v |= 0x40000000u | (tin ? 0x80000000u : 0u);
    }
    return v;
}

bool ppc_mfspr(ppc_t *p, uint32_t iw) {
    uint32_t n = PPC_SPR_NUMBER(iw);
    uint32_t d = PPC_RT(iw);
    uint32_t v;
    switch (n) {
        // The table's plain reads (ppc_spr.h): the model gate, the
        // privilege gate, the field
#define MF_PLAIN(n_, field_, flags_, models_)                                                                          \
    case n_:                                                                                                           \
        if (!ppc_spr_on(p, models_))                                                                                   \
            goto undefined;                                                                                            \
        if (((flags_) & PPC_SPR_PRIV) && ppc_priv_check(p))                                                            \
            return false;                                                                                              \
        v = p->field_;                                                                                                 \
        break;
#define MF_OWN(n_, field_, flags_, models_)
#define MF_NO(n_, field_, flags_, models_)
#define X(n_, name_, mf_, mt_, field_, flags_, models_) MF_##mf_(n_, field_, flags_, models_)
        PPC_SPRS(X)
#undef X
#undef MF_PLAIN
#undef MF_OWN
#undef MF_NO
        // The rest: arms of their own
    case 4: // RTC reads use SPR 4/5 in EVERY mode (601 asymmetry); no RTC on the 604
        if (ppc_is_604(p))
            goto undefined;
        v = ppc_rtcu_now(p);
        break;
    case 5:
        if (ppc_is_604(p))
            goto undefined;
        v = ppc_rtcl_now(p);
        break;
    case 6: // POWER user-level DEC read, 601-supported (601UM Table 10-4 note 3)
        if (ppc_is_604(p))
            goto undefined;
        v = ppc_dec_now(p);
        break;
    case 22:
        if (ppc_priv_check(p))
            return false;
        v = ppc_dec_now(p);
        break;
    case 268: // TBL through mfspr rather than mftb (604/750)
    case 269: // TBU
        // The architected read is mftb (xo 371), but the 60x decodes the
        // mfspr form of the same TBR as the same read: IBM's OS/2 Warp
        // PowerPC Edition boot loader (December 1995, shipped for the
        // 604-based Power Series 830/850) reads the time base with
        // `mfspr r3,269` / `mfspr r3,268` on every non-601 CPU, and ran there.
        if (!ppc_is_604(p))
            goto undefined;
        v = n == 268 ? (uint32_t)ppc_tb_now(p) : (uint32_t)(ppc_tb_now(p) >> 32);
        break;
    case 528:
    case 529:
    case 530:
    case 531:
    case 532:
    case 533:
    case 534:
    case 535: // 601 unified BATs / 604 IBATs — same storage
    case 536:
    case 537:
    case 538:
    case 539:
    case 540:
    case 541:
    case 542:
    case 543: // DBATs: 604 only (PEM Table 2-8)
        if (n >= 536 && !ppc_is_604(p))
            goto undefined;
        if (ppc_priv_check(p))
            return false;
        v = *ppc_bat_slot(p, n);
        break;
    case 952: // MMCR0 — 604: read-zero stubs; 750: store-and-readback
    case 953: // PMC1     (the $00F00 interrupt never fires)
    case 954: // PMC2
    case 955: // SIA
    case 959: // SDA (604 only)
        if (!ppc_is_604(p) || (n == 959 && ppc_is_750(p)))
            goto undefined;
        if (ppc_priv_check(p))
            return false;
        if (ppc_is_750(p))
            v = (n == 952) ? p->mmcr[0] : (n == 955) ? p->sia : p->pmc[n - 953];
        else
            v = 0;
        break;
    case 1017: // L2CR (750)
        if (!ppc_is_750(p))
            goto undefined;
        if (ppc_priv_check(p))
            return false;
        v = ppc_l2cr_read(p);
        break;
    case 1020: // THRM1-3 (750)
    case 1021:
    case 1022:
        if (!ppc_is_750(p))
            goto undefined;
        if (ppc_priv_check(p))
            return false;
        v = ppc_thrm_read(p, (int)(n - 1020));
        break;
    default:
    undefined:
        return !spr_undefined(p, n, true);
    }
    p->gpr[d] = v;
    return true;
}

// mftb/mftbu (opcode 31 xo 371, 604-only — the 601 traps the opcode
// before reaching here).  User-readable in every mode (PEM §2.2.1); the
// TBR field uses the same swapped halves as an SPR number, and only 268
// (TBL) / 269 (TBU) are defined — anything else is an invalid form
// taking the illegal-instruction program exception (PEM mftb page).
void ppc_do_mftb(ppc_t *p, uint32_t iw) {
    uint32_t n = PPC_SPR_NUMBER(iw);
    uint64_t tb = ppc_tb_now(p);
    if (n == 268)
        p->gpr[PPC_RT(iw)] = (uint32_t)tb;
    else if (n == 269)
        p->gpr[PPC_RT(iw)] = (uint32_t)(tb >> 32);
    else
        ppc_exception(p, PPC_VEC_PROGRAM, PPC_SRR1_PROG_ILLEGAL, p->instruction_pc);
}

bool ppc_mtspr(ppc_t *p, uint32_t iw) {
    uint32_t n = PPC_SPR_NUMBER(iw);
    uint32_t v = p->gpr[PPC_RT(iw)];
    switch (n) {
        // The table's plain writes (ppc_spr.h)
#define MT_PLAIN(n_, field_, flags_, models_)                                                                          \
    case n_:                                                                                                           \
        if (!ppc_spr_on(p, models_))                                                                                   \
            goto undefined;                                                                                            \
        if (((flags_) & PPC_SPR_PRIV) && ppc_priv_check(p))                                                            \
            return false;                                                                                              \
        p->field_ = v;                                                                                                 \
        break;
#define MT_OWN(n_, field_, flags_, models_)
#define MT_NO(n_, field_, flags_, models_)
#define X(n_, name_, mf_, mt_, field_, flags_, models_) MT_##mt_(n_, field_, flags_, models_)
        PPC_SPRS(X)
#undef X
#undef MT_PLAIN
#undef MT_OWN
#undef MT_NO
        // The rest: arms of their own
    case 1:
        p->xer = ppc_is_604(p) ? v : (v & PPC_XER_MASK_601);
        break;
    case 20: // RTC writes use SPR 20/21 (supervisor); reads use 4/5; 601-only
        if (ppc_is_604(p))
            goto undefined;
        if (ppc_priv_check(p))
            return false;
        ppc_write_rtcu(p, v);
        break;
    case 21:
        if (ppc_is_604(p))
            goto undefined;
        if (ppc_priv_check(p))
            return false;
        ppc_write_rtcl(p, v);
        break;
    case 22:
        if (ppc_priv_check(p))
            return false;
        ppc_write_dec(p, v);
        break;
    case 25:
        if (ppc_priv_check(p))
            return false;
        if (p->sdr1 != v) {
            p->sdr1 = v;
            ppc_mmu_invalidate_all(p); // the whole HTAB moved
        }
        break;
    case 284: // TBL write (604; reads go through mftb — PEM §2.3.1)
        if (!ppc_is_604(p))
            goto undefined;
        if (ppc_priv_check(p))
            return false;
        ppc_write_tbl(p, v);
        break;
    case 285: // TBU write (604)
        if (!ppc_is_604(p))
            goto undefined;
        if (ppc_priv_check(p))
            return false;
        ppc_write_tbu(p, v);
        break;
    case 528:
    case 529:
    case 530:
    case 531:
    case 532:
    case 533:
    case 534:
    case 535: // 601 unified BATs / 604 IBATs — same storage
    case 536:
    case 537:
    case 538:
    case 539:
    case 540:
    case 541:
    case 542:
    case 543: { // DBATs: 604 only
        if (n >= 536 && !ppc_is_604(p))
            goto undefined;
        if (ppc_priv_check(p))
            return false;
        uint32_t *slot = ppc_bat_slot(p, n);
        if (*slot != v) {
            *slot = v;
            // Change-triggered only: the nanokernel rewrites identical
            // BAT values on every 601 space reload (SetSpace).
            ppc_mmu_invalidate_all(p);
        }
        break;
    }
    case 952: // 604: write-ignore stubs; 750: store-and-readback
    case 953:
    case 954:
    case 955:
    case 959: // SDA (604 only)
        if (!ppc_is_604(p) || (n == 959 && ppc_is_750(p)))
            goto undefined;
        if (ppc_priv_check(p))
            return false;
        if (ppc_is_750(p)) {
            if (n == 952)
                p->mmcr[0] = v;
            else if (n == 955)
                p->sia = v;
            else
                p->pmc[n - 953] = v;
        }
        break;
    case 1008:
        if (ppc_priv_check(p))
            return false;
        // 750: ICFI/DCFI (bits 20/21) flash-invalidate and self-clear
        // (750UM Table 2-4) — they never read back set.
        p->hid0 = ppc_is_750(p) ? (v & ~0x00000C00u) : v;
        break;
    case 1009: // HID1: 601 store-and-readback; 750 read-only ("executes as a no-op", 750UM §2.3.2.4.3)
        if (ppc_is_604(p) && !ppc_is_750(p))
            goto undefined;
        if (ppc_priv_check(p))
            return false;
        if (!ppc_is_750(p))
            p->hid1 = v;
        break;
    case 1017: // L2CR (750)
        if (!ppc_is_750(p))
            goto undefined;
        if (ppc_priv_check(p))
            return false;
        ppc_l2cr_write(p, v);
        break;
    case 1020: // THRM1-3 (750): stored; TIN/TIV are read-only and derived
    case 1021:
    case 1022:
        if (!ppc_is_750(p))
            goto undefined;
        if (ppc_priv_check(p))
            return false;
        p->thrm[n - 1020] = v & 0x3FFFFFFFu;
        break;
    default:
    undefined:
        return !spr_undefined(p, n, false);
    }
    return true;
}

// === Public register accessors ==============================================

void ppc_set_identity(ppc_t *p, uint32_t pvr, uint32_t hid1) {
    p->reset_pvr = pvr;
    p->reset_hid1 = hid1;
    if (pvr)
        p->pvr = pvr;
    if (ppc_is_750(p))
        p->hid1 = hid1;
}

uint32_t ppc_get_pc(ppc_t *restrict p) {
    return p->pc;
}

uint32_t ppc_get_lr(ppc_t *restrict p) {
    return p->lr;
}

uint32_t ppc_get_gpr(ppc_t *restrict p, int n) {
    assert(n >= 0 && n < 32);
    return p->gpr[n];
}

void ppc_set_msr(ppc_t *restrict p, uint32_t value) {
    p->msr = value & ppc_msr_mask(p);
    ppc_update_active_maps(p);
}

// === Lifecycle ==============================================================

// Hard-reset register state per model (601UM Table 5-8; 604UM §8.8.4 —
// HRESET sets only MSR[IP], and the 604's HID0 comes up all-zero with the
// caches and BHT disabled; 750UM Table 2-19 — MSR[IP], HID0 = L2CR = 0,
// DEC all-ones).  The cpu_model and the profile's identity survive.
void ppc_reset(ppc_t *p) {
    memory_lines_drop_all(&p->dlines); // a reset invalidates the cache
    struct object *keep_cpu = p->cpu_object;
    struct object *keep_fpu = p->fpu_object;
    struct object *keep_mmu = p->mmu_object;
    int keep_model = p->cpu_model;
    uint32_t keep_pvr = p->reset_pvr, keep_hid1 = p->reset_hid1;
    // The TIME BINDING survives a reset, for the same reason the object
    // handles and the model do: it is not processor state, it is how this
    // core is wired to the machine's clock.  A reset line does not unbind a
    // CPU from its oscillator.
    //
    // This mattered the moment anything actually asserted the line.  Cuda's
    // RESET SYSTEM is the first thing to do so on a PowerPC machine here —
    // the Apple Network Server's firmware resets itself mid-install — and
    // with the binding zeroed, tick_mul is 0, ppc_ticks_now stops advancing,
    // the timebase freezes, and the first firmware delay loop after the
    // reset spins forever with the machine apparently alive.
    struct scheduler *keep_sched = p->scheduler;
    sched_event_t keep_ev_dec = p->ev_dec;
    uint32_t keep_tick_mul = p->tick_mul, keep_tick_div = p->tick_div;
    memset(p, 0, sizeof(*p));
    p->cpu_object = keep_cpu;
    p->fpu_object = keep_fpu;
    p->mmu_object = keep_mmu;
    p->cpu_model = keep_model;
    p->reset_pvr = keep_pvr;
    p->reset_hid1 = keep_hid1;
    p->scheduler = keep_sched;
    p->ev_dec = keep_ev_dec;
    p->tick_mul = keep_tick_mul;
    p->tick_div = keep_tick_div;
    // Both counters restart from NOW rather than from tick zero: they are
    // derived as (ticks_now - base), and a base of zero would have the
    // timebase read out as however long the machine had been running.
    p->rtc_base_ticks = ppc_ticks_now(p);
    p->dec_base_ticks = p->rtc_base_ticks;
    if (ppc_is_750(p)) {
        p->msr = PPC_MSR_EP; // $00000040 (IP only)
        p->pvr = 0x00080202u; // 750, revision 2.2 — the stock beige-G3 part
        p->dec = 0xFFFFFFFFu; // 750UM Table 2-19
    } else if (ppc_is_604(p)) {
        p->msr = PPC_MSR_EP; // $00000040 (IP only)
        p->pvr = 0x00040103u; // 604, revision 1.3 (chosen constant; the kernel keys on the $0004 half)
    } else {
        p->msr = PPC_MSR_ME | PPC_MSR_EP; // $00001040
        p->pvr = 0x00010001u;
        p->hid0 = 0x80010080u;
    }
    if (p->reset_pvr)
        p->pvr = p->reset_pvr; // the profile's part (upgrade cards, other revisions)
    if (ppc_is_750(p))
        p->hid1 = p->reset_hid1; // PLL_CFG pins, sampled at HRESET
    p->pc = 0xFFF00100u; // reset vector, MSR[EP]=1 on every model
    p->instruction_pc = p->pc;
    ppc_mmu_invalidate_all(p); // translation state gone with the SRs/BATs
    ppc_context_sync(p); // the fetch-side BAT view starts out cleared too
    if (p->tick_mul)
        ppc_dec_arm(p); // the decrementer's expiry event, against the new base
}

// === `$reg` aliases (main-CPU privilege per cores.md) =======================

// Register the PPC `$reg` aliases (alias_register_builtin_or_log logs a rejection)
static void register_ppc_aliases(void) {
    alias_register_builtin_or_log("ppc", "pc", "machine.cpu.pc");
    alias_register_builtin_or_log("ppc", "lr", "machine.cpu.lr");
    alias_register_builtin_or_log("ppc", "ctr", "machine.cpu.ctr");
    alias_register_builtin_or_log("ppc", "cr", "machine.cpu.cr");
    alias_register_builtin_or_log("ppc", "msr", "machine.cpu.msr");
    alias_register_builtin_or_log("ppc", "xer", "machine.cpu.xer");
    for (int i = 0; i < 32; i++) {
        char name[8], path[24];
        snprintf(name, sizeof(name), "r%d", i);
        snprintf(path, sizeof(path), "machine.cpu.r%d", i);
        alias_register_builtin_or_log("ppc", name, path);
    }
}

// Memory-logpoint installs reshape the SoA fast path behind the MMU's
// back; drop every cache that could bypass the slow path (the xtlb's
// physical rewrites included — see ppc_mmu_logpoints_changed).
static void ppc_fastpath_changed(void) {
    ppc_mmu_logpoints_changed();
}

// g_mem_logical_xlate: current-data-context logical→physical for the
// memory slow path's logpoint resolution.  Side-effect-free.
static uint32_t ppc_hook_logical_xlate(void *ctx, uint32_t addr, bool *ok) {
    return ppc_mmu_translate_debug((ppc_t *)ctx, addr, true, ok);
}

static void ppc_hook_selected(void *ctx) {
    ppc_mmu_caches_unknown();
    ppc_update_active_maps((ppc_t *)ctx); // the active pair follows the MSR, not the sprint
}

// The physical decode changed under the MMU (memory_decode_changed): its
// translation TLB, translated fills, fetch window and fetch TLB describe
// host pages that may have moved, and so do the JIT's real-mode
// translations.
uint32_t g_ppc_decode_gen;
static void ppc_hook_decode_changed(void *ctx) {
    ppc_mmu_invalidate_all((ppc_t *)ctx);
    g_ppc_decode_gen++;
}

memory_cpu_hooks_t ppc_memory_hooks(ppc_t *p) {
    // The fetch TLB keeps predecoded block pointers across sprints: drop
    // them with the blocks when the pool is freed.
    g_pd_pool_freed_hook = ppc_mmu_flush_fetch;
    // The user SoA arrays carry this MMU's logical fills — the generic
    // identity-restore paths must leave them alone (memory.h).  Real-mode
    // device pages go in the physical view's tables too.
    return (memory_cpu_hooks_t){.user_soa_reserved = true,
                                .map_changed = ppc_fastpath_changed,
                                .logical_xlate = ppc_hook_logical_xlate,
                                .selected = ppc_hook_selected,
                                .decode_changed = ppc_hook_decode_changed,
                                .ctx = p,
                                .dev_entries_phys = true};
}

#include "ppc_pd_ids.h"
#include "ppc_pd_t1_names.h" // generated: leaf names by T1 id

// Handler name for the decode histogram (predecode.hist).
static const char *ppc_pd_id_name(uint16_t id) {
    static const char *const t0_names[] = {
#define X(name) #name,
        PPC_PD_T0(X)
#undef X
    };
    if (id == PD_UNDECODED)
        return "undecoded";
    if (id == PD_GENERIC)
        return "generic";
    if (id >= T1_FIRST && id < T1_END)
        return ppc_pd_t1_names[id - T1_FIRST];
    if (id > PPD_FIRST && id < PPD_END)
        return t0_names[id - PPD_FIRST - 1];
    return "?";
}

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(ppc_t, cpu_object);

ppc_t *ppc_init(struct object *node, int cpu_model) {
    ppc_t *p = (ppc_t *)malloc(sizeof(ppc_t));
    if (!p)
        return NULL;
    g_pd_id_name[PD_ARCH_PPC] = ppc_pd_id_name;
    g_pd_t0_first[PD_ARCH_PPC] = PPD_FIRST;
    assert(cpu_model == CPU_MODEL_PPC601 || cpu_model == CPU_MODEL_PPC604 || cpu_model == CPU_MODEL_PPC750);

    memset(p, 0, sizeof(ppc_t));
    p->cpu_model = cpu_model; // ppc_reset keeps the model
    ppc_reset(p);

    // Object-tree binding: the main CPU owns `machine.cpu`.
    p->cpu_object = object_claim(node, ppc_class_for(p->cpu_model), p, "cpu", machine_object());
    if (p->cpu_object) {
        object_set_label(p->cpu_object, "CPU");
        object_set_order(p->cpu_object, OBJ_ORDER_CPU);
        // machine.cpu.mmu: the translation debug window.
        p->mmu_object = object_new(&ppc_mmu_class, p, "mmu");
        if (p->mmu_object) {
            object_set_label(p->mmu_object, "MMU");
            object_attach(p->cpu_object, p->mmu_object);
        }
        // machine.cpu.fpu: the FPR file + FPSCR.
        p->fpu_object = object_new(&ppc_fpu_class, p, "fpu");
        if (p->fpu_object) {
            object_set_label(p->fpu_object, "FPU");
            object_attach(p->cpu_object, p->fpu_object);
        }
    }

    // `$pc`, `$r0`... — the 68K `$d0`-style aliases simply don't exist on a
    // PPC machine; registration is idempotent.
    register_ppc_aliases();

    return p;
}

// Load a saved core over one as built: the prefix (the pointer section after
// it -- the object nodes, the time source -- stays this machine's), then the
// state derived from it.
void ppc_load(ppc_t *p, checkpoint_t *checkpoint) {
    // The time base's ratio is the build's (ppc_bind_time), not the file's
    uint32_t tick_mul = p->tick_mul, tick_div = p->tick_div;
    checkpoint_load_prefix(checkpoint, p, ppc_t);
    p->tick_mul = tick_mul;
    p->tick_div = tick_div;
    g_mem_lines = p->dlines.count ? &p->dlines : NULL;
    // The MMU caches are derived state and refill lazily; the T-bit
    // mask is derived from the restored SRs.
    ppc_recompute_sr_t_mask(p);
    ppc_mmu_invalidate_all(p); // also drops the fetch window and fetch TLB
    ppc_update_active_maps(p);
    // No context synchronization: the restored ibatu_cs/ibatl_cs are the
    // fetch side's view at the save, and a save taken between a BAT write
    // and its isync must resume on that view, as the uninterrupted run does.
}

void ppc_delete(ppc_t *p) {
    if (!p)
        return;
    memory_lines_drop_all(&p->dlines);
    // The decrementer event carries `p`; only the live re-arm path removed it.
    if (p->scheduler)
        scheduler_forget_source(p->scheduler, p);
    object_destroy(&p->fpu_object);
    object_destroy(&p->mmu_object);
    object_destroy(&p->cpu_object);
    free(p);
}

void ppc_checkpoint(ppc_t *restrict p, checkpoint_t *checkpoint) {
    if (!p || !checkpoint)
        return;
    // Everything before the pointer section, which ppc_internal.h marks and
    // ppc_init nulls on the way back in.  It used to write sizeof(ppc_t) and
    // null them afterwards -- harmless to the restore, but it put four host
    // pointers into a user-shareable save file and made two saves of the same
    // guest state differ between processes, which defeats diff-based
    // checkpoint testing.  Measured: four 4-byte runs at 8-byte stride,
    // exactly cpu_object/fpu_object/mmu_object/scheduler.  cpu.c's 68k
    // checkpoint stops short of its pointers the same way.
    checkpoint_save_prefix(checkpoint, p, ppc_t);
}

// === Scheduler adapter (the main-CPU seam) ==================================

static void ppc_if_run_sprint(void *ctx, uint32_t *instructions) {
    ppc_t *p = ctx;
    if (p->reset_pending)
        ppc_reset(p); // a power-on's reset, before the first instruction
    ppc_run(p, instructions);
    memory_lines_age();
}

// HID0 power-mode bits (750UM Table 2-4).  Exactly one is meant to be set
// when software raises MSR[POW]; DOZE and NAP keep the time base and the
// decrementer running and wake on an external or decrementer interrupt.
#define PPC_HID0_DOZE 0x00800000u
#define PPC_HID0_NAP  0x00400000u

// After an mtmsr that raised MSR[POW]: a core that powers down stops
// fetching until an asynchronous interrupt.  End the sprint at this boundary
// -- the PC is already past the mtmsr, where the wake-up interrupt's SRR0
// must point -- and let the scheduler's is_stopped path sleep emulated time
// to the next event, as it does for the 68K's STOP.  Mac OS 9 idles this
// way on the G3 thousands of times a boot; running its idle loop instead
// burns the host for nothing.
//
//   604  POW alone enters nap: everything stops but the decrementer, the
//        time base and the interrupt logic (604UM §1.4).
//   750  POW enters the mode HID0 selects; DOZE and NAP keep the time base
//        and decrementer running (750UM §10.2).  SLEEP also stops those,
//        which the model derives from the scheduler clock and cannot
//        freeze, so it stays a no-op rather than waking on a decrementer
//        the hardware would not deliver -- as does POW with no mode set.
//   601  no MSR[POW] (the mask clears it).
void ppc_check_power_mode(ppc_t *p) {
    if (!(p->msr & PPC_MSR_POW))
        return;
    if (ppc_is_750(p) ? !(p->hid0 & (PPC_HID0_DOZE | PPC_HID0_NAP)) : !ppc_is_604(p))
        return;
    p->dozing = 1;
    memory_end_sprint(g_bus_error_instr_ptr);
}

// Stopped only while the core naps or dozes (ppc_check_power_mode).  Otherwise the
// guest idles in loops, exactly as the real machine burns its CPU.
// A core with a power-on reset pending is not: the reset ends the doze.
static bool ppc_if_is_stopped(void *ctx) {
    return ((ppc_t *)ctx)->dozing != 0 && !((ppc_t *)ctx)->reset_pending;
}

static void ppc_if_poll_interrupt(void *ctx) {
    ppc_t *p = ctx;
    if (p->reset_pending)
        ppc_reset(p);
    ppc_poll_interrupt(p);
}

sched_cpu_if_t ppc_sched_if(ppc_t *p) {
    sched_cpu_if_t cif = {p, ppc_if_run_sprint, ppc_if_is_stopped, ppc_if_poll_interrupt};
    return cif;
}

// === Debugger adapter =======================================================

static uint32_t ppc_dbgif_get_pc(void *ctx) {
    return ((ppc_t *)ctx)->pc;
}

static void ppc_dbgif_set_pc(void *ctx, uint32_t pc) {
    ((ppc_t *)ctx)->pc = pc;
    debug_pc_written(pc); // a redirect, not guest code: drop a stale resume skip
}

// One instruction at pc through the debug memory view; always 4 bytes.
// The pc is translated with the fetch rules so disassembly through
// translated pages shows the bytes the CPU would execute.
static int ppc_dbgif_disasm(void *ctx, uint32_t pc, char *buf, size_t buflen) {
    ppc_t *p = (ppc_t *)ctx;
    bool ok;
    uint32_t pa = ppc_mmu_translate_debug(p, pc, false, &ok);
    // LE mode: show the word the CPU fetches (the fetch munge, pc ^ 4), so a
    // listing of little-endian code reads in program order.
    if (p->msr & PPC_MSR_LE)
        pa ^= 4u;
    ppc_insn ins;
    ppc_disassemble_model(ok ? memory_debug_read_uint32(pa) : 0, pc, p->cpu_model, &ins);
    // debug.c splits on '\t'; ppc_disasm emits "mnemonic\toperands" already.
    snprintf(buf, buflen, "%s", ins.text); // ins.text is char[96]; caller gives 100
    return 4;
}

// Data-side logical→physical for the shared debug paths (debug.mac reads
// the 68k world through this hook).  Side-effect-free.
static uint32_t ppc_dbgif_translate(void *ctx, uint32_t logical, bool *ok) {
    return ppc_mmu_translate_debug((ppc_t *)ctx, logical, true, ok);
}

// The PPC register file for debug.frame: the GPRs, PC and the user and
// supervisor control registers a debugger reads first.  The segment and BAT
// registers stay on machine.cpu (the MMU view reads them there).
static void ppc_dbgif_regs(void *ctx, struct value_map_builder *regs) {
    ppc_t *p = (ppc_t *)ctx;
    char rname[4];
    for (int i = 0; i < 32; i++) {
        snprintf(rname, sizeof(rname), "r%d", i);
        val_map_put(regs, rname, val_int((int64_t)p->gpr[i]));
    }
    val_map_put(regs, "pc", val_int((int64_t)p->pc));
    val_map_put(regs, "lr", val_int((int64_t)p->lr));
    val_map_put(regs, "ctr", val_int((int64_t)p->ctr));
    val_map_put(regs, "cr", val_int((int64_t)p->cr));
    val_map_put(regs, "xer", val_int((int64_t)p->xer));
    val_map_put(regs, "msr", val_int((int64_t)p->msr));
    val_map_put(regs, "srr0", val_int((int64_t)p->srr0));
    val_map_put(regs, "srr1", val_int((int64_t)p->srr1));
    if (p->cpu_model == CPU_MODEL_PPC601)
        val_map_put(regs, "mq", val_int((int64_t)p->mq)); // POWER MQ: 601 only
}

// The FPU register file for debug.frame: fpr0-fpr31 (IEEE doubles) as raw
// hex plus a decimal rendering, and FPSCR.  Every 601 and 604 has an FPU.
static bool ppc_dbgif_fpu(void *ctx, struct value_map_builder *fb) {
    ppc_t *p = (ppc_t *)ctx;
    value_t *fps = NULL;
    size_t n_fps = 0, cap_fps = 0;
    char hexbuf[20];
    char valbuf[40];
    for (int i = 0; i < 32; i++) {
        value_map_builder_t *fpb = val_map_new();
        snprintf(hexbuf, sizeof(hexbuf), "%016llX", (unsigned long long)p->fpr[i]);
        val_map_put(fpb, "hex", val_str(hexbuf));
        double d;
        memcpy(&d, &p->fpr[i], sizeof(d));
        // Inf/NaN aren't legal JSON numbers: keep the value a string.
        if (d != d)
            snprintf(valbuf, sizeof(valbuf), "NaN");
        else if (d > 1.7976931348623157e308 || d < -1.7976931348623157e308)
            snprintf(valbuf, sizeof(valbuf), "%s", d < 0 ? "-Inf" : "Inf");
        else
            snprintf(valbuf, sizeof(valbuf), "%.17g", d);
        val_map_put(fpb, "val", val_str(valbuf));
        val_list_push(&fps, &n_fps, &cap_fps, val_map_finish(fpb));
    }
    val_map_put(fb, "fpr", val_list(fps, n_fps));
    val_map_put(fb, "fpscr", val_int((int64_t)p->fpscr));
    return true;
}

// Instruction-side translation for disassembly rows (the IBATs / fetch rules).
static uint32_t ppc_dbgif_translate_code(void *ctx, uint32_t logical, bool *ok) {
    return ppc_mmu_translate_debug((ppc_t *)ctx, logical, false, ok);
}

// Supervisor state: MSR[PR] clear.
static bool ppc_dbgif_is_supervisor(void *ctx) {
    return (((ppc_t *)ctx)->msr & PPC_MSR_PR) == 0;
}

cpu_debug_if_t ppc_debug_if(ppc_t *p) {
    cpu_debug_if_t dif = {.ctx = p,
                          .get_pc = ppc_dbgif_get_pc,
                          .set_pc = ppc_dbgif_set_pc,
                          .disasm = ppc_dbgif_disasm,
                          .translate = ppc_dbgif_translate,
                          .arch = "ppc",
                          .regs = ppc_dbgif_regs,
                          .fpu = ppc_dbgif_fpu,
                          .translate_code = ppc_dbgif_translate_code,
                          .is_supervisor = ppc_dbgif_is_supervisor};
    return dif;
}

// === The memory map's translation (mem_translate_if_t) ======================

// mem_translate_if_t.translate: the current context's translation (MSR, the
// BATs and the page table), the fetch rules for `fetch`; the PowerPC's
// privilege is MSR[PR], so `supervisor` is not consulted.
static bool ppc_xif_translate(void *ctx, uint32_t logical, bool supervisor, bool fetch, uint32_t *phys,
                              const char **space) {
    (void)supervisor;
    if (space)
        *space = NULL;
    bool ok = false;
    uint32_t pa = ppc_mmu_translate_debug((ppc_t *)ctx, logical, !fetch, &ok);
    *phys = ok ? pa : logical;
    return ok;
}

// mem_translate_if_t.translate_world: the mac world on PDM is the user data
// context (the 68K emulator runs in user mode); debug.mac resolves through it
// whatever the stop context.
static bool ppc_xif_translate_world(void *ctx, uint32_t logical, uint32_t *phys) {
    bool ok = false;
    uint32_t pa = ppc_mmu_translate_mac((ppc_t *)ctx, logical, &ok);
    *phys = ok ? pa : logical;
    return ok;
}

// The PowerPC MMU as the memory map carries it: a debug read is physical.
static mem_translate_if_t ppc_translate_if(ppc_t *p) {
    return (mem_translate_if_t){.ctx = p,
                                .translate = ppc_xif_translate,
                                .translate_world = ppc_xif_translate_world,
                                .flags = MEM_XLATE_DEBUG_READS_PHYSICAL};
}

// === Object-model class =====================================================

static ppc_t *ppc_from(struct object *self) {
    return (ppc_t *)object_data(self);
}

// An FPSCR poke (machine.cpu.fpscr, machine.cpu.fpu.fpscr): the bits the
// model has no storage for stay clear and FEX/VX are re-derived, so the
// trap check never trusts a summary inconsistent with its conditions.
static void ppc_poke_fpscr(ppc_t *p, uint32_t v) {
    p->fpscr = ppc_fpscr_derive(v & ~(ppc_fpscr_nowrite(p) & ~PPC_FPSCR_UNWRITABLE));
}

// Uniform hex attribute plumbing: user_data selects the field.
enum ppc_attr_id {
    PA_PC = 0,
    PA_MSR,
    PA_CR,
    PA_FPSCR,
    PA_GPR0 = 0x100, // ..0x11F
    PA_SR0 = 0x200, // ..0x20F
    PA_BAT0U = 0x300, // U/L interleaved ..0x307 (601 unified / 604 IBATs)
    PA_DBAT0U = 0x400, // U/L interleaved ..0x407 (604 DBATs)
    PA_SPR0 = 0x1000, // + an SPR number (ppc_spr.h) ..0x13FF
};
#define PA_SPR(n) (PA_SPR0 + (n))
// The SPR attributes with code of their own: the time-derived registers
// (read live, as mfspr does), L2CR (L2IP) and SDR1 (a poke invalidates)
#define PA_RTCU PA_SPR(20)
#define PA_RTCL PA_SPR(21)
#define PA_DEC  PA_SPR(22)
#define PA_SDR1 PA_SPR(25)
#define PA_L2CR PA_SPR(1017)

static uint32_t *ppc_attr_slot(ppc_t *p, int id) {
    if (id >= PA_GPR0 && id < PA_GPR0 + 32)
        return &p->gpr[id - PA_GPR0];
    if (id >= PA_SR0 && id < PA_SR0 + 16)
        return &p->sr[id - PA_SR0];
    if (id >= PA_BAT0U && id < PA_BAT0U + 8) {
        int i = id - PA_BAT0U;
        return (i & 1) ? &p->batl[i >> 1] : &p->batu[i >> 1];
    }
    if (id >= PA_DBAT0U && id < PA_DBAT0U + 8) {
        int i = id - PA_DBAT0U;
        return (i & 1) ? &p->dbatl[i >> 1] : &p->dbatu[i >> 1];
    }
    switch (id) {
    case PA_PC:
        return &p->pc;
    case PA_MSR:
        return &p->msr;
    case PA_CR:
        return &p->cr;
    case PA_FPSCR:
        return &p->fpscr;
        // The SPR table's plainly read registers: their fields
#define SLOT_PLAIN(n_, field_)                                                                                         \
    case PA_SPR(n_):                                                                                                   \
        return &p->field_;
#define SLOT_OWN(n_, field_)
#define SLOT_NO(n_, field_)
#define X(n_, name_, mf_, mt_, field_, flags_, models_) SLOT_##mf_(n_, field_)
        PPC_SPRS(X)
#undef X
#undef SLOT_PLAIN
#undef SLOT_OWN
#undef SLOT_NO
    // ...and the stored halves of the ones mfspr computes
    case PA_RTCU:
        return &p->rtcu;
    case PA_RTCL:
        return &p->rtcl;
    case PA_DEC:
        return &p->dec;
    case PA_L2CR:
        return &p->l2cr;
    }
    return NULL;
}

static DEF_GETTER(attr_ppc_get) {
    ppc_t *p = ppc_from(self);
    if (!p)
        return val_err("cpu not initialised");
    if (p->reset_pending)
        ppc_reset(p); // a machine not yet run shows the registers it will start with
    int id = (int)(uintptr_t)m->attr.user_data;
    uint32_t raw;
    // The time-derived SPRs read live, exactly as mfspr/mftb do; on the
    // 604 the rtcu/rtcl slots ARE the timebase halves (tbu/tbl aliases).
    if (id == PA_RTCU)
        raw = ppc_is_604(p) ? (uint32_t)(ppc_tb_now(p) >> 32) : ppc_rtcu_now(p);
    else if (id == PA_RTCL)
        raw = ppc_is_604(p) ? (uint32_t)ppc_tb_now(p) : ppc_rtcl_now(p);
    else if (id == PA_DEC)
        raw = ppc_dec_now(p);
    else if (id == PA_L2CR)
        raw = p->l2cr | ((p->scheduler && p->tick_mul && scheduler_cpu_cycles(p->scheduler) < p->l2_inval_end)
                             ? 1u
                             : 0u); // L2IP without consuming a read
    else {
        uint32_t *slot = ppc_attr_slot(p, id);
        if (!slot)
            return val_err("bad register id");
        raw = *slot;
    }
    value_t v = val_uint(4, raw);
    v.flags |= VFLAG_HEX;
    return v;
}

static DEF_SETTER(attr_ppc_set) {
    ppc_t *p = ppc_from(self);
    if (!p)
        return val_err("cpu not initialised");
    if (p->reset_pending)
        ppc_reset(p); // a write to a machine not yet run: take its reset first
    int id = (int)(uintptr_t)m->attr.user_data;
    uint32_t v = (uint32_t)in.u;
    // The time-derived SPRs and the FPSCR go through the instruction path's
    // writers: a poke rebases and re-arms like mtspr, and the FPSCR's
    // summary bits stay derived (as machine.cpu.fpu.fpscr).
    if (id == PA_RTCU || id == PA_RTCL) {
        if (ppc_is_604(p))
            (id == PA_RTCU ? ppc_write_tbu : ppc_write_tbl)(p, v);
        else
            (id == PA_RTCU ? ppc_write_rtcu : ppc_write_rtcl)(p, v);
        return val_none();
    }
    if (id == PA_DEC) {
        ppc_write_dec(p, v);
        return val_none();
    }
    if (id == PA_FPSCR) {
        ppc_poke_fpscr(p, v);
        return val_none();
    }
    uint32_t *slot = ppc_attr_slot(p, id);
    if (!slot)
        return val_err("bad register id");
    *slot = v;
    // A PC poke drops a breakpoint resume skip armed for another address
    if (id == PA_PC)
        debug_pc_written(p->pc);
    // An MSR poke must keep the SoA maps coherent (ppc_update_active_maps);
    // SR/BAT/SDR1 pokes invalidate the translation caches like their
    // instruction-level counterparts do.
    if (id == PA_MSR) {
        p->msr &= ppc_msr_mask(p);
        ppc_update_active_maps(p);
    } else if ((id >= PA_SR0 && id < PA_SR0 + 16) || (id >= PA_BAT0U && id < PA_BAT0U + 8) ||
               (id >= PA_DBAT0U && id < PA_DBAT0U + 8) || id == PA_SDR1) {
        ppc_recompute_sr_t_mask(p);
        ppc_mmu_invalidate_all(p);
        // A poke is an operator action, not guest code: publish it to the
        // fetch side at once rather than waiting for the guest to isync.
        ppc_context_sync(p);
    }
    return val_none();
}

#define PPC_ATTR(name_, id_, doc_)                                                                                     \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = name_, .doc = doc_, .attr = {                                                         \
            .type = VK_UINT,                                                                                           \
            .presentation_flags = VFLAG_HEX,                                                                           \
            .get = attr_ppc_get,                                                                                       \
            .set = attr_ppc_set,                                                                                       \
            .user_data = (const void *)(uintptr_t)(id_)                                                                \
        }                                                                                                              \
    }
// The GPR, segment-register and BAT files differ only by number, so their doc
// text is generated with them rather than written out eighty times.
#define PPC_GPR(N) PPC_ATTR("r" #N, PA_GPR0 + (N), "General-purpose register r" #N " (32-bit)")
#define PPC_SREG(N)                                                                                                    \
    PPC_ATTR("sr" #N, PA_SR0 + (N), "Segment register " #N " — maps effective address bits 0-3 to a 24-bit VSID")
#define PPC_BAT(N)                                                                                                     \
    PPC_ATTR("bat" #N "u", PA_BAT0U + 2 * (N), "IBAT " #N " upper — block effective address, length and valid bits"),  \
        PPC_ATTR("bat" #N "l", PA_BAT0U + 2 * (N) + 1,                                                                 \
                 "IBAT " #N " lower — block physical address and protection bits")
#define PPC_DBAT(N)                                                                                                    \
    PPC_ATTR("dbat" #N "u", PA_DBAT0U + 2 * (N),                                                                       \
             "DBAT " #N " upper — block effective address, length and valid bits"),                                    \
        PPC_ATTR("dbat" #N "l", PA_DBAT0U + 2 * (N) + 1,                                                               \
                 "DBAT " #N " lower — block physical address and protection bits")

// Read `instr_count`: the scheduler's retired-instruction count, which is
// architecture-neutral (68K exposes the same attribute).
static DEF_GETTER(ppc_attr_instr_count) {
    return val_uint(8, cpu_instr_count());
}

// `cpu.reset_pending` -- a power-on's reset not yet taken (ppc_t).
static DEF_GETTER(ppc_attr_reset_pending) {
    ppc_t *p = object_data(self);
    return val_bool(p && p->reset_pending);
}

// `machine.cpu.frame([addr], [count], [before])` -- this CPU's debug frame,
// the contract every CPU-like object shares (debug_frame_build; debug.frame
// is the same call).
static DEF_METHOD(ppc_method_frame) {
    ppc_t *p = ppc_from(self);
    if (!p)
        return val_err("cpu not initialised");
    cpu_debug_if_t dif = ppc_debug_if(p);
    return debug_frame_build(&dif, "machine.cpu.frame", argc, argv);
}

// clang-format off
static const member_t ppc_members[] = {
    PPC_ATTR("pc",    PA_PC,        "Program counter — address of the next instruction to execute"),
    PPC_ATTR("msr",   PA_MSR,       "Machine state register: privilege level, interrupt enables, and the MMU translation bits"),
    PPC_ATTR("cr",    PA_CR,        "Condition register — eight 4-bit fields the compare and record-form instructions set"),
    PPC_ATTR("xer",   PA_SPR(1),    "Fixed-point exception register: summary overflow, overflow and carry"),
    PPC_ATTR("lr",    PA_SPR(8),    "Link register — the return address a branch-and-link leaves behind"),
    PPC_ATTR("ctr",   PA_SPR(9),    "Count register, used as a loop counter and as an indirect branch target"),
    PPC_ATTR("mq",    PA_SPR(0),    "MQ register — a 601-only holding register for multiply, divide and shift"),
    PPC_ATTR("srr0",  PA_SPR(26),   "Save/restore register 0 — the PC an exception interrupted, where rfi returns to"),
    PPC_ATTR("srr1",  PA_SPR(27),   "Save/restore register 1 — the MSR an exception interrupted, plus its status bits"),
    PPC_ATTR("dec",   PA_DEC,       "Decrementer — counts down and raises a decrementer exception when it passes zero"),
    PPC_ATTR("rtcu",  PA_RTCU,      "Real-time clock, upper half (601); the timebase upper half on the 604"),
    PPC_ATTR("rtcl",  PA_RTCL,      "Real-time clock, lower half (601); the timebase lower half on the 604"),
    PPC_ATTR("sdr1",  PA_SDR1,      "Page-table base address and size — where hashed address translation looks"),
    PPC_ATTR("fpscr", PA_FPSCR,     "Floating-point status and control: rounding mode, exception enables and sticky flags"),
    PPC_ATTR("dar",   PA_SPR(19),   "Data address register — the effective address that caused the last data storage exception"),
    PPC_ATTR("dsisr", PA_SPR(18),   "Data storage interrupt status — why that access faulted"),
    PPC_ATTR("pvr",   PA_SPR(287),  "Processor version register — the model and revision the firmware keys on"),
    PPC_ATTR("hid0",  PA_SPR(1008), "Hardware implementation register 0 — cache enables, power modes and branch-prediction controls"),
    PPC_ATTR("hid1",  PA_SPR(1009), "Hardware implementation register 1 — 601 debug modes; on the 750 the read-only PLL configuration"),
    PPC_ATTR("l2cr",  PA_L2CR,      "L2 cache control register (750) — backside L2 size, clock ratio, enable and invalidate"),
    PPC_GPR(0),  PPC_GPR(1),  PPC_GPR(2),  PPC_GPR(3),  PPC_GPR(4),  PPC_GPR(5),  PPC_GPR(6),  PPC_GPR(7),
    PPC_GPR(8),  PPC_GPR(9),  PPC_GPR(10), PPC_GPR(11), PPC_GPR(12), PPC_GPR(13), PPC_GPR(14), PPC_GPR(15),
    PPC_GPR(16), PPC_GPR(17), PPC_GPR(18), PPC_GPR(19), PPC_GPR(20), PPC_GPR(21), PPC_GPR(22), PPC_GPR(23),
    PPC_GPR(24), PPC_GPR(25), PPC_GPR(26), PPC_GPR(27), PPC_GPR(28), PPC_GPR(29), PPC_GPR(30), PPC_GPR(31),
    PPC_SREG(0),  PPC_SREG(1),  PPC_SREG(2),  PPC_SREG(3),  PPC_SREG(4),  PPC_SREG(5),  PPC_SREG(6),  PPC_SREG(7),
    PPC_SREG(8),  PPC_SREG(9),  PPC_SREG(10), PPC_SREG(11), PPC_SREG(12), PPC_SREG(13), PPC_SREG(14), PPC_SREG(15),
    PPC_BAT(0), PPC_BAT(1), PPC_BAT(2), PPC_BAT(3),
    // 604 additions: the DBAT file, and tbu/tbl as aliases of the rtcu/rtcl
    // storage (which holds the timebase halves on that model).  Present on
    // both models — a static member table — and simply inert on the 601.
    PPC_DBAT(0), PPC_DBAT(1), PPC_DBAT(2), PPC_DBAT(3),
    PPC_ATTR("tbu", PA_RTCU, "Timebase upper half (604); the same storage as rtcu"),
    PPC_ATTR("tbl", PA_RTCL, "Timebase lower half (604); the same storage as rtcl"),
    {.kind = MK_ATTR, .name = "instr_count", 
     .doc = "Instructions retired since the machine was created (the same count machine.cpu.instr_count gives on 68K)",
     .attr = {.type = VK_UINT, .get = ppc_attr_instr_count}},
    {.kind = MK_ATTR, .name = "reset_pending", .flags = M_CAT_ADVANCED,
     .doc = "True from a power-on until the core next runs and takes its reset",
     .attr = {.type = VK_BOOL, .get = ppc_attr_reset_pending}},
    {.kind = MK_METHOD, .name = "frame", .examples = EXAMPLES("machine.cpu.frame", "machine.cpu.frame 0xfff00100 16"),
     .doc = "The CPU's debug frame: registers, a disassembly window and per-row translation",
     .method = {.result_doc = "{arch, pc, regs, rows, fpu?}", .args = debug_frame_args, .nargs = DEBUG_FRAME_NARGS, .result = VK_MAP, .fn = ppc_method_frame}},
};
// clang-format on

// The core's lifecycle: its block, saved and loaded over it as built.
static void ppc_life_save(void *self, checkpoint_t *cp) {
    ppc_checkpoint((ppc_t *)self, cp);
}
static void ppc_life_load(void *self, checkpoint_t *cp) {
    ppc_load((ppc_t *)self, cp);
}
// Power-on: the reset is taken when the core next runs (ppc_reset, which
// re-arms the decrementer's expiry event against its new base), after the
// board's /RESET net; power_on itself changes nothing else.
static void ppc_life_power_on(void *self) {
    ((ppc_t *)self)->reset_pending = 1;
}
static const object_life_t ppc_life = {.save = ppc_life_save, .load = ppc_life_load, .power_on = ppc_life_power_on};

// One class per processor over the same members.
// The core's event: the decrementer's underflow (saved)
static const event_decl_t ppc_events[] = {
    {"dec", true },
    {NULL,  false}
};
#define PPC_CLASS(var, class_name, class_doc)                                                                          \
    static const class_desc_t var = {                                                                                  \
        .events = ppc_events,                                                                                          \
        .build = &ppc_build,                                                                                           \
        .params_size = sizeof(ppc_params_t),                                                                           \
        .life = &ppc_life,                                                                                             \
        .name = class_name,                                                                                            \
        .members = ppc_members,                                                                                        \
        .n_members = sizeof(ppc_members) / sizeof(ppc_members[0]),                                                     \
        .doc = class_doc,                                                                                              \
    }
// Built by the engine (machine_build.h): the core, bound to the memory map's
// CPU hooks, attached to the scheduler built before it, and its time base on
// that scheduler at the tick its parameters give (ppc_bind_time registers the
// decrementer's event type).
static void *ppc_build_construct(struct object *self, const void *params, struct config *cfg) {
    const ppc_params_t *pp = params;
    if (!cfg->scheduler)
        return NULL; // no scheduler was built before it
    ppc_t *p = ppc_init(self, pp->model);
    if (!p) {
        LOG_OBJ(self, 0, "Error: out of memory constructing the PowerPC core");
        return NULL;
    }
    // The board's straps (a load reads the registers over them, and the
    // straps stay outside its block)
    if (pp->set_identity)
        ppc_set_identity(p, pp->pvr, pp->hid1);
    cfg->ppc = p;
    memory_cpu_hooks_t hooks = ppc_memory_hooks(p);
    memory_map_set_cpu_hooks(cfg->memory_map, &hooks);
    mem_translate_if_t xif = ppc_translate_if(p);
    memory_map_set_translate(cfg->memory_map, &xif);
    sched_cpu_if_t cif = ppc_sched_if(p);
    scheduler_attach_cpu(cfg->scheduler, &cif);
    ppc_bind_time(p, cfg->scheduler, cfg->machine->freq, pp->tb_hz);
    return p;
}

static void ppc_build_destroy(void *state, struct config *cfg) {
    ppc_t *p = state;
    if (cfg->ppc == p)
        cfg->ppc = NULL;
    if (cfg->memory_map)
        memory_map_set_translate(cfg->memory_map, NULL);
    // The scheduler was built before the core and outlives it
    if (cfg->scheduler)
        scheduler_attach_cpu(cfg->scheduler, NULL);
    ppc_delete(p);
}

// The CPU's entry
static const param_field_t ppc_fields[] = {
    PARAM_FIELD(ppc_params_t, model, PARAM_INT, "model"),
    PARAM_FIELD(ppc_params_t, set_identity, PARAM_BOOL, "set_identity"),
    PARAM_FIELD(ppc_params_t, pvr, PARAM_UINT, "pvr"),
    PARAM_FIELD(ppc_params_t, hid1, PARAM_UINT, "hid1"),
    PARAM_FIELD(ppc_params_t, tb_hz, PARAM_UINT, "tb_hz"),
};
static const object_build_ops_t ppc_build = {.fields = ppc_fields,
                                             .n_fields = sizeof ppc_fields / sizeof ppc_fields[0],
                                             .construct = ppc_build_construct,
                                             .destroy = ppc_build_destroy};

PPC_CLASS(ppc_cpu_class, "ppc601", "The main CPU, a PowerPC 601: registers and execution state");
PPC_CLASS(ppc_cpu_class_604, "ppc604", "The main CPU, a PowerPC 604: registers and execution state");
PPC_CLASS(ppc_cpu_class_750, "ppc750", "The main CPU, a PowerPC 750: registers and execution state");

// The class of a core of `model`.
const class_desc_t *ppc_class_for(int model) {
    return model == CPU_MODEL_PPC604   ? &ppc_cpu_class_604
           : model == CPU_MODEL_PPC750 ? &ppc_cpu_class_750
                                       : &ppc_cpu_class;
}

// === machine.cpu.mmu ========================================================
// Debug window into the 601/604 translation: side-effect-free translate,
// walk and map, the page-table entry decoder and a translated peek -- the
// same methods and result shapes as every other MMU kind (debug_mmu.h), so
// tests and debugging reach the 68k world's logical memory without knowing
// the HTAB layout.

// The PowerPC's debugger translation (debug_mmu_xlate_fn): data side unless
// `fetch`, which takes the instruction-side rules (the IBATs, MSR[IT]).
static void ppc_mmu_xlate(void *ctx, uint32_t addr, bool supervisor, bool fetch, mmu_xlate_t *out, mmu_trace_t *trace) {
    ppc_mmu_debug_translate((ppc_t *)ctx, addr, !fetch, !supervisor, out, trace);
}

// translate(addr, [supervisor], [fetch]) -> {phys, valid, via, access}.
// Omitted `supervisor` means the current MSR[PR].
static DEF_METHOD(mmu_method_translate) {
    ppc_t *p = (ppc_t *)object_data(self);
    if (!p)
        return val_err("cpu not initialised");
    return debug_mmu_translate(ppc_mmu_xlate, p, (p->msr & PPC_MSR_PR) == 0, argc, argv);
}

// walk(addr, [supervisor], [fetch]) -> translate's map plus the steps: the
// segment register, the BAT file and each PTE group searched, in the
// model's order (601: segment, BATs, page table; 604: BATs, segment, page
// table).
static DEF_METHOD(mmu_method_walk) {
    ppc_t *p = (ppc_t *)object_data(self);
    if (!p)
        return val_err("cpu not initialised");
    return debug_mmu_walk(ppc_mmu_xlate, p, (p->msr & PPC_MSR_PR) == 0, argc, argv);
}

// map([start], [end], [supervisor], [fetch], [limit]) -> the mapped runs of
// the current context (the segment registers' VSIDs).
static DEF_METHOD(mmu_method_map) {
    ppc_t *p = (ppc_t *)object_data(self);
    if (!p)
        return val_err("cpu not initialised");
    return debug_mmu_map(ppc_mmu_xlate, p, (p->msr & PPC_MSR_PR) == 0, 1ull << 32, 12, argc, argv);
}

// descriptor(addr, [count], [format]) -> decoded 8-byte page-table entries
// at a physical address (eight make a PTE group).  A valid entry whose VSID
// a segment register currently holds also gets `ea`, the effective page
// address it maps: the page index's low bits come back out of the hash
// that placed the entry in its group.
static DEF_METHOD(mmu_method_descriptor) {
    ppc_t *p = (ppc_t *)object_data(self);
    if (!p)
        return val_err("cpu not initialised");
    uint32_t addr = (uint32_t)argv[0].u & ~7u; // PTEs are 8-byte aligned
    uint32_t count = debug_mmu_desc_count(argc, argv);
    value_t *items = NULL;
    size_t len = 0, cap = 0;
    for (uint32_t i = 0; i < count; i++, addr += 8) {
        uint32_t hi = memory_debug_read_uint32(addr);
        uint32_t lo = memory_debug_read_uint32(addr + 4);
        bool v = (hi >> 31) != 0;
        value_map_builder_t *b = val_map_new();
        debug_mmu_put_hex(b, "addr", addr);
        debug_mmu_put_hex(b, "desc", hi);
        debug_mmu_put_hex(b, "desc_lo", lo);
        val_map_put(b, "type", val_str(v ? "page" : "invalid"));
        if (v) {
            uint32_t vsid = (hi >> 7) & 0x00FFFFFFu;
            bool h = (hi >> 6) & 1u;
            uint32_t api = hi & 0x3Fu;
            debug_mmu_put_hex(b, "vsid", vsid);
            debug_mmu_put_bool(b, "h", h);
            val_map_put(b, "api", val_uint(4, api));
            debug_mmu_put_hex(b, "phys", lo & 0xFFFFF000u);
            debug_mmu_put_bool(b, "r", (lo >> 8) & 1u);
            debug_mmu_put_bool(b, "c", (lo >> 7) & 1u);
            val_map_put(b, "wimg", val_uint(4, (lo >> 3) & 0xFu));
            val_map_put(b, "pp", val_uint(4, lo & 3u));
            // Reverse the hash: the group's address holds the low ten hash
            // bits (complemented for a secondary entry), and hash = VSID ^
            // page index, so the page index is those bits ^ the VSID's low
            // ten, under the API's top six.
            uint32_t hs = (addr >> 6) & 0x3FFu;
            if (h)
                hs = ~hs & 0x3FFu;
            uint32_t page_idx = (api << 10) | ((hs ^ vsid) & 0x3FFu);
            for (int sr = 0; sr < 16; sr++) {
                if (!(p->sr[sr] & 0x80000000u) && (p->sr[sr] & 0x00FFFFFFu) == vsid) {
                    debug_mmu_put_hex(b, "ea", ((uint32_t)sr << 28) | (page_idx << 12));
                    break;
                }
            }
        }
        val_list_push(&items, &len, &cap, val_map_finish(b));
    }
    return val_list(items, len);
}

// Translate one peek address on the data side at the CPU's live MSR[DR] and
// MSR[PR].  With MSR[DR] clear that is the identity (logical = physical),
// except in a 601 T=1 segment, as the hardware sees it.  A miss is an error
// naming the address asked for and the reason.
static bool ppc_peek_translate(ppc_t *p, uint32_t ea, uint32_t *pa, value_t *err) {
    bool ok;
    const char *via = NULL;
    *pa = ppc_mmu_translate_debug_ex(p, ea, true, (p->msr & PPC_MSR_PR) != 0, &ok, &via);
    if (ok)
        return true;
    const char *why = (via && strcmp(via, "segment") == 0) ? "T=1 direct-store segment" : "no page-table entry";
    *err = val_err("peek: no translation for $%08X (%s, MSR[DR]=%d)", ea, why, (p->msr & PPC_MSR_DT) ? 1 : 0);
    return false;
}

// One peek read: "logical" goes through the data-side translation (above),
// "physical" reads the address as is.  Within one 4 KB page one translation
// covers every byte, so the read is made at full width, exactly as
// machine.memory.peek reads that physical address (a device register
// answers at its own width; unbacked space reads as all ones).  A read that
// straddles a page translates byte by byte.
static value_t ppc_peek_read(void *ctx, uint32_t addr, unsigned size, bool physical, uint32_t *out) {
    ppc_t *p = (ppc_t *)ctx;
    value_t err;
    if ((addr & 0xFFFu) <= 0x1000u - size) {
        uint32_t pa = addr;
        if (!physical && !ppc_peek_translate(p, addr, &pa, &err))
            return err;
        *out = size == 1   ? memory_debug_read_uint8(pa)
               : size == 2 ? memory_debug_read_uint16(pa)
                           : memory_debug_read_uint32(pa);
        return val_none();
    }
    uint32_t raw = 0;
    for (uint32_t i = 0; i < size; i++) {
        uint32_t pa = addr + i;
        if (!physical && !ppc_peek_translate(p, addr + i, &pa, &err))
            return err;
        raw = (raw << 8) | memory_debug_read_uint8(pa);
    }
    *out = raw;
    return val_none();
}

// peek(addr, [size], [space]) -> the value, big-endian (debug_mmu_peek).
// (machine.memory.peek on a PowerPC machine is physical; this is the
// logical read a debugger wants.)
static DEF_METHOD(mmu_method_peek) {
    ppc_t *p = (ppc_t *)object_data(self);
    if (!p)
        return val_err("cpu not initialised");
    return debug_mmu_peek(ppc_peek_read, p, argc, argv);
}

// descriptor formats: the one PowerPC page-table entry layout.
static const char *const ppc_desc_formats[] = {"pte", NULL};

static const arg_decl_t mmu_desc_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "physical address of the first entry"},
    {.name = "count",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &debug_mmu_desc_count_default,
     .doc = "how many consecutive entries (8 = one PTE group; at most 256)"},
    {.name = "format",
     .kind = VK_ENUM,
     .enum_values = ppc_desc_formats,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "\"pte\", the one PowerPC entry layout (accepted for the uniform signature)",
     .default_doc = "pte"},
};
static const arg_decl_t mmu_peek_args[DEBUG_MMU_PEEK_NARGS] =
    DEBUG_MMU_PEEK_ARGS("effective (logical) address", "\"logical\" or \"physical\"");

static const member_t ppc_mmu_members[] = {
    {.kind = MK_METHOD,
     .name = "translate",
     .examples = EXAMPLES("machine.cpu.mmu.translate 0x5fff8000"),
     .doc = "Translate an address, side-effect-free (same shape on every MMU kind)",
     .method = {.result_doc = "{phys, valid, via, access}",
                .args = debug_mmu_xlate_args,
                .nargs = DEBUG_MMU_XLATE_NARGS,
                .result = VK_MAP,
                .fn = mmu_method_translate}},
    {.kind = MK_METHOD,
     .name = "walk",
     .examples = EXAMPLES("machine.cpu.mmu.walk 0x5fff8000", "machine.cpu.mmu.walk 0x2000 supervisor=false"),
     .doc = "Translate an address and show every step: segment register, BATs, each PTE group searched",
     .method = {.result_doc = "{phys, valid, via, access, steps: [{step, outcome, ...}]}",
                .args = debug_mmu_xlate_args,
                .nargs = DEBUG_MMU_XLATE_NARGS,
                .result = VK_MAP,
                .fn = mmu_method_walk}},
    {.kind = MK_METHOD,
     .name = "map",
     .examples = EXAMPLES("machine.cpu.mmu.map", "machine.cpu.mmu.map 0 0x10000000 supervisor=false"),
     .doc = "List the mapped address ranges: runs that translate linearly with the same via and access",
     .method = {.result_doc = "[{start, size, phys, via, access}]",
                .args = debug_mmu_map_args,
                .nargs = DEBUG_MMU_MAP_NARGS,
                .result = VK_LIST,
                .fn = mmu_method_map}},
    {.kind = MK_METHOD,
     .name = "descriptor",
     .examples = EXAMPLES("machine.cpu.mmu.descriptor 0x00F00000 8"),
     .doc = "Decode raw page-table entries at a physical address",
     .method = {.result_doc = "[{addr, desc, desc_lo, type, vsid, h, api, phys, r, c, wimg, pp, ea?}]",
                .args = mmu_desc_args,
                .nargs = 3,
                .result = VK_LIST,
                .fn = mmu_method_descriptor}},
    {.kind = MK_METHOD,
     .name = "peek",
     .examples = EXAMPLES("machine.cpu.mmu.peek 0x5fff8000", "machine.cpu.mmu.peek 0x3000 2 physical"),
     .doc = "Read memory, logical (through the translation) or physical; side-effect-free",
     .method = {.args = mmu_peek_args, .nargs = DEBUG_MMU_PEEK_NARGS, .result = VK_UINT, .fn = mmu_method_peek}},
};

static const class_desc_t ppc_mmu_class = {
    .name = "ppc_mmu",
    .doc = "The PowerPC MMU: translate, walk, map, descriptor and peek over the BATs, segments and page table",
    .members = ppc_mmu_members,
    .n_members = sizeof(ppc_mmu_members) / sizeof(ppc_mmu_members[0]),
};

// === machine.cpu.fpu — the FPR file and FPSCR ===============================
// Registered alongside the arithmetic datapath; its existence is
// also what flips the capability probe's `fpu` bit for the PDM machines.

static DEF_GETTER(attr_fpr_get) {
    ppc_t *p = ppc_from(self);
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
    ppc_t *p = ppc_from(self);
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

static const class_desc_t ppc_fpu_class = {
    .name = "ppc_fpu",
    .doc = "The PowerPC floating-point registers and FPSCR",
    .members = ppc_fpu_members,
    .n_members = sizeof(ppc_fpu_members) / sizeof(ppc_fpu_members[0]),
};
