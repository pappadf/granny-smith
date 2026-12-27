// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc_jit.h
// The PowerPC translation tier: hot guest code becomes WebAssembly at run
// time, compiled by the host engine and called from the predecoded sprint
// loop (docs/internals/core/cpu/ppc/ppc_jit.md).  The unit is a region: the
// pages of one megabyte of logical address space that were entered,
// translated together (in chunks of at most jit.chunk_cap instructions, one
// function each), so that branches between them stay inside.  A translation
// runs only where its result is the predecoded tier's: anything it does not
// handle -- an instruction outside the specialized set, a memory access
// that misses the fast path, the sprint's last block -- leaves it, with the
// state committed, for the predecoded loop.
//
// Only the wasm build runs generated code: the translator bakes
// linear-memory addresses into what it emits.  Native builds compile the
// translator too -- the unit suite (tests/unit/suites/ppc_jit) emits and
// validates modules there -- but report jit.available = 0.

#ifndef PPC_JIT_H
#define PPC_JIT_H

#include <stdbool.h>
#include <stdint.h>

struct ppc;

// Why a translation returned (g_ppc_jit_exit):
//   PPC_JIT_EXIT_PC     continue at p->pc (a branch out, an instruction it
//                       does not translate, a block the budget cannot fit);
//   PPC_JIT_EXIT_DEOPT  the instruction at p->pc missed the memory fast path:
//                       the predecoded loop runs it, everything before it is
//                       committed.
enum { PPC_JIT_EXIT_PC = 0, PPC_JIT_EXIT_DEOPT = 1 };

// Set at run time by the shell (`jit.enabled`); never in native builds.
extern bool g_ppc_jit_on;

// The page the dispatcher last declined, for PPD_JIT_TRY to decline again
// without the call: its key (page | 4 | MSR[IT] << 1 | MSR[PR]), the budget
// at the last lookup, the instructions the predecoded loop ran there since
// it was declined (its heat), and the heat at which the dispatcher wants it.
typedef struct {
    uint32_t key, budget, heat, limit;
} ppc_jit_cold_t;
extern ppc_jit_cold_t g_ppc_jit_cold;

// Words of member pages the dispatcher declines until the next translation
// (no block there yet, an entry that runs too short, a volatile page),
// direct-mapped by word: pc | MSR[IT] << 1 | MSR[PR].  A stale entry costs
// only a missed translation.
#define PPC_JIT_SKIP 4096
extern uint32_t g_ppc_jit_skip[PPC_JIT_SKIP];
#define PPC_JIT_SKIP_TAG(pc, msr) ((pc) | (((msr) & PPC_MSR_IT) ? 2u : 0u) | (((msr) & PPC_MSR_PR) ? 1u : 0u))

// Try to run translated code at p->pc, whose page the fetch window maps.
// Returns false when nothing ran (no translation for this entry; it may
// have been counted towards one).  Otherwise the translation ran: the
// budget and folds_left are updated and *exit says how it ended.
bool ppc_jit_enter(struct ppc *p, uint32_t *instructions, uint64_t *folds_left, int *exit);

// The predecode pool's invalidation hook calls this first: a store or a
// host-side writer changed [host, host + len).
void ppc_jit_code_written(const uint8_t *host, uint32_t len);

// Drop every translation (pool reset, memory map change, model change,
// checkpoint restore).
void ppc_jit_reset(void);

// The `jit` node (object root).
void ppc_jit_object_install(void);

// The tier's state for the web status bar: whether it runs, whether it
// translates supervisor code, and its running totals (instructions run
// translated, regions, bytes generated).  All zero where there is no tier.
typedef struct ppc_jit_status {
    bool on, supervisor;
    uint64_t insns, regions, bytes;
} ppc_jit_status_t;
void ppc_jit_status(ppc_jit_status_t *out);

// Every running total the tier keeps, for the perf line (log.perf_every);
// all zero where there is no tier.  The async counts are the compiles
// sent off the core thread, installed, and dropped (stale on landing).
typedef struct ppc_jit_perf {
    bool on, async;
    uint32_t budget_pct;
    uint64_t compiles, functions, bytes, calls, deopts, block_invals, regions, insns, lookups, deferred;
    uint64_t async_issued, async_landed, async_dropped;
    double compile_ms;
} ppc_jit_perf_t;
void ppc_jit_perf(ppc_jit_perf_t *out);

// The unit suite's seam (tests/unit/suites/ppc_jit), outside the tier's own
// bookkeeping.  ppc_jit_test_translate translates `words`, the page at the
// logical address `lpage`, as one chunk of its own: a block starts at each
// word `leader` marks 1, under the fetch mode of p's MSR and for p's model.
// It returns the number of blocks, with the module in *module / *len (valid
// until the next translation; NULL / 0 with no block).
// ppc_jit_test_block is the block a leader word starts (0xFFFF: none).
// ppc_jit_test_run runs the module from `block` with the budget and fold
// allowance given (installing it at the first run; the next translation
// releases it): the budget left, *exit how it ended, or -1 when the engine
// refused the module (and always in a native build, which runs no
// generated code).
uint32_t ppc_jit_test_translate(struct ppc *p, uint32_t lpage, const uint32_t *words, const uint8_t *leader,
                                const uint8_t **module, uint32_t *len);
uint16_t ppc_jit_test_block(uint32_t word);
int32_t ppc_jit_test_run(struct ppc *p, uint32_t block, int32_t budget, int32_t folds, int *exit);

#endif // PPC_JIT_H
