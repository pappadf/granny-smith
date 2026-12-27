// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc_jit_internal.h
// The PowerPC translation tier's private declarations, shared by the tier
// (ppc_jit.c: the writer, the translator, the tier manager) and its
// diagnostics and `jit` node (ppc_jit_diag.c): the regions, their member
// pages and chunks, the counters and tunables, and the calls by which the
// tier's hot paths reach the diagnostics.  Nothing outside those two files
// includes it; the tier's interface is ppc_jit.h.

#ifndef PPC_JIT_INTERNAL_H
#define PPC_JIT_INTERNAL_H

#include "ppc_internal.h"
#include "ppc_jit.h"
#include "predecode.h"

#include <stdbool.h>
#include <stdint.h>

// A region is one megabyte of logical address space in one fetch mode
#define JIT_REGION_SHIFT 20
#define JIT_REGION_PAGES (1u << (JIT_REGION_SHIFT - MEM_PAGE_SHIFT))
#define JIT_PAGE_INSNS   (MEM_PAGE_SIZE / 4)
#define NONE16           0xFFFFu
#define JIT_HASH         256 // region hash chains (g_regions)
#define JIT_HOST_HASH    1024 // host-page chains (g_by_host)

// Per region page, read by the translated code: the page's map and its
// expected fetch mapping (the indirect-branch lookup).  Zero map: not a member.
typedef struct jt_ref {
    uint32_t map;
    uint32_t host_adjust;
} jt_ref_t;

#define JIT_MAX_CHUNKS 255 // (owner[] is a byte, NONE8 the last value)
#define NONE8          0xFFu

// A member page of a region: what was translated and from where
typedef struct jit_slot {
    uint32_t lpage;
    uint8_t *host; // the host page (the coherence hook's key)
    uint32_t host_adjust; // the fetch mapping (host - lpage)
    uint32_t words[JIT_PAGE_INSNS];
    uint8_t extra[JIT_PAGE_INSNS]; // entries seen at run time at words that lead no block (saturating)
    uint8_t owner[JIT_PAGE_INSNS]; // per word: the chunk that translated it (NONE8)
    uint32_t hits; // stores that invalidated its blocks since the region's last translation
    uint32_t churn; // translations after which it had been invalidated again
    uint8_t changes; // how often its code changed lately: up at a translation that found it invalidated, down otherwise
    bool churny; // its code keeps changing: its words share no chunk with a steady page's (JIT_CHURNY_*)
    bool volatile_; // written too often: not translated for now (the predecoded tier runs it)
    uint32_t vol_count; // times it turned volatile
    uint64_t vol_until; // when it is tried again (g_st.lookups)
    uint8_t writes[JIT_PAGE_INSNS]; // stores into each word, halved at each translation of the region
    bool unstable[JIT_PAGE_INSNS]; // once written JIT_UNSTABLE_WRITES times between translations: not translated
    uint16_t ids[JIT_PAGE_INSNS]; // words[] classified (jit_classify)
    pd_entry_t ents[JIT_PAGE_INSNS];
    bool classified;
    uint8_t poor[JIT_PAGE_INSNS]; // per entry word: recent runs that ended early (JIT_POOR_MAX: not entered)
    uint16_t last_hit; // the last word whose write invalidated a block (jit.trace)
    uint16_t cov[JIT_PAGE_INSNS]; // per word: its block in that chunk (NONE16)
    // jit.inline: the words of this page that blocks hold copies of, beyond
    // the block each belongs to, and the chunks those blocks are in.  A store
    // into such a word stops those chunks (all of the page's: the bits are
    // cleared with them, so a stale one costs a regeneration at most)
    uint8_t copied[JIT_PAGE_INSNS / 8];
    uint8_t deps[(JIT_MAX_CHUNKS + 8) / 8];
    bool has_deps;
    struct jit_region *region;
    struct jit_slot *next_host; // the host-page chain
} jit_slot_t;

typedef struct jit_chunk {
    uint32_t fn; // the function (table index), 0 = none
    uint32_t fn_dead; // the function while the chunk is dead (fn 0): revalidated or released later
    bool guarded; // translated with per-block valid-flag tests: it was invalidated before
    bool dead; // a code write hit it since its translation and its blocks carry no tests: not entered
    // Allocated when the chunk is first translated (JIT_REGION_PAGES entries
    // each) and freed with the region: a region holds 255 chunks and a
    // typical one uses a handful, so inline arrays cost 0.8 MB per region.
    jt_ref_t *refs; // read by the function: its maps of the member pages
    uint16_t **maps; // per member page: block per leader word (NONE16)
    uint8_t *bvalid; // per block, 1 = valid
    uint32_t bcap; // bvalid's size
    uint32_t nb; // blocks
    uint64_t sig; // what it was translated from (its pages' words, leaders, mappings)
    uint64_t sigw; // the same without the leaders
    uint32_t regens; // translations of it
    uint32_t nwords; // words it translated (jit.trace)
    bool empty; // translated to no block
    uint32_t pending; // the token of its translation being compiled asynchronously (0: none)
    uint32_t last_regen; // the region's translation count at the last one
    bool dep_killed; // stopped for a store into a word it holds a copy of (jit.inline), not into its own blocks
} jit_chunk_t;

// A region: its member pages and the chunks they are translated in
typedef struct jit_region {
    uint32_t key; // logical base | MSR[IT] << 1 | MSR[PR]
    jit_slot_t *slot[JIT_REGION_PAGES];
    jit_chunk_t chunk[JIT_MAX_CHUNKS];
    uint32_t nchunks;
    uint32_t ncompiles; // translations of the region
    uint32_t heat[JIT_REGION_PAGES]; // instructions run on pages that are not (validly) members
    uint32_t since; // entries since the last compile
    uint32_t cool; // entries required between compiles: doubles with every compile (backoff)
    uint32_t stale; // blocks invalidated since the last compile
    bool want; // entry points or members were added since the last compile
    struct jit_region *next;
} jit_region_t;

// The tier's running totals (the `jit` node, ppc_jit_perf)
typedef struct jit_stats {
    uint64_t compiles, functions, bytes, calls, deopts, block_invals, regions, insns, lookups, deferred;
    uint64_t rfi_skips; // entries not counted: the word an rfi returned to
    uint64_t async_issued, async_landed, async_dropped; // jit.async compiles
    double compile_ms;
} jit_stats_t;
extern jit_stats_t g_st;

// The tunables (the `jit` node, ppc_jit_diag.c; settable in every build)
extern uint32_t g_threshold, g_cooldown, g_quiet, g_supervisor, g_chunk_cap, g_churn_ok, g_inl, g_budget_pct;
extern uint32_t g_trace; // jit.trace: the diagnostic mode, 0 = none (the one flag the hot paths test)
extern uint32_t g_fn_regs, g_direct, g_async;
extern bool g_async_set; // jit.async was set explicitly
#define JIT_INL_SEGS 16 // the most jit.inline takes

// The tier's state the diagnostics read
extern jit_region_t *g_regions[JIT_HASH];
extern jit_slot_t *g_by_host[JIT_HOST_HASH];
extern ppc_t *g_wa_p; // the CPU the generated code's helpers work on
extern int g_wa_src; // 1 while ppc_jit_code_store writes (a store from translated code)
extern uint32_t g_ppc_jit_exit; // PPC_JIT_EXIT_*, written by a deopt exit
// The helper translated FP code calls (modes 2 and 3: jit.trace = 17's check)
int32_t ppc_jit_fp(uint32_t iw, uint32_t mode, uint32_t unused);
uint32_t jit_host_hash(const uint8_t *host);
uint32_t jit_region_key(uint32_t pc, uint32_t msr);
jit_region_t *jit_region_find(uint32_t key); // (creates nothing)
bool jit_region_entry(jit_region_t *R, jit_slot_t *s, uint32_t k, uint32_t idx, jit_chunk_t **chp, uint16_t *bp);
bool jit_translatable(uint16_t id, uint32_t iw, uint32_t ipc);
uint16_t jit_classify_word(uint32_t iw, uint32_t ipc, uint32_t page_lo, bool is601, pd_entry_t *e);
int jit_fp_inline_op(uint32_t kind); // the inline FP arithmetic's operation for a JX_FP kind, or -1
uint32_t jit_fp_kind(uint32_t iw); // the JX_FP kind of an FP word the tier hands to its helper, or ~0u
int jit_engine_ok(void); // the engine runs what the tier generates (wasm tail calls)

// The diagnostics (ppc_jit_diag.c), called only while jit.trace is set:
// around every run of translated code, from the FP helper, and from the
// coherence hook (per call, and per written word of a member page).
void jit_diag_enter(ppc_t *p, jit_region_t *R, jit_chunk_t *ch, jit_slot_t *s, uint32_t idx, uint16_t b,
                    uint32_t budget);
void jit_diag_exit(ppc_t *p, jit_region_t *R, jit_chunk_t *ch, uint32_t budget, int32_t left);
void jit_diag_fp_helper(ppc_t *p, uint32_t iw);
int32_t jit_diag_fp_check(ppc_t *p, uint32_t iw, uint32_t mode);
void jit_diag_written(const uint8_t *host, uint32_t len, int region, uint32_t pg, const uint8_t *page);
void jit_diag_word(jit_region_t *R, jit_slot_t *s, uint32_t w, uint32_t len);

#endif // PPC_JIT_INTERNAL_H
