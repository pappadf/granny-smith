// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc_internal.h
// Internal state and shared helpers for the PPC (MPC601 / MPC604 / MPC750)
// core.  Unqualified chapter/table citations refer to Motorola/IBM,
// "PowerPC 601 RISC Microprocessor User's Manual", 1995 (MPC601UM/AD);
// citations marked "604UM" refer to "PowerPC 604 RISC Microprocessor User's
// Manual", 1994 (MPC604UM/AD), "750UM" to "MPC750 RISC Microprocessor
// User's Manual" (MPC750UM/D), and "PEM" to "PowerPC Microprocessor Family:
// The Programming Environments", 32-bit (MPCFPE32B).

#ifndef GS_CPU_PPC_INTERNAL_H
#define GS_CPU_PPC_INTERNAL_H

#include "ppc.h"

#include "machine_profile.h" // CPU_MODEL_PPC601 / CPU_MODEL_PPC604 / CPU_MODEL_PPC750
#include "memory.h"
#include "mmu_trace.h"
#include "ppc_softfp.h" // FPSCR bit masks (leaf header: stdint only)

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// === MSR bits (Table 2-9; big-endian bit n = mask 1<<(31-n)) ===
#define PPC_MSR_EE  0x8000u // external interrupt enable (bit 16)
#define PPC_MSR_PR  0x4000u // privilege level: 1 = user (bit 17)
#define PPC_MSR_FP  0x2000u // floating-point available (bit 18)
#define PPC_MSR_ME  0x1000u // machine check enable (bit 19)
#define PPC_MSR_FE0 0x0800u // FP exception mode 0 (bit 20)
#define PPC_MSR_SE  0x0400u // single-step trace enable (bit 21)
#define PPC_MSR_FE1 0x0100u // FP exception mode 1 (bit 23)
#define PPC_MSR_EP  0x0040u // exception prefix: 1 = $FFFnnnnn (bit 25)
#define PPC_MSR_IT  0x0020u // instruction translation (bit 26)
#define PPC_MSR_DT  0x0010u // data translation (bit 27)
// 604-only MSR bits (604UM Table 4-3).
#define PPC_MSR_POW 0x00040000u // power management enable (bit 13): ppc_check_power_mode
// Little-endian mode (604UM Table 4-3 bits 15/31; PEM §3.2.2).  LE selects
// the address munging below for every data access and instruction fetch;
// ILE is copied into LE on exception entry.  Implemented on the 604 only:
// Apple's NT-era Open Firmware (`little-endian?` true) and the PowerPC NT
// veneer/loaders run the 604 in this mode; the 601 Macs never leave BE.
#define PPC_MSR_ILE 0x00010000u // exception little-endian mode (bit 15)
#define PPC_MSR_LE  0x00000001u // little-endian mode (bit 31)
#define PPC_MSR_BE  0x0200u // branch trace enable (bit 22)
#define PPC_MSR_PM  0x0004u // performance monitor marked mode (bit 29)
#define PPC_MSR_RI  0x0002u // recoverable interrupt (bit 30)
// All MSR bits the 601 implements — mtmsr/rfi writes are masked to this
// (601 has no POW/ILE/BE/RI; those bits read as zero).
#define PPC_MSR_MASK                                                                                                   \
    (PPC_MSR_EE | PPC_MSR_PR | PPC_MSR_FP | PPC_MSR_ME | PPC_MSR_FE0 | PPC_MSR_SE | PPC_MSR_FE1 | PPC_MSR_EP |         \
     PPC_MSR_IT | PPC_MSR_DT)
// The 604 adds POW/BE/PM/RI and the little-endian pair ILE/LE (604UM Table 4-3).
#define PPC_MSR_MASK_604 (PPC_MSR_MASK | PPC_MSR_POW | PPC_MSR_BE | PPC_MSR_PM | PPC_MSR_RI | PPC_MSR_ILE | PPC_MSR_LE)

// === XER bits ===
#define PPC_XER_SO      0x80000000u
#define PPC_XER_OV      0x40000000u
#define PPC_XER_CA      0x20000000u
#define PPC_XER_BYTES   0x0000007Fu // string byte count, XER[25-31]
#define PPC_XER_CMPBYTE 0x0000FF00u // lscbx compare byte, XER[16-23]
// The XER bits the 601 implements: its reserved bits (3-15, 24) read as zero
// (MPC601UM 2.2.5.2).  The 604 leaves them implementation-defined (PEM), so
// it keeps what was written.
#define PPC_XER_MASK_601 (PPC_XER_SO | PPC_XER_OV | PPC_XER_CA | PPC_XER_CMPBYTE | PPC_XER_BYTES)

// === Exception vector offsets (Table 5-2) ===
#define PPC_VEC_RESET     0x00100u
#define PPC_VEC_MCHECK    0x00200u
#define PPC_VEC_DSI       0x00300u // data access
#define PPC_VEC_ISI       0x00400u // instruction access
#define PPC_VEC_EXTERNAL  0x00500u
#define PPC_VEC_ALIGNMENT 0x00600u
#define PPC_VEC_PROGRAM   0x00700u
#define PPC_VEC_FPUNAVAIL 0x00800u
#define PPC_VEC_DEC       0x00900u
#define PPC_VEC_IOERROR   0x00A00u // 601-only I/O controller interface error
#define PPC_VEC_SYSCALL   0x00C00u
#define PPC_VEC_TRACE     0x02000u // 601 run-mode/trace (not $00D00)
// 604-only vectors (604UM Table 4-2).  Trace (MSR[SE]/[BE]) is delivered by
// the generic step on every model (ppc_trace_check); the instruction and
// data address breakpoints (IABR, DABR) are stored only.  $00F00 never
// fires: the performance monitor SPRs are read-zero/write-ignore stubs.
#define PPC_VEC_TRACE604 0x00D00u
#define PPC_VEC_PERFMON  0x00F00u

// SRR1 exception-specific bits for the program exception (Table 5-16)
#define PPC_SRR1_PROG_FPENABLED 0x00100000u // bit 11
#define PPC_SRR1_PROG_ILLEGAL   0x00080000u // bit 12
#define PPC_SRR1_PROG_PRIV      0x00040000u // bit 13
#define PPC_SRR1_PROG_TRAP      0x00020000u // bit 14
#define PPC_SRR1_PROG_NEXT      0x00010000u // bit 15: SRR0 holds a subsequent instruction

// DSISR bits for the data access exception (Table 5-10; 604UM Table 4-2 DSI row)
#define PPC_DSISR_DIRECT   0x80000000u // bit 0: direct-store error (604 — no XIO device answers)
#define PPC_DSISR_NOTFOUND 0x40000000u // bit 1: no HTEG/BAT translation
#define PPC_DSISR_PROT     0x08000000u // bit 4: protection violation
#define PPC_DSISR_ATOMIC   0x04000000u // bit 5: lwarx/stwcx./eciwx/ecowx to a direct-store segment
#define PPC_DSISR_STORE    0x02000000u // bit 6: access was a store

// === Instruction state ===

// The one-page instruction-fetch window, refilled by ppc_fetch_fill and
// checked inline in the sprint loop.  host_adjust = host_base - lo, so
// LOAD_BE32(host_adjust + pc) fetches directly.  span == 0 = invalid.
typedef struct ppc_fetch_window {
    uint32_t lo, span;
    uintptr_t host_adjust;
    struct pd_block *blk; // the predecoded block of the window's page (NULL: not looked up / none)
    uint32_t le_xor; // 4 while MSR[LE] is set (fetch munges like a word load), else 0; refreshed by every refill
    struct ppc_ftlb_entry *fe; // the fetch-TLB entry the window came from (NULL: real mode, a device window)
} ppc_fetch_window_t;

// The fetch TLB behind the window: direct-mapped, logical page and
// privilege to host page, for MSR[IT] set.  Each entry also remembers the
// predecoded block last found for its page, so a page transition to a page
// seen before needs neither ppc_fetch_fill nor a pool lookup (the block is
// re-validated with predecode_block_ok before use).  Invalidated by
// ppc_mmu_flush_fetch and, per congruence class, by tlbie.
#define PPC_FTLB_SIZE 256
typedef struct ppc_ftlb_entry {
    uint32_t tag; // (pc & 0xFFFFF000) | user<<1 | valid
    uintptr_t host_adjust; // host_base - page_base
    struct pd_block *blk; // the predecoded block last found for this page (NULL: none yet)
} ppc_ftlb_entry_t;

// How a core is wired into its machine: what it was built with and what
// drives it.  None of it is processor state -- a reset line does not
// unbind a CPU from its oscillator, its object nodes or its interrupt
// controller -- so ppc_reset leaves it alone and the checkpoint stream
// carries only ext_irq (ppc_checkpoint).
typedef struct ppc_wiring {
    int cpu_model; // CPU_MODEL_PPC601 / CPU_MODEL_PPC604 / CPU_MODEL_PPC750 (the model discriminator)
    // Identity the machine profile chose (ppc_set_identity): PVR and the
    // 750's HID1 PLL_CFG image -- pins and mask ROM, so they survive a hard
    // reset.  Zero = the model's default.
    uint32_t reset_pvr, reset_hid1;
    // The time binding (ppc_bind_time): ticks = cycles * tick_mul / tick_div,
    // the reduced tick_hz/freq_hz rational (601: the 7.8336 MHz RTC input;
    // 604: the timebase rate, bus/4); tick_mul == 0 means unbound (unit
    // tests: static SPRs).
    //
    // That it survives a reset mattered the moment anything asserted the
    // line: Cuda's RESET SYSTEM on the Apple Network Server (its firmware
    // resets itself mid-install) zeroed the binding while it was reset
    // state, ppc_ticks_now stopped advancing, the timebase froze, and the
    // first firmware delay loop after the reset spun forever.
    uint32_t tick_mul, tick_div;
    // Level of the external-interrupt line, driven by the board's interrupt
    // controller on its transitions only (ppc_set_ext_irq): a CPU reset must
    // not drop a level the controller still holds.  Saved with the core.
    uint32_t ext_irq;
    struct object *cpu_object; // machine.cpu node
    struct object *fpu_object; // machine.cpu.fpu
    struct object *mmu_object; // machine.cpu.mmu
    struct scheduler *scheduler; // time source (ppc_bind_time; NULL in tests)
    sched_event_t ev_dec; // its event types (scheduler handles)
} ppc_wiring_t;

// The cycles->ticks division ppc_ticks_now carries forward between reads.
typedef struct ppc_tick_cache {
    uint64_t cycles, q;
    uint32_t r, div;
} ppc_tick_cache_t;

// One PowerPC core (601, 604, 750) in three parts:
//   - the processor state, first: architected registers and execution
//     state, plain data -- checkpointed whole (the prefix up to `wire`,
//     CHECKPOINT_PREFIX in ppc.c) and zeroed whole by a hard reset;
//   - the wiring (ppc_wiring_t);
//   - the derived state: the MMU's and the fetch path's caches, the tick
//     cache.  Per instance, never saved (they embed host pointers), and
//     rebuilt lazily after an invalidation or a restore.
struct ppc {
    // --- user register file ---
    uint32_t gpr[32];
    uint32_t pc; // address of the NEXT instruction to fetch
    uint32_t cr; // condition register (8 fields)
    uint32_t xer;
    uint32_t lr, ctr;
    uint32_t mq; // POWER MQ register (SPR 0)
    uint64_t fpr[32]; // raw IEEE-double bit patterns
    uint32_t fpscr;

    // --- supervisor register file ---
    uint32_t msr;
    uint32_t srr0, srr1;
    uint32_t sprg[4];
    uint32_t dsisr, dar;
    uint32_t dec; // decrementer value at its rebase instant (ppc_dec_now derives the live count)
    uint32_t sdr1;
    uint32_t ear;
    uint32_t pvr; // processor version, read-only (the model default, or the profile's part)
    uint32_t hid0, hid1, iabr, dabr, pir; // HID group: store-and-readback (hid1: 601 R/W, 750 read-only PLL_CFG)
    // 750-only implementation registers (750UM Tables 2-48/2-49).  L2CR is
    // stored as written except L2IP (bit 31), which is derived from
    // l2_inval_end below.  THRM1-3 and ICTC are stored; TIN/TIV are derived
    // on read (ppc_thrm_read).  The performance monitor is store-and-readback
    // (pmc[] never counts).
    uint32_t l2cr, ictc;
    uint32_t thrm[3];
    uint32_t mmcr[2], pmc[4], sia;
    // 601: RTC pair (read SPR 4/5, write SPR 20/21).  604: TBU/TBL — the
    // timebase halves at their rebase instant (read via mftb, write SPR
    // 285/284); same rebase discipline, different tick semantics.
    uint32_t rtcu, rtcl;
    uint32_t batu[4],
        batl[4]; // 601: 4 unified BAT pairs, 601 format.  604: the IBATs (SPR 528-535), architected format
    uint32_t dbatu[4], dbatl[4]; // 604 only: the DBATs (SPR 536-543), architected format
    // The fetch side's view of batu/batl: the values as of the last
    // context-synchronizing instruction.  Instruction fetch runs ahead of
    // the mtspr that changes a BAT, so a half-written pair must not
    // relocate the code that is writing it (ppc_context_sync).
    uint32_t ibatu_cs[4], ibatl_cs[4];
    uint32_t sr[16]; // segment registers
    // Which segments have T=1 (bit n = sr[n] bit 0) — 601 data accesses
    // consult the segment's T bit even with MSR[DT]=0 (601UM §6.5.2),
    // and this mask keeps that check off the translation-off fast path.
    // Derived from sr[]; maintained by ppc_set_sr/ppc_recompute_sr_t_mask.
    // Always zero on the 604: with MSR[DR]=0 it runs in real addressing
    // mode with no segment consult at all (PEM §7.2).
    uint32_t sr_t_mask;

    // --- execution state ---
    uint32_t instruction_pc; // address of the instruction being executed
    uint32_t fold; // 601 branch-folding classification for the sprint loop
    uint32_t reserve; // lwarx reservation held
    uint32_t reserve_addr; // lwarx effective address (state only; stwcx. does not compare it)
    // 750 L2 global invalidate (750UM §9.1.5): scheduler cycle at which
    // L2IP drops back to 0 after L2I was set with L2E clear.  With no time
    // binding, l2_inval_reads counts the L2IP=1 reads still owed instead.
    uint64_t l2_inval_end;
    uint32_t l2_inval_reads;
    uint32_t dec_pending; // latched decrementer exception request
    // Nap/doze: MSR[POW] (with a HID0 mode on the 750) stops instruction
    // fetch until an interrupt -- Mac OS 9's idle loop does exactly this.
    // The scheduler's is_stopped path then sleeps emulated time to the next
    // event instead of running the idle loop, as the 68K core does for
    // STOP.  Any exception entry clears it.
    // PPC_CHECKSTOP: a machine check with MSR[ME] clear stopped the core
    // for good; only a reset (which zeroes the field) restarts it.
    uint32_t dozing;
    // A power-on's reset not yet taken: set by power_on and taken when the
    // core next runs (ppc_reset, which clears it), after the board's /RESET
    // net.  Saved, so a checkpoint taken before the first instruction
    // resumes the same way.
    uint32_t reset_pending;
    // The data-cache lines dcbz allocated over device pages (memory.h,
    // mem_lines_t; g_mem_lines points here while any is held).  In the
    // struct so a checkpoint carries them.
    mem_lines_t dlines;

    // --- time derivation (exact-rational RTC/TB/DEC) ---
    // ticks = cycles * wire.tick_mul / wire.tick_div.  rtcu/rtcl/dec above
    // hold the values AT their rebase instant.  Per tick, the 601's RTCL
    // advances 128 ns-units and DEC drops 128 units; the 604's TB advances
    // 1 and DEC drops 1.
    uint64_t rtc_base_ticks; // tick count when rtcu/rtcl (601 RTC / 604 TB) were written
    uint64_t dec_base_ticks; // tick count when dec was written

    // === The wiring (the first byte past the processor state) ===
    ppc_wiring_t wire;

    // === Derived state, per instance ===
    // The one-page fetch window while the core is not the running one: the
    // running core's is g_ppc_fetch (ppc_fetch_window_of, ppc_fetch_activate)
    ppc_fetch_window_t fetch;
    ppc_ftlb_entry_t ftlb[PPC_FTLB_SIZE]; // the fetch TLB behind it
    // The address the last rfi returned to.  An interrupt lands on any word
    // of hot code and its return is not an entry worth a block leader: the
    // translation tier does not count it (ppc_jit_enter).  Odd: none yet.
    uint32_t rfi_pc;
    // Bumped when the physical decode changes (ppc_hook_decode_changed): the
    // real-mode translations, which are identity-mapped onto host pages, are
    // dropped at the translation tier's next entry.  A counter of its own,
    // because moving the memory map's generation would empty the predecode
    // pool too.
    uint32_t decode_gen;
    ppc_tick_cache_t tick_cache; // ppc_ticks_now's carried division
    // The supervisor-translated SoA arrays (ppc_mmu.c): LOGICAL fills for
    // data accesses with MSR[PR]=0 and MSR[DT]=1 -- a kernel that runs with
    // translation on (Mac OS X, Linux, the BSDs, AIX) -- kept like the user
    // arrays' fills.  NULL until the first such access allocates them.
    uintptr_t *sv_read, *sv_write;
    // Per logical page, the write entry the last user SoA fill would have
    // planted had the page not been a code page (0: the fill left it
    // read-only).  It describes the current mapping only while it equals the
    // page's g_mem_active.user_read entry: every fill sets both, every invalidation of a
    // fill zeroes both.  The translation tier completes a store into a code
    // page through it (ppc_jit_code_store).  NULL where there is no tier.
    uintptr_t *user_wok;
    struct ppc_mmu_cache *mmu_cache; // the translation TLB and the fill trackers (ppc_mmu.c)
};

// Instruction-field accessors, shared with the dependency-free disassembler.
#include "ppc_fields.h"

// (rA|0): a zero RA field reads as the value 0, not r0 (EA computation rule)
static inline uint32_t ppc_ra0(ppc_t *p, uint32_t iw) {
    uint32_t a = PPC_RA(iw);
    return a ? p->gpr[a] : 0;
}

// ppc_t.dozing's checkstop value (any nonzero value stops the core).
#define PPC_CHECKSTOP 2u

// A deliverable interrupt: an input pending (external or decrementer) and
// MSR[EE] set.  The boundary test every tier makes before
// ppc_poll_interrupt.
static inline bool ppc_irq_deliverable(const ppc_t *p) {
    return (p->wire.ext_irq | p->dec_pending) && (p->msr & PPC_MSR_EE);
}

// Model discrimination (the cpu.c 68000/030/040 pattern).  ppc_is_604 is
// the OEA-class test — "a 604 or anything built on its programming model":
// true for the 604 and the 750, whose MMU, timebase/DEC, exception vectors,
// split BATs, FP group and holdover rejection are the 604's (750UM §1.1,
// §2.3).  The 750's own deltas key on ppc_is_750.
static inline bool ppc_is_604(const ppc_t *p) {
    return p->wire.cpu_model != CPU_MODEL_PPC601;
}

// The MPC750: L2CR/ICTC/THRM, read-only HID1, its own performance-monitor
// map (no SDA, user mirrors), no PIR (750UM Table 2-49).
void ppc_check_power_mode(ppc_t *p);

static inline bool ppc_is_750(const ppc_t *p) {
    return p->wire.cpu_model == CPU_MODEL_PPC750;
}

// MSR bits the active model implements (mtmsr/rfi/pokes mask to this).
static inline uint32_t ppc_msr_mask(const ppc_t *p) {
    return ppc_is_604(p) ? PPC_MSR_MASK_604 : PPC_MSR_MASK;
}

// FPSCR bits no "move to FPSCR" instruction may write on the active model.
// Always FEX and VX (derived summaries — MPCFPE32B Table 2-1: "cannot alter
// explicitly"), plus VXSOFT and VXSQRT on the 601, which 601UM Table 2-1
// marks "Not implemented in the 601" (bits 21 and 22).
//
// Not implemented means the bits do not exist, not merely that hardware
// never raises them: VXSOFT can ONLY ever be set by software — MPCFPE32B
// bit 21, "can be altered only by the mcrfs, mtfsfi, mtfsf, mtfsb0, or
// mtfsb1 instructions" — so if the 601 held the storage the bit would be
// fully functional and there would be nothing to call unimplemented.  The
// same row style marks VXSQRT, whose purpose is likewise to let software
// simulate the fsqrt/frsqrte the 601 does not have (601UM Table 5-17).
//
// Consequence for mtfsb1: writing an unimplemented bit is a no-op, so it
// causes no 0->1 transition and therefore does NOT set FX.  The 604 keeps
// both bits — the 604UM has no FPSCR table of its own and defers to the
// architecture, where bits 21 and 22 are ordinary sticky bits.
//
// The same argument covers two more bits.  Bit 20 is reserved on every
// model (MPCFPE32B Table 2-4; 601UM Table 2-1), so no model stores it.
// Bit 29 is "Reserved" on the 601 (601UM Table 2-1) but is NI, the
// non-IEEE mode bit, on the 604 and 750 (604UM/750UM "non-IEEE mode"), so
// only the 601 drops it.
static inline uint32_t ppc_fpscr_nowrite(const ppc_t *p) {
    return PPC_FPSCR_UNWRITABLE | PPC_FPSCR_RSVD20 |
           (ppc_is_604(p) ? 0u : (PPC_FPSCR_VXSOFT | PPC_FPSCR_VXSQRT | PPC_FPSCR_NI));
}

// MSR bits an exception entry preserves: ME and EP on both models, plus PM
// and ILE on the 604 (unlisted in the 604UM per-exception MSR rows —
// unaltered; LE itself is REPLACED by a copy of ILE, see ppc_exception).
static inline uint32_t ppc_msr_exception_keep(const ppc_t *p) {
    return PPC_MSR_ME | PPC_MSR_EP | (ppc_is_604(p) ? (PPC_MSR_PM | PPC_MSR_ILE) : 0u);
}

// === Little-endian mode (PEM §3.2.2 "PowerPC Byte Ordering"; 604UM §4.5.6) ===
//
// A 60x in LE mode does not reorder bytes: it MUNGES the low three bits of
// every effective address — XOR 7 for a byte, 6 for a halfword, 4 for a
// word, nothing for an aligned doubleword — and instruction fetch munges
// like a word load.  Memory therefore holds the LE program's image with
// every doubleword byte-reversed (code: the two words of each doubleword
// swapped).  That is exactly the in-place transformation Apple's NT-era
// Open Firmware performs on its own dictionary before flipping MSR[LE],
// and the layout the PE veneer/SETUPLDR expect.  A misaligned access, or
// any multiple/string instruction, takes the alignment exception in LE
// mode (604UM §4.5.6).  `ea` stays architected (unmunged) everywhere the
// instruction writes it back or reports it; only the address handed to
// memory is munged.
static inline uint32_t ppc_le_ea(const ppc_t *p, uint32_t ea, uint32_t size) {
    // (8 - size) & 7 is 7/6/4/0 for size 1/2/4/8; the mask is all-ones in LE mode.
    return ea ^ ((0u - (p->msr & PPC_MSR_LE)) & (8u - size) & 7u);
}

// True when iw is a floating-point load/store (601: alignment exception in
// a non-memory-forced T=1 segment, 601UM §5.4.10; 604: the word-alignment
// requirement, 604UM §4.5.6).
static inline bool ppc_iw_is_fp_ls(uint32_t iw) {
    uint32_t op = PPC_OPCD(iw);
    if (op >= 48 && op <= 55)
        return true;
    if (op != 31)
        return false;
    uint32_t xo = PPC_XO10(iw);
    return xo == 535 || xo == 567 || xo == 599 || xo == 631 || xo == 663 || xo == 695 || xo == 727 || xo == 759 ||
           xo == 983; // stfiwx included (604-only encoding)
}

// MASK(MB,ME): 1-bits from BE bit MB through BE bit ME, wrapping when
// MB > ME (601UM §10, rotate instructions).
static inline uint32_t ppc_mask(uint32_t mb, uint32_t me) {
    uint32_t m_begin = 0xFFFFFFFFu >> mb; // bits mb..31 set
    uint32_t m_end = (uint32_t)(0xFFFFFFFFu << (31 - me)); // bits 0..me set
    return (mb <= me) ? (m_begin & m_end) : (m_begin | m_end);
}

static inline uint32_t ppc_rotl(uint32_t v, uint32_t n) {
    n &= 31;
    return n ? ((v << n) | (v >> (32 - n))) : v;
}

// CR0 record form: LT/GT/EQ from the signed result, SO from XER[SO]
static inline void ppc_record_cr0(ppc_t *p, uint32_t result) {
    uint32_t f = ((int32_t)result < 0) ? 8u : (result == 0 ? 2u : 4u);
    if (p->xer & PPC_XER_SO)
        f |= 1u;
    p->cr = (p->cr & 0x0FFFFFFFu) | (f << 28);
}

// Set/clear XER[OV], keeping SO sticky on set
static inline void ppc_set_ov(ppc_t *p, int ov) {
    if (ov)
        p->xer |= PPC_XER_OV | PPC_XER_SO;
    else
        p->xer &= ~PPC_XER_OV;
}

static inline void ppc_set_ca(ppc_t *p, int ca) {
    if (ca)
        p->xer |= PPC_XER_CA;
    else
        p->xer &= ~PPC_XER_CA;
}

// === MMU front end (ppc_mmu.c, 601UM Ch. 6) =================================

// The running core's fetch window, checked inline in the sprint loops, and
// the core it is.  Each core keeps its window in ppc_t.fetch; the one that
// runs works on this alias of it, as the memory system works on the active
// SoA maps (g_mem_active.active_read), because the sprint loops pay for a window
// behind `p` (the predecoded loop's register allocation: 2.7-3.9 % more
// host instructions per guest instruction on the 604 and 750 bench rows).
// ppc_run plants it (ppc_fetch_activate); the fetch paths -- the loops,
// ppc_fetch_window_hit, ppc_fetch_fill -- run only on the planted core.
extern ppc_fetch_window_t g_ppc_fetch;
extern ppc_t *g_ppc_fetch_cpu;
// Make p the running core: its window into g_ppc_fetch, the previous
// core's back into its ppc_t (ppc_mmu.c)
void ppc_fetch_activate(ppc_t *p);
// A core's window, wherever it is
static inline ppc_fetch_window_t *ppc_fetch_window_of(ppc_t *p) {
    return p == g_ppc_fetch_cpu ? &g_ppc_fetch : &p->fetch;
}

// Refill the running core's window from a fetch-TLB hit, inline: the
// common page transition.  False on a miss (or with MSR[IT] clear):
// ppc_fetch_fill then translates and fills.
static inline bool ppc_fetch_window_hit(ppc_t *p, uint32_t msr, uint32_t pc) {
    if (!(msr & PPC_MSR_IT))
        return false;
    uint32_t page = pc & ~(uint32_t)MEM_PAGE_MASK;
    ppc_ftlb_entry_t *fe = &p->ftlb[(pc >> MEM_PAGE_SHIFT) & (PPC_FTLB_SIZE - 1)];
    if (fe->tag != (page | ((msr & PPC_MSR_PR) ? 2u : 0u) | 1u))
        return false;
    g_ppc_fetch.lo = page;
    g_ppc_fetch.span = MEM_PAGE_SIZE;
    g_ppc_fetch.host_adjust = fe->host_adjust;
    g_ppc_fetch.le_xor = (msr & PPC_MSR_LE) ? 4u : 0u;
    g_ppc_fetch.blk = fe->blk;
    g_ppc_fetch.fe = fe;
    return true;
}

// An MSR write drops only the one-page window: it carries no privilege or
// translation mode.  The fetch TLB's tag holds MSR[PR] and it is used only
// with MSR[IT] set, and nothing else in the MSR changes an instruction
// translation, so its entries stay valid.  (Wiping it on every exception
// and rfi cost the 68K emulator a full translation on 15 % of its page
// transitions.)
static inline void ppc_mmu_flush_fetch_window(ppc_t *p) {
    ppc_fetch_window_t *w = ppc_fetch_window_of(p);
    w->span = 0;
    w->blk = NULL;
    w->fe = NULL;
}

// Refill the running core's fetch window for pc (and return the word there
// via *iw).  Returns false when the fetch raised ISI.
bool ppc_fetch_fill(ppc_t *p, uint32_t pc, uint32_t *iw);

// Full data translation (slow half of ppc_dxlate below).  On return
// false, *addr holds the address to access: the EA itself when the user
// SoA maps now cover it (logical fast path), else the physical address.
// True = exception raised (DSI / I/O-controller error) — abandon.
bool ppc_dxlate_slow(ppc_t *p, uint32_t iw, uint32_t *addr, bool store);

// dcbz's translated form: W/I alignment rule, T=1 no-op case.
// Returns 0 = proceed (zero at *addr), 1 = exception raised, 2 = no-op.
int ppc_dxlate_dcbz(ppc_t *p, uint32_t iw, uint32_t *addr);
// dcbst, dcbf, icbi (as loads) and dcbi (as a store): translate and check
// protection, raising the DSI a load or store would.  True = DSI raised.
bool ppc_dxlate_cacheop(ppc_t *p, uint32_t ea, bool store);
// The same decision for the translation tier, without side effects: the
// block's host address when it is plain zeroing, else NULL (ppc_mmu.c).
uint8_t *ppc_dcbz_host(ppc_t *p, uint32_t ea);

// Rebuild sr_t_mask from sr[] (reset, checkpoint restore, shell pokes).
void ppc_recompute_sr_t_mask(ppc_t *p);

// Invalidation entry points.  invalidate_all: address-space change (SR/
// BAT/SDR1 value change, bank remap, checkpoint restore).  tlbie:
// congruence-class invalidation.  flush_fetch: the fetch window and the
// fetch TLB (BAT change at a context synchronization, logpoints).
void ppc_mmu_invalidate_all(ppc_t *p);
void ppc_mmu_tlbie(ppc_t *p, uint32_t ea);
void ppc_mmu_flush_fetch(ppc_t *p);
void ppc_mmu_logpoints_changed(ppc_t *p); // memory-logpoint shape changed: drop xtlb + fetch caches
void ppc_mmu_caches_unknown(ppc_t *p); // the memory map was selected: the fill tracker and caches start over

// Segment-register write with change-triggered invalidation (the
// nanokernel reloads identical SR values wholesale on space touches).
void ppc_set_sr(ppc_t *p, uint32_t n, uint32_t v);

// Publish pending BAT writes to the fetch side.  Called from every
// context-synchronizing event (isync, rfi, mtmsr, exception entry, reset)
// — see the ibatu_cs comment in ppc_t.  A checkpoint restore keeps the
// saved fetch-side view instead (ppc_load).
void ppc_context_sync(ppc_t *p);

// Side-effect-free translation for the debug surfaces (no R/C update, no
// SoA fill, no exception).  data=true follows MSR[DT], else MSR[IT].
uint32_t ppc_mmu_translate_debug(ppc_t *p, uint32_t ea, bool data, bool *ok);
// The same with the privilege explicit (user = MSR[PR]) and, in *via (may be
// NULL), how it resolved: "identity", "bat", "segment" or "page".
uint32_t ppc_mmu_translate_debug_ex(ppc_t *p, uint32_t ea, bool data, bool user, bool *ok, const char **via);

// The debugger's translation for machine.cpu.mmu.translate / walk / map
// (mmu_trace.h): the answer, the protection the key sees, and, with a trace,
// each segment register, BAT file and PTE group consulted.
void ppc_mmu_debug_translate(ppc_t *p, uint32_t ea, bool data, bool user, mmu_xlate_t *x, mmu_trace_t *trace);

// The 68k world's view (user data context, translation forced on) for
// debug.mac — stable across supervisor/user stop contexts.
uint32_t ppc_mmu_translate_mac(ppc_t *p, uint32_t ea, bool *ok);

// A user store served from the translation TLB (ppc_mmu.c): the host bytes
// a user store to ea reaches without a walk, or NULL (ppc_t.user_wok's
// companion for the translation tier).
uint8_t *ppc_mmu_user_store_host(ppc_t *p, uint32_t ea);

// The MMU's per-instance caches (ppc_t.mmu_cache): made with the core,
// freed with it (with the supervisor-translated arrays and user_wok).
bool ppc_mmu_create(ppc_t *p);
void ppc_mmu_destroy(ppc_t *p);

// Keep the SoA fast-path maps in sync with the (MSR[PR], MSR[DT]) pair — the
// one global obligation of a main CPU.  Called on every MSR write, exception
// entry, and rfi.  The user arrays hold the MMU's LOGICAL fills for
// translated user-mode data, the supervisor-translated arrays the same for
// translated supervisor data; real mode runs on the machine's eager
// physical identity view in the supervisor arrays.  (Accesses the logical
// arrays cannot serve rewrite their address to physical in ppc_dxlate_slow
// before touching memory.)
static inline void ppc_update_active_maps(ppc_t *p) {
    ppc_mmu_flush_fetch_window(p);
    uint32_t m = p->msr & (PPC_MSR_PR | PPC_MSR_DT);
    if (m == (PPC_MSR_PR | PPC_MSR_DT)) {
        g_mem_active.active_read = g_mem_active.user_read;
        g_mem_active.active_write = g_mem_active.user_write;
    } else if (m == PPC_MSR_DT && p->sv_read) {
        g_mem_active.active_read = p->sv_read;
        g_mem_active.active_write = p->sv_write;
    } else {
        g_mem_active.active_read = g_mem_active.supervisor_read;
        g_mem_active.active_write = g_mem_active.supervisor_write;
    }
}

// Data-access translation gate, called with *addr = EA before any
// register writeback (a faulting access must leave the instruction
// abandoned with no side effects — the update forms depend on this).
// Fast paths: with translation off, only T=1 segments need the slow
// half (601UM §6.5.2 — SR[T] is consulted independent of MSR[DT]); with
// translation on the active maps hold logical fills (user, or supervisor
// once its arrays exist), so a covered page needs no address rewrite.
static inline bool ppc_dxlate(ppc_t *p, uint32_t iw, uint32_t *addr, bool store) {
    if (!(p->msr & PPC_MSR_DT)) {
        if (__builtin_expect(!(p->sr_t_mask & (1u << (*addr >> 28))), 1))
            return false;
        return ppc_dxlate_slow(p, iw, addr, store);
    }
    if (g_mem_active.active_read != g_mem_active.supervisor_read) { // logical maps (never the physical view)
        uintptr_t e = (store ? g_mem_active.active_write : g_mem_active.active_read)[*addr >> MEM_PAGE_SHIFT];
        if (__builtin_expect(e != 0, 1))
            return false;
    }
    return ppc_dxlate_slow(p, iw, addr, store);
}

// Live RTC/TB/DEC derivation.  With no time binding these return the stored SPR
// values unchanged.  The RTC pair is 601 semantics; the TB functions are 604
// semantics over the same rtcu/rtcl storage.
uint64_t ppc_ticks_now(ppc_t *p);
uint32_t ppc_rtcu_now(ppc_t *p);
uint32_t ppc_rtcl_now(ppc_t *p);
uint64_t ppc_tb_now(ppc_t *p); // 604: TBU||TBL as one 64-bit counter
uint32_t ppc_dec_now(ppc_t *p);
void ppc_dec_arm(ppc_t *p); // (re)schedule the DEC sign-transition event

// === Shared entry points (ppc.c) ===

// Raise an exception: SRR0 = resume_pc, SRR1 = srr1_hi | MSR[16-31], MSR
// mutated per the per-exception Register Settings tables (EE/PR/FP/FE0/SE/
// FE1/IT/DT cleared; ME and EP kept), PC vectored via MSR[EP].
void ppc_exception(ppc_t *p, uint32_t vector, uint32_t srr1_hi, uint32_t resume_pc);

// The trace exception after an instruction that started with MSR[SE] or
// MSR[BE] set (`traced`: those bits of the MSR it ran under); ppc.c.  Only
// the generic step calls it: the predecoded loop runs traced code there,
// and the translation tier declines it.
void ppc_trace_check(ppc_t *p, uint32_t iw, uint32_t traced);

// DSISR image for an alignment exception (601UM Table 5-13): opcode fields
// repacked so the handler can emulate the access without re-reading the
// instruction.  X-form (opcode 31) and D-form encode differently.
static inline uint32_t ppc_align_dsisr(uint32_t iw) {
    uint32_t dsisr = 0;
    if (PPC_OPCD(iw) == 31) {
        dsisr |= ((iw >> 2) & 1u) << 16 | ((iw >> 1) & 1u) << 15; // DSISR[15-16] = instr bits 29-30
        dsisr |= ((iw >> 6) & 1u) << 14; // DSISR[17] = instr bit 25
        dsisr |= ((iw >> 7) & 0xFu) << 10; // DSISR[18-21] = instr bits 21-24
    } else {
        dsisr |= ((iw >> 26) & 1u) << 14; // DSISR[17] = instr bit 5
        dsisr |= ((iw >> 27) & 0xFu) << 10; // DSISR[18-21] = instr bits 1-4
    }
    dsisr |= ((iw >> 21) & 0x1Fu) << 5; // DSISR[22-26] = source/destination
    dsisr |= (iw >> 16) & 0x1Fu; // DSISR[27-31] = rA
    return dsisr;
}

// Raise the alignment exception for the access described by iw/ea.
static inline void ppc_align_exception(ppc_t *p, uint32_t iw, uint32_t ea) {
    p->dar = ea;
    p->dsisr = ppc_align_dsisr(iw);
    ppc_exception(p, PPC_VEC_ALIGNMENT, 0, p->instruction_pc);
}

// mfspr/mtspr dispatch (601 SPR map incl. the RTC read/write asymmetry).
// Returns false if the SPR access raised an exception (privileged from user
// mode); a no-op for unimplemented SPR numbers per the 601UM mfspr/mtspr
// pages ("treated as a no-op").
bool ppc_mfspr(ppc_t *p, uint32_t iw);
bool ppc_mtspr(ppc_t *p, uint32_t iw);

// Exception-raise guards shared by the OP_ table (ppc_ops.h).  Each returns
// true when the fault was taken (the instruction body must abandon).
static inline bool ppc_priv_check(ppc_t *p) {
    if (p->msr & PPC_MSR_PR) {
        ppc_exception(p, PPC_VEC_PROGRAM, PPC_SRR1_PROG_PRIV, p->instruction_pc);
        return true;
    }
    return false;
}

// FP-availability gate for every FP opcode (601UM §5.4.8).
static inline bool ppc_fp_check(ppc_t *p) {
    if (!(p->msr & PPC_MSR_FP)) {
        ppc_exception(p, PPC_VEC_FPUNAVAIL, 0, p->instruction_pc);
        return true;
    }
    return false;
}

// An mtmsr or rfi that enables FP exceptions (MSR[FE0|FE1] from 00) while
// FPSCR[FEX] is already set takes the FP-enabled program exception at once,
// SRR0 at the instruction that would have run next, not the one that wrote
// the MSR (PEM §6.4.7, Program Exception register settings, SRR0 row; the
// exception ranks with rfi/mtmsr's own, after privileged instruction, in
// the PEM's priority table).  All four cores take it:
//  - 601: Figure 5-1 lists "Precise Mode FP Enabled" (footnote 2) under
//    "rfi or mtmsr", and §5.4.7 states the condition as the level
//    (MSR[FE0] | MSR[FE1]) & FPSCR[FEX].  §5.4.7 also says every FP-enabled
//    program exception on the 601 clears SRR1[15].
//  - 603e, 604, 750: the program exception is the OEA's (604UM/750UM
//    §4.5.7), whose SRR1[15] is set when SRR0 holds a subsequent
//    instruction, as it does here.  Their imprecise modes are either
//    treated as precise (603e, 750, the 604's recoverable mode) or allow
//    the exception to be taken late, never not at all, so taking it now is
//    exact for every setting.
// Called by mtmsr and rfi after the MSR update, with p->pc at the next
// instruction.
static inline void ppc_fe_enable_check(ppc_t *p, uint32_t old_msr) {
    const uint32_t fe = PPC_MSR_FE0 | PPC_MSR_FE1;
    if ((p->fpscr & PPC_FPSCR_FEX) && (p->msr & fe) && !(old_msr & fe))
        ppc_exception(p, PPC_VEC_PROGRAM, PPC_SRR1_PROG_FPENABLED | (ppc_is_604(p) ? PPC_SRR1_PROG_NEXT : 0u), p->pc);
}

// Scalar access gate shared by the CHKA_LD/CHKA_ST macros (ppc_run.c):
// per-model alignment rules plus translation.  Returns PPC_GATE_EXCEPTION
// when an exception was raised (abandon), 0 to proceed with a normal access at
// *addr, +1 when the access was completed byte-wise here — the 604's
// hardware-split page-crossing case (604UM §4.5.6): loads deliver the raw
// big-endian value via *val, stores consumed it.
#define PPC_GATE_EXCEPTION (-1)
int ppc_scalar_gate(ppc_t *p, uint32_t iw, uint32_t *addr, uint32_t size, bool store, uint64_t *val);

// The gate's common case, inline at every load and store: a naturally
// aligned access with MSR[LE] clear.  It cannot cross a page or segment,
// and no model's alignment rule applies to it, so only the translation
// remains (the inline ppc_dxlate).  Everything else takes the full gate.
static inline int ppc_scalar_gate_inl(ppc_t *p, uint32_t iw, uint32_t *addr, uint32_t size, bool store, uint64_t *val) {
    if (__builtin_expect(((*addr & (size - 1u)) | (p->msr & PPC_MSR_LE)) == 0, 1))
        return ppc_dxlate(p, iw, addr, store) ? PPC_GATE_EXCEPTION : 0;
    return ppc_scalar_gate(p, iw, addr, size, store, val);
}

// The same for the integer D-form loads and stores of the predecoded loop
// (lwz/lhz/lha/stw/sth and their update forms), which no model requires to
// be word-aligned.  On the 604 and 750 with MSR[LE] clear, a misaligned
// access that stays inside its page is an ordinary access (ppc_scalar_gate:
// the hardware split is for page crossings only), so it is translated here
// too.  The ROM's 68K emulator makes many such accesses (68K word
// alignment).  Page crossings, LE mode and the 601's boundary rule still
// take the full gate.
static inline int ppc_scalar_gate_int_inl(ppc_t *p, uint32_t iw, uint32_t *addr, uint32_t size, bool store,
                                          uint64_t *val) {
    uint32_t ea = *addr;
    if (__builtin_expect(!(p->msr & PPC_MSR_LE), 1) &&
        __builtin_expect(!(ea & (size - 1u)) || (ppc_is_604(p) && (ea & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - size), 1))
        return ppc_dxlate(p, iw, addr, store) ? PPC_GATE_EXCEPTION : 0;
    return ppc_scalar_gate(p, iw, addr, size, store, val);
}

// The fused fast path of a load or store: the conjunction of the inline
// gate's fast case (ppc_scalar_gate_inl, or ppc_scalar_gate_int_inl with
// int_split) and the memory accessor's RAM case, decided with one table
// lookup.  Returns the host address of the access, or NULL to take the
// unchanged slow chain (gate -> ppc_dxlate_slow -> memory_*), which then
// decides exactly as before:
//   - MSR[LE] clear, and the access naturally aligned -- or, for the
//     integer D-forms on the 604/750 (int_split), misaligned inside its
//     page;
//   - DT=1 with the logical maps active (the physical view under
//     translation needs the walk), or DT=0 outside the 601's T=1 segments;
//   - the active table's entry is RAM and the access stays in its page.
// The PowerPC machines' address mask is all ones, so the masked index the
// memory accessor uses is the EA's page, as ppc_dxlate's test is.
static inline __attribute__((always_inline)) uint8_t *ppc_fast_host(const ppc_t *p, uint32_t ea, uint32_t size,
                                                                    bool store, bool int_split) {
    uint32_t msr = p->msr;
    if (__builtin_expect(msr & PPC_MSR_LE, 0))
        return NULL;
    if ((ea & (size - 1u)) && !(int_split && ppc_is_604(p) && (ea & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - size))
        return NULL;
    if (msr & PPC_MSR_DT) {
        if (g_mem_active.active_read == g_mem_active.supervisor_read)
            return NULL;
    } else if (p->sr_t_mask & (1u << (ea >> 28))) {
        return NULL;
    }
    uint32_t masked = ea & g_mem_active.address_mask;
    uintptr_t e = (store ? g_mem_active.active_write : g_mem_active.active_read)[masked >> MEM_PAGE_SHIFT];
    if (!MEM_ENTRY_IS_RAM(e) || (masked & MEM_PAGE_MASK) > MEM_PAGE_SIZE - size)
        return NULL;
    return MEM_ENTRY_HOST(e, masked);
}

// Big-endian load / store of a constant size at a host address the fused
// fast path returned.
static inline __attribute__((always_inline)) uint64_t ppc_host_load(const uint8_t *h, uint32_t size) {
    switch (size) {
    case 1:
        return LOAD_BE8(h);
    case 2:
        return LOAD_BE16(h);
    case 4:
        return LOAD_BE32(h);
    default:
        return ((uint64_t)LOAD_BE32(h) << 32) | LOAD_BE32(h + 4);
    }
}
static inline __attribute__((always_inline)) void ppc_host_store(uint8_t *h, uint32_t size, uint64_t v) {
    switch (size) {
    case 1:
        STORE_BE8(h, v);
        break;
    case 2:
        STORE_BE16(h, (uint16_t)v);
        break;
    case 4:
        STORE_BE32(h, (uint32_t)v);
        break;
    default:
        STORE_BE32(h, (uint32_t)(v >> 32));
        STORE_BE32(h + 4, (uint32_t)v);
        break;
    }
}

// Multi-statement instruction bodies (ppc_run.c) referenced by the OP_
// one-liner table: branches, divides with their deterministic-undefined
// results, string transfers, and the store-conditional.
void ppc_illegal_op(ppc_t *p, uint32_t iw);
void ppc_do_mftb(ppc_t *p, uint32_t iw); // 604 mftb/mftbu (in ppc.c beside the SPR file)
void ppc_do_divw(ppc_t *p, uint32_t iw);
void ppc_do_divwu(ppc_t *p, uint32_t iw);
void ppc_do_doz(ppc_t *p, uint32_t iw);
void ppc_do_mul(ppc_t *p, uint32_t iw);
void ppc_do_div(ppc_t *p, uint32_t iw);
void ppc_do_divs(ppc_t *p, uint32_t iw);
void ppc_do_sraw(ppc_t *p, uint32_t iw);
void ppc_do_lmw(ppc_t *p, uint32_t iw);
void ppc_do_stmw(ppc_t *p, uint32_t iw);
void ppc_do_lswi(ppc_t *p, uint32_t iw);
void ppc_do_lswx(ppc_t *p, uint32_t iw);
void ppc_do_stswi(ppc_t *p, uint32_t iw);
void ppc_do_stswx(ppc_t *p, uint32_t iw);
void ppc_do_lscbx(ppc_t *p, uint32_t iw);
void ppc_do_stwcx(ppc_t *p, uint32_t iw);
void ppc_ecx_fault(ppc_t *p, uint32_t ea, bool store);
// LE-mode doubleword FP access as two munged word accesses (PEM §3.2.2:
// a word-aligned double is two word transfers; the high-order word sits
// at the higher LE address).  Return true when an exception was raised.
bool ppc_le_ld64(ppc_t *p, uint32_t iw, uint32_t ea, uint64_t *v);
bool ppc_le_st64(ppc_t *p, uint32_t iw, uint32_t ea, uint64_t v);

// FP surface (ppc_fpu.c): single<->double conversion in integer code
// (WASM/native byte determinism), compares, the FPSCR instruction semantics,
// and the arithmetic wrappers over the integer-only kernel in ppc_softfp.c.
uint64_t ppc_f32_to_f64(uint32_t s);
uint32_t ppc_f64_to_f32_store(uint64_t d);
void ppc_fcmp(ppc_t *p, uint32_t iw, bool ordered);
void ppc_do_mcrfs(ppc_t *p, uint32_t iw);
void ppc_fp_arith(ppc_t *p, uint32_t iw, int op, bool single);
void ppc_do_frsp(ppc_t *p, uint32_t iw);
void ppc_do_fctiw(ppc_t *p, uint32_t iw, bool round_to_zero);
void ppc_do_mtfsf(ppc_t *p, uint32_t iw);
void ppc_do_mtfsfi(ppc_t *p, uint32_t iw);
void ppc_do_mtfsb(ppc_t *p, uint32_t iw, bool set);
void ppc_fp_trap_check(ppc_t *p);
// An FPSCR poke from the object tree (machine.cpu.fpscr, machine.cpu.fpu.fpscr):
// the bits the model has no storage for stay clear, FEX/VX are re-derived.
void ppc_poke_fpscr(ppc_t *p, uint32_t v);
// 604 optional-FP group (PEM fselx/fresx/frsqrtex pages)
void ppc_do_fsel(ppc_t *p, uint32_t iw);
void ppc_do_fres(ppc_t *p, uint32_t iw);
void ppc_do_frsqrte(ppc_t *p, uint32_t iw);

// The interpreter proper is generated from ppc_decode.h as a static
// function inside ppc_run.c (single call site, inlined into the sprint
// loop) — there is deliberately no external ppc_execute entry point.
// The one external instantiation runs the FP register-to-register leaves
// only (ppc_ops_fp.h), for the translation tier's FP helper: 0 when the
// word was one of them and ran, nonzero (nothing done) otherwise.  The
// caller checks MSR[FP] and that FP exceptions are disabled first.
int ppc_execute_fp(ppc_t *restrict p, uint32_t iw);

// The core's child nodes: machine.cpu.mmu, the translation debug window
// (ppc_mmu.c, beside the translation it inspects), and machine.cpu.fpu, the
// FPR file and FPSCR (ppc_fpu.c, beside the FP semantics).
struct class_desc;
extern const struct class_desc ppc_mmu_class;
extern const struct class_desc ppc_fpu_class;

#endif // GS_CPU_PPC_INTERNAL_H
