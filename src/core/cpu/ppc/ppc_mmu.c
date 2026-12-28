// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc_mmu.c
// The 601/604/750 MMU front end: T=1 I/O-controller segments, BAT match, and
// the hashed page table search, with four software caches in front of the
// full walk, and the `machine.cpu.mmu` debug node over it (at the end):
//
//   1. the user SoA fast path — with MSR[PR]=1 and MSR[DT]=1 the active
//      maps are g_mem_active.user_read/write, which hold LOGICAL page fills made
//      here (the supervisor arrays keep the machine's eager physical
//      identity view, so exception entry/rfi cost nothing);
//   2. the supervisor-translated SoA — with MSR[PR]=0 and MSR[DT]=1 the
//      active maps are the core's sv_read/sv_write, LOGICAL fills kept like the
//      user ones (a kernel that runs translated: Mac OS X, Linux, AIX);
//      both kinds are tracked per 256 MB segment;
//   3. a small direct-mapped translation TLB serving the pages the SoA
//      arrays cannot hold (device I/O, watched pages, stores owing C);
//   4. a fetch window + fetch TLB caching instruction-page host pointers.
//
// The cache state is per core: the fetch window, the fetch TLB and the
// supervisor-translated arrays in ppc_t's derived part, the translation TLB
// and the fill trackers in ppc_mmu_cache_t beside it.  It embeds host
// pointers and is derived: none of it is checkpointed, and everything here
// rebuilds lazily after restore/invalidation.
//
// 601-specific rules implemented here (Motorola/IBM, "PowerPC 601 RISC
// Microprocessor User's Manual", 1995 — "601UM"):
//   - a segment with T=1 PREVAILS over any BAT match (Table 6-10), and
//     data accesses consult SR[T] independent of MSR[DT] (§6.5.2) — this
//     is how HWInit reaches RAM and I/O "untranslated";
//   - the 601 BAT layout (Tables 6-11/6-12): V+BSM in the LOWER register,
//     WIM/Ks/Ku/PP in the upper; Ks/Ku are protection keys (key = Ks
//     supervisor / Ku user, §6.4), never match qualifiers;
//   - R is set even when protection denies the access (§6.8.4); C only
//     on permitted stores — and the nanokernel harvests C from evicted
//     PTEs, so the in-RAM write-back is load-bearing;
//   - ISI SRR1: HTAB miss sets bit 1 ONLY ($40000000); the nanokernel's
//     InstStorageInt masks $40200000 but with `andis.`/`beq`, so one bit
//     is enough, and Copland reads bit 10 as a hard access error.
//     Protection sets bit 4 ($08000000), a non-memory-forced T=1 fetch
//     sets NO bits (Table 6-3 footnote);
//   - tlbie invalidates the congruence class selected by EA[13-19] —
//     128 classes (Figure 6-15) — and the kernel's FlushTLB loop relies
//     on exactly that granularity;
//   - the $00A00 I/O controller error resumes at the FOLLOWING
//     instruction with DSISR unchanged (Table 5-21).
//
// 604-specific rules (604UM Ch. 5, PEM Ch. 7), keyed on cpu_model:
//   - the ARCHITECTED BAT format — BEPI/BL/Vs/Vp upper, BRPN/WIMG/PP
//     lower — with four SPLIT pairs each way: instruction translation
//     consults the IBATs (batu/batl), data the DBATs;
//   - BATs take precedence over the segment: T=1 is consulted only after
//     a BAT miss, and with MSR[DR]=0 there is no segment consult at all
//     (real addressing mode — sr_t_mask stays zero on this model);
//   - a direct-store access that no BAT claimed takes the DSI/ISI path
//     (no XIO device exists): DSISR[0] direct-store error (atomics and
//     external control DSISR[5]), ISI SRR1[3] for fetches — there is no
//     $00A00 vector on the 604;
//   - ISI SRR1 for an HTAB miss sets bit 1 alone ($40000000 — no 601
//     bit-10 companion);
//   - tlbie invalidates the class selected by EA[14-19] — 64 classes,
//     both TLBs (604UM §5.4.3.2; the 64-iteration flush idiom).

#include "ppc_internal.h"
#include "ppc_jit.h" // g_ppc_jit_on: TLB-hit fills for RAM only with the tier on

// Whether a TLB hit refills RAM's table entry (ppc_dxlate_slow): only where
// a miss is a deopt, with the translation tier on -- wasm builds; native
// builds have no tier and do not link it (the unit suites)
#ifdef __EMSCRIPTEN__
#define TLB_HIT_FILLS_RAM() g_ppc_jit_on
#else
#define TLB_HIT_FILLS_RAM() false
#endif

#include "debug_mmu.h"
#include "log.h"
#include "object.h"
#include "value.h"

#include <stdlib.h>

LOG_CLASS(ppc_mmu);

// ============================================================
// Cache state (per core: ppc_t's derived part and ppc_mmu_cache_t)
// ============================================================

// Direct-mapped translation TLB for the slow (non-SoA) paths.  Tag packs
// the EA page with the privilege the entry was created under; `w_ok`
// requires that a store through the entry needs no PTE side effects
// (protection allows it AND the C bit is already set).
#define XTLB_SIZE 256
typedef struct {
    uint32_t tag; // (ea & 0xFFFFF000) | user<<1 | valid
    uint32_t pa_page; // physical page base
    uint32_t w_ok; // store permitted with no walk side effects
} xtlb_entry_t;

// Pages filled into the logical SoA arrays -- the user ones and the
// supervisor-translated ones -- since their last invalidation, one list per
// 256 MB segment: a segment-register write visits only its own segment's
// fills.  (On PDM the supervisor arrays hold the machine's eager identity
// map and must survive MMU invalidations: they are never tracked here.)  A
// segment whose list overflowed is zeroed whole.
#define PPC_SEG_TRACK_MAX 2048
typedef struct {
    uint32_t page[16][PPC_SEG_TRACK_MAX];
    uint16_t n[16];
    uint32_t over; // segments whose list overflowed
} fill_track_t;

static inline void track_add(fill_track_t *t, uint32_t pg) {
    uint32_t sg = pg >> 16;
    if (t->n[sg] < PPC_SEG_TRACK_MAX)
        t->page[sg][t->n[sg]++] = pg;
    else
        t->over |= 1u << sg;
}

// One logical SoA array pair the translated fills maintain: the user arrays,
// with their write-ok shadow (ppc_t.user_wok), or the supervisor-translated
// ones (ppc_t.sv_read/sv_write), which are allocated lazily (sv_soa_ready)
// and written with no write tag (they are the "extra" write table,
// g_mem_extra_write).
typedef struct {
    ppc_t *p; // the core whose fills these are
    uintptr_t **rd; // the read array (reallocated, so held by address)
    uintptr_t **wr; // the write array
    fill_track_t *t; // the fills to undo, per segment
    const uint32_t *npages; // the arrays' length in pages
    bool user; // the user set: keeps the write-ok shadow, always allocated
    uint32_t wt; // memory_write_fill's write tag
} soa_set_t;

// The MMU's caches beside ppc_t (ppc_t.mmu_cache), allocated with the core.
// They embed host pointers and are derived state: nothing here is saved,
// and everything rebuilds lazily after a restore or an invalidation.
typedef struct ppc_mmu_cache {
    xtlb_entry_t xtlb[XTLB_SIZE];
    fill_track_t ut; // the user fills (conservative until the first invalidation)
    fill_track_t svt; // the supervisor-translated fills
    uint32_t sv_pages; // ppc_t.sv_read/sv_write's length in pages
    uint32_t user_wok_pages; // ppc_t.user_wok's length in pages
    soa_set_t user, sv; // the two logical sets, over this core's arrays
} ppc_mmu_cache_t;

// The write entry each user fill would plant were the page not a code page
// (ppc_t.user_wok): set by every fill, zeroed with the fills.  Only the
// translation tier reads it, so builds without one keep it NULL and skip
// the upkeep.
#ifdef __EMSCRIPTEN__
static void user_wok_clear_all(ppc_t *p) {
    if (p->user_wok)
        memset(p->user_wok, 0, (size_t)p->mmu_cache->user_wok_pages * sizeof(uintptr_t));
}
static inline void user_wok_zero(ppc_t *p, uint32_t pg) {
    if (pg < p->mmu_cache->user_wok_pages)
        p->user_wok[pg] = 0;
}
static void user_wok_zero_range(ppc_t *p, uint32_t lo, uint32_t hi) {
    if (hi > p->mmu_cache->user_wok_pages)
        hi = p->mmu_cache->user_wok_pages;
    if (lo < hi)
        memset(p->user_wok + lo, 0, (size_t)(hi - lo) * sizeof(uintptr_t));
}
static inline void user_wok_set(ppc_t *p, uint32_t pg, uintptr_t adjusted) {
    ppc_mmu_cache_t *mc = p->mmu_cache;
    if (mc->user_wok_pages != g_mem_active.page_count) {
        free(p->user_wok);
        p->user_wok = calloc(g_mem_active.page_count, sizeof(uintptr_t));
        mc->user_wok_pages = p->user_wok ? g_mem_active.page_count : 0;
    }
    if (pg < mc->user_wok_pages)
        p->user_wok[pg] = adjusted;
}
#else
static inline void user_wok_clear_all(ppc_t *p) {
    (void)p;
}
static inline void user_wok_zero(ppc_t *p, uint32_t pg) {
    (void)p;
    (void)pg;
}
static inline void user_wok_zero_range(ppc_t *p, uint32_t lo, uint32_t hi) {
    (void)p;
    (void)lo;
    (void)hi;
}
static inline void user_wok_set(ppc_t *p, uint32_t pg, uintptr_t adjusted) {
    (void)p;
    (void)pg;
    (void)adjusted;
}
#endif

ppc_fetch_window_t g_ppc_fetch; // the running core's window (ppc_internal.h)
ppc_t *g_ppc_fetch_cpu; // the core it is

void ppc_fetch_activate(ppc_t *p) {
    if (g_ppc_fetch_cpu)
        g_ppc_fetch_cpu->fetch = g_ppc_fetch;
    g_ppc_fetch = p->fetch;
    g_ppc_fetch_cpu = p;
}

bool ppc_mmu_create(ppc_t *p) {
    ppc_mmu_cache_t *mc = calloc(1, sizeof *mc);
    if (!mc)
        return false;
    mc->ut.over = 0xFFFFu; // conservative until the first invalidation
    mc->svt.over = 0xFFFFu;
    // The user set's arrays are the memory map's (g_mem_active.user_read/write, filled
    // here only: user_soa_reserved); the supervisor-translated set's are
    // this core's own
    mc->user = (soa_set_t){
        p, &g_mem_active.user_read, &g_mem_active.user_write, &mc->ut, &g_mem_active.page_count, true, MEM_WT_USER};
    mc->sv = (soa_set_t){p, &p->sv_read, &p->sv_write, &mc->svt, &mc->sv_pages, false, 0};
    p->mmu_cache = mc;
    return true;
}

void ppc_mmu_destroy(ppc_t *p) {
    if (g_ppc_fetch_cpu == p) { // (its window goes with it)
        g_ppc_fetch_cpu = NULL;
        memset(&g_ppc_fetch, 0, sizeof g_ppc_fetch);
    }
    if (p->sv_read) {
        // The memory system must let go of the arrays before they go: the
        // device-entry records, the extra write table, the active pair
        memory_dev_entries_forget(p->sv_read);
        memory_dev_entries_forget(p->sv_write);
        if (g_mem_extra_write == p->sv_write)
            g_mem_extra_write = NULL;
        if (g_mem_active.active_read == p->sv_read) {
            g_mem_active.active_read = g_mem_active.supervisor_read;
            g_mem_active.active_write = g_mem_active.supervisor_write;
        }
    }
    free(p->sv_read);
    free(p->sv_write);
    free(p->user_wok);
    p->sv_read = p->sv_write = p->user_wok = NULL;
    free(p->mmu_cache);
    p->mmu_cache = NULL;
}

// Zero one segment's tracked fills (all of it when its list overflowed).
static void soa_zero_seg(const soa_set_t *s, uint32_t sg) {
    fill_track_t *t = s->t;
    uintptr_t *rd = *s->rd, *wr = *s->wr;
    uint32_t n = *s->npages;
    if (t->over & (1u << sg)) {
        uint32_t lo = sg << 16, hi = lo + 0x10000u;
        if (hi > n)
            hi = n;
        if (lo < hi) {
            if (rd)
                memset(rd + lo, 0, (size_t)(hi - lo) * sizeof(uintptr_t));
            if (wr)
                memset(wr + lo, 0, (size_t)(hi - lo) * sizeof(uintptr_t));
            if (s->user)
                user_wok_zero_range(s->p, lo, hi);
        }
    } else if (rd || s->user) { // the supervisor arrays may not exist yet
        for (uint32_t i = 0; i < t->n[sg]; i++) {
            uint32_t pg = t->page[sg][i];
            if (pg >= n)
                continue;
            rd[pg] = 0;
            wr[pg] = 0;
            if (s->user)
                user_wok_zero(s->p, pg);
        }
    }
    t->n[sg] = 0;
    t->over &= ~(1u << sg);
}

// Zero every tracked fill of one set
static void soa_invalidate_all(const soa_set_t *s) {
    for (uint32_t sg = 0; sg < 16; sg++)
        if (s->t->n[sg] || (s->t->over & (1u << sg)))
            soa_zero_seg(s, sg);
}

// The arrays for the current page table (false: none could be had).  A
// reallocation makes the old ones unreachable before the maps switch back.
static bool sv_soa_ready(ppc_t *p) {
    ppc_mmu_cache_t *mc = p->mmu_cache;
    if (p->sv_read && mc->sv_pages == g_mem_active.page_count)
        return true;
    uintptr_t *r = calloc(g_mem_active.page_count, sizeof(uintptr_t));
    uintptr_t *w = calloc(g_mem_active.page_count, sizeof(uintptr_t));
    if (!r || !w) {
        free(r);
        free(w);
        return false;
    }
    uintptr_t *old_r = p->sv_read, *old_w = p->sv_write;
    if (old_r) { // the device-entry records must not write into freed tables
        memory_dev_entries_forget(old_r);
        memory_dev_entries_forget(old_w);
    }
    p->sv_read = r;
    p->sv_write = w;
    g_mem_extra_write = w;
    mc->sv_pages = g_mem_active.page_count;
    memset(mc->svt.n, 0, sizeof mc->svt.n);
    mc->svt.over = 0;
    ppc_update_active_maps(p); // the supervisor-translated mode now runs on them
    free(old_r);
    free(old_w);
    return true;
}

// tlbie congruence class: 601 EA[13-19] = 128 classes (601UM Figure 6-15);
// 604 EA[14-19] = 64 classes (604UM §5.4.3.2).
static inline uint32_t tlbie_class_mask(const ppc_t *p) {
    return ppc_is_604(p) ? 63u : 127u;
}

// ============================================================
// Invalidation
// ============================================================

void ppc_mmu_flush_fetch(ppc_t *p) {
    ppc_mmu_flush_fetch_window(p);
    memset(p->ftlb, 0, sizeof(p->ftlb));
}

// The machine's memory map was selected: the translation caches and the fill
// tracker describe whichever map was selected before, so the user tracker
// goes back to its conservative state (the next invalidation zeroes
// everything) and the caches refill.  The supervisor-translated arrays are
// this core's own: their host pointers belong to the old map, so they go now.
void ppc_mmu_caches_unknown(ppc_t *p) {
    ppc_mmu_cache_t *mc = p->mmu_cache;
    memset(mc->ut.n, 0, sizeof mc->ut.n);
    mc->ut.over = 0xFFFFu;
    mc->svt.over = 0xFFFFu;
    soa_invalidate_all(&mc->sv);
    user_wok_clear_all(p);
    memset(mc->xtlb, 0, sizeof(mc->xtlb));
    ppc_mmu_flush_fetch(p);
}

// Memory-logpoint install/uninstall reshaped the watch arrays: drop the
// translation TLB too — a stale entry would keep rewriting a now-watched
// EA to physical before ppc_dxlate_slow's keep-logical check can run.
// (The installer zeroes the four SoA arrays itself; the supervisor-
// translated ones go whole here.)
void ppc_mmu_logpoints_changed(ppc_t *p) {
    ppc_mmu_cache_t *mc = p->mmu_cache;
    mc->svt.over = 0xFFFFu;
    soa_invalidate_all(&mc->sv);
    memset(mc->xtlb, 0, sizeof(mc->xtlb));
    ppc_mmu_flush_fetch(p);
}

// Full invalidation: context change (BAT/SDR1 value change, HMC bank
// remap, checkpoint restore).
void ppc_mmu_invalidate_all(ppc_t *p) {
    ppc_mmu_cache_t *mc = p->mmu_cache;
    soa_invalidate_all(&mc->user);
    soa_invalidate_all(&mc->sv);
    memset(mc->xtlb, 0, sizeof(mc->xtlb));
    ppc_mmu_flush_fetch(p);
}

// Drop a tracker's fills in tlbie's congruence class, keeping the rest
// listed.
static void track_tlbie(const soa_set_t *s, uint32_t mask, uint32_t cls) {
    fill_track_t *t = s->t;
    uintptr_t *r = *s->rd, *w = *s->wr;
    uint32_t pages = *s->npages;
    for (uint32_t sg = 0; sg < 16; sg++) {
        if (t->over & (1u << sg)) {
            soa_zero_seg(s, sg);
            continue;
        }
        uint32_t k = 0;
        for (uint32_t i = 0; i < t->n[sg]; i++) {
            uint32_t pg = t->page[sg][i];
            if ((pg & mask) != cls) {
                t->page[sg][k++] = pg;
                continue;
            }
            if (pg < pages) {
                r[pg] = w[pg] = 0;
                if (s->user)
                    user_wok_zero(s->p, pg);
            }
        }
        t->n[sg] = (uint16_t)k;
    }
}

// tlbie: invalidate the EA's congruence class — every cached translation
// whose page index matches modulo the model's class count (128 on the
// 601, 64 on the 604).  Over-invalidation relative to the hardware's
// two-way class is fine; under-invalidation would break the kernel's
// flush loops (one tlbie per class).
void ppc_mmu_tlbie(ppc_t *p, uint32_t ea) {
    uint32_t mask = tlbie_class_mask(p);
    uint32_t cls = (ea >> MEM_PAGE_SHIFT) & mask;
    ppc_mmu_cache_t *mc = p->mmu_cache;
    if (g_mem_active.user_read)
        track_tlbie(&mc->user, mask, cls);
    if (p->sv_read)
        track_tlbie(&mc->sv, mask, cls);
    for (int i = 0; i < XTLB_SIZE; i++)
        if (((mc->xtlb[i].tag >> MEM_PAGE_SHIFT) & mask) == cls)
            mc->xtlb[i].tag = 0;
    for (int i = 0; i < PPC_FTLB_SIZE; i++)
        if (((p->ftlb[i].tag >> MEM_PAGE_SHIFT) & mask) == cls)
            p->ftlb[i].tag = 0;
    ppc_fetch_window_of(p)->span = 0;
}

// Recompute the which-segments-have-T=1 mask consulted by the inline
// translation-off fast path (601 data accesses reach T=1 segments even
// with MSR[DT]=0 — 601UM §6.5.2).  The 604 in real addressing mode never
// consults a segment (PEM §7.2), so its mask stays zero and the fast path
// short-circuits every translation-off access.
void ppc_recompute_sr_t_mask(ppc_t *p) {
    uint32_t m = 0;
    if (!ppc_is_604(p))
        for (int i = 0; i < 16; i++)
            if (p->sr[i] & 0x80000000u)
                m |= 1u << i;
    p->sr_t_mask = m;
}

// Segment-register write with the invalidation the 601 requires; a
// rewrite of the same value is free — the nanokernel reloads all 16 SRs
// with identical values on every address-space touch (SetSpace).
//
// A segment register translates only the effective addresses of its own
// 256 MB segment, so only the cached translations there go: the user and
// supervisor-translated fills, the translation and fetch TLBs.  (A kernel
// that keeps its own mappings in some segments and switches the user's in
// others on every trap -- Mac OS X 10.1 rewrites SR0-3 about every 13 K
// instructions -- keeps the rest.)
void ppc_set_sr(ppc_t *p, uint32_t n, uint32_t v) {
    if (p->sr[n] == v)
        return;
    p->sr[n] = v;
    ppc_recompute_sr_t_mask(p);
    ppc_mmu_cache_t *mc = p->mmu_cache;
    soa_zero_seg(&mc->user, n);
    soa_zero_seg(&mc->sv, n);
    for (int i = 0; i < XTLB_SIZE; i++)
        if ((mc->xtlb[i].tag >> 28) == n)
            mc->xtlb[i].tag = 0;
    for (int i = 0; i < PPC_FTLB_SIZE; i++)
        if ((p->ftlb[i].tag >> 28) == n)
            p->ftlb[i].tag = 0;
    ppc_mmu_flush_fetch_window(p);
}

// ============================================================
// The translation core
// ============================================================

// Result of one translation attempt.
typedef enum {
    XL_OK = 0, // *pa valid
    XL_NOTFOUND, // no BAT match and no PTE
    XL_PROT, // key/PP violation
    XL_IOSEG, // T=1 segment, BUID != $07F
    XL_NOEXEC, // 604/750 instruction fetch through a no-execute (SR[N]) segment
} xl_result_t;

// Attributes of a successful translation.
typedef struct {
    uint32_t pa;
    uint32_t wimg; // W/I/M (+G always 0 on 601) of the mapping
    bool w_ok; // store permitted with no further walk side effects
} xl_out_t;

// What the debugger's translation wants beyond xl_out_t: how the address
// resolved, what the access key permits, how large a region resolves the
// same way, and the step trace (mmu_trace.h).  The real translations pass
// NULL, so the hot paths only test a pointer.
typedef struct {
    mmu_trace_t *trace; // may be NULL
    const char *bat_file; // the BAT file consulted, for the trace: "bat", "ibat", "dbat"
    const char *via; // "identity", "bat", "segment", "page"
    bool readable, writable; // the protection the queried key sees
    uint32_t span_bits; // log2 of the uniform region around the address
} xl_debug_t;

// PP/key evaluation (601UM Table 6-7).
// key=0: PP 00/01/10 rw, 11 ro.  key=1: 00 none, 01 ro, 10 rw, 11 ro.
static inline bool pp_allows(uint32_t key, uint32_t pp, bool store) {
    if (!key)
        return !(store && pp == 3u);
    if (pp == 2u)
        return true;
    return !store && pp != 0u;
}

// Record a BAT hit in the debugger's trace: which pair, its two words, the
// protection key and PP, the block size and the translated address.
static void bat_trace_hit(mmu_trace_step_t *ts, int index, uint32_t bu, uint32_t bl, uint32_t key, uint32_t pp,
                          uint32_t size, uint32_t pa) {
    if (!ts)
        return;
    mmu_trace_uint(ts, "index", (uint32_t)index);
    mmu_trace_hex(ts, "desc", bu);
    mmu_trace_hex(ts, "desc_lo", bl);
    mmu_trace_uint(ts, "key", key);
    mmu_trace_uint(ts, "pp", pp);
    mmu_trace_hex(ts, "size", size);
    mmu_trace_hex(ts, "phys", pa);
    mmu_trace_outcome(ts, "hit");
}

// Architected BAT protection (PEM Table 7-16): PP 00 = no access,
// x1 = read-only, 10 = read/write.  No key participates.
static inline bool bat604_pp_allows(uint32_t pp, bool store) {
    if (pp == 0u)
        return false;
    if (pp & 1u)
        return !store;
    return true;
}

// One BAT pair, decoded from either format into what the match needs.
typedef struct {
    bool valid; // valid for the access's privilege
    uint32_t cmp_mask; // the EA bits the block compares (BL/BSM applied)
    uint32_t bepi; // the block's effective address (compared under cmp_mask)
    uint32_t wimg; // W/I/M in the shared 3-bit convention
    uint32_t key; // the 601's protection key (the 604's: the privilege, trace only)
    uint32_t pp;
} bat_decoded_t;

// 601 BAT format (601UM §6.7, Tables 6-11/6-12): BATU = BLPI[0:14] |
// WIM[25:27] | Ks[28] | Ku[29] | PP[30:31]; BATL = PBN[0:14] | V[25] |
// BSM[26:31].  Protection key = Ks supervisor / Ku user.
// 604 format (PEM §7.4.2, Figure 7-13): BATU = BEPI[0:14] | BL[19:29] |
// Vs[30] | Vp[31]; BATL = BRPN[0:14] | WIMG[25:28] | PP[30:31].  Validity is
// per-mode (Vs supervisor / Vp user), block sizes 128 KB (BL=0) through
// 256 MB; G is unmodeled.  Both formats keep the physical block number in
// BATL[0:14].
static inline bat_decoded_t bat_decode(bool arch, uint32_t bu, uint32_t bl, bool user) {
    bat_decoded_t d;
    if (arch) {
        d.valid = (bu & (user ? 1u : 2u)) != 0; // Vp / Vs
        d.cmp_mask = ~((((bu >> 2) & 0x7FFu) << 17) | 0x1FFFFu);
        d.bepi = bu & 0xFFFE0000u;
        d.wimg = (bl >> 4) & 7u;
        d.key = user ? 1u : 0u;
        d.pp = bl & 3u;
    } else {
        d.valid = (bl & 0x40u) != 0; // V
        d.cmp_mask = ~(((bl & 0x3Fu) << 17) | 0x1FFFFu);
        d.bepi = bu;
        d.wimg = (bu >> 4) & 7u;
        d.key = user ? ((bu >> 2) & 1u) : ((bu >> 3) & 1u);
        d.pp = bu & 3u;
    }
    return d;
}

// BAT match + protection over one file: the 601's unified BATs (arch =
// false) or one of the 604's split files (arch = true).  Returns true when
// a BAT matched (result in *res).
static bool bat_xlate(bool arch, const uint32_t *batu, const uint32_t *batl, uint32_t ea, bool user, bool store,
                      xl_out_t *out, xl_result_t *res, xl_debug_t *dbg) {
    mmu_trace_step_t *ts = dbg ? mmu_trace_step(dbg->trace, "bat") : NULL;
    mmu_trace_str(ts, "name", dbg ? dbg->bat_file : NULL);
    for (int i = 0; i < 4; i++) {
        bat_decoded_t d = bat_decode(arch, batu[i], batl[i], user);
        if (!d.valid || (ea & d.cmp_mask) != (d.bepi & d.cmp_mask))
            continue;
        bool can_read = arch ? bat604_pp_allows(d.pp, false) : pp_allows(d.key, d.pp, false);
        bool can_write = arch ? bat604_pp_allows(d.pp, true) : pp_allows(d.key, d.pp, true);
        uint32_t pa = ((batl[i] & 0xFFFE0000u) & d.cmp_mask) | (ea & ~d.cmp_mask);
        if (dbg) {
            dbg->via = "bat";
            dbg->readable = can_read;
            dbg->writable = can_write;
            dbg->span_bits = 17; // every BAT block boundary is 128 KB aligned
            bat_trace_hit(ts, i, batu[i], batl[i], d.key, d.pp, ~d.cmp_mask + 1u, pa);
        }
        if (!(store ? can_write : can_read)) {
            *res = XL_PROT;
            return true;
        }
        out->pa = pa;
        out->wimg = d.wimg;
        out->w_ok = can_write; // no C bit on BAT mappings
        *res = XL_OK;
        return true;
    }
    return false;
}

// Resolve physical RAM/ROM to a host pointer during the table search.
// The PDM identity page table is the physical resolver of record (it
// tracks HMC bank moves); HTAB reads must not touch the mode-dependent
// SoA maps.
static inline uint8_t *phys_host(uint32_t pa) {
    const page_entry_t *pe = memory_phys_page(pa >> MEM_PAGE_SHIFT);
    uint8_t *host = pe ? pe->host_rd : NULL;
    return host ? host + (pa & MEM_PAGE_MASK) : NULL;
}

// The write side of the physical page at `pa` (NULL when it cannot be
// written): where an update of a PTE lands.  Mirrors the check
// memory_phys_write8 makes on the 68K side.
static inline uint8_t *phys_host_wr(uint32_t pa) {
    const page_entry_t *pe = memory_phys_page(pa >> MEM_PAGE_SHIFT);
    uint8_t *host = pe ? pe->host_wr : NULL;
    return host ? host + (pa & MEM_PAGE_MASK) : NULL;
}

// Hashed page table search (601UM §6.9): SDR1 = HTABORG[0:15] |
// HTABMASK[23:31]; hash1 = low 19 VSID bits XOR page index; PTEG PA =
// ORG[0:6] || (ORG[7:15] | (hash[0:8] & MASK)) || hash[9:18] || 000000.
// On a match R is set unconditionally (even on protection violation,
// §6.8.4) and C on permitted stores, written back to the in-RAM PTE.
static xl_result_t htab_search(ppc_t *p, uint32_t ea, uint32_t sr, bool user, bool store, bool nosideffect,
                               xl_out_t *out, xl_debug_t *dbg) {
    uint32_t vsid = sr & 0x00FFFFFFu;
    uint32_t page_idx = (ea >> 12) & 0xFFFFu;
    uint32_t api = (ea >> 22) & 0x3Fu;
    uint32_t htaborg = p->sdr1 & 0xFFFF0000u;
    uint32_t htabmask = p->sdr1 & 0x1FFu;
    uint32_t hash = (vsid & 0x7FFFFu) ^ page_idx;
    // PTE word 0 to match: V | VSID[1:24] | H | API[26:31]
    uint32_t match = 0x80000000u | (vsid << 7) | api;

    if (dbg) {
        dbg->via = "page";
        dbg->span_bits = 12; // one page
    }
    for (int h = 0; h < 2; h++) {
        uint32_t hs = (h ? ~hash : hash) & 0x7FFFFu;
        uint32_t pteg = htaborg | ((((hs >> 10) & 0x1FFu) & htabmask) << 16) | ((hs & 0x3FFu) << 6);
        mmu_trace_step_t *ts = dbg ? mmu_trace_step(dbg->trace, "pteg") : NULL;
        if (ts) {
            mmu_trace_str(ts, "name", h ? "secondary" : "primary");
            mmu_trace_hex(ts, "addr", pteg);
            mmu_trace_hex(ts, "hash", hs);
            mmu_trace_uint(ts, "api", api);
        }
        uint8_t *pte = phys_host(pteg);
        if (!pte) {
            mmu_trace_str(ts, "reason", "outside RAM");
            mmu_trace_outcome(ts, h ? "fault" : "miss");
            continue; // PTEG outside RAM: nothing to find there
        }
        uint32_t want = match | (h ? 0x40u : 0u);
        for (int s = 0; s < 8; s++, pte += 8) {
            if (LOAD_BE32(pte) != want)
                continue;
            uint32_t lo = LOAD_BE32(pte + 4);
            uint32_t key = user ? ((sr >> 29) & 1u) : ((sr >> 30) & 1u);
            bool allowed = pp_allows(key, lo & 3u, store);
            if (dbg) {
                dbg->readable = pp_allows(key, lo & 3u, false);
                dbg->writable = pp_allows(key, lo & 3u, true);
                if (ts) {
                    mmu_trace_uint(ts, "slot", (uint32_t)s);
                    mmu_trace_hex(ts, "desc", want);
                    mmu_trace_hex(ts, "desc_lo", lo);
                    mmu_trace_uint(ts, "key", key);
                    mmu_trace_uint(ts, "pp", lo & 3u);
                    mmu_trace_uint(ts, "wimg", (lo >> 3) & 0xFu);
                    mmu_trace_bool(ts, "r", (lo & 0x100u) != 0);
                    mmu_trace_bool(ts, "c", (lo & 0x80u) != 0);
                    mmu_trace_hex(ts, "phys", (lo & 0xFFFFF000u) | (ea & 0xFFFu));
                    mmu_trace_outcome(ts, "hit");
                }
            }
            // R set even when protection denies (601UM §6.8.4); C only
            // when the store is permitted.  Suppressed for the
            // side-effect-free debug translate.
            // The R/C write-back goes straight through the host pointer, which
            // phys_host resolves without consulting page_entry_t.writable.  A
            // page table placed in ROM -- a guest bug, but a reachable one --
            // therefore wrote into the ROM buffer, and that buffer is mirrored
            // across the whole ROM window, so one stray byte poisons every
            // later ROM read for the session, machine.rom.identify included.
            // Update the in-memory PTE only when the page it lives on is
            // actually writable; the translation itself still proceeds, since
            // R/C are a hint to the OS, not a precondition.  (The 68K side has
            // had the equivalent guard all along, in memory_phys_write8.)
            // The write side of this slot's PTE (pteg + 8 per slot)
            uint8_t *ptew = nosideffect ? NULL : phys_host_wr(pteg + (uint32_t)s * 8u);
            if (ptew) {
                uint32_t nlo = lo | 0x100u | ((store && allowed) ? 0x80u : 0u);
                if (nlo != lo) {
                    memory_host_written(ptew + 4, 4); // a PTEG that is also cached code (absurd, but honest)
                    STORE_BE32(ptew + 4, nlo);
                }
                lo = nlo;
            }
            if (!allowed)
                return XL_PROT;
            out->pa = (lo & 0xFFFFF000u) | (ea & 0xFFFu);
            out->wimg = (lo >> 4) & 7u;
            // Stores through a cached entry must not skip the C update:
            // w_ok only once C is set and protection allows writes.
            out->w_ok = (lo & 0x80u) != 0 && pp_allows(key, lo & 3u, true);
            return XL_OK;
        }
        if (ts) {
            mmu_trace_str(ts, "reason", "no matching PTE");
            mmu_trace_outcome(ts, h ? "fault" : "miss");
        }
    }
    return XL_NOTFOUND;
}

// The memory-forced direct-store case shared by both models: a T=1
// segment with BUID $07F maps straight to memory (601UM §6.10.4; PEM
// §7.8 defines the same encoding architecturally).
static inline bool tseg_buid_memory(uint32_t sr) {
    return ((sr >> 20) & 0x1FFu) == 0x07Fu;
}

static inline bool tseg_memory_forced(uint32_t sr, uint32_t ea, xl_out_t *out) {
    if (!tseg_buid_memory(sr))
        return false;
    out->pa = ((sr & 0xFu) << 28) | (ea & 0x0FFFFFFFu);
    out->wimg = 0x3u; // WIM assumed 011 (§6.10.4)
    out->w_ok = true; // bypasses all protection
    return true;
}

// A T=1 segment that is not memory-forced: an I/O controller interface
// (601) / direct-store (604) segment.
static inline bool tseg_io(uint32_t sr) {
    return (sr & 0x80000000u) && !tseg_buid_memory(sr);
}

// Record the segment register consult in the debugger's trace, and the
// answer when the segment decides it (T=1).  `searching` says whether a T=0
// segment leads on to the page table (translation on) or not.
static void seg_trace(xl_debug_t *dbg, uint32_t ea, uint32_t sr, bool user, bool searching) {
    bool t = (sr & 0x80000000u) != 0;
    mmu_trace_step_t *ts = mmu_trace_step(dbg->trace, "segment");
    if (ts) {
        mmu_trace_str(ts, "name", "sr");
        mmu_trace_uint(ts, "index", ea >> 28);
        mmu_trace_hex(ts, "desc", sr);
        mmu_trace_bool(ts, "t", t);
        mmu_trace_bool(ts, "ks", (sr >> 30) & 1u);
        mmu_trace_bool(ts, "kp", (sr >> 29) & 1u);
        mmu_trace_uint(ts, "key", user ? ((sr >> 29) & 1u) : ((sr >> 30) & 1u));
    }
    if (!t) {
        mmu_trace_hex(ts, "vsid", sr & 0x00FFFFFFu);
        mmu_trace_outcome(ts, searching ? "next" : "miss");
        return;
    }
    uint32_t buid = (sr >> 20) & 0x1FFu;
    mmu_trace_hex(ts, "buid", buid);
    dbg->via = "segment";
    dbg->readable = dbg->writable = true; // memory-forced bypasses protection
    dbg->span_bits = 28; // the whole segment
    if (buid == 0x07Fu) {
        mmu_trace_hex(ts, "phys", ((sr & 0xFu) << 28) | (ea & 0x0FFFFFFFu));
        mmu_trace_outcome(ts, "hit");
    } else {
        mmu_trace_str(ts, "reason", "direct-store");
        mmu_trace_outcome(ts, "fault");
    }
}

// Full translation for one access.  `translation_on` reflects MSR[DT] (or
// MSR[IT] for fetches); `ifetch` selects the 604's IBAT file over the
// DBATs (the 601's unified BATs serve both sides).
//
// 601 order (Figure 6-4, Table 6-10): the segment's T bit decides first —
// T=1 prevails over any BAT match — then BAT, then the hashed table; with
// translation off only T=1 segments translate.
//
// 604 order (PEM §7.4/7.5): with translation off, real addressing mode —
// EA = PA, nothing consulted; with it on, BATs take precedence and the
// segment (T=1 direct-store, else the hashed table) is reached only on a
// BAT miss.
//
// `dbg` (the debugger's translation; NULL everywhere else) collects how the
// address resolved and, through its trace, each register and PTE group the
// search consulted, in the order consulted.
static xl_result_t xlate(ppc_t *p, uint32_t ea, bool user, bool store, bool ifetch, bool translation_on,
                         bool nosideffect, xl_out_t *out, xl_debug_t *dbg) {
    if (ppc_is_604(p)) {
        if (!translation_on) { // real addressing mode
            out->pa = ea;
            out->wimg = 1u;
            out->w_ok = true;
            if (dbg) {
                dbg->via = "identity";
                dbg->span_bits = 32;
            }
            return XL_OK;
        }
        xl_result_t res;
        if (dbg)
            dbg->bat_file = ifetch ? "ibat" : "dbat";
        if (bat_xlate(true, ifetch ? p->ibatu_cs : p->dbatu, ifetch ? p->ibatl_cs : p->dbatl, ea, user, store, out,
                      &res, dbg))
            return res;
        uint32_t sr = p->sr[ea >> 28];
        if (dbg)
            seg_trace(dbg, ea, sr, user, true);
        if (sr & 0x80000000u)
            return tseg_memory_forced(sr, ea, out) ? XL_OK : XL_IOSEG;
        // SR[N] (bit 3): an instruction fetch from a no-execute segment
        // takes the ISI (604UM §4.5.4).  The 601's segment format has no N.
        if (ifetch && (sr & 0x10000000u))
            return XL_NOEXEC;
        return htab_search(p, ea, sr, user, store, nosideffect, out, dbg);
    }

    uint32_t sr = p->sr[ea >> 28];
    if (dbg)
        seg_trace(dbg, ea, sr, user, translation_on);
    if (sr & 0x80000000u) // T=1: I/O controller interface segment
        return tseg_memory_forced(sr, ea, out) ? XL_OK : XL_IOSEG;
    if (!translation_on) { // direct translation: EA = PA, no protection
        out->pa = ea;
        out->wimg = 1u; // WIM = 001 (§6.6)
        out->w_ok = true;
        if (dbg) {
            dbg->via = "identity";
            dbg->span_bits = 28; // this segment: another may be T=1
        }
        return XL_OK;
    }
    xl_result_t res;
    if (dbg)
        dbg->bat_file = "bat"; // the 601's BATs are unified
    if (bat_xlate(false, ifetch ? p->ibatu_cs : p->batu, ifetch ? p->ibatl_cs : p->batl, ea, user, store, out, &res,
                  dbg))
        return res;
    return htab_search(p, ea, sr, user, store, nosideffect, out, dbg);
}

// ============================================================
// SoA fill (user translated fast path)
// ============================================================

// Try to give one SoA set a logical fill for ea→pa.  Mirrors
// mmu_fill_soa_page's rules (host-backed only, logpoint suppression,
// tracking) but touches ONLY that set's arrays.  `write_ok` is the walk's
// w_ok — protection allows stores and no C update remains owed.
static void soa_fill(const soa_set_t *s, ppc_t *p, uint32_t ea, uint32_t pa, bool write_ok) {
    uint32_t lpage = ea >> MEM_PAGE_SHIFT;
    uint32_t ppage = pa >> MEM_PAGE_SHIFT;
    if (lpage >= g_mem_active.page_count || ppage >= g_mem_active.page_count)
        return;
    const page_entry_t *pe = memory_phys_page(ppage);
    if (!pe->dev && !pe->host_rd)
        return; // neither host memory nor a device
    if (g_mem_active.logpoint_page_count && g_mem_active.logpoint_page_count[lpage])
        return; // logical logpoint: stay slow
    if (g_mem_active.logpoint_phys_page_count && g_mem_active.logpoint_phys_page_count[ppage])
        return; // physical logpoint: stay slow
    // Index-collision guard: dxlate_slow hands back PHYSICAL addresses that
    // then index these (logically-filled) arrays.  A fill at an index that
    // doubles as a watched physical page would swallow those accesses on
    // the fast path — through the WRONG host mapping — so keep it empty.
    if (g_mem_active.logpoint_phys_page_count && g_mem_active.logpoint_phys_page_count[lpage])
        return;
    if (!s->user && !sv_soa_ready(p))
        return; // the supervisor arrays could not be had
    uintptr_t *rd = *s->rd, *wr = *s->wr;
    if (pe->dev) { // a device page goes in the table as its descriptor
        const mem_dev_desc_t *d = memory_dev_desc_for_page(ppage);
        if (!d)
            return;
        track_add(s->t, lpage);
        memory_dev_entry_install(rd, lpage, d);
        if (s->user)
            user_wok_set(s->p, lpage, 0);
        if (write_ok)
            memory_dev_entry_install(wr, lpage, d);
        return;
    }
    track_add(s->t, lpage);
    uintptr_t adjusted = MEM_RAM_ENTRY((uintptr_t)pe->host_rd - (lpage << MEM_PAGE_SHIFT));
    rd[lpage] = adjusted;
    // The write side: the same page except on a split page
    uintptr_t wadjusted = pe->host_wr ? MEM_RAM_ENTRY((uintptr_t)pe->host_wr - (lpage << MEM_PAGE_SHIFT)) : 0;
    if (s->user)
        user_wok_set(s->p, lpage, (write_ok && pe->host_wr) ? wadjusted : 0);
    if (write_ok && pe->host_wr) // refused on a predecoded code page (memory.h)
        wr[lpage] = memory_write_fill(lpage, pe->host_wr, wadjusted, s->wt);
}

// A physical fallback address (device page, logpointed page, or a page
// whose write entry the code-page marks refused) is handed back to the
// inline accessors, which in translated mode index the LOGICALLY-filled
// tables — by that physical page number.  Whatever logical page happens
// to sit at that index must not be on the fast path, or the access lands
// in the wrong host page (the index-collision guard above generalized:
// the marks make this the common case, not a logpoint corner).  The
// evicted page refills itself on its next slow access.
static void soa_phys_fallback(const soa_set_t *s, uint32_t pa, bool store) {
    uint32_t ppage = pa >> MEM_PAGE_SHIFT;
    if (ppage >= *s->npages)
        return;
    if (store)
        (*s->wr)[ppage] = 0;
    else {
        (*s->rd)[ppage] = 0;
        if (s->user)
            user_wok_zero(s->p, ppage);
    }
}

// Give the privilege's logical SoA set a fill for ea -> pa (the walk's
// w_ok), and say whether the active table now serves the access by its EA.
// The supervisor arrays count only while they are the active ones (an MSR
// poked without ppc_update_active_maps leaves the identity view in place);
// ppc_update_active_maps switches the read and write pointers together, so
// testing the read pair answers for stores too.
static bool soa_try_logical(ppc_t *p, bool user, uint32_t ea, uint32_t pa, bool w_ok, bool store) {
    uint32_t lpage = ea >> MEM_PAGE_SHIFT;
    if (user) {
        soa_fill(&p->mmu_cache->user, p, ea, pa, w_ok);
        return (store ? g_mem_active.user_write : g_mem_active.user_read)[lpage] != 0;
    }
    soa_fill(&p->mmu_cache->sv, p, ea, pa, w_ok);
    uintptr_t *tab = store ? p->sv_write : p->sv_read;
    return tab && g_mem_active.active_read == p->sv_read && tab[lpage];
}

// ============================================================
// Data-access entry point (ppc_dxlate slow half)
// ============================================================

// DSI delivery (601UM Table 5-10: bit 1 not-found, bit 4 protection,
// bit 5 atomics-to-T=1, bit 6 store).
static void raise_dsi(ppc_t *p, uint32_t ea, uint32_t dsisr) {
    p->dar = ea;
    p->dsisr = dsisr;
    LOG_OBJ(p->wire.mmu_object, 4,
            "DSI: ea $%08X dsisr $%08X pc $%08X r14 $%08X r25 $%08X r28 $%08X r31 $%08X sr0 $%08X", ea, dsisr,
            p->instruction_pc, p->gpr[14], p->gpr[25], p->gpr[28], p->gpr[31], p->sr[0]);
    ppc_exception(p, PPC_VEC_DSI, 0, p->instruction_pc);
}

// True when iw takes a DSI with DSISR bit 5 instead of completing in a
// T=1 segment: lwarx/stwcx./lscbx on the 601; lwarx/stwcx./eciwx/ecowx on
// the 604 (Table 4-9 — its lscbx is illegal long before memory access).
static bool iw_is_atomic_class(ppc_t *p, uint32_t iw) {
    if (PPC_OPCD(iw) != 31)
        return false;
    uint32_t xo = PPC_XO10(iw);
    if (xo == 20 || xo == 150)
        return true;
    return ppc_is_604(p) ? (xo == 310 || xo == 438) : xo == 277;
}

// See ppc_internal.h for the contract: on return false *addr is the
// address to access — the EA itself when the user SoA now covers it, the
// physical address otherwise.  True = exception raised, abandon.
bool ppc_dxlate_slow(ppc_t *p, uint32_t iw, uint32_t *addr, bool store) {
    uint32_t ea = *addr;
    bool user = (p->msr & PPC_MSR_PR) != 0;
    bool dt = (p->msr & PPC_MSR_DT) != 0;

    // Logically-watched page (memory logpoint): skip the xtlb so the
    // access keeps its LOGICAL address through the memory slow path — the
    // logpoint must fire with the address the guest used, and the slow
    // path resolves the physical backing via g_mem_active.logical_xlate.
    bool lp_watched = g_mem_active.logpoint_page_count && g_mem_active.logpoint_page_count[ea >> MEM_PAGE_SHIFT];

    // Translation TLB (serves supervisor accesses and user pages that
    // could not be SoA-filled).
    // The tag keys on EA and privilege only -- deliberately NOT on MSR[DT] --
    // and ppc_update_active_maps flushes just the FETCH cache on mtmsr/rfi, so
    // entries here survive a DT toggle.  That would be architecturally
    // observable in general (MPCFPE32B Table 2-23 requires only a
    // context-synchronizing instruction AFTER mtmsr(DR)), but it is unreachable
    // in this model, and the reason is itself architectural:
    //
    //   - DT=0, non-T segment: ppc_dxlate returns before consulting the xtlb at
    //     all, using EA as PA.
    //   - DT=0, T=1 segment (601 only): 601UM 6.5.2.2 -- "the determination of
    //     whether the address maps to an I/O controller interface segment
    //     occurs PRIOR TO the checking of MSR[DT].  Therefore, I/O controller
    //     interface address translation occurs INDEPENDENTLY OF MSR[DT] for
    //     data accesses."  xlate() implements exactly that ordering (the T-bit
    //     test precedes the translation-enabled test), so DT=0 and DT=1 yield
    //     the same PA and a cross-DT hit is not a stale answer.
    //   - 604, DT=0: ppc_recompute_sr_t_mask forces sr_t_mask = 0 (PEM 7.2 --
    //     the 604 in real addressing mode never consults a segment), so every
    //     DT=0 access short-circuits above.
    //
    // Everything else that would invalidate the key already flushes: mtsr, the
    // BAT writes and SDR1 all call ppc_mmu_invalidate_all.  Adding DT to the
    // tag would cost tag space and buy nothing.  The invariant lives in two
    // other files, which is why it is written down here.
    uint32_t tag = (ea & 0xFFFFF000u) | (user ? 2u : 0u) | 1u;
    xtlb_entry_t *te = &p->mmu_cache->xtlb[(ea >> MEM_PAGE_SHIFT) & (XTLB_SIZE - 1)];
    if (!lp_watched && te->tag == tag && (!store || te->w_ok)) {
        // A device page served from the TLB gets its table entry, so the next
        // access to it skips this walk entirely.  So does RAM whose entry a
        // flush took away (the TLB keeps a RAM page only when a walk could not
        // fill it for a store: a code page, a store owing C), but only with
        // the translation tier on: there a miss is a deopt -- leave, the
        // predecoded loop's step, a lookup, enter again -- and every load from
        // such a page missed for as long as its TLB entry lived (Quake III's
        // driver data: 75 % of the exits).  In the predecoded loop a miss
        // costs little more than a hit, and refilling pages the guest keeps
        // evicting cost the pm8500-finder bench row 5 % more host
        // instructions.  Not a store into a code page: its write entry is
        // refused, so the fill would be redone, in vain, on every such store.
        uint32_t tppage = te->pa_page >> MEM_PAGE_SHIFT;
        if (dt && tppage < g_mem_active.page_count &&
            (memory_phys_page(tppage)->dev || (TLB_HIT_FILLS_RAM() && (!store || memory_phys_page(tppage)->host_wr)))) {
            if (soa_try_logical(p, user, ea, te->pa_page, te->w_ok, store))
                return false; // *addr stays the EA
        }
        *addr = te->pa_page | (ea & 0xFFFu);
        if (dt)
            soa_phys_fallback(user ? &p->mmu_cache->user : &p->mmu_cache->sv, *addr,
                              store); // the slot may have refilled since the miss
        return false;
    }

    xl_out_t out;
    xl_result_t res = xlate(p, ea, user, store, false, dt, false, &out, NULL);
    if (res == XL_IOSEG) {
        // Non-memory-forced T=1: the atomics/external-control class takes
        // a DSI with DSISR bit 5 on both models.  Past that they diverge:
        // the 601 gives FP load/stores the alignment exception and models
        // everything else as the 601-only $00A00 I/O controller error —
        // SRR0 = FOLLOWING instruction, DSISR unchanged (601UM Table
        // 5-21); the 604 has no $00A00 and delivers the direct-store
        // error DSI (DSISR bit 0 — no XIO device ever answers, 604UM
        // Table 4-9 / Table 4-2 DSI row).
        if (iw_is_atomic_class(p, iw)) {
            raise_dsi(p, ea, PPC_DSISR_ATOMIC | (store ? PPC_DSISR_STORE : 0));
            return true;
        }
        if (ppc_is_604(p)) {
            raise_dsi(p, ea, PPC_DSISR_DIRECT | (store ? PPC_DSISR_STORE : 0));
            return true;
        }
        if (ppc_iw_is_fp_ls(iw)) {
            ppc_align_exception(p, iw, ea);
            return true;
        }
        p->dar = ea;
        ppc_exception(p, PPC_VEC_IOERROR, 0, p->pc);
        return true;
    }
    if (res == XL_PROT) {
        raise_dsi(p, ea, PPC_DSISR_PROT | (store ? PPC_DSISR_STORE : 0));
        return true;
    }
    if (res != XL_OK) {
        raise_dsi(p, ea, PPC_DSISR_NOTFOUND | (store ? PPC_DSISR_STORE : 0));
        return true;
    }

    // Logically-watched plain-RAM page: hand the memory slow path the
    // LOGICAL address (uncached — every access must re-enter here) so the
    // logpoint hook fires with it.  Device targets keep the physical
    // rewrite: the slow path would misdispatch a logical address on the
    // identity page table.
    if (lp_watched) {
        uint32_t ppg = out.pa >> MEM_PAGE_SHIFT;
        const page_entry_t *ppe = memory_phys_page(ppg);
        if (ppe && ppe->host_rd && !ppe->dev)
            return false; // *addr stays the EA
    }

    if (dt) {
        // Prefer a logical SoA fill so the page goes fast-path.
        if (soa_try_logical(p, user, ea, out.pa, out.w_ok, store)) {
            *addr = ea;
            return false;
        }
        soa_phys_fallback(user ? &p->mmu_cache->user : &p->mmu_cache->sv, out.pa, store);
    }
    // Not SoA-fillable (device page, logpointed, a store owing C):
    // cache in the translation TLB and access physically.
    te->tag = tag;
    te->pa_page = out.pa & 0xFFFFF000u;
    te->w_ok = out.w_ok ? 1u : 0u;
    *addr = out.pa;
    return false;
}

// The translation tier's store into a code page whose user SoA entries are
// gone (ppc_jit_code_store): when the translation TLB holds a store-capable
// user entry for ea -- the case ppc_dxlate_slow serves from it without a
// walk -- return the host bytes, as that path would reach them, with its
// side effect on the user write array.  NULL otherwise.
uint8_t *ppc_mmu_user_store_host(ppc_t *p, uint32_t ea) {
    if (g_mem_active.logpoint_page_count && g_mem_active.logpoint_page_count[ea >> MEM_PAGE_SHIFT])
        return NULL;
    uint32_t tag = (ea & 0xFFFFF000u) | 2u | 1u;
    const xtlb_entry_t *te = &p->mmu_cache->xtlb[(ea >> MEM_PAGE_SHIFT) & (XTLB_SIZE - 1)];
    if (te->tag != tag || !te->w_ok)
        return NULL;
    uint32_t pa = te->pa_page | (ea & 0xFFFu);
    uint32_t ppage = pa >> MEM_PAGE_SHIFT;
    if (ppage >= g_mem_active.page_count)
        return NULL;
    const page_entry_t *pe = memory_phys_page(ppage);
    if (!pe->host_wr || pe->dev)
        return NULL;
    if (g_mem_active.logpoint_phys_page_count && g_mem_active.logpoint_phys_page_count[ppage])
        return NULL;
    soa_phys_fallback(&p->mmu_cache->user, pa, true);
    return pe->host_wr + (pa & MEM_PAGE_MASK);
}

// A block a device decodes: dcbz allocates it in the cache instead of
// zeroing memory (memory.h, mem_line_t), so the caller wants its physical
// address.
static bool dcbz_device(uint32_t pa) {
    uint32_t ppage = pa >> MEM_PAGE_SHIFT;
    const page_entry_t *pe = memory_phys_page(ppage);
    return pe && pe->dev;
}

// dcbz's translated form (601UM Table 6-3; 604UM §4.5.6): a W=1 or I=1
// mapping takes the alignment exception (R already updated by the walk);
// a non-memory-forced T=1 segment makes it a no-op (§6.10.6 / PEM "cache
// operations to direct-store are no-ops"); the 604 additionally takes the
// alignment exception with its data cache disabled or locked (HID0[17]
// clear / HID0[19] set — the reset state until the ROM enables caches).
// The framebuffer is mapped write-through, so the W case is
// guest-visible, not a corner.
// Returns: 0 = proceed (zero at *addr), 1 = exception raised, 2 = no-op,
// 3 = the block is a device's: *addr is its physical address (dcbz_device).
int ppc_dxlate_dcbz(ppc_t *p, uint32_t iw, uint32_t *addr) {
    uint32_t ea = *addr;
    bool dt = (p->msr & PPC_MSR_DT) != 0;
    bool is604 = ppc_is_604(p);
    if (is604 && (!(p->hid0 & 0x00004000u) || (p->hid0 & 0x00001000u))) { // DCE clear or DCL set
        ppc_align_exception(p, iw, ea);
        return 1;
    }
    if (!dt && !(p->sr_t_mask & (1u << (ea >> 28))))
        return dcbz_device(ea) ? 3 : 0; // direct translation: plain zeroing (mask covers the 604 unconditionally)
    bool user = (p->msr & PPC_MSR_PR) != 0;
    uint32_t sr = p->sr[ea >> 28];
    // 601 order: T=1 prevails, so the no-op is decided before any walk.
    // The 604 checks T only after a BAT miss — the xlate result decides.
    if (!is604 && tseg_io(sr))
        return 2; // T=1 I/O controller: no-op (§6.10.6)

    xl_out_t out;
    xl_result_t res = xlate(p, ea, user, true, false, dt, false, &out, NULL);
    if (res == XL_IOSEG)
        return 2; // 604 direct-store after BAT miss: cache-op no-op
    if (res == XL_PROT) {
        raise_dsi(p, ea, PPC_DSISR_PROT | PPC_DSISR_STORE);
        return 1;
    }
    if (res != XL_OK) {
        raise_dsi(p, ea, PPC_DSISR_NOTFOUND | PPC_DSISR_STORE);
        return 1;
    }
    // 601: memory-forced T=1 zeroes real memory (WIM 011 describes the
    // bus attributes; HWInit's RAM work runs through these segments) —
    // its W/I alignment rule applies to BAT/page mappings only.  The 604
    // faults any noncacheable/write-through target (604UM §4.5.6).
    if ((is604 || !(sr & 0x80000000u)) && (out.wimg & 0x6u)) { // W or I
        ppc_align_exception(p, iw, ea);
        return 1;
    }
    if (dcbz_device(out.pa)) {
        *addr = out.pa;
        return 3;
    }
    if (dt) {
        if (soa_try_logical(p, user, ea, out.pa, out.w_ok, true)) {
            *addr = ea;
            return 0;
        }
        soa_phys_fallback(user ? &p->mmu_cache->user : &p->mmu_cache->sv, out.pa, true);
    }
    *addr = out.pa;
    return 0;
}

// The other cache-block operations: dcbst, dcbf and icbi are treated as a
// load from the addressed byte for translation and protection (PEM Table
// 4-32), dcbi as a store (PEM §5.3.3); the
// 604 computes, translates and checks each (604UM §3.8.1, §3.8.5-3.8.7).
// So an EA with no translation takes a DSI, as a load would: a guest that
// sweeps the caches through an unmapped range faults on the hardware and
// must fault here.  Referenced/changed recording need not occur (PEM), so
// the walk leaves R and C alone.  A direct-store (T=1) segment makes them
// no-ops, as it does dcbz.  Nothing is accessed.  (The 601's icbi skips
// even the translation, 601UM "icbi": the caller decides that.)
// Returns false to go on, true when a DSI was raised.
bool ppc_dxlate_cacheop(ppc_t *p, uint32_t ea, bool store) {
    bool dt = (p->msr & PPC_MSR_DT) != 0;
    if (!dt && !(p->sr_t_mask & (1u << (ea >> 28))))
        return false; // real addressing: nothing to translate
    bool user = (p->msr & PPC_MSR_PR) != 0;
    uint32_t sr = p->sr[ea >> 28];
    if (!ppc_is_604(p) && tseg_io(sr))
        return false; // 601, T=1 I/O controller segment: no-op (§6.10.6)
    xl_out_t out;
    xl_result_t res = xlate(p, ea, user, store, false, dt, true, &out, NULL);
    if (res == XL_OK || res == XL_IOSEG)
        return false;
    uint32_t dsisr = (res == XL_PROT) ? PPC_DSISR_PROT : PPC_DSISR_NOTFOUND;
    raise_dsi(p, ea, dsisr | (store ? PPC_DSISR_STORE : 0u));
    return true;
}

// dcbz from the translation tier (ppc_jit_dcbz): the block's host address
// when ppc_dxlate_dcbz would zero it through a live write entry -- the
// data cache on, no T=1 segment, W and I clear, not a device's block, and
// the active write table covering the page -- else NULL with nothing
// changed (the walk runs without side effects), and the instruction is
// left to the predecoded loop: the exception, the no-op, the held line or
// the fill.  `ea` is the block's (32-byte aligned).  604 family only.
uint8_t *ppc_dcbz_host(ppc_t *p, uint32_t ea) {
    if (!(p->hid0 & 0x00004000u) || (p->hid0 & 0x00001000u)) // DCE clear or DCL set
        return NULL;
    if (p->sr_t_mask & (1u << (ea >> 28)))
        return NULL;
    uint32_t masked = ea & g_mem_active.address_mask;
    uintptr_t base = g_mem_active.active_write[masked >> MEM_PAGE_SHIFT];
    if (!MEM_ENTRY_IS_RAM(base))
        return NULL;
    bool dt = (p->msr & PPC_MSR_DT) != 0;
    if (!dt) {
        if (dcbz_device(ea))
            return NULL;
    } else {
        if (g_mem_active.active_read ==
            g_mem_active.supervisor_read) // no logical maps: ppc_dxlate_dcbz rewrites the address
            return NULL;
        xl_out_t out;
        if (xlate(p, ea, (p->msr & PPC_MSR_PR) != 0, true, false, true, true, &out, NULL) != XL_OK ||
            (out.wimg & 0x6u) || dcbz_device(out.pa))
            return NULL;
    }
    return MEM_ENTRY_HOST(base, masked);
}

// ============================================================
// Instruction fetch
// ============================================================

// Refill the fetch window for pc and deliver the word there via *iw.
// MSR[IT] is checked BEFORE the segment's T bit (§6.8.2.2): with IT off
// this is the identity map read through the physical page table (never
// the mode-dependent SoA arrays).  Returns false when ISI was raised, or
// when the fetch itself bus-errored (the slow path then also zeroed the
// sprint's burndown, so the caller's loop ends and its epilogue delivers
// the machine check): the one test the loop already makes carries both.
bool ppc_fetch_fill(ppc_t *p, uint32_t pc, uint32_t *iw) {
    uint32_t page = pc & ~(uint32_t)MEM_PAGE_MASK;
    bool user = (p->msr & PPC_MSR_PR) != 0;
    uint32_t pa = pc;
    // LE-mode fetch munge (PEM §3.2.2): the instruction word is read from
    // pc ^ 4.  Cached in the window for the inline fast path; every MSR
    // write flushes the window, so a stale value cannot survive a mode
    // change.  Translation is unaffected (the munge stays inside the page).
    const uint32_t le_xor = (p->msr & PPC_MSR_LE) ? 4u : 0u;
    g_ppc_fetch.le_xor = le_xor;

    if (p->msr & PPC_MSR_IT) {
        // A fetch-TLB hit (its block is re-validated by the predecoded loop
        // before use)
        if (ppc_fetch_window_hit(p, p->msr, pc)) {
            *iw = LOAD_BE32((uint8_t *)(g_ppc_fetch.host_adjust + (pc ^ le_xor)));
            return true;
        }
        uint32_t tag = page | (user ? 2u : 0u) | 1u;
        ppc_ftlb_entry_t *fe = &p->ftlb[(pc >> MEM_PAGE_SHIFT) & (PPC_FTLB_SIZE - 1)];
        xl_out_t out;
        xl_result_t res = xlate(p, pc, user, false, true, true, false, &out, NULL);
        if (res == XL_IOSEG || res == XL_NOEXEC) {
            // T=1 fetch: the 601 raises ISI with NO SRR1 status bits
            // (quirk, Table 6-3 footnote); the 604 sets the architected
            // direct-store-fetch bit SRR1[3] (PEM Table 7-14), which is
            // also its bit for a fetch from a no-execute segment.
            ppc_exception(p, PPC_VEC_ISI, ppc_is_604(p) ? 0x10000000u : 0, pc);
            return false;
        }
        if (res == XL_PROT) {
            ppc_exception(p, PPC_VEC_ISI, 0x08000000u, pc);
            return false;
        }
        if (res != XL_OK) {
            // HTAB miss: SRR1 bit 1 ONLY ($40000000), on BOTH models.
            // Not bit 10 as well on the 601: the nanokernel's
            // InstStorageInt masks $40200000 — but it does
            // that with `andis. r8,r11,$4020` followed by `beq` (ROM
            // file offset $311878, the only such instruction in the
            // image), so either bit alone satisfies it.  Bit 10 is NOT
            // a page-fault bit, and Copland's GetFaultInformation reads
            // it as one of the two hard-error bits ($10200000) and
            // turns an ordinary instruction page fault into
            // kAccessException — which panics its kernel.  Two
            // independent guests only agree if a 601 leaves bit 10
            // clear for an HTAB miss; the 604's architected value is
            // bit 1 alone anyway.
            ppc_exception(p, PPC_VEC_ISI, 0x40000000u, pc);
            return false;
        }
        pa = out.pa;
        uint8_t *host = phys_host(pa & ~(uint32_t)MEM_PAGE_MASK);
        bool watched =
            (g_mem_active.logpoint_page_count && g_mem_active.logpoint_page_count[page >> MEM_PAGE_SHIFT]) ||
            (g_mem_active.logpoint_phys_page_count && g_mem_active.logpoint_phys_page_count[pa >> MEM_PAGE_SHIFT]);
        if (host && !watched) {
            uintptr_t adj = (uintptr_t)host - page;
            fe->tag = tag;
            fe->host_adjust = adj;
            fe->blk = NULL; // a new mapping: the block is looked up afresh
            g_ppc_fetch.lo = page;
            g_ppc_fetch.span = MEM_PAGE_SIZE;
            g_ppc_fetch.host_adjust = adj;
            g_ppc_fetch.blk = NULL;
            g_ppc_fetch.fe = fe;
            *iw = LOAD_BE32((uint8_t *)(adj + (pc ^ le_xor)));
            return true;
        }
    } else {
        uint32_t ppg = pa >> MEM_PAGE_SHIFT;
        uint8_t *host = phys_host(pa & ~(uint32_t)MEM_PAGE_MASK);
        bool watched = (g_mem_active.logpoint_page_count && g_mem_active.logpoint_page_count[ppg]) ||
                       (g_mem_active.logpoint_phys_page_count && g_mem_active.logpoint_phys_page_count[ppg]);
        if (host && !watched) {
            g_ppc_fetch.lo = page;
            g_ppc_fetch.span = MEM_PAGE_SIZE;
            g_ppc_fetch.host_adjust = (uintptr_t)host - page;
            g_ppc_fetch.blk = NULL;
            g_ppc_fetch.fe = NULL; // real mode: no fetch-TLB entry behind the window
            *iw = LOAD_BE32((uint8_t *)(g_ppc_fetch.host_adjust + (pc ^ le_xor)));
            return true;
        }
    }

    // Not host-backed (device window) or memory-logpointed: single-word
    // fetch through the physical slow path so logpoints and device
    // semantics stay honest.  No window: every fetch here re-resolves.
    g_ppc_fetch.span = 0;
    g_ppc_fetch.blk = NULL;
    g_ppc_fetch.fe = NULL;
    *iw = memory_read_uint32_slow((pa ^ le_xor) & g_mem_active.address_mask);
    return !g_bus_error_pending;
}

// ============================================================
// Debug surface
// ============================================================

// Side-effect-free translation for the debug interfaces (debug.mac, the
// disassembler view): no R/C updates, no fills, no exceptions.
// data=true follows the data-access rules (MSR[DT]), else fetch rules.
uint32_t ppc_mmu_translate_debug(ppc_t *p, uint32_t ea, bool data, bool *ok) {
    return ppc_mmu_translate_debug_ex(p, ea, data, (p->msr & PPC_MSR_PR) != 0, ok, NULL);
}

// The debugger's translation (machine.cpu.mmu.translate / walk / map):
// side-effect-free, following xlate's decision order, with the protection
// the queried key sees and, given a trace, every register and PTE group the
// search read.  A protection failure still resolves (retried with the
// supervisor key, as debug reads always have); only a true miss is invalid.
void ppc_mmu_debug_translate(ppc_t *p, uint32_t ea, bool data, bool user, mmu_xlate_t *x, mmu_trace_t *trace) {
    bool on = data ? (p->msr & PPC_MSR_DT) != 0 : (p->msr & PPC_MSR_IT) != 0;
    if (!data && !on) {
        mmu_xlate_identity(x, ea); // fetch with IT off is always direct
        return;
    }
    xl_debug_t dbg = {.trace = trace, .via = "page", .readable = true, .writable = true, .span_bits = 12};
    xl_out_t out;
    xl_result_t res = xlate(p, ea, user, false, !data, on, true, &out, &dbg);
    if (res == XL_PROT && xlate(p, ea, false, false, !data, on, true, &out, NULL) == XL_OK)
        res = XL_OK;
    x->valid = res == XL_OK;
    x->phys = x->valid ? out.pa : ea;
    x->via = dbg.via;
    x->space = NULL;
    x->access = mmu_access(dbg.readable, dbg.writable);
    x->translation_off = !on; // the live MSR[DR] (MSR[IT] for a fetch) is clear
    x->span_bits = dbg.span_bits;
    // A 604 BAT miss narrows a T=1 segment's or real mode's uniform region to
    // one BAT granule: a BAT elsewhere in the segment would win there.
    if (ppc_is_604(p) && on && dbg.span_bits > 17)
        x->span_bits = 17;
}

// ppc_mmu_translate_debug with the privilege given explicitly and, in *via,
// how the address resolved -- "identity", "bat", "segment" (a T=1
// direct-store segment) or "page" -- following xlate's decision order.
uint32_t ppc_mmu_translate_debug_ex(ppc_t *p, uint32_t ea, bool data, bool user, bool *ok, const char **via) {
    mmu_xlate_t x;
    ppc_mmu_debug_translate(p, ea, data, user, &x, NULL);
    if (ok)
        *ok = x.valid;
    if (via)
        *via = x.via;
    return x.phys;
}

// The 68k world's view: user data context with translation forced on,
// independent of where the sprint stopped (the nanokernel relocates
// logical low memory once the framebuffer claims physical 0, so a
// supervisor-context read of a 68k global lands in the frame buffer —
// debug.mac must always resolve against the user mapping).
uint32_t ppc_mmu_translate_mac(ppc_t *p, uint32_t ea, bool *ok) {
    xl_out_t out;
    if (ok)
        *ok = true;
    xl_result_t res = xlate(p, ea, true, false, false, true, true, &out, NULL);
    if (res == XL_OK)
        return out.pa;
    if (res == XL_PROT && xlate(p, ea, false, false, false, true, true, &out, NULL) == XL_OK)
        return out.pa;
    if (ok)
        *ok = false;
    return ea;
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

const class_desc_t ppc_mmu_class = {
    .name = "ppc_mmu",
    .doc = "The PowerPC MMU: translate, walk, map, descriptor and peek over the BATs, segments and page table",
    .members = ppc_mmu_members,
    .n_members = sizeof(ppc_mmu_members) / sizeof(ppc_mmu_members[0]),
};
