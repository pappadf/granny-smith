// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// predecode.c
// The predecoded-instruction page pool (predecode.h): allocation keyed by
// host page, round-robin eviction, sub-page invalidation driven by the
// memory layer's code-page marks, thrash demotion, the debug audit, and
// the `predecode` object-model node.  The decoders and executors that fill
// and run the entries live in the cores (cpu_pd_run.h, ppc_pd_run.c).

#include "predecode.h"

#include "debug.h"
#include "memory.h"
#include "object.h"
#include "object_order.h"
#include "scheduler.h"
#include "value.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// === Switches and tunables ===

static bool s_pd_enabled = true; // the predecoded executors (predecode.enabled=0: the switch cores)
static int s_pd_elide = 2; // flag-liveness elision level (68K): E2
static uint32_t s_pd_pool_cap = 2048; // blocks (16 KB of 68K entries + 4 KB shadow each)
static uint32_t s_pd_thrash_limit = 32; // stores into one page within the window before the ratio rule applies
static uint32_t s_pd_thrash_window = 4096; // the window, in pool lookups (page transitions)
static uint32_t s_pd_demote_hold = 65536; // pool lookups (page transitions) a demoted page stays on the generic tier
static uint32_t s_pd_thrash_ratio = 64; // stores × ratio > instructions retired from the page → demote (68K)
// PowerPC pages are never demoted (ratio 0).  The code a Mac writes and runs
// on PowerPC is the DR 68K emulator's translation cache: bursts of stores,
// then many executions.  Demoted, a page's executions go uncounted, so it is
// demoted again on its return with a doubled hold: on the pm8500 at the
// System 7.6 desktop the whole cache ended up generic (53 % of all
// instructions).  Without demotion that machine runs 20 % faster and no
// PowerPC bench row is slower (predecode.md section 3.13).
static uint32_t s_pd_thrash_ratio_ppc = 0;
pd_block_t *g_pd_current = NULL;

// === Pool state ===

pd_stats_t g_pd_stats;
uint32_t g_pd_blocks_live = 0;
const char *(*g_pd_id_name[2])(uint16_t id) = {NULL, NULL};
uint16_t g_pd_t0_first[2];

// Decodes per id and architecture (256 KB each; the histogram behind the
// specialization order of the T0 shapes).
static uint32_t *s_pd_hist[2];

void predecode_count_decode(pd_arch_t arch, uint16_t id) {
    if (!s_pd_hist[arch])
        s_pd_hist[arch] = (uint32_t *)calloc(65536, sizeof(uint32_t));
    if (s_pd_hist[arch])
        s_pd_hist[arch][id]++;
    g_pd_stats.decodes++;
}

static pd_block_t **s_pd_pool = NULL; // every block ever allocated, up to the cap
static uint32_t s_pd_pool_count = 0;
static uint32_t s_pd_pool_next = 0; // round-robin recycle cursor
static uint32_t s_pd_seq = 0; // allocation sequence

// Per code region: page → block slot, and the demotion stamp per page: the
// lookup count at which the page's hold expires (0 = never demoted). It is a
// full 64-bit lookup count, compared without truncation, so a page that was
// never demoted is never "held" however long the machine runs.
static pd_block_t **s_pd_slots[MEM_CODE_REGIONS_MAX];
static uint64_t *s_pd_demoted[MEM_CODE_REGIONS_MAX];
static uint8_t *s_pd_demote_count[MEM_CODE_REGIONS_MAX]; // demotions so far per page: the hold backs off
static uint32_t s_pd_slot_pages[MEM_CODE_REGIONS_MAX];
uint32_t g_pd_generation = 0; // g_mem_map_generation the slots belong to
pd_block_t *g_pd_tcache[PD_TCACHE_SIZE]; // predecode_find's page-transition cache
void (*g_pd_pool_freed_hook)(void *ctx) = NULL; // predecode_set_pool_cap freed the blocks
void *g_pd_pool_freed_ctx = NULL; // the hook's argument

bool predecode_enabled(void) {
    return s_pd_enabled;
}

void predecode_set_enabled(bool on) {
    s_pd_enabled = on;
    // A disabled pool hands out no blocks and holds none: detaching them also
    // unmarks their code pages, so stores there stop taking the invalidation
    // path while the switch core runs (an honest A/B comparison).
    if (!on)
        predecode_reset();
    memset(g_pd_tcache, 0, sizeof(g_pd_tcache));
}

int predecode_elide_level(void) {
    return s_pd_elide;
}

void predecode_set_elide(int level) {
    s_pd_elide = level < 0 ? 0 : level > 2 ? 2 : level;
}

void predecode_set_thrash(uint32_t limit, uint32_t window_lookups, uint32_t demote_hold_lookups) {
    s_pd_thrash_limit = limit;
    s_pd_thrash_window = window_lookups;
    s_pd_demote_hold = demote_hold_lookups;
}

void predecode_set_thrash_ratio(uint32_t ratio) {
    s_pd_thrash_ratio = ratio;
    s_pd_thrash_ratio_ppc = ratio;
}

// Forget the per-region slot tables (the regions they index are gone).
static void slots_reset(void) {
    for (int r = 0; r < MEM_CODE_REGIONS_MAX; r++) {
        free(s_pd_slots[r]);
        free(s_pd_demoted[r]);
        free(s_pd_demote_count[r]);
        s_pd_slots[r] = NULL;
        s_pd_demoted[r] = NULL;
        s_pd_demote_count[r] = NULL;
        s_pd_slot_pages[r] = 0;
    }
}

// Make sure region r has a slot table sized to the region.
static bool slots_ensure(int r) {
    if (s_pd_slots[r])
        return true;
    uint32_t pages = (uint32_t)((g_mem_code_regions[r].size + MEM_PAGE_SIZE - 1) >> MEM_PAGE_SHIFT);
    s_pd_slots[r] = (pd_block_t **)calloc(pages, sizeof(pd_block_t *));
    s_pd_demoted[r] = (uint64_t *)calloc(pages, sizeof(uint64_t));
    s_pd_demote_count[r] = (uint8_t *)calloc(pages, sizeof(uint8_t));
    if (!s_pd_slots[r] || !s_pd_demoted[r] || !s_pd_demote_count[r]) {
        free(s_pd_slots[r]);
        free(s_pd_demoted[r]);
        free(s_pd_demote_count[r]);
        s_pd_slots[r] = NULL;
        s_pd_demoted[r] = NULL;
        s_pd_demote_count[r] = NULL;
        return false;
    }
    s_pd_slot_pages[r] = pages;
    return true;
}

// Detach a block from its page: clear the slot and the code mark.
static void block_detach(pd_block_t *blk) {
    if (!blk->host)
        return;
    if (blk->region < MEM_CODE_REGIONS_MAX && s_pd_slots[blk->region] && blk->page < s_pd_slot_pages[blk->region] &&
        s_pd_slots[blk->region][blk->page] == blk)
        s_pd_slots[blk->region][blk->page] = NULL;
    memory_code_page_unmark(blk->host);
    blk->host = NULL;
    blk->thrashed = false;
    if (g_pd_current == blk)
        g_pd_current = NULL;
    if (g_pd_blocks_live)
        g_pd_blocks_live--;
}

void (*g_pd_tier_written_hook)(const uint8_t *host, uint32_t len);
void (*g_pd_tier_reset_hook)(void);

void predecode_reset(void) {
    if (g_pd_tier_reset_hook)
        g_pd_tier_reset_hook();
    for (uint32_t i = 0; i < s_pd_pool_count; i++)
        block_detach(s_pd_pool[i]);
    slots_reset();
    s_pd_pool_next = 0;
    g_pd_blocks_live = 0;
    g_pd_current = NULL;
    memset(g_pd_tcache, 0, sizeof(g_pd_tcache));
    memset(&g_pd_stats, 0, sizeof(g_pd_stats));
    for (int a = 0; a < 2; a++)
        if (s_pd_hist[a])
            memset(s_pd_hist[a], 0, 65536 * sizeof(uint32_t));
    g_pd_generation = g_mem_map_generation;
}

void predecode_set_pool_cap(uint32_t blocks) {
    if (blocks < 4)
        blocks = 4;
    predecode_reset(); // detach every block, then free the pool itself
    for (uint32_t i = 0; i < s_pd_pool_count; i++)
        free(s_pd_pool[i]);
    free(s_pd_pool);
    s_pd_pool = NULL;
    s_pd_pool_count = 0;
    s_pd_pool_cap = blocks;
    if (g_pd_pool_freed_hook)
        g_pd_pool_freed_hook(g_pd_pool_freed_ctx);
}

// Take a block for a new page: a fresh one below the cap, else the next
// round-robin victim (evicted from its page first).
static pd_block_t *block_take(void) {
    pd_block_t *blk;
    if (s_pd_pool_count < s_pd_pool_cap) {
        if (!s_pd_pool) {
            s_pd_pool = (pd_block_t **)calloc(s_pd_pool_cap, sizeof(pd_block_t *));
            if (!s_pd_pool)
                return NULL;
        }
        blk = (pd_block_t *)calloc(1, sizeof(pd_block_t));
        if (!blk)
            return NULL;
        s_pd_pool[s_pd_pool_count++] = blk;
        return blk;
    }
    // Round-robin over the whole pool: the least recently ALLOCATED page
    // goes (hot code pages allocate once and stay).
    blk = s_pd_pool[s_pd_pool_next];
    s_pd_pool_next = (s_pd_pool_next + 1) % s_pd_pool_count;
    if (blk->host) {
        block_detach(blk);
        g_pd_stats.evictions++;
    }
    return blk;
}

pd_block_t *predecode_lookup(uint8_t *host_page, uint32_t guest_lo, pd_arch_t arch) {
    if (!s_pd_enabled || !memory_predecode_ok())
        return NULL; // (a probed sprint gets here with either: all of it runs on the generic tier)
    if (__builtin_expect(g_mem_code_written_hook == NULL, 0))
        g_mem_code_written_hook = predecode_invalidate_host; // first use without the object node (unit tests)
    if (__builtin_expect(g_pd_generation != g_mem_map_generation, 0))
        predecode_reset(); // the regions changed under the pool: start over
    g_pd_stats.lookups++;
    uint32_t page;
    int r = memory_code_region_of(host_page, &page);
    if (r < 0) {
        g_pd_stats.lookup_noregion++;
        return NULL; // device window, card VRAM, declaration ROM: generic tier
    }
    if (!s_pd_slots[r] && !slots_ensure(r))
        return NULL;
    if (page >= s_pd_slot_pages[r])
        return NULL;
    pd_block_t *blk = s_pd_slots[r][page];
    if (blk) {
        if (__builtin_expect(blk->thrashed, 0)) {
            // Demote: the page mixes hot stores with code — back to the
            // generic tier (today's speed) until the hold expires.
            // The hold doubles with every demotion of the same page (a page
            // that keeps coming back and thrashing is a data page).
            uint8_t n = s_pd_demote_count[r] ? s_pd_demote_count[r][page] : 0;
            s_pd_demoted[r][page] = g_pd_stats.lookups + ((uint64_t)s_pd_demote_hold << (n < 8 ? n : 8));
            if (s_pd_demote_count[r] && n < 255)
                s_pd_demote_count[r][page] = n + 1;
            block_detach(blk);
            g_pd_stats.demotions++;
            return NULL;
        }
        if (__builtin_expect(blk->guest_lo != guest_lo, 0)) {
            // Another alias of the same host page (a ROM overlay, a 24-bit
            // mirror, a second BAT mapping): the entries' absolute targets
            // belong to the old alias — decode again for this one.
            memset(blk->e, 0, sizeof(blk->e));
            blk->e[blk->arch == PD_ARCH_PPC ? PD_ENTRIES_PPC : PD_ENTRIES_68K].id = PD_PAGE_END;
            blk->guest_lo = guest_lo;
            g_pd_stats.realiases++;
        }
        g_pd_tcache[predecode_tcache_slot(host_page)] = blk;
        return blk;
    }
    if (g_pd_stats.lookups < s_pd_demoted[r][page]) {
        g_pd_stats.lookup_held++;
        return NULL; // still held on the generic tier (hold expiry ahead of the lookup count)
    }
    blk = block_take();
    if (!blk)
        return NULL;
    blk->host = host_page;
    blk->guest_lo = guest_lo;
    blk->region = (uint32_t)r;
    blk->page = page;
    blk->seq = ++s_pd_seq;
    blk->writes = 0;
    blk->write_window = (uint32_t)g_pd_stats.lookups;
    blk->execs = 0;
    blk->enter_budget = 0;
    blk->arch = (uint32_t)arch;
    blk->thrashed = false;
    // All entries undecoded; the raw shadow is filled as entries decode.
    // The sentinel past the last entry catches a straight-line fall-through
    // off the page (an entry there would index the shadow out of bounds).
    memset(blk->e, 0, sizeof(blk->e));
    blk->e[arch == PD_ARCH_PPC ? PD_ENTRIES_PPC : PD_ENTRIES_68K].id = PD_PAGE_END;
    s_pd_slots[r][page] = blk;
    memory_code_page_mark(host_page); // suppress the page's write entries
    g_pd_stats.allocs++;
    g_pd_blocks_live++;
    g_pd_tcache[predecode_tcache_slot(host_page)] = blk;
    return blk;
}

// === Probed sprints =========================================================

pd_probe_t g_pd_probe;

void predecode_probe_start(uint32_t pc) {
    g_pd_probe = (pd_probe_t){.on = true, .first_pc = pc, .end = SCHED_PROBE_DUE};
}

void predecode_probe_enter(uint32_t pc, uint32_t slots, uint64_t folds) {
    g_pd_probe.at_first = pc == g_pd_probe.first_pc;
    g_pd_probe.first_slots = slots;
    g_pd_probe.first_folds = folds;
    if (!g_pd_probe.at_first)
        debug_note_pc(false); // an interrupt or a reset: the instruction there has not run
}

// Whether the sprint has not run an instruction yet: each takes a slot, or a
// fold
static bool probe_nothing_ran(uint32_t slots, uint64_t folds) {
    return g_pd_probe.at_first && slots == g_pd_probe.first_slots && folds == g_pd_probe.first_folds;
}

bool predecode_probe(uint32_t pc, uint32_t *instructions, uint64_t folds) {
    if (!g_pd_probe.on || (pc == g_pd_probe.first_pc && probe_nothing_ran(*instructions, folds)))
        return false;
    // Conditions and templates may read a device: that is an inspection, so
    // it charges the guest no bus time.
    uint32_t cpi_x256 = g_sprint_io.cpi_x256;
    g_sprint_io.cpi_x256 = 0; // (memory_io_penalty: disabled)
    bool stop = debug_break_and_trace();
    g_sprint_io.cpi_x256 = cpi_x256;
    if (!stop && *instructions > 0)
        return false;
    // Stopped by the breakpoint, or the sprint ended by what the probe ran
    memory_end_sprint(instructions);
    g_pd_probe.end = stop ? SCHED_PROBE_STOP : SCHED_PROBE_DONE;
    g_pd_probe.end_pc = pc;
    return true;
}

bool predecode_probe_unmarked(uint32_t pc, uint32_t *instructions, uint64_t folds) {
    return debug_probe_site(pc, NULL) && predecode_probe(pc, instructions, folds);
}

void predecode_probe_redirected(uint32_t slots, uint64_t folds) {
    if (g_pd_probe.on && probe_nothing_ran(slots, folds)) {
        g_pd_probe.at_first = false;
        debug_note_pc(false);
    }
}

uint32_t predecode_probe_finish(uint32_t pc) {
    g_pd_probe.on = false;
    // Probed there, but the sprint's exit moved the PC since
    if (g_pd_probe.end == SCHED_PROBE_DONE && pc != g_pd_probe.end_pc)
        return SCHED_PROBE_DUE;
    return g_pd_probe.end;
}

void predecode_remark(void) {
    for (uint32_t i = 0; i < s_pd_pool_count; i++) {
        pd_block_t *blk = s_pd_pool[i];
        // (All but the sentinel.  The loop may be running from the block: it
        // works on a copy of the entry it dispatched.)
        if (blk->host)
            memset(blk->e, 0, (blk->arch == PD_ARCH_PPC ? PD_ENTRIES_PPC : PD_ENTRIES_68K) * sizeof(blk->e[0]));
    }
}

void predecode_sites_changed(void) {
    predecode_remark();
    if (g_pd_tier_reset_hook)
        g_pd_tier_reset_hook();
}

void predecode_site_added(uint32_t pc) {
    uint32_t guest_lo = pc & ~(uint32_t)MEM_PAGE_MASK;
    for (uint32_t i = 0; i < s_pd_pool_count; i++) {
        pd_block_t *blk = s_pd_pool[i];
        if (!blk->host || blk->guest_lo != guest_lo)
            continue;
        // The entry, and those before it whose elision counted on it
        bool ppc = blk->arch == PD_ARCH_PPC;
        uint32_t idx = (pc & MEM_PAGE_MASK) >> (ppc ? 2 : 1);
        uint32_t back = ppc ? PD_INVALIDATE_BACK_PPC : PD_INVALIDATE_BACK_68K;
        for (uint32_t k = idx >= back ? idx - back : 0; k <= idx; k++)
            blk->e[k].id = PD_UNDECODED;
    }
    if (g_pd_tier_reset_hook)
        g_pd_tier_reset_hook();
}

#ifdef PD_PROFILE
// === Page-heat profiler (EXTRA_CFLAGS=-DPD_PROFILE; the JIT proposal's
// Phase 0 measurements) ===
//
// Per host code page: instructions retired from it on the predecoded tier,
// visits (a run of instructions from one page, entry to exit or sprint
// end: what one call of a page translation would execute), stores into it
// and the stores that reset decoded entries.  An "epoch" is the life of
// one version of the page, between such resets: a translation made when
// the page reaches a heat threshold covers the rest of its epoch, so for
// each threshold the profiler counts the epochs that reach it (one
// translation each) and the instructions they retire after reaching it.

#define PD_PROF_SLOTS   (1u << 16)
#define PD_PROF_NTHRESH 4
static const uint64_t s_prof_thresh[PD_PROF_NTHRESH] = {16384, 65536, 262144, 1048576};

typedef struct pd_prof_page {
    const uint8_t *host;
    uint32_t guest_lo;
    uint32_t arch;
    uint64_t instr;
    uint64_t visits;
    uint64_t stores;
    uint64_t invals;
    uint64_t exact; // ...of which the stored words themselves were decoded
    uint64_t epoch_instr;
    uint64_t epoch_exact_instr; // the epoch when only exact stores end it
} pd_prof_page_t;

static pd_prof_page_t *s_prof;
static uint32_t s_prof_used;
static uint64_t s_prof_trans[PD_PROF_NTHRESH], s_prof_covered[PD_PROF_NTHRESH];
static uint64_t s_prof_trans_x[PD_PROF_NTHRESH], s_prof_covered_x[PD_PROF_NTHRESH]; // epochs ended by exact stores
static uint64_t s_prof_visit_hist[33][2]; // log2(visit length): visits, instructions
static uint64_t s_prof_sprint_hist[33][2]; // log2(sprint budget): sprints, budget
static uint64_t s_prof_slow0, s_prof_generic0;
// The instruction count at the last transition.
static uint64_t s_prof_count;
// Page entries that follow a visit of another page in the same sprint, and
// how many of those stay within the same 64 KB and the same 1 MB of guest
// address space (what a translation unit larger than a page would keep
// inside one call).
static uint32_t s_prof_last_guest = 1; // guest page of the last visit (odd: none this sprint)
static uint64_t s_prof_hops, s_prof_hops_64k, s_prof_hops_1m;
uint64_t g_pd_prof_slow_in_block;
uint64_t *g_pd_prof_exec;

static inline uint32_t prof_log2(uint32_t n) {
    return n ? 32u - (uint32_t)__builtin_clz(n) : 0u;
}

static pd_prof_page_t *prof_page(const pd_block_t *blk) {
    if (!s_prof) {
        s_prof = calloc(PD_PROF_SLOTS, sizeof *s_prof);
        if (!s_prof)
            return NULL;
    }
    uint32_t i = (uint32_t)(((uintptr_t)blk->host >> 12) * 2654435761u) & (PD_PROF_SLOTS - 1);
    for (uint32_t probe = 0; probe < PD_PROF_SLOTS; probe++, i = (i + 1) & (PD_PROF_SLOTS - 1)) {
        pd_prof_page_t *pp = &s_prof[i];
        if (pp->host == blk->host)
            return pp;
        if (!pp->host) {
            if (s_prof_used >= PD_PROF_SLOTS / 2)
                return NULL; // full enough: stop adding pages
            s_prof_used++;
            pp->host = blk->host;
            pp->guest_lo = blk->guest_lo;
            pp->arch = blk->arch;
            return pp;
        }
    }
    return NULL;
}

void pd_prof_mark(void) {
    s_prof_count = cpu_instr_count();
}

// `slots` (the budget the visit consumed) also counts slots the scheduler
// took off the sprint when an earlier event arrived (reconcile_sprint), so
// the visit's length comes from the instruction count instead (which
// already leaves out the slots I/O stalls burned and the ones an ended
// sprint left unrun).
void pd_prof_entry(const pd_block_t *blk) {
    if (s_prof_last_guest & 1)
        return;
    s_prof_hops++;
    s_prof_hops_64k += ((blk->guest_lo ^ s_prof_last_guest) >> 16) == 0;
    s_prof_hops_1m += ((blk->guest_lo ^ s_prof_last_guest) >> 20) == 0;
}

void pd_prof_visit(const pd_block_t *blk, uint32_t slots) {
    (void)slots;
    uint64_t now = cpu_instr_count();
    uint32_t n = now > s_prof_count ? (uint32_t)(now - s_prof_count) : 0;
    if (!n)
        return;
    pd_prof_page_t *pp = prof_page(blk);
    if (!pp)
        return;
    pp->instr += n;
    pp->epoch_instr += n;
    pp->epoch_exact_instr += n;
    pp->visits++;
    s_prof_last_guest = blk->guest_lo;
    uint32_t b = prof_log2(n);
    s_prof_visit_hist[b][0]++;
    s_prof_visit_hist[b][1] += n;
}

void pd_prof_sprint(uint32_t budget) {
    pd_prof_mark(); // the sprint's counters start afresh
    s_prof_last_guest = 1;
    uint32_t b = prof_log2(budget);
    s_prof_sprint_hist[b][0]++;
    s_prof_sprint_hist[b][1] += budget;
}

static void prof_epoch_end(uint64_t epoch_instr, uint64_t *trans, uint64_t *covered) {
    for (int t = 0; t < PD_PROF_NTHRESH; t++)
        if (epoch_instr >= s_prof_thresh[t]) {
            trans[t]++;
            covered[t] += epoch_instr - s_prof_thresh[t];
        }
}

static void prof_store(const pd_block_t *blk, bool reset, bool exact) {
    pd_prof_page_t *pp = prof_page(blk);
    if (!pp)
        return;
    pp->stores++;
    if (reset) {
        pp->invals++;
        prof_epoch_end(pp->epoch_instr, s_prof_trans, s_prof_covered);
        pp->epoch_instr = 0;
    }
    if (exact) {
        pp->exact++;
        prof_epoch_end(pp->epoch_exact_instr, s_prof_trans_x, s_prof_covered_x);
        pp->epoch_exact_instr = 0;
    }
}

static void prof_reset(void) {
    if (s_prof)
        memset(s_prof, 0, PD_PROF_SLOTS * sizeof *s_prof);
    s_prof_used = 0;
    memset(s_prof_trans, 0, sizeof s_prof_trans);
    memset(s_prof_covered, 0, sizeof s_prof_covered);
    memset(s_prof_trans_x, 0, sizeof s_prof_trans_x);
    memset(s_prof_covered_x, 0, sizeof s_prof_covered_x);
    memset(s_prof_visit_hist, 0, sizeof s_prof_visit_hist);
    memset(s_prof_sprint_hist, 0, sizeof s_prof_sprint_hist);
    g_pd_prof_slow_in_block = 0;
    if (!g_pd_prof_exec)
        g_pd_prof_exec = calloc(65536, sizeof *g_pd_prof_exec);
    else
        memset(g_pd_prof_exec, 0, 65536 * sizeof *g_pd_prof_exec);
    s_prof_hops = s_prof_hops_64k = s_prof_hops_1m = 0;
    s_prof_slow0 = g_mem_slowpath_count;
    s_prof_generic0 = g_pd_stats.generic_steps;
}

static int prof_cmp(const void *a, const void *b) {
    const pd_prof_page_t *x = a, *y = b;
    return x->instr < y->instr ? 1 : x->instr > y->instr ? -1 : 0;
}

// Write the profile as one JSON object.  The open epochs count as ended
// here (without changing the live counters).
static bool prof_write(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f)
        return false;
    uint64_t trans[PD_PROF_NTHRESH], covered[PD_PROF_NTHRESH], trans_x[PD_PROF_NTHRESH], covered_x[PD_PROF_NTHRESH];
    memcpy(trans, s_prof_trans, sizeof trans);
    memcpy(covered, s_prof_covered, sizeof covered);
    memcpy(trans_x, s_prof_trans_x, sizeof trans_x);
    memcpy(covered_x, s_prof_covered_x, sizeof covered_x);
    pd_prof_page_t *pages = calloc(s_prof_used ? s_prof_used : 1, sizeof *pages);
    uint32_t n = 0;
    for (uint32_t i = 0; s_prof && pages && i < PD_PROF_SLOTS; i++)
        if (s_prof[i].host) {
            prof_epoch_end(s_prof[i].epoch_instr, trans, covered);
            prof_epoch_end(s_prof[i].epoch_exact_instr, trans_x, covered_x);
            pages[n++] = s_prof[i];
        }
    if (pages)
        qsort(pages, n, sizeof *pages, prof_cmp);
    fprintf(f, "{\"slowpath\":%llu,\"slowpath_in_block\":%llu,\"generic_steps\":%llu,",
            (unsigned long long)(g_mem_slowpath_count - s_prof_slow0), (unsigned long long)g_pd_prof_slow_in_block,
            (unsigned long long)(g_pd_stats.generic_steps - s_prof_generic0));
    fprintf(f, "\"hops\":%llu,\"hops_64k\":%llu,\"hops_1m\":%llu,", (unsigned long long)s_prof_hops,
            (unsigned long long)s_prof_hops_64k, (unsigned long long)s_prof_hops_1m);
    fprintf(f, "\"thresholds\":[");
    for (int t = 0; t < PD_PROF_NTHRESH; t++)
        fprintf(f, "%s{\"heat\":%llu,\"translations\":%llu,\"covered\":%llu}", t ? "," : "",
                (unsigned long long)s_prof_thresh[t], (unsigned long long)trans[t], (unsigned long long)covered[t]);
    fprintf(f, "],\"thresholds_exact\":[");
    for (int t = 0; t < PD_PROF_NTHRESH; t++)
        fprintf(f, "%s{\"heat\":%llu,\"translations\":%llu,\"covered\":%llu}", t ? "," : "",
                (unsigned long long)s_prof_thresh[t], (unsigned long long)trans_x[t], (unsigned long long)covered_x[t]);
    fprintf(f, "],\"visit_hist\":[");
    for (int b = 0; b < 33; b++)
        fprintf(f, "%s[%llu,%llu]", b ? "," : "", (unsigned long long)s_prof_visit_hist[b][0],
                (unsigned long long)s_prof_visit_hist[b][1]);
    fprintf(f, "],\"sprint_hist\":[");
    for (int b = 0; b < 33; b++)
        fprintf(f, "%s[%llu,%llu]", b ? "," : "", (unsigned long long)s_prof_sprint_hist[b][0],
                (unsigned long long)s_prof_sprint_hist[b][1]);
    // Executed entries per id (PowerPC), with the id's name: which shapes
    // the code spends its instructions on, T0 and T1 alike
    fprintf(f, "],\"exec\":[");
    bool first = true;
    for (uint32_t id = 0; g_pd_prof_exec && id < 65536; id++) {
        if (!g_pd_prof_exec[id])
            continue;
        const char *name = g_pd_id_name[PD_ARCH_PPC] ? g_pd_id_name[PD_ARCH_PPC]((uint16_t)id) : NULL;
        fprintf(f, "%s[%u,\"%s\",%llu,%d]", first ? "" : ",", id, name ? name : "?",
                (unsigned long long)g_pd_prof_exec[id], id > g_pd_t0_first[PD_ARCH_PPC]);
        first = false;
    }
    fprintf(f, "],\"pages\":[");
    for (uint32_t i = 0; i < n; i++)
        fprintf(f,
                "%s\n{\"guest\":%u,\"arch\":%u,\"instr\":%llu,\"visits\":%llu,\"stores\":%llu,\"invals\":%llu,"
                "\"exact\":%llu}",
                i ? "," : "", pages[i].guest_lo, pages[i].arch, (unsigned long long)pages[i].instr,
                (unsigned long long)pages[i].visits, (unsigned long long)pages[i].stores,
                (unsigned long long)pages[i].invals, (unsigned long long)pages[i].exact);
    fprintf(f, "]}\n");
    free(pages);
    return fclose(f) == 0;
}
#endif // PD_PROFILE

void predecode_invalidate_host(const uint8_t *host, uint32_t len) {
    if (len == 0)
        return;
#ifdef __EMSCRIPTEN__ // (a tier above the pool exists only there)
    if (g_pd_tier_written_hook)
        g_pd_tier_written_hook(host, len);
#endif
    uint32_t page;
    int r = memory_code_region_of(host, &page);
    if (r < 0 || !s_pd_slots[r] || page >= s_pd_slot_pages[r])
        return;
    pd_block_t *blk = s_pd_slots[r][page];
    if (!blk)
        return;
    uint32_t off = (uint32_t)((uintptr_t)host - (uintptr_t)blk->host);
    uint32_t end = off + len; // exclusive; the memory layer splits ranges per page
    if (end > MEM_PAGE_SIZE)
        end = MEM_PAGE_SIZE;
    uint32_t first, last;
    if (blk->arch == PD_ARCH_PPC) {
        // An entry is decoded from its own word alone: no look-back.
        _Static_assert(PD_INVALIDATE_BACK_PPC == 0, "a PowerPC look-back needs its subtraction back here");
        first = off >> 2;
        last = (end - 1) >> 2;
    } else {
        // An entry's decision depends on its own words and, through the
        // elision pass, on its successor's: reset the longest instruction's
        // worth of predecessors too.
        first = off >> 1;
        last = (end - 1) >> 1;
        first = first >= PD_INVALIDATE_BACK_68K ? first - PD_INVALIDATE_BACK_68K : 0;
    }
    bool any = false;
#ifdef PD_PROFILE
    // Whether a word the store itself wrote was decoded (rather than only
    // the entry before it, which the reset also covers): a translation of
    // the decoded words needs to change only then.
    bool exact = false;
    if (blk->arch == PD_ARCH_PPC)
        for (uint32_t i = off >> 2; i <= last; i++)
            exact |= blk->e[i].id != PD_UNDECODED;
#endif
    for (uint32_t i = first; i <= last; i++) {
        if (blk->e[i].id != PD_UNDECODED) {
            blk->e[i].id = PD_UNDECODED;
            any = true;
        }
    }
    if (any)
        g_pd_stats.invalidations++;
#ifdef PD_PROFILE
    prof_store(blk, any, exact);
#endif
    // Thrash detector: stores into this page within a window of page
    // transitions.  The page keeps its block until the CPU's next lookup
    // (its executor may be running from it right now).
    uint32_t now = (uint32_t)g_pd_stats.lookups;
    // The sprint budget is only readable while an executor is running from
    // a block: the pointer the executors publish is their caller's local
    // and dangles once the sprint returns (a DMA or debug write between
    // sprints must not read it).
    uint32_t budget = (blk == g_pd_current && g_bus_error_instr_ptr) ? *g_bus_error_instr_ptr : 0;
    if (now - blk->write_window > s_pd_thrash_window) {
        blk->write_window = now; // a fresh window starts at this store
        blk->writes = 0;
        blk->execs = 0;
        if (blk == g_pd_current)
            blk->enter_budget = budget;
    }
    // Instructions retired from the page this window, including the ones
    // of the current visit (the executor may be storing into its own page).
    uint32_t execs = blk->execs;
    if (blk == g_pd_current)
        execs += blk->enter_budget - budget;
    uint32_t ratio = blk->arch == PD_ARCH_PPC ? s_pd_thrash_ratio_ppc : s_pd_thrash_ratio;
    if (++blk->writes > s_pd_thrash_limit && (uint64_t)blk->writes * ratio > execs)
        blk->thrashed = true;
    // A PowerPC page that takes stores and retires nothing in the window is
    // data beside a stale decode (memory that held code, reused for data):
    // its mark sends every store through this path, and a page nothing runs
    // from never reaches the lookup that acts on `thrashed`.  Released here,
    // not demoted: no hold, and the next execution there decodes it afresh.
    // (On Quake III's demo 487 M stores reached the coherence hooks, nearly
    // all into a dozen such pages, from translated code.)
    if (blk->arch == PD_ARCH_PPC && blk != g_pd_current && blk->writes > s_pd_thrash_limit && execs == 0) {
        block_detach(blk);
        g_pd_stats.data_releases++;
    }
}

#ifdef GS_DEBUG
// The single most important check of the design: a dispatched entry whose
// raw words no longer match memory means a writer bypassed the marks.
void predecode_audit_fail(const pd_block_t *blk, uint32_t idx, uint32_t words) {
    uint32_t gran = blk->arch == PD_ARCH_PPC ? 4u : 2u;
    fprintf(stderr, "predecode: coherence audit failed: host page %p entry %u (%u word%s) region %u page %u\n",
            (const void *)blk->host, idx, words, words == 1 ? "" : "s", blk->region, blk->page);
    for (uint32_t w = 0; w < words; w++) {
        uint32_t off = (idx + w) * gran;
        uint32_t cached = blk->arch == PD_ARCH_PPC ? blk->raw32[idx + w] : blk->raw16[idx + w];
        uint32_t live = blk->arch == PD_ARCH_PPC ? LOAD_BE32(blk->host + off) : LOAD_BE16(blk->host + off);
        fprintf(stderr, "  +%03X cached %0*X live %0*X\n", off, (int)gran * 2, cached, (int)gran * 2, live);
    }
    assert(!"predecode coherence audit failed");
    abort();
}
#endif

// === Object model: `predecode` (root sibling of `machine`) ===

static value_t pd_attr_enabled(struct object *self, const member_t *m) {
    (void)self;
    (void)m;
    return val_uint(1, s_pd_enabled ? 1 : 0);
}

static value_t pd_set_enabled(struct object *self, const member_t *m, value_t in) {
    (void)self;
    (void)m;
    predecode_set_enabled((in.u & 1u) != 0);
    return val_none();
}

static value_t pd_attr_elide(struct object *self, const member_t *m) {
    (void)self;
    (void)m;
    return val_uint(1, (uint64_t)s_pd_elide);
}

static value_t pd_set_elide(struct object *self, const member_t *m, value_t in) {
    (void)self;
    (void)m;
    predecode_set_elide((int)in.u);
    predecode_reset(); // decisions already baked into entries follow the old level
    return val_none();
}

// Tunables and counters share one getter/setter pair keyed on user_data.
enum {
    PDA_POOL_CAP = 1,
    PDA_THRASH_LIMIT,
    PDA_THRASH_WINDOW,
    PDA_DEMOTE_HOLD,
    PDA_BLOCKS,
    PDA_LOOKUPS,
    PDA_ALLOCS,
    PDA_EVICTIONS,
    PDA_DECODES,
    PDA_INVALIDATIONS,
    PDA_DEMOTIONS,
    PDA_DATA_RELEASES,
    PDA_ELIDED,
    PDA_FUSED,
    PDA_SUPPRESSED_WRITES,
    PDA_THRASH_RATIO,
    PDA_THRASH_RATIO_PPC,
    PDA_REALIASES,
    PDA_GENERIC_STEPS,
    PDA_GENERIC_CROSS,
    PDA_GENERIC_DECLINED,
    PDA_RELOOKUP_NOMAP,
    PDA_RELOOKUP_NOPOOL,
    PDA_LOOKUP_NOREGION,
    PDA_LOOKUP_HELD,
};

static value_t pd_attr_get(struct object *self, const member_t *m) {
    (void)self;
    switch ((int)(uintptr_t)m->attr.user_data) {
    case PDA_POOL_CAP:
        return val_uint(4, s_pd_pool_cap);
    case PDA_THRASH_LIMIT:
        return val_uint(4, s_pd_thrash_limit);
    case PDA_THRASH_WINDOW:
        return val_uint(4, s_pd_thrash_window);
    case PDA_DEMOTE_HOLD:
        return val_uint(4, s_pd_demote_hold);
    case PDA_BLOCKS:
        return val_uint(4, g_pd_blocks_live);
    case PDA_LOOKUPS:
        return val_uint(8, g_pd_stats.lookups);
    case PDA_ALLOCS:
        return val_uint(8, g_pd_stats.allocs);
    case PDA_EVICTIONS:
        return val_uint(8, g_pd_stats.evictions);
    case PDA_DECODES:
        return val_uint(8, g_pd_stats.decodes);
    case PDA_INVALIDATIONS:
        return val_uint(8, g_pd_stats.invalidations);
    case PDA_DEMOTIONS:
        return val_uint(8, g_pd_stats.demotions);
    case PDA_DATA_RELEASES:
        return val_uint(8, g_pd_stats.data_releases);
    case PDA_ELIDED:
        return val_uint(8, g_pd_stats.elided);
    case PDA_FUSED:
        return val_uint(8, g_pd_stats.fused);
    case PDA_SUPPRESSED_WRITES:
        return val_uint(8, g_mem_code_write_count);
    case PDA_THRASH_RATIO:
        return val_uint(4, s_pd_thrash_ratio);
    case PDA_THRASH_RATIO_PPC:
        return val_uint(4, s_pd_thrash_ratio_ppc);
    case PDA_REALIASES:
        return val_uint(8, g_pd_stats.realiases);
    case PDA_GENERIC_STEPS:
        return val_uint(8, g_pd_stats.generic_steps);
    case PDA_GENERIC_CROSS:
        return val_uint(8, g_pd_stats.generic_cross);
    case PDA_GENERIC_DECLINED:
        return val_uint(8, g_pd_stats.generic_declined);
    case PDA_RELOOKUP_NOMAP:
        return val_uint(8, g_pd_stats.relookup_nomap);
    case PDA_RELOOKUP_NOPOOL:
        return val_uint(8, g_pd_stats.relookup_nopool);
    case PDA_LOOKUP_NOREGION:
        return val_uint(8, g_pd_stats.lookup_noregion);
    case PDA_LOOKUP_HELD:
        return val_uint(8, g_pd_stats.lookup_held);
    default:
        return val_err("unknown predecode attribute");
    }
}

static value_t pd_attr_set(struct object *self, const member_t *m, value_t in) {
    (void)self;
    switch ((int)(uintptr_t)m->attr.user_data) {
    case PDA_POOL_CAP:
        if (in.u < 16 || in.u > 65536)
            return val_err("pool_cap must be 16..65536 blocks");
        predecode_set_pool_cap((uint32_t)in.u);
        return val_none();
    case PDA_THRASH_LIMIT:
        s_pd_thrash_limit = (uint32_t)in.u;
        return val_none();
    case PDA_THRASH_WINDOW:
        s_pd_thrash_window = (uint32_t)in.u;
        return val_none();
    case PDA_DEMOTE_HOLD:
        s_pd_demote_hold = (uint32_t)in.u;
        return val_none();
    case PDA_THRASH_RATIO:
        s_pd_thrash_ratio = (uint32_t)in.u;
        return val_none();
    case PDA_THRASH_RATIO_PPC:
        s_pd_thrash_ratio_ppc = (uint32_t)in.u;
        return val_none();
    default:
        return val_err("read-only predecode attribute");
    }
}

// `predecode.hist([top])` — print the most-decoded ids (static shape
// frequency of the code executed so far) with their names and tier.
static value_t pd_method_hist(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    uint32_t top = (argc >= 1 && argv[0].u > 0) ? (uint32_t)argv[0].u : 40u;
    for (int a = 0; a < 2; a++) {
        if (!s_pd_hist[a])
            continue;
        uint64_t total = 0;
        for (uint32_t i = 0; i < 65536; i++)
            total += s_pd_hist[a][i];
        if (!total)
            continue;
        printf("%s: %llu decoded entries\n", a == PD_ARCH_PPC ? "ppc" : "68k", (unsigned long long)total);
        for (uint32_t n = 0; n < top; n++) {
            uint32_t best = 0, best_i = 0;
            for (uint32_t i = 0; i < 65536; i++)
                if (s_pd_hist[a][i] > best) {
                    best = s_pd_hist[a][i];
                    best_i = i;
                }
            if (!best)
                break;
            const char *name = g_pd_id_name[a] ? g_pd_id_name[a]((uint16_t)best_i) : NULL;
            printf("  %5.1f%% %9u  %-5u %s\n", 100.0 * best / (double)total, best, best_i, name ? name : "?");
            s_pd_hist[a][best_i] = 0; // consumed; the histogram is a diagnostic snapshot
        }
    }
    return val_none();
}

static const arg_decl_t pd_hist_args[] = {
    {.name = "top", .kind = VK_UINT, .validation_flags = OBJ_ARG_OPTIONAL, .doc = "entries to print (default 40)"},
};

#ifdef PD_PROFILE
static value_t pd_method_profile(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    (void)argc;
    if (!prof_write(argv[0].s))
        return val_err("predecode.profile: cannot write %s", argv[0].s);
    return val_none();
}

static value_t pd_method_profile_reset(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    (void)argc;
    (void)argv;
    prof_reset();
    return val_none();
}

static const arg_decl_t pd_profile_args[] = {
    {.name = "path", .kind = VK_STRING, .doc = "file to write the JSON profile to"},
};
#endif

static value_t pd_method_reset(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    (void)argc;
    (void)argv;
    predecode_reset();
    return val_none();
}

#define PD_ATTR_RW(name_, id_, doc_)                                                                                   \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = name_, .doc = doc_, .attr = {                                                         \
            .type = VK_UINT,                                                                                           \
            .get = pd_attr_get,                                                                                        \
            .set = pd_attr_set,                                                                                        \
            .user_data = (const void *)(uintptr_t)(id_)                                                                \
        }                                                                                                              \
    }
// A read-only counter, shown only under the Advanced toggle.
#define PD_ATTR_RO(name_, id_, doc_)                                                                                   \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = name_, .doc = doc_, .flags = M_CAT_ADVANCED, .attr = {                                \
            .type = VK_UINT,                                                                                           \
            .get = pd_attr_get,                                                                                        \
            .set = NULL,                                                                                               \
            .user_data = (const void *)(uintptr_t)(id_)                                                                \
        }                                                                                                              \
    }

static const member_t predecode_members[] = {
    {.kind = MK_ATTR,
     .name = "enabled",
     .doc = "1 = the predecoded executors run the main CPU; 0 = the switch cores (A/B from the shell)",
     .attr = {.type = VK_UINT, .get = pd_attr_enabled, .set = pd_set_enabled}                             },
    {.kind = MK_ATTR,
     .name = "elide",
     .doc = "68K flag-liveness elision level: 0 off, 1 register-only definers (E1), 2 memory forms too (E2)",
     .attr = {.type = VK_UINT, .get = pd_attr_elide, .set = pd_set_elide}                                 },
    PD_ATTR_RW("pool_cap", PDA_POOL_CAP, "maximum blocks in the pool (setting it drops every block)"),
    PD_ATTR_RW("thrash_limit", PDA_THRASH_LIMIT, "stores into one code page within thrash_window before it is demoted"),
    PD_ATTR_RW("thrash_window", PDA_THRASH_WINDOW, "the demotion window, in page transitions"),
    PD_ATTR_RW("demote_hold", PDA_DEMOTE_HOLD, "page transitions a demoted page stays on the generic tier"),
    PD_ATTR_RW("thrash_ratio", PDA_THRASH_RATIO,
               "68K: demote when stores x ratio exceed the instructions the page retired in the window"),
    PD_ATTR_RW("thrash_ratio_ppc", PDA_THRASH_RATIO_PPC,
               "PowerPC: the same rule's ratio (lower: blocks are worth more)"),
    PD_ATTR_RO("blocks", PDA_BLOCKS, "blocks currently holding a code page"),
    PD_ATTR_RO("lookups", PDA_LOOKUPS, "page transitions that consulted the pool"),
    PD_ATTR_RO("allocs", PDA_ALLOCS, "blocks allocated"),
    PD_ATTR_RO("evictions", PDA_EVICTIONS, "blocks recycled under pool pressure"),
    PD_ATTR_RO("decodes", PDA_DECODES, "entries decoded"),
    PD_ATTR_RO("invalidations", PDA_INVALIDATIONS, "stores that reset at least one cached entry"),
    PD_ATTR_RO("demotions", PDA_DEMOTIONS, "blocks released for thrashing"),
    PD_ATTR_RO("data_releases", PDA_DATA_RELEASES,
               "PowerPC blocks released at a store: stores, and nothing retired from the page, in the window"),
    PD_ATTR_RO("elided", PDA_ELIDED, "entries retargeted to a no-flags twin"),
    PD_ATTR_RO("fused", PDA_FUSED, "68K entries fused with the branch behind them"),
    PD_ATTR_RO("realiases", PDA_REALIASES, "blocks re-decoded because their host page ran at another guest address"),
    PD_ATTR_RO("generic_steps", PDA_GENERIC_STEPS, "instructions run through the generic tier"),
    PD_ATTR_RO("generic_cross", PDA_GENERIC_CROSS, "...of which page-straddling instructions"),
    PD_ATTR_RO("generic_declined", PDA_GENERIC_DECLINED, "...of which shapes the classifier declined"),
    PD_ATTR_RO("relookup_nomap", PDA_RELOOKUP_NOMAP, "page transitions with no fast-path read entry for the PC"),
    PD_ATTR_RO("relookup_nopool", PDA_RELOOKUP_NOPOOL, "page transitions the pool declined (no region, held, full)"),
    PD_ATTR_RO("lookup_noregion", PDA_LOOKUP_NOREGION, "...of which the host page lies in no code region"),
    PD_ATTR_RO("lookup_held", PDA_LOOKUP_HELD, "...of which the page is demoted and held"),
    PD_ATTR_RO("suppressed_writes", PDA_SUPPRESSED_WRITES,
               "guest stores that hit a code page (slow path + invalidate)"),
    {.kind = MK_METHOD,
     .name = "hist",
     .doc = "Print the most-decoded ids with their names (static shape histogram; consumes the counts)",
     .method = {.args = pd_hist_args, .nargs = 1, .result = VK_NONE, .fn = pd_method_hist}                },
#ifdef PD_PROFILE
    {.kind = MK_METHOD,
     .name = "profile",
     .doc = "Write the page-heat profile since profile_reset as JSON (PD_PROFILE builds)",
     .method = {.args = pd_profile_args, .nargs = 1, .result = VK_NONE, .fn = pd_method_profile}          },
    {.kind = MK_METHOD,
     .name = "profile_reset",
     .doc = "Zero the page-heat profile (PD_PROFILE builds)",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = pd_method_profile_reset}               },
#endif
    {.kind = MK_METHOD,
     .name = "reset",
     .doc = "Drop every block and zero the counters",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = pd_method_reset, .ui_flags = MM_MUTATE}},
};

static const class_desc_t predecode_class = {
    .name = "predecode",
    .doc = "The predecoded executors: on/off against the switch cores, tuning, counters and the decode histogram",
    .members = predecode_members,
    .n_members = sizeof(predecode_members) / sizeof(predecode_members[0]),
};

static struct object *s_predecode_object = NULL;

void predecode_object_install(void) {
    if (s_predecode_object)
        return;
    s_predecode_object = object_new(&predecode_class, NULL, "predecode");
    if (s_predecode_object) {
        object_set_label(s_predecode_object, "Predecode");
        // Beside `pacing`: another host-side execution setting, and like it
        // an advanced node in a tree.
        object_set_order(s_predecode_object, OBJ_ORDER_PREDECODE);
        object_set_category(s_predecode_object, M_CAT_ADVANCED);
        object_attach(object_root(), s_predecode_object);
    }
    // The memory layer reports code-page stores here from now on.
    g_mem_code_written_hook = predecode_invalidate_host;
}
