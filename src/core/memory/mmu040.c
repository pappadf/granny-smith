// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mmu040.c
// MC68040 MMU: register file, transparent-translation registers, and the
// fixed three-level table walk (MC68040UM §3).  A sibling of, not a patch
// to, the 68030 PMMU in mmu.c: translation dispatches here through the
// mmu_state_t.m040 link, while the physical resolver, SoA fill, and TLB
// tracking are shared (mmu_fill_soa_page in mmu.c); descriptors are read
// through the page table (memory_phys_read32), as the 68030 PMMU reads them.

#include "mmu040.h"

#include "debug_mmu.h"
#include "log.h"
#include "memory.h"
#include "mmu.h"
#include "object.h"

#include <stdlib.h>
#include <string.h>

LOG_CLASS(mmu040);

// === Descriptor field constants (MC68040UM Figures 3-11/3-12) ===
#define DESC040_UDT_MASK 3u // upper-level descriptor type (2/3 = resident)
#define DESC040_W        (1u << 2) // write protected (accumulates through levels)
#define DESC040_U        (1u << 3) // used (set by the walk)
#define DESC040_M        (1u << 4) // modified (set before a write completes)
#define DESC040_S        (1u << 7) // supervisor protected (page level)
#define DESC040_G        (1u << 10) // global (page level)

// Allocate a zeroed 040 MMU state (translation disabled).
mmu040_state_t *mmu040_init(void) {
    mmu040_state_t *mmu = (mmu040_state_t *)calloc(1, sizeof(mmu040_state_t));
    return mmu;
}

// Free the state.
void mmu040_delete(mmu040_state_t *mmu) {
    free(mmu);
}

// Invalidate the software TLB.  When attached to the map's MMU state, reuse
// the PMMU's tracked invalidation (fast path + dis→dis shortcut keyed on the
// mirrored enable bit); otherwise zero the arrays directly (bare unit tests).
void mmu040_invalidate_tlb(mmu040_state_t *mmu) {
    if (mmu && mmu->bus) {
        mmu_invalidate_tlb(mmu->bus);
        return;
    }
    memory_write_refused_reset();
    size_t sz = (size_t)g_mem_active.page_count * sizeof(uintptr_t);
    if (g_mem_active.supervisor_read)
        memset(g_mem_active.supervisor_read, 0, sz);
    if (g_mem_active.supervisor_write)
        memset(g_mem_active.supervisor_write, 0, sz);
    if (g_mem_active.user_read)
        memset(g_mem_active.user_read, 0, sz);
    if (g_mem_active.user_write)
        memset(g_mem_active.user_write, 0, sz);
}

// MOVEC to TC: only E (bit 15) and P (bit 14) are implemented bits.  The
// enable state mirrors into the map's mmu_state_t so the memory.c
// fast-path checks (`g_mmu->enabled`) stay unchanged.
void mmu040_set_tc(mmu040_state_t *mmu, uint32_t value) {
    if (!mmu)
        return;
    mmu->tc = value & (TC040_E | TC040_P);
    mmu->enabled = (mmu->tc & TC040_E) != 0;
    LOG(2, "mmu040 TC <- $%04X (enabled=%d) urp=$%08X srp=$%08X dtt0=$%08X dtt1=$%08X itt0=$%08X itt1=$%08X", mmu->tc,
        mmu->enabled ? 1 : 0, mmu->urp, mmu->srp, mmu->dtt0, mmu->dtt1, mmu->itt0, mmu->itt1);
    if (mmu->bus)
        mmu->bus->enabled = mmu->enabled;
    mmu040_invalidate_tlb(mmu);
}

// MOVEC to ITT0/ITT1/DTT0/DTT1: mask to the writable bits, then flush.
void mmu040_set_ttr(mmu040_state_t *mmu, uint32_t *reg, uint32_t value) {
    if (!mmu || !reg)
        return;
    *reg = value & TT040_WRITE_MASK;
    LOG(2, "mmu040 TTR <- $%08X (raw $%08X)", *reg, value);
    mmu040_invalidate_tlb(mmu);
}

// MOVEC to URP/SRP: roots are 512-byte aligned (bits 8:0 read as zero).
void mmu040_set_root(mmu040_state_t *mmu, uint32_t *reg, uint32_t value) {
    if (!mmu || !reg)
        return;
    *reg = value & 0xFFFFFE00u;
    mmu040_invalidate_tlb(mmu);
}

// PFLUSH (An) / PFLUSHN (An): v1 flushes everything (correct, coarse — the
// SoA repopulates lazily; global entries are not modeled separately).
void mmu040_pflush_page(mmu040_state_t *mmu, uint32_t addr, bool nonglobal_only) {
    (void)addr;
    (void)nonglobal_only;
    mmu040_invalidate_tlb(mmu);
}

// PFLUSHA / PFLUSHAN.
void mmu040_pflush_all(mmu040_state_t *mmu, bool nonglobal_only) {
    (void)nonglobal_only;
    mmu040_invalidate_tlb(mmu);
}

// ============================================================================
// Transparent translation registers
// ============================================================================

// One TTR against one access.  FC selection per the S-field: 0 = user only,
// 1 = supervisor only, 2/3 = both.
static bool ttr_matches(uint32_t tt, uint32_t addr, bool supervisor) {
    if (!TT040_E(tt))
        return false;
    uint32_t s = TT040_SFIELD(tt);
    if (s == 0 && supervisor)
        return false;
    if (s == 1 && !supervisor)
        return false;
    uint32_t hi = (addr >> 24) & 0xFFu;
    uint32_t mask = TT040_MASK(tt);
    return ((hi ^ TT040_BASE(tt)) & ~mask & 0xFFu) == 0;
}

// Find the matching TTR value for this access, or 0 (a TTR with E=0 can
// never be returned, so 0 doubles as "no match").  Our SoA merges the
// instruction and data streams, so both TTR pairs are consulted: the data
// registers first (data accesses dominate), then the instruction pair.
static uint32_t ttr_lookup(mmu040_state_t *mmu, uint32_t addr, bool supervisor) {
    if (ttr_matches(mmu->dtt0, addr, supervisor))
        return mmu->dtt0;
    if (ttr_matches(mmu->dtt1, addr, supervisor))
        return mmu->dtt1;
    if (ttr_matches(mmu->itt0, addr, supervisor))
        return mmu->itt0;
    if (ttr_matches(mmu->itt1, addr, supervisor))
        return mmu->itt1;
    return 0;
}

// True if any enabled TTR matches this access.  Write protection is not a
// match failure — the fault for a write to a W=1 region is raised in
// mmu040_handle_fault, mirroring the hardware access-error rule.
bool mmu040_check_tt(mmu040_state_t *mmu, uint32_t addr, bool write, bool supervisor) {
    (void)write;
    if (!mmu)
        return false;
    return ttr_lookup(mmu, addr, supervisor) != 0;
}

// ============================================================================
// Three-level table walk (MC68040UM §3.2)
// ============================================================================

// Result of a walk, in emulator terms plus the MMUSR image PTEST needs.
typedef struct m040_walk_result {
    uint32_t physical_addr; // translated physical address
    uint32_t mmusr; // 040 MMUSR image for this translation
    bool valid; // page descriptor reached and resident
    bool write_protected; // W accumulated across all levels
    bool supervisor_only; // S bit from the page descriptor
    bool modified; // M bit state after any update
    bool cache_inhibited; // CM = 2 or 3: accesses bypass the caches
} m040_walk_result_t;

// Fetch a descriptor longword from physical memory: the page table
// (memory_phys_read32), as the 68030 PMMU's walk does.
static inline uint32_t desc_read(struct mmu_state *bus, uint32_t phys_addr) {
    (void)bus;
    return memory_phys_read32(phys_addr);
}

// Write a descriptor back (U/M bit updates).  Descriptor tables live in RAM;
// the shared writer refuses ROM/unmapped targets, which is the right failure
// mode for a garbage root.
static inline void desc_write(struct mmu_state *bus, uint32_t phys_addr, uint32_t value) {
    (void)bus;
    (void)memory_phys_write32(phys_addr, value);
}

// Record one table level of the walk in the debugger's trace (no-op
// without one): the level, its index, the descriptor read and its type.
static mmu_trace_step_t *m040_trace_level(mmu_trace_t *trace, const char *name, uint32_t index, uint32_t addr,
                                          uint32_t desc, const char *type) {
    mmu_trace_step_t *ts = mmu_trace_step(trace, "level");
    if (ts) {
        mmu_trace_str(ts, "name", name);
        mmu_trace_uint(ts, "index", index);
        mmu_trace_hex(ts, "addr", addr);
        mmu_trace_hex(ts, "desc", desc);
        mmu_trace_uint(ts, "dt", desc & 3u);
        mmu_trace_str(ts, "type", type);
    }
    return ts;
}

// Mark a traced level as the end of an unsuccessful walk.
static void m040_trace_fault(mmu_trace_step_t *ts) {
    mmu_trace_str(ts, "reason", "invalid");
    mmu_trace_outcome(ts, "fault");
}

// Record an upper-level (root/pointer) descriptor's flags and next table.
static void m040_trace_next(mmu_trace_step_t *ts, uint32_t desc, uint32_t next) {
    if (!ts)
        return;
    mmu_trace_bool(ts, "wp", (desc & DESC040_W) != 0);
    mmu_trace_bool(ts, "u", (desc & DESC040_U) != 0);
    mmu_trace_hex(ts, "next", next);
    mmu_trace_outcome(ts, "next");
}

// Walk the translation tables for `la`.  With `update_um` set, the walk
// performs the architectural U-bit updates (and the M-bit update for an
// allowed write), exactly once per descriptor touched (MC68040UM §3.2.2.3:
// the processor never clears U or M).  `trace`, when non-NULL, records the
// root pointer and each level for the debugger's `walk`; `span_bits_out`
// (may be NULL) receives log2 of the region the last descriptor read covers.
static m040_walk_result_t m040_walk(mmu040_state_t *mmu, struct mmu_state *bus, uint32_t la, bool write,
                                    bool supervisor, bool update_um, mmu_trace_t *trace, uint32_t *span_bits_out) {
    m040_walk_result_t r = {0};
    bool page8k = (mmu->tc & TC040_P) != 0;
    uint32_t root = supervisor ? mmu->srp : mmu->urp;
    uint32_t span_bits = 25; // a root-level descriptor covers 32 MB

    mmu_trace_step_t *ts = mmu_trace_step(trace, "root");
    if (ts) {
        mmu_trace_str(ts, "name", supervisor ? "srp" : "urp");
        mmu_trace_hex(ts, "desc", root);
        mmu_trace_hex(ts, "next", root & 0xFFFFFE00u);
        mmu_trace_outcome(ts, "next");
    }

    // Root level: RI = LA[31:25], 128 four-byte descriptors per table.
    uint32_t rdesc_addr = (root & 0xFFFFFE00u) | (((la >> 25) & 0x7Fu) << 2);
    uint32_t rdesc = desc_read(bus, rdesc_addr);
    ts = m040_trace_level(trace, "root", (la >> 25) & 0x7Fu, rdesc_addr, rdesc,
                          (rdesc & DESC040_UDT_MASK) < 2 ? "invalid" : "table");
    if ((rdesc & DESC040_UDT_MASK) < 2) {
        m040_trace_fault(ts);
        if (span_bits_out)
            *span_bits_out = span_bits;
        return r; // invalid — R stays clear in MMUSR
    }
    bool wp = (rdesc & DESC040_W) != 0;
    m040_trace_next(ts, rdesc, rdesc & 0xFFFFFE00u);
    if (update_um && !(rdesc & DESC040_U))
        desc_write(bus, rdesc_addr, rdesc | DESC040_U);

    // Pointer level: PI = LA[24:18], 128 four-byte descriptors per table.
    uint32_t table_mask = page8k ? 0xFFFFFF80u : 0xFFFFFF00u;
    uint32_t pdesc_addr = (rdesc & 0xFFFFFE00u) | (((la >> 18) & 0x7Fu) << 2);
    uint32_t pdesc = desc_read(bus, pdesc_addr);
    span_bits = 18; // a pointer-level descriptor covers 256 KB
    ts = m040_trace_level(trace, "pointer", (la >> 18) & 0x7Fu, pdesc_addr, pdesc,
                          (pdesc & DESC040_UDT_MASK) < 2 ? "invalid" : "table");
    if ((pdesc & DESC040_UDT_MASK) < 2) {
        m040_trace_fault(ts);
        if (span_bits_out)
            *span_bits_out = span_bits;
        return r;
    }
    wp |= (pdesc & DESC040_W) != 0;
    m040_trace_next(ts, pdesc, pdesc & table_mask);
    if (update_um && !(pdesc & DESC040_U))
        desc_write(bus, pdesc_addr, pdesc | DESC040_U);

    // Page level: PGI = LA[17:12] (4K, 64 entries) or LA[17:13] (8K, 32).
    uint32_t pgi = page8k ? ((la >> 13) & 0x1Fu) : ((la >> 12) & 0x3Fu);
    uint32_t pgdesc_addr = (pdesc & table_mask) | (pgi << 2);
    uint32_t pgdesc = desc_read(bus, pgdesc_addr);
    span_bits = page8k ? 13 : 12; // one page
    if (span_bits_out)
        *span_bits_out = span_bits;

    uint32_t pdt = pgdesc & 3u;
    ts = m040_trace_level(trace, "page", pgi, pgdesc_addr, pgdesc,
                          pdt == 0   ? "invalid"
                          : pdt == 2 ? "indirect"
                                     : "page");
    if (pdt == 2) {
        // Indirect descriptor: bits 31:2 point at the real page descriptor,
        // which must itself be resident (indirect-to-indirect is invalid).
        pgdesc_addr = pgdesc & 0xFFFFFFFCu;
        mmu_trace_hex(ts, "next", pgdesc_addr);
        mmu_trace_outcome(ts, "next");
        pgdesc = desc_read(bus, pgdesc_addr);
        pdt = pgdesc & 3u;
        ts = mmu_trace_step(trace, "level");
        if (ts) {
            mmu_trace_str(ts, "name", "indirect");
            mmu_trace_hex(ts, "addr", pgdesc_addr);
            mmu_trace_hex(ts, "desc", pgdesc);
            mmu_trace_uint(ts, "dt", pdt);
            mmu_trace_str(ts, "type", (pdt == 0 || pdt == 2) ? "invalid" : "page");
        }
        if (pdt == 0 || pdt == 2) {
            m040_trace_fault(ts);
            return r;
        }
    } else if (pdt == 0) {
        m040_trace_fault(ts);
        return r;
    }

    wp |= (pgdesc & DESC040_W) != 0;
    bool s_only = (pgdesc & DESC040_S) != 0;
    bool modified = (pgdesc & DESC040_M) != 0;

    if (update_um) {
        uint32_t new_desc = pgdesc | DESC040_U;
        // M is set before a write completes, except on write-protect or
        // supervisor violations (MC68040UM §3.2.2.3).
        if (write && !wp && !(s_only && !supervisor))
            new_desc |= DESC040_M;
        if (new_desc != pgdesc)
            desc_write(bus, pgdesc_addr, new_desc);
        modified = (new_desc & DESC040_M) != 0;
    }

    r.physical_addr = page8k ? ((pgdesc & 0xFFFFE000u) | (la & 0x1FFFu)) : ((pgdesc & 0xFFFFF000u) | (la & 0xFFFu));
    r.valid = true;
    if (ts) {
        mmu_trace_bool(ts, "wp", (pgdesc & DESC040_W) != 0);
        mmu_trace_bool(ts, "u", (pgdesc & DESC040_U) != 0);
        mmu_trace_bool(ts, "m", modified);
        mmu_trace_bool(ts, "s", s_only);
        mmu_trace_bool(ts, "g", (pgdesc & DESC040_G) != 0);
        mmu_trace_uint(ts, "cm", (pgdesc >> 5) & 3u);
        mmu_trace_hex(ts, "phys", r.physical_addr);
        mmu_trace_hex(ts, "size", 1u << span_bits);
        mmu_trace_outcome(ts, "hit");
    }
    r.write_protected = wp;
    r.supervisor_only = s_only;
    r.modified = modified;
    r.cache_inhibited = ((pgdesc >> 5) & 3u) >= 2;

    // MMUSR image: PA plus the page attributes (G, U1/U0, S, CM carried
    // through at their descriptor positions), M, W, R.
    r.mmusr = (r.physical_addr & MMUSR040_PA_MASK) | (pgdesc & (DESC040_G | 0x300u | DESC040_S | 0x60u)) |
              (modified ? MMUSR040_M : 0) | (wp ? MMUSR040_W : 0) | MMUSR040_R;
    return r;
}

// ============================================================================
// TLB-miss handling (dispatched from mmu_handle_fault)
// ============================================================================

// A cache-inhibited RAM page, when the machine prices uncached reads: drop
// its read fast-path entries so every read reaches the slow path, which
// charges the bus cycles (memory_uncached_read_cycles).  The write entries
// stay; only reads are priced.
static void mmu040_uncached_read_page(uint32_t emu_page, uint32_t phys_page) {
    uint32_t page_index = emu_page >> MEM_PAGE_SHIFT;
    if (!g_uncached_read_cycles || page_index >= g_mem_active.page_count || !memory_phys_host(phys_page, NULL))
        return;
    if (g_mem_active.supervisor_read)
        g_mem_active.supervisor_read[page_index] = 0;
    if (g_mem_active.user_read)
        g_mem_active.user_read[page_index] = 0;
}

bool mmu040_handle_fault(struct mmu_state *bus, uint32_t logical_addr, bool write, bool supervisor) {
    mmu040_state_t *mmu = bus ? bus->m040 : NULL;
    if (!mmu || !mmu->enabled) {
        g_bus_error_is_pmmu = false; // no MMU to blame: never a retry frame from stale state
        return false;
    }

    uint32_t emu_page = logical_addr & ~(uint32_t)MEM_PAGE_MASK;

    // Transparent translation: identity mapping, no walk.
    uint32_t tt = ttr_lookup(mmu, logical_addr, supervisor);
    if (tt) {
        if (write && TT040_W(tt)) {
            g_bus_error_is_pmmu = true; // protection fault: retry semantics
            return false;
        }
        mmu_fill_soa_page(bus, emu_page, emu_page, supervisor, !supervisor, !TT040_W(tt));
        if (TT040_CM(tt) >= 2)
            mmu040_uncached_read_page(emu_page, emu_page);
        // Unmapped physical under a TTR: bus-error only inside the NuBus
        // window on reads; silent otherwise (same policy as the PMMU path).
        if (!write) {
            uint32_t page_index = emu_page >> MEM_PAGE_SHIFT;
            if (page_index < g_mem_active.page_count && g_mem_active.supervisor_read &&
                g_mem_active.supervisor_read[page_index] == 0 && memory_addr_faults_when_unmapped(logical_addr)) {
                g_bus_error_is_pmmu = false; // bus timeout: skip semantics
                return false;
            }
        }
        return true;
    }

    // Three-level walk with architectural U/M updates.
    m040_walk_result_t r = m040_walk(mmu, bus, logical_addr, write, supervisor, true, NULL, NULL);

    // MMUSR is not touched: on the 68040 only PTEST writes it (MC68040UM
    // 3.1.3), and a handler that issues PTEST and then reads MMUSR must not
    // lose the result to a TLB miss in between.

    if (!r.valid) {
        g_bus_error_is_pmmu = true; // nonresident: handler pages in, retries
        return false;
    }
    if (r.supervisor_only && !supervisor) {
        g_bus_error_is_pmmu = true;
        return false;
    }
    if (r.write_protected && write) {
        g_bus_error_is_pmmu = true;
        return false;
    }

    uint32_t phys_page = r.physical_addr & ~(uint32_t)MEM_PAGE_MASK;

    // Write-array fill policy: only once the page is marked modified (which
    // this access establishes when it is a write).  A read fault on a clean
    // page leaves the write SoA empty so the first write re-faults and the
    // walk sets M — the architectural modified-bit protocol, which VM's
    // dirty-page accounting relies on.
    bool writable = !r.write_protected && (write || r.modified);

    // URP == SRP means both modes share one table (the common Mac OS setup):
    // one walk serves both SoAs.  Split roots fill only the walked FC.
    bool shared_roots = (mmu->urp == mmu->srp);
    bool fill_super = supervisor || shared_roots;
    bool fill_user = (!supervisor || shared_roots) && !r.supervisor_only;

    mmu_fill_soa_page(bus, emu_page, phys_page, fill_super, fill_user, writable);
    bool ok = mmu_fault_epilogue(bus, emu_page, phys_page, write, supervisor);
    if (r.cache_inhibited)
        mmu040_uncached_read_page(emu_page, phys_page);
    return ok;
}

// Side-effect-free translation for debugger reads and memory.c dispatch
// decisions (no SoA fill, no U/M updates).
bool mmu040_translate_checked(struct mmu_state *bus, uint32_t logical_addr, bool supervisor, uint32_t *pa_out) {
    mmu040_state_t *mmu = bus ? bus->m040 : NULL;
    if (!mmu || !mmu->enabled) {
        if (pa_out)
            *pa_out = logical_addr;
        return true; // MMU off: identity
    }
    if (ttr_lookup(mmu, logical_addr, supervisor)) {
        if (pa_out)
            *pa_out = logical_addr;
        return true;
    }
    m040_walk_result_t r = m040_walk(mmu, bus, logical_addr, false, supervisor, false, NULL, NULL);
    if (pa_out)
        *pa_out = r.valid ? r.physical_addr : logical_addr;
    return r.valid;
}

// The debugger's translation (mmu_debug_translate's 68040 half): the TT
// registers, then the walk, both side-effect-free.  The access kind's own
// pair is consulted first (a fetch the ITTs, data the DTTs), then the other
// pair, because the SoA-filling path above serves both streams from one
// software TLB and so translates either through any matching TTR
// (ttr_lookup); the trace names the register that matched.
void mmu040_debug_translate(mmu040_state_t *mmu, struct mmu_state *bus, uint32_t logical_addr, bool supervisor,
                            bool fetch, mmu_xlate_t *out, mmu_trace_t *trace) {
    out->space = NULL;
    const uint32_t regs[4] = {fetch ? mmu->itt0 : mmu->dtt0, fetch ? mmu->itt1 : mmu->dtt1,
                              fetch ? mmu->dtt0 : mmu->itt0, fetch ? mmu->dtt1 : mmu->itt1};
    static const char *const names[2][4] = {
        {"dtt0", "dtt1", "itt0", "itt1"},
        {"itt0", "itt1", "dtt0", "dtt1"}
    };
    mmu_trace_step_t *ts = mmu_trace_step(trace, "tt");
    const char *tt_name = NULL;
    uint32_t tt = 0;
    for (int i = 0; i < 4 && !tt_name; i++) {
        if (ttr_matches(regs[i], logical_addr, supervisor)) {
            tt_name = names[fetch ? 1 : 0][i];
            tt = regs[i];
        }
    }
    if (tt_name) {
        mmu_trace_str(ts, "name", tt_name);
        mmu_trace_hex(ts, "value", tt);
        mmu_trace_outcome(ts, "hit");
        out->phys = logical_addr;
        out->valid = true;
        out->via = "tt";
        out->access = mmu_access(true, !TT040_W(tt));
        out->span_bits = 24; // TT registers match on A31-A24
        return;
    }
    uint32_t span_bits = 0;
    m040_walk_result_t r = m040_walk(mmu, bus, logical_addr, false, supervisor, false, trace, &span_bits);
    out->via = "page";
    out->valid = r.valid;
    out->phys = r.valid ? r.physical_addr : logical_addr;
    out->access = mmu_access(!(r.supervisor_only && !supervisor), !r.write_protected);
    out->span_bits = span_bits;
}

// PTESTR/PTESTW (An): load MMUSR with the translation result.  The address
// space is selected by DFC (bit 2 = supervisor); the walk performs the same
// U/M updates as a normal table search (MC68040UM §3.4.2).
void mmu040_ptest(mmu040_state_t *mmu, uint32_t addr, bool write, uint32_t fc) {
    if (!mmu)
        return;
    bool supervisor = (fc & 4u) != 0;
    if (!mmu->enabled) {
        mmu->mmusr = (addr & MMUSR040_PA_MASK) | MMUSR040_R;
        return;
    }
    if (ttr_lookup(mmu, addr, supervisor)) {
        // TTR hit: T and R set, all other bits zero (MC68040UM 3.1.4).
        mmu->mmusr = MMUSR040_T | MMUSR040_R;
        return;
    }
    if (!mmu->bus) {
        LOG(1, "mmu040: PTEST with translation enabled but no bus attachment (addr=%08X)", addr);
        mmu->mmusr = 0;
        return;
    }
    m040_walk_result_t r = m040_walk(mmu, mmu->bus, addr, write, supervisor, true, NULL, NULL);
    mmu->mmusr = r.valid ? r.mmusr : 0; // R clear on nonresident
}

// ============================================================================
// The machine.cpu.mmu inspector (class mmu040)
// ============================================================================
//
// The 040 MMU is on-chip (register file in mmu040_state_t, owned by the CPU;
// registers reached via MOVEC, no PMOVE).  Expose TC, the four transparent-
// translation registers, both root pointers, and MMUSR as cpu.mmu.*
// attributes -- the PMMU-shaped classes (mmu.c) would misread this state --
// and the methods every 68K MMU node shares (MMU68K_METHODS).  instance_data
// on the node is the mmu040_state_t itself; cpu_init binds it.

// descriptor formats: the 040's three table levels (the level decides how a
// 4-byte descriptor reads).
static const char *const mmu040_desc_formats[] = {"root", "pointer", "page", NULL};

// descriptor(addr, [count], [format]) on the 68040: decode 4-byte root,
// pointer or page descriptors at a physical address.
static DEF_METHOD(mmu040_method_descriptor) {
    if (!g_mmu || !g_mmu->m040)
        return val_err("mmu not present");
    uint32_t addr = (uint32_t)argv[0].u;
    uint32_t count = debug_mmu_desc_count(argc, argv);
    int fmt = mmu68k_desc_format(argc, argv, mmu040_desc_formats, 2);
    bool page8k = (g_mmu->m040->tc & TC040_P) != 0;
    value_t *items = NULL;
    size_t len = 0, cap = 0;
    for (uint32_t i = 0; i < count; i++, addr += 4) {
        uint32_t d = memory_phys_read32(addr);
        uint32_t dt = d & 3;
        value_map_builder_t *b = val_map_new();
        debug_mmu_put_hex(b, "addr", addr);
        debug_mmu_put_hex(b, "desc", d);
        val_map_put(b, "dt", val_uint(4, dt));
        if (fmt != 2) {
            // Root / pointer level: UDT 2 or 3 is resident, pointing at the next table.
            bool resident = dt >= 2;
            val_map_put(b, "type", val_str(resident ? "table" : "invalid"));
            if (resident) {
                debug_mmu_put_bool(b, "wp", (d >> 2) & 1);
                debug_mmu_put_bool(b, "u", (d >> 3) & 1);
                uint32_t mask = fmt == 0 ? 0xFFFFFE00u : page8k ? 0xFFFFFF80u : 0xFFFFFF00u;
                debug_mmu_put_hex(b, "next", d & mask);
            }
        } else if (dt == 2) {
            // Page level, PDT 2: an indirect pointer to the real page descriptor.
            val_map_put(b, "type", val_str("indirect"));
            debug_mmu_put_hex(b, "next", d & 0xFFFFFFFCu);
        } else {
            val_map_put(b, "type", val_str(dt == 0 ? "invalid" : "page"));
            if (dt != 0) {
                debug_mmu_put_bool(b, "wp", (d >> 2) & 1);
                debug_mmu_put_bool(b, "u", (d >> 3) & 1);
                debug_mmu_put_bool(b, "m", (d >> 4) & 1);
                debug_mmu_put_bool(b, "s", (d >> 7) & 1);
                debug_mmu_put_bool(b, "g", (d >> 10) & 1);
                val_map_put(b, "cm", val_uint(4, (d >> 5) & 3));
                debug_mmu_put_hex(b, "phys", d & (page8k ? 0xFFFFE000u : 0xFFFFF000u));
            }
        }
        val_list_push(&items, &len, &cap, val_map_finish(b));
    }
    return val_list(items, len);
}

// descriptor's arguments on the 040.
static const arg_decl_t mmu040_desc_args[] = MMU68K_DESC_ARGS(
    mmu040_desc_formats, "the table level the descriptors sit at: \"root\", \"pointer\" or \"page\"", "page");

static const member_t mmu040_members[] = {
    {.kind = MK_ATTR,
     .name = "tc",
     .flags = M_CAT_ADVANCED,
     .doc = "Translation control: enable bit and page size (4K or 8K); the 68040 has no configurable table split",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, tc), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "itt0",
     .flags = M_CAT_ADVANCED,
     .doc = "Instruction transparent translation register 0 — an instruction-fetch range that bypasses the tables",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, itt0), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "itt1",
     .flags = M_CAT_ADVANCED,
     .doc = "Instruction transparent translation register 1",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, itt1), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "dtt0",
     .flags = M_CAT_ADVANCED,
     .doc = "Data transparent translation register 0 — a data-access range that bypasses the tables",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, dtt0), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "dtt1",
     .flags = M_CAT_ADVANCED,
     .doc = "Data transparent translation register 1",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, dtt1), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "urp",
     .flags = M_CAT_ADVANCED,
     .doc = "User root pointer — physical address of the root table used in user mode",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, urp), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "srp",
     .flags = M_CAT_ADVANCED,
     .doc = "Supervisor root pointer — physical address of the root table used in supervisor mode",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, srp), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "mmusr",
     .flags = M_CAT_ADVANCED,
     .doc = "Status of the last PTEST: physical address plus the resident, write-protected and transparent bits",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, mmusr), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "enabled",
     .doc = "Nonzero when TC's enable bit is set and translation is actually in effect",
     .attr = {.type = VK_UINT, OBJ_U8_GET(mmu040_state_t, enabled), .set = NULL}},
    MMU68K_METHODS,
    {.kind = MK_METHOD,
     .name = "descriptor",
     .examples = EXAMPLES("machine.cpu.mmu.descriptor 0x3000 4 root", "machine.cpu.mmu.descriptor 0x3400 8"),
     .doc = "Decode raw 68040 table descriptors at a physical address",
     .method = {.result_doc = "[{addr, desc, dt, type, ...}]",
                .args = mmu040_desc_args,
                .nargs = 3,
                .result = VK_LIST,
                .fn = mmu040_method_descriptor}},
};

const class_desc_t mmu040_class = {
    .name = "mmu040",
    .doc = "The 68040 MMU: translation registers; translate, walk, map, descriptor and peek",
    .members = mmu040_members,
    .n_members = sizeof(mmu040_members) / sizeof(mmu040_members[0]),
};
