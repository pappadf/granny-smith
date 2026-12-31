// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// mmu.c
// 68030 PMMU (Paged Memory Management Unit) implementation.
// Lazy-fill TLB using SoA pointer arrays: on a TLB miss the slow path
// calls mmu_handle_fault() which walks the guest translation tables and
// populates the SoA entry so subsequent accesses hit the fast path.

#include "mmu.h"
#include "checkpoint.h" // system_{read,write}_checkpoint_data, the PMMU's block
#include "debug_cpu.h" // debug_cpu_is_supervisor: the inspectors' default privilege
#include "debug_mmu.h"
#include "log.h"
#include "memory.h"
#include "mmu040.h"
#include "mmu851.h"
#include "object.h"
#include "system_internal.h" // config_t: the machine the PMMU's build constructs into

#include <assert.h>
#include <stdlib.h>
#include <string.h>

// Global MMU state pointer (NULL for 68000 machines)
mmu_state_t *g_mmu = NULL;

// ============================================================================
// ATC-style block-descriptor cache
// ============================================================================

// The guest's tables use early-termination block descriptors covering large
// ranges (e.g. one level-A descriptor covering 32 MB).  The real 68030 ATC
// caches one descriptor for the whole covered range and never re-walks; the
// old emulator approximation eagerly materialised every covered 4 KB page
// into the SoA arrays (~9,200 entries per walk), which dominated steady-state
// host time under System 6's per-VBL _SwapMMUMode invalidation storm.
// Instead, cache the walked descriptor itself; on a later fault inside the
// covered range, fill only the touched 4 KB page from the cached descriptor —
// no re-walk.
// The cache itself is the MMU's (mmu_state_t.atc): one per machine, like the
// hardware's.

// Drop every cached block descriptor.  Runs wherever a real ATC dies: any
// invalidation that actually zeroes the SoA (PMOVE to TC/CRP/SRP/TT without
// FD, PFLUSH variants, machine reset).  The FD (flush-disable) PMOVE forms
// skip mmu_invalidate_tlb entirely, so cached blocks survive them — exactly
// the hardware contract A/UX's "clear root after PMOVE, rely on ATC
// residency" sequence needs.
static void atc_flush(mmu_state_t *mmu) {
    if (!mmu)
        return;
    memset(mmu->atc, 0, sizeof(mmu->atc));
    mmu->atc_next = 0;
}

// Find the cached block covering logical_addr for this FC class, if any.
// When TC.SRE=0 a single walk serves both FC classes (super and user share
// the CRP), so the FC recorded at walk time doesn't restrict the hit.
static inline atc_block_t *atc_probe(mmu_state_t *mmu, uint32_t logical_addr, bool supervisor) {
    bool sre_split = TC_SRE(mmu->tc) != 0;
    for (int i = 0; i < ATC_BLOCKS; i++) {
        atc_block_t *b = &mmu->atc[i];
        if (!b->valid)
            continue;
        if ((logical_addr & b->log_mask) != b->log_base)
            continue;
        if (sre_split && b->fc_super != supervisor)
            continue;
        return b;
    }
    return NULL;
}

// Invalidate any cached block covering logical_addr for this FC class.
// Called before recording a fresh walk so a re-walked range (PLOAD, or a
// mapping the guest reshaped from block to page tables) can never leave a
// stale duplicate behind.
static void atc_invalidate_covering(mmu_state_t *mmu, uint32_t logical_addr, bool supervisor) {
    atc_block_t *b;
    while ((b = atc_probe(mmu, logical_addr, supervisor)) != NULL)
        b->valid = false;
}

// Record a successful walk's early-termination descriptor in the block cache.
static void atc_record(mmu_state_t *mmu, uint32_t log_base, uint32_t log_mask, uint32_t phys_base, bool supervisor_only,
                       bool write_protected, bool modified, bool fc_super) {
    atc_block_t *b = &mmu->atc[mmu->atc_next];
    mmu->atc_next = (mmu->atc_next + 1) % ATC_BLOCKS;
    b->log_base = log_base;
    b->log_mask = log_mask;
    b->phys_base = phys_base;
    b->supervisor_only = supervisor_only;
    b->write_protected = write_protected;
    b->modified = modified;
    b->fc_super = fc_super;
    b->valid = true;
}

// ============================================================================
// Helpers: physical memory access during table walks
// ============================================================================

// The PMMU's view of physical memory is the page table (memory_phys_page):
// the board's claims and pushes, resolved on demand -- RAM with its banks
// and mirrors, the ROM, card memory.  It keeps no copy of its own.

// Read a 32-bit big-endian value from physical memory: a descriptor of the
// guest's page tables during a walk.  0 where nothing host-backed decodes.
static inline __attribute__((always_inline)) uint32_t phys_read32(uint32_t phys_addr) {
    return memory_phys_read32(phys_addr);
}

// Resolve a physical address to a host pointer for a translated fill, and
// report through *writable (when non-NULL) whether the fill may take writes
// to it.  NULL -- and *writable false -- where no host memory decodes (a
// device page goes to the slow path, which dispatches it).  A split page
// fills its read side read-only, so writes take the slow path to the write
// side.
static inline __attribute__((always_inline)) uint8_t *phys_resolve(uint32_t phys_addr, bool *writable) {
    return memory_phys_host(phys_addr, writable);
}

// ============================================================================
// Transparent Translation
// ============================================================================

// Check if a single TT register matches the given access
static bool tt_matches(uint32_t tt, uint32_t addr, bool write, bool supervisor) {
    if (!TT_ENABLE(tt))
        return false;

    // Function code matching: build the FC value for this access
    // FC: 001=user data, 010=user program, 101=super data, 110=super program
    // Simplified: supervisor=1 → FC bit 2 set
    uint32_t fc = supervisor ? 5 : 1; // data space
    uint32_t fc_base = TT_FC_BASE(tt);
    uint32_t fc_mask = TT_FC_MASK(tt);
    // FC matches if (fc & ~fc_mask) == (fc_base & ~fc_mask)
    if ((fc & ~fc_mask) != (fc_base & ~fc_mask))
        return false;

    // Address matching: compare upper 8 bits with base, masked by mask field
    uint32_t addr_upper = (addr >> 24) & 0xFF;
    uint32_t tt_base = TT_BASE(tt);
    uint32_t tt_mask = TT_MASK(tt);
    if ((addr_upper & ~tt_mask) != (tt_base & ~tt_mask))
        return false;

    // R/W field matching (if enabled; see TT_RW in mmu.h)
    if (!TT_RWM(tt) && TT_RW(tt) != (uint32_t)!write)
        return false;

    return true;
}

// Check TT0 and TT1 transparent translation registers
bool mmu_check_tt(mmu_state_t *mmu, uint32_t addr, bool write, bool supervisor) {
    if (!mmu)
        return false;
    if (mmu->m040)
        return mmu040_check_tt(mmu->m040, addr, write, supervisor);
    return tt_matches(mmu->tt0, addr, write, supervisor) || tt_matches(mmu->tt1, addr, write, supervisor);
}

// ============================================================================
// Table Walk
// ============================================================================

// Name of a 68030 descriptor type code, for the walk trace.
static const char *mmu_dt_name(uint32_t dt) {
    static const char *const names[4] = {"invalid", "page", "table", "table"};
    return names[dt & 3];
}

// Walk the guest's PMMU translation descriptor table tree.
// Resolves a logical address to a physical address + permission bits.
// `update_um` selects whether the search maintains the architectural history
// bits in the guest's tables.  True for real translations and PLOAD; FALSE for
// PTEST, which M68000PRM states "alters neither the used or modified bits of
// the translation tables nor the address translation cache", and for the
// side-effect-free debug translators.  The 68040 walker takes the same flag
// but defaults the other way, so the two cannot share a default.
// `trace`, when non-NULL, records one step per root pointer and table level
// for the debugger's `walk` (mmu_trace.h); the real translations pass NULL.
// `root_ptr` is the root pointer the search starts from (`root_name` names it
// for the trace): the caller picks it, so a walk against a root other than the
// live CRP/SRP never has to modify the MMU state.
// max_levels bounds the search at that many descriptor fetches (PTEST's level
// field, 1-7); 0 walks to the page descriptor.
static mmu_walk_result_t mmu_table_walk_from(mmu_state_t *mmu, uint64_t root_ptr, const char *root_name,
                                             uint32_t logical_addr, bool write, bool supervisor, bool update_um,
                                             mmu_trace_t *trace, int max_levels) {
    mmu_walk_result_t result = {0};
    result.valid = false;
    result.mmusr = 0;

    uint32_t tc = mmu->tc;

    // Extract TC configuration fields
    uint32_t is = TC_IS(tc); // initial shift
    uint32_t ti[4]; // table index sizes for levels A, B, C, D
    ti[0] = TC_TIA(tc);
    ti[1] = TC_TIB(tc);
    ti[2] = TC_TIC(tc);
    ti[3] = TC_TID(tc);

    // LIMIT, carried from the root pointer or the long-format descriptor just
    // followed.  It bounds the index into the table at the NEXT level, so it
    // cannot be checked where it is read.
    bool limit_active = false;
    bool limit_is_lower = false;
    uint32_t limit_value = 0;

    // Root pointer: upper 32 bits contain flags, lower 32 bits contain address
    uint32_t root_upper = (uint32_t)(root_ptr >> 32);
    uint32_t root_lower = (uint32_t)(root_ptr & 0xFFFFFFFF);

    // DT from root pointer (bits 1:0 of upper word)
    uint32_t root_dt = root_upper & 3;
    mmu_trace_step_t *ts = mmu_trace_step(trace, "root");
    if (ts) {
        mmu_trace_str(ts, "name", root_name);
        mmu_trace_hex(ts, "desc", root_upper);
        mmu_trace_hex(ts, "desc_lo", root_lower);
        mmu_trace_uint(ts, "dt", root_dt);
        mmu_trace_str(ts, "type", mmu_dt_name(root_dt));
    }
    if (root_dt == DESC_DT_INVALID) {
        result.mmusr |= MMUSR_I;
        result.page_size_bits = 32; // the whole space is invalid
        mmu_trace_str(ts, "reason", "invalid");
        mmu_trace_outcome(ts, "fault");
        return result;
    }

    // Descriptor size from root DT: 2=short (4 bytes), 3=long (8 bytes)
    bool long_desc = (root_dt == DESC_DT_TABLE8);

    // Table base address from root pointer (lower 32 bits, bits 31:4).
    // 68030 PMMU requires descriptor tables to be 16-byte aligned; bits 3:0
    // are reserved in the root and carry the WP (bit 2) and U (bit 3) flags
    // in nested short-format table descriptors.  Masking only bits 1:0 would
    // pick up WP as an address bit and shift the table base by 4 bytes — one
    // entry's worth — breaking every subsequent lookup by one index.
    uint32_t table_addr = root_lower & 0xFFFFFFF0;

    // The root pointer carries its own L/U + LIMIT, bounding the index into
    // the FIRST table (MC68030UM Figure 9-35: "LIMIT -- LIMIT ON TABLE INDEX
    // FOR THIS TABLE ADDRESS").  Seed the carried limit from it so level A is
    // checked like every level below.
    limit_active = true;
    limit_is_lower = (root_upper >> 31) & 1;
    limit_value = (root_upper >> 16) & 0x7FFF;
    if (ts) {
        mmu_trace_hex(ts, "next", table_addr);
        mmu_trace_uint(ts, "limit", limit_value);
        mmu_trace_bool(ts, "lower_limit", limit_is_lower);
        mmu_trace_outcome(ts, "next");
    }

    // Current bit position in logical address (start after IS bits)
    uint32_t bit_pos = 32 - is;
    int levels_walked = 0;

    // Protection accumulates across the WHOLE search, not just the leaf.
    // MC68030UM 9.5.5.4 (WRITE PROTECT): "When a table search encounters a WP
    // bit set in ANY table or page descriptor, the table search is completed
    // and an ATC descriptor ... is created with the WP bit set ... The WP bit
    // can be used to protect the entire area of memory defined in a branch of
    // the translation tree."  9.5.5.3 (SUPERVISOR ONLY) is the same shape for
    // S, with the added detail that only the LONG formats carry an S bit.
    // Taking either from the page descriptor alone let protection placed on a
    // POINTER table be bypassed by a permissive leaf, which defeats the point
    // of putting it there.  mmu040.c already accumulates this way.
    bool acc_wp = false;
    bool acc_s = false;
    // MC68851 shared-globally attribute (MC68851UM 5.1.6: conferred if set at
    // any level, the root pointer's SG bit 41 included).  Collected for the
    // 851's PTEST; the 68030 has no SG and ignores it.
    bool acc_sg = ((root_upper >> 9) & 1) != 0;

    // Walk through up to 4 table levels (A, B, C, D)
    for (int level = 0; level < 4; level++) {
        uint32_t index_bits = ti[level];
        if (index_bits == 0)
            break; // the first zero TIx field ends the tree (MC68030UM 9.7.2)

        // index_bits is from a 4-bit TC field so it's in [0, 15] — well clear
        // of the `1u << 32` UB threshold. Defensive guard so a future widening
        // of the field doesn't silently invoke UB.
        if (index_bits >= 32) {
            result.mmusr |= MMUSR_I;
            return result;
        }

        // A degenerate TC (IS + TIA..TID > 32, only rejected for E=1) would
        // underflow bit_pos and shift by a huge count: invalid translation.
        if (index_bits > bit_pos) {
            result.mmusr |= MMUSR_I;
            return result;
        }

        // Extract index from logical address
        bit_pos -= index_bits;
        uint32_t index = (logical_addr >> bit_pos) & ((1u << index_bits) - 1);
        ts = mmu_trace_step(trace, "level");
        if (ts) {
            static const char *const level_names[4] = {"A", "B", "C", "D"};
            mmu_trace_str(ts, "name", level_names[level]);
            mmu_trace_uint(ts, "index", index);
        }
        result.page_size_bits = bit_pos; // what this level's descriptor covers, if the walk stops here

        // Limit check on the index into THIS table, from the long-format
        // descriptor that pointed here.  MC68030UM: "When the L/U bit is set,
        // the limit is a lower limit, and an index less than the limit is out
        // of bounds.  When the L/U bit is zero, the limit is an upper limit,
        // and an index greater than the limit is out of bounds."  The field is
        // disabled by L/U = 1 with limit 0, or L/U = 0 with limit $7FFF, both
        // of which the comparisons below satisfy without a special case.
        //
        // On violation: "During a table search for a normal translation or a
        // PLOAD instruction, if a limit violation is detected, the ATC is
        // loaded with an entry having the bus error (B) bit set.  If a limit
        // violation is detected during a table search for a PTEST instruction,
        // the invalid (I) and limit (L) bits are set in the MMUSR."  MMUSR_L
        // was defined and never set by anything until now.
        if (limit_active && (limit_is_lower ? (index < limit_value) : (index > limit_value))) {
            result.mmusr |= MMUSR_I | MMUSR_L | MMUSR_B;
            result.mmusr |= (levels_walked & 7);
            if (ts) {
                mmu_trace_uint(ts, "limit", limit_value);
                mmu_trace_bool(ts, "lower_limit", limit_is_lower);
                mmu_trace_str(ts, "reason", "limit");
                mmu_trace_outcome(ts, "fault");
            }
            return result;
        }

        // Fetch descriptor from physical memory.
        // Short format: all fields (DT, flags, address) live in one 32-bit word.
        // Long format: upper 32 bits hold LIMIT/flags/DT; lower 32 bits hold
        // the table or page physical address.
        uint32_t desc_addr = table_addr + index * (long_desc ? 8 : 4);
        uint32_t desc_hi = phys_read32(desc_addr);
        uint32_t desc_lo = long_desc ? phys_read32(desc_addr + 4) : desc_hi;
        result.descriptor_addr = desc_addr; // track for PTEST's A-reg output
        levels_walked++;

        // DT is always in bits 1:0 of the first (upper, for long) word
        uint32_t dt = desc_hi & 3;
        if (ts) {
            mmu_trace_hex(ts, "addr", desc_addr);
            mmu_trace_hex(ts, "desc", desc_hi);
            if (long_desc)
                mmu_trace_hex(ts, "desc_lo", desc_lo);
            mmu_trace_uint(ts, "dt", dt);
            mmu_trace_str(ts, "type", mmu_dt_name(dt));
        }

        if (dt == DESC_DT_INVALID) {
            // Invalid descriptor → bus error
            result.mmusr |= MMUSR_I;
            result.mmusr |= (levels_walked & 7);
            mmu_trace_str(ts, "reason", "invalid");
            mmu_trace_outcome(ts, "fault");
            return result;
        }
        if (ts) {
            mmu_trace_bool(ts, "wp", ((desc_hi >> 2) & 1) != 0);
            mmu_trace_bool(ts, "u", ((desc_hi >> 3) & 1) != 0);
            if (long_desc)
                mmu_trace_bool(ts, "s", ((desc_hi >> 8) & 1) != 0);
        }

        // OR in this descriptor's protection bits.  Must happen before long_desc
        // is reassigned at the bottom of the loop: that reassignment describes
        // the NEXT level's format, not this one's.
        acc_wp |= ((desc_hi >> 2) & 1) != 0; // WP, both formats
        if (long_desc) {
            acc_s |= ((desc_hi >> 8) & 1) != 0; // S, long format only
            acc_sg |= ((desc_hi >> 9) & 1) != 0; // SG (MC68851), long format only
        }

        // U (bit 3) is set on EVERY descriptor the search touches, pointer
        // tables included.  MC68030UM, descriptor field definitions: "This bit
        // is automatically set by the processor when a descriptor is accessed
        // in which the U bit is clear except after a supervisor violation is
        // detected ... Updates of the U bit are performed before the MC68030
        // allows a page to be accessed.  The processor never clears this bit."
        // The same text notes a pointer may have its U set for an address that
        // is denied at a lower level, which is why this is not deferred until
        // the walk is known to succeed.
        if (update_um && !(acc_s && !supervisor) && !((desc_hi >> 3) & 1))
            (void)memory_phys_write32(desc_addr, desc_hi | (1u << 3));

        if (dt == DESC_DT_PAGE) {
            // Page descriptor (early termination) — translation complete.
            // The remaining address bits below bit_pos form the page offset.
            // Guard against `1u << 32` UB if a degenerate TC (IS=0, no TI
            // levels) left bit_pos at 32 — treat as invalid translation.
            if (bit_pos >= 32) {
                result.mmusr |= MMUSR_I;
                result.mmusr |= (levels_walked & 7);
                mmu_trace_str(ts, "reason", "invalid");
                mmu_trace_outcome(ts, "fault");
                return result;
            }
            uint32_t page_mask = (1u << bit_pos) - 1;
            // Short: address in same word as flags; Long: address in lower word.
            // The page address field is bits 31..PS: only the bits below the
            // PAGE SIZE are unused, however many index bits the early
            // termination left unwalked.  MC68030UM 9.5.3.1: "the physical
            // address in the ATC entry is the sum of the page address field in
            // the descriptor plus an offset.  The offset is the logical address
            // with the bits used in the search set to zero."  Masking the frame
            // to the whole covered range instead dropped the frame's low bits:
            // the IIci ROM maps logical 0 to physical $50000 (past the RBV's
            // in-RAM screen buffer) with a level-A descriptor $00050019, and that
            // came out as logical == physical, so the A/UX launcher's root
            // pointer block, written through logical $2000, landed at physical
            // $2000 while the ROM trampoline read it (MMU off) at $52000.
            uint32_t ps_mask = (1u << TC_PS(tc)) - 1;
            // The extra low-bit clear is not redundant for a malformed TC:
            // a PS below 2 leaves DT bits inside the mask.
            uint32_t phys_base = desc_lo & ~ps_mask & 0xFFFFFFFC;

            result.physical_addr = phys_base + (logical_addr & page_mask);
            result.page_size_bits = bit_pos;
            result.valid = true;
            // Accumulated above, this descriptor included.  M is deliberately
            // NOT accumulated: it is a per-page modified flag, not a protection
            // attribute, and nothing in 9.5.5 ORs it.
            result.write_protected = acc_wp;
            result.supervisor_only = acc_s;
            result.modified = (desc_hi >> 4) & 1;
            // G (MC68851UM 5.1.5.3.7): bit 7 of a short page descriptor, bit 39
            // -- bit 7 of the upper word -- of a long one.
            result.gate = ((desc_hi >> 7) & 1) != 0;
            result.shared = acc_sg;

            // M (bit 4) is set in the PAGE descriptor ahead of the write.
            // MC68030UM, descriptor field definitions: "The MC68030 sets the M
            // bit in the corresponding page descriptor before a write operation
            // to a page for which the M bit is zero, except after a descriptor
            // with the WP bit set is encountered, or after a supervisor
            // violation is encountered.  An access is considered to be a write
            // for updating purposes if either the R/W or RMC signal is low.
            // The MC68030 never clears this bit."
            if (update_um && write && !result.modified && !acc_wp && !(acc_s && !supervisor)) {
                (void)memory_phys_write32(desc_addr, desc_hi | (1u << 4));
                result.modified = true;
            }

            if (ts) {
                mmu_trace_bool(ts, "m", result.modified);
                mmu_trace_bool(ts, "ci", ((desc_hi >> 6) & 1) != 0);
                mmu_trace_hex(ts, "phys", result.physical_addr);
                mmu_trace_hex(ts, "size", 1u << bit_pos);
                mmu_trace_outcome(ts, "hit");
            }

            // Build MMUSR
            if (result.write_protected)
                result.mmusr |= MMUSR_W;
            if (result.modified)
                result.mmusr |= MMUSR_M;
            if (result.supervisor_only)
                result.mmusr |= MMUSR_S;
            result.mmusr |= (levels_walked & 7);
            return result;
        }

        // Table descriptor (short=DT2, long=DT3) — follow to next level.
        // Short: bits 31:4 hold TA; bit 3=U, bit 2=WP, bits 1:0=DT.
        // Long:  bits 31:4 of the lower word hold TA; bits 3:0 must be zero.
        // Either way mask with 0xFFFFFFF0 to strip the flag nibble.
        table_addr = desc_lo & 0xFFFFFFF0;
        if (ts) {
            mmu_trace_hex(ts, "next", table_addr);
            if (long_desc) {
                mmu_trace_uint(ts, "limit", (desc_hi >> 16) & 0x7FFF);
                mmu_trace_bool(ts, "lower_limit", ((desc_hi >> 31) & 1) != 0);
            }
            mmu_trace_outcome(ts, "next");
        }
        // A long-format table descriptor carries L/U in bit 31 of its upper
        // word and the 15-bit LIMIT in bits 30:16; both bound the next level's
        // index.  Short-format descriptors have no limit field, so following
        // one clears any limit inherited from above.
        limit_active = long_desc;
        if (long_desc) {
            limit_is_lower = (desc_hi >> 31) & 1;
            limit_value = (desc_hi >> 16) & 0x7FFF;
        }
        long_desc = (dt == DESC_DT_TABLE8);

        // A level-limited PTEST stops here: MC68030UM Table 9-3 (PTEST, level
        // 1-7) -- the search ends after `level` descriptors, N reports how many
        // were fetched, and W/S carry what the search accumulated so far.  The
        // A-register output is then this table descriptor's address, which is
        // how Penguin (MMU_V2's Get030_PTE) finds a page descriptor's parent.
        if (max_levels > 0 && levels_walked >= max_levels) {
            if (acc_wp)
                result.mmusr |= MMUSR_W;
            if (acc_s)
                result.mmusr |= MMUSR_S;
            result.mmusr |= (levels_walked & 7);
            return result;
        }
    }

    // Ran out of table levels without finding a page descriptor.
    // This shouldn't happen with a correctly configured TC, but treat as invalid.
    result.mmusr |= MMUSR_I;
    result.mmusr |= (levels_walked & 7);
    ts = mmu_trace_step(trace, "level");
    mmu_trace_str(ts, "reason", "no page descriptor");
    mmu_trace_outcome(ts, "fault");
    return result;
}

// Walk from the live root pointer: the SRP for a supervisor access when
// TC.SRE splits the trees, else the CRP.
static inline mmu_walk_result_t mmu_table_walk(mmu_state_t *mmu, uint32_t logical_addr, bool write, bool supervisor,
                                               bool update_um, mmu_trace_t *trace) {
    bool use_srp = TC_SRE(mmu->tc) && supervisor;
    return mmu_table_walk_from(mmu, use_srp ? mmu->srp : mmu->crp, use_srp ? "srp" : "crp", logical_addr, write,
                               supervisor, update_um, trace, 0);
}

// ============================================================================
// TLB Fill
// ============================================================================

// Fill the SoA entries for one translated page from a 68030 table walk.
//
// The mechanical half of this -- resolve the host pointer, bound the page
// index, suppress the fill for a logical- or physical-space logpoint, compute
// the adjusted base, track the page, write the four arrays -- is
// mmu_fill_soa_page, which the 68040 walker already calls directly.  What is
// specific to the 030 is only the POLICY for which of the two SoAs to fill, so
// that is all that lives here.
//
// Fill rules:
//   TT match: the transparent-translation registers are FC-specific
//     (supervisor-only or user-only), so fill ONLY the SoA matching the walk's
//     FC.  Filling both would leak the supervisor TT identity into the user
//     SoA, where the same VA actually maps elsewhere via the (C)RP.
//   Table walk: fill only the SoA matching the walk's FC, whatever TC.SRE
//     says.  The ATC tags every entry with the function code of the access
//     that created it (MC68030UM 9.5.1), so a translation a supervisor access
//     loaded never satisfies a user access, even when SRE=0 has both use the
//     CRP.  Filling the user SoA from a supervisor walk under SRE=0 broke
//     A/UX 1.1: its kernel calls Mac ROM code that switches TC to the Mac OS
//     single-root form, the kernel touches its vectors at logical 0 meanwhile,
//     and the identity translation landed in the user SoA.  TC came back to
//     SRE=1 with the flush-disable PMOVE, the entry survived, and the next
//     user fetch from page 0 read kernel memory ($FFFF: an F-line trap, then
//     "Memory fault - core dumped" in the installer).
static void mmu_fill_soa_entry(mmu_state_t *mmu, uint32_t logical_page, uint32_t physical_page, bool supervisor_only,
                               bool write_protected, bool supervisor, bool tt_match) {
    (void)tt_match; // TT registers are FC-specific too: the same rule
    bool fill_super = supervisor;
    bool fill_user = !supervisor && !supervisor_only;
    mmu_fill_soa_page(mmu, logical_page, physical_page, fill_super, fill_user, !write_protected);
}

// ============================================================================
// Public API
// ============================================================================

// Create MMU state
mmu_state_t *mmu_init(void) {
    mmu_state_t *mmu = (mmu_state_t *)calloc(1, sizeof(mmu_state_t));
    if (!mmu)
        return NULL;
    mmu->enabled = false;
    mmu->tlb_was_enabled = false;
    return mmu;
}

void mmu_set_board_strap(mmu_state_t *mmu, const mmu_board_strap_t *strap) {
    if (!mmu || !strap)
        return;
    mmu->fault_lo = strap->fault_lo;
    mmu->fault_hi = strap->fault_hi;
    mmu->icache_hold_enabled = strap->icache_hold;
}

// Destroy MMU state
void mmu_delete(mmu_state_t *mmu) {
    if (!mmu)
        return;
    if (g_mmu == mmu)
        g_mmu = NULL;
    free(mmu);
}

// Attach a 68040 register file (owned by the CPU) to the MMU state the
// memory map uses.
// From here on translation dispatches to the mmu040.c walker; `enabled`
// mirrors the 040's TC.E (kept in sync by mmu040_set_tc via the backlink).
void mmu_attach_mmu040(mmu_state_t *mmu, struct mmu040_state *m040) {
    if (!mmu)
        return;
    mmu->m040 = m040;
    if (m040) {
        m040->bus = mmu;
        mmu->enabled = m040->enabled;
    }
}

// Fill one 4 KiB SoA page from an already-resolved translation (68040 walker
// entry point).  Shares host resolution, logpoint suppression, and TLB
// tracking with the PMMU fill above.
//
// `fill_read` = false fills the write arrays only (a write-only transparent
// window); the read arrays are left for the tables.
//
// A physical page with no host memory but a device behind it is planted as
// the device's descriptor (memory_dev_entry_install), as the PowerPC fills
// do: later accesses dispatch from the table to the PHYSICAL device at its
// physical offset, with no table walk.  The installation is recorded, and
// the page tracked, so every TLB invalidation and decode change clears it.
static void fill_soa_page_dirs(uint32_t logical_page, uint32_t physical_page, bool fill_super, bool fill_user,
                               bool fill_read, bool writable) {
    uint32_t page_index = logical_page >> MEM_PAGE_SHIFT;
    if (page_index >= g_page_count)
        return;

    // Memory logpoints force the slow path (memory.md, Memory logpoints).  The
    // physical array is sized by the page table like the logical one, so a
    // physical page past it cannot be watched (and must not be indexed).
    uint32_t phys_index = physical_page >> MEM_PAGE_SHIFT;
    if (g_mem_active.logpoint_page_count && g_mem_active.logpoint_page_count[page_index])
        return;
    if (g_mem_active.logpoint_phys_page_count && phys_index < g_page_count &&
        g_mem_active.logpoint_phys_page_count[phys_index])
        return;

    bool host_writable;
    uint8_t *host_ptr = phys_resolve(physical_page, &host_writable);
    if (!host_ptr) {
        const mem_dev_desc_t *d = phys_index < g_page_count ? memory_dev_desc_for_page(phys_index) : NULL;
        if (!d)
            return; // unmapped physical address — leave SoA entry as zero
        if (fill_super) {
            if (fill_read)
                memory_dev_entry_install(g_supervisor_read, page_index, d);
            if (writable)
                memory_dev_entry_install(g_supervisor_write, page_index, d);
        }
        if (fill_user) {
            if (fill_read)
                memory_dev_entry_install(g_user_read, page_index, d);
            if (writable)
                memory_dev_entry_install(g_user_write, page_index, d);
        }
        tlb_track_page(page_index);
        return;
    }

    host_writable = host_writable && writable;

    uintptr_t adjusted = MEM_RAM_ENTRY((uintptr_t)host_ptr - logical_page);
    uintptr_t wadj = memory_write_fill(
        page_index, host_ptr, adjusted,
        host_writable ? ((fill_super ? MEM_WT_SUPER : 0u) | (fill_user ? MEM_WT_USER : 0u)) : 0u); // 0 on a code page

    if (fill_super) {
        if (g_supervisor_read && fill_read)
            g_supervisor_read[page_index] = adjusted;
        if (g_supervisor_write && host_writable)
            g_supervisor_write[page_index] = wadj;
    }
    if (fill_user) {
        if (g_user_read && fill_read)
            g_user_read[page_index] = adjusted;
        if (g_user_write && host_writable)
            g_user_write[page_index] = wadj;
    }
    // Track after the stores: the entry is on the list exactly when it is
    // populated, so the next invalidation zeroes it (or, past the tracker's
    // capacity, falls back to zeroing everything).
    tlb_track_page(page_index);
}

void mmu_fill_soa_page(mmu_state_t *mmu, uint32_t logical_page, uint32_t physical_page, bool fill_super, bool fill_user,
                       bool writable) {
    (void)mmu; // the page table is the one physical view
    fill_soa_page_dirs(logical_page, physical_page, fill_super, fill_user, true, writable);
}

// Invalidate the software TLB.  The memory map's population tracker zeroes
// only the populated entries (memory_soa_invalidate).
void mmu_invalidate_tlb(mmu_state_t *mmu) {
    // Fast path: when the MMU is disabled and was disabled the previous
    // time we ran (no enabled→disabled transition), the SoA fast-path
    // already holds the direct host-backed mappings the boot ROM relies
    // on; PMOVE updates to TC/SRP/TT0/TT1 don't perturb them, so the
    // zero-and-repopulate walk below is wasted work — and a hot one,
    // because the IIcx PrimaryInit's JMFB driver fires _SwapMMUMode
    // many thousands of times during slot-scan / sBlock dispatch and
    // each call PMOVE-writes TC.  The full path still runs on
    // disabled→enabled and enabled→disabled transitions, where the SoA
    // really does need to switch shape.
    bool now_enabled = mmu && mmu->enabled;
    if (!now_enabled && mmu && !mmu->tlb_was_enabled) {
        mmu->tlb_was_enabled = now_enabled;
        return;
    }
    if (mmu)
        mmu->tlb_was_enabled = now_enabled;
    // Any later invalidation ends an instruction-cache hold (mmu_icache_hold)
    if (mmu && mmu->icache_hold) {
        if (mmu->icache_hold == 2)
            mmu->icache_hold = 0;
        else
            mmu->icache_hold = 2; // the PMOVE's own flush keeps it
    }
    // A real invalidation is where the hardware ATC dies too: drop the cached
    // block descriptors along with the SoA fill.  (The dis→dis early-out above
    // and the FD PMOVE forms — which never call here — both preserve them.)
    atc_flush(mmu);
    memory_write_refused_reset(); // the write entries go with it on the switch core
    // Zero every SoA entry populated since the last invalidation -- the
    // memory map tracks them, so typically ~2000-3000 pages rather than the
    // whole 1M-page arrays.
    memory_soa_invalidate();

    // When the MMU is disabled, host-backed pages (RAM/ROM/VRAM) are
    // installed lazily on first access by the memory.c slow path via
    // rebuild_soa_page. An eager repopulate here would be a linear scan of
    // all g_page_count AoS slots (32 MB for SE/30) to find ~1500 host-backed
    // pages, and that scan dominates SE/30 boot (37% of CPU time). See
    // docs/notes/2026-06-23-mmu-tlb-invalidate-perf.md.
}

// Shared tail of the fault path: after a fill attempt, if the SoA entry
// stayed zero (physical page is device, unmapped, or logpoint-suppressed),
// decide bus error vs silent success.
//
// On real hardware, unmapped physical addresses cause bus errors.  However,
// Mac OS legitimately probes RAM expansion addresses (e.g. $00F80000,
// $80000000) via page table entries and expects to read $FF without
// faulting, and our deferred bus error mechanism is incompatible with the
// ROM's bail-out handler for data probes.  So only bus error for physical
// addresses that are clearly garbage — outside all known hardware regions.

// Handle a TLB miss: perform table walk or TT check, fill SoA entry.
// `probe_atc` selects whether the block-descriptor cache may satisfy the miss
// without a walk; PLOAD passes false to force a fresh table walk (its whole
// purpose is to reload the ATC from the current guest tables).
static bool mmu_handle_fault_internal(mmu_state_t *mmu, uint32_t logical_addr, bool write, bool supervisor,
                                      bool probe_atc) {
    if (!mmu || !mmu->enabled) {
        g_bus_error_is_pmmu = false; // no PMMU to blame: never a retry frame from stale state
        return false;
    }

    // Align to emulator page boundary for SoA entry
    uint32_t emu_page = logical_addr & ~(uint32_t)MEM_PAGE_MASK;

    // The fetch of the instruction after a PMOVE to TC, which the instruction
    // cache held: served from the old translation, once (see mmu_icache_hold).
    // Any other miss -- a data access, a write -- drops the hold unused.
    if (mmu->icache_hold) {
        bool fetch = !write && logical_addr == mmu->icache_hold_pc;
        mmu->icache_hold = 0;
        if (fetch) {
            mmu_fill_soa_page(mmu, emu_page, mmu->icache_hold_phys, supervisor, !supervisor, false);
            return true;
        }
    }

    // Check transparent translation first
    if (mmu_check_tt(mmu, logical_addr, write, supervisor)) {
        // TT match: identity mapping (logical = physical), in the direction
        // that matched only.  A TT register with RWM = 0 is transparent for
        // one direction; the other goes through the tables, so it must not
        // find a fast-path entry this match planted.
        bool reads = mmu_check_tt(mmu, logical_addr, false, supervisor);
        bool writes = mmu_check_tt(mmu, logical_addr, true, supervisor);
        fill_soa_page_dirs(emu_page, emu_page, supervisor, !supervisor, reads, writes);
        // If the page table had no host page there (unmapped physical), the SoA entry
        // stays zero.  For reads, only bus error within the configured NuBus
        // expansion slot range (e.g. $F9-$FD on SE/30).  Outside that range,
        // return 0 silently — the hardware doesn't bus error for internal
        // pseudo-slots like slot $F.  Writes are always silently dropped.
        if (!write) {
            uint32_t page_index = emu_page >> MEM_PAGE_SHIFT;
            if (page_index < g_page_count && g_supervisor_read && g_supervisor_read[page_index] == 0 &&
                memory_addr_faults_when_unmapped(logical_addr)) {
                // TT + unmapped physical = plain bus timeout; ROM handlers
                // expect skip semantics (Format $A).
                g_bus_error_is_pmmu = false;
                return false;
            }
        }
        return true;
    }

    // Block-descriptor cache: a prior walk of this range cached its
    // early-termination descriptor (the ATC residency the real 68030 gives).
    // On hit, fill just the touched page — no guest-table re-walk, and
    // mmu->mmusr stays untouched (matching ATC-hit behaviour on hardware).
    // Accesses the cached permissions would REJECT fall through to the real
    // walk so the failure publishes MMUSR exactly as before (A/UX's bus-error
    // path reads it).
    if (probe_atc) {
        atc_block_t *b = atc_probe(mmu, logical_addr, supervisor);
        // A write to a block whose descriptor still has M clear must fall
        // through to the real walk, so the walk can set M -- otherwise the
        // block cache would silently bypass the modified-bit protocol for every
        // page the block covers.
        if (b && !(b->supervisor_only && !supervisor) && !(b->write_protected && write) && !(write && !b->modified)) {
            uint32_t phys_page = b->phys_base + (emu_page - b->log_base);
            bool b_writable = !b->write_protected && b->modified;
            mmu_fill_soa_entry(mmu, emu_page, phys_page, b->supervisor_only, !b_writable, supervisor, false);
            return mmu_fault_epilogue(mmu, emu_page, phys_page, write, supervisor);
        }
    }

    // Perform table walk.  This is the real translation path (and PLOAD), so
    // the architectural history bits are maintained.
    mmu_walk_result_t result = mmu_table_walk(mmu, logical_addr, write, supervisor, /*update_um=*/true, NULL);

    // Publish the walk's MMUSR to mmu->mmusr so that any PMOVE MMUSR,EA the
    // kernel issues from its bus-error handler reflects the actual fault
    // condition (Invalid descriptor / Write-Protected / Supervisor-Only /
    // Bus error during walk).  Real M68030 sets MMUSR as a side effect of
    // the failing access; A/UX 3.0.1's bus-error path relies on this — it
    // reads MMUSR ~8000 times during boot without ever issuing PTEST.
    // Leaving mmu->mmusr stale (only mmu_test_address updated it) caused
    // the kernel to misclassify every fault as the previous PTEST's
    // condition and never reach the right page-allocator branch.
    //
    // Only a walk that FAILS publishes: a fault handler reads the status of
    // the access that faulted, and a successful walk -- any translation miss
    // filled in an interrupt handler -- must not overwrite the status a
    // kernel is between producing and reading.  Linux's bus_error030 does
    // `PTESTR #1,(A3),#7; PMOVE MMUSR,(A0)`; an interrupt between the two
    // replaced the PTEST's I with the interrupt's own successful walk, and
    // the kernel reported a "weird read access" and killed the process.
    // The MC68851 is the exception: its PSR is "affected only by the PTEST,
    // PMOVE to PSR, and PRESTORE instructions" (MC68851UM 6.1.8), and its
    // fault handlers PTEST the fault address (6.3.1).
    bool walk_faults = !result.valid || (result.supervisor_only && !supervisor) || (result.write_protected && write);
    if (mmu && walk_faults && mmu->pmmu_model != MMU_PMMU_68851)
        mmu->mmusr = result.mmusr;

    if (!result.valid) {
        // Invalid descriptor: PMMU walk fault, retry semantics (Format $B)
        g_bus_error_is_pmmu = true;
        return false;
    }

    // Check supervisor-only restriction
    if (result.supervisor_only && !supervisor) {
        g_bus_error_is_pmmu = true;
        return false; // user accessing supervisor page → bus error
    }

    // Check write protection
    if (result.write_protected && write) {
        g_bus_error_is_pmmu = true;
        return false; // write to write-protected page → bus error
    }

    // Fill the SoA entry for this emulator page.
    // The physical address from the walk gives us the physical page base.
    // We need to map the emulator's 4KB page granularity.
    uint32_t phys_page = result.physical_addr & ~(uint32_t)MEM_PAGE_MASK;
    // Write-array fill policy: a page becomes writable through the SoA only
    // once it is marked modified -- which this access establishes when it is a
    // write.  A read fault on a clean page deliberately leaves the write entry
    // empty so the first write re-faults and the walk sets M.  That is the
    // architectural modified-bit protocol (MC68030UM's ATC M-bit description:
    // on a write to a page whose entry has M clear the processor "aborts the
    // access and initiates a table search, setting the M bit in the page
    // descriptor ... and the access is retried"), and it is what a guest's VM
    // dirty-page accounting depends on.  Without this gate the write-back
    // above would be cosmetic: nothing would ever re-fault to trigger it.
    // mmu040.c has had the identical policy all along.
    bool soa_writable = !result.write_protected && (write || result.modified);
    mmu_fill_soa_entry(mmu, emu_page, phys_page, result.supervisor_only, !soa_writable, supervisor, false);

    // When the descriptor covers more than one emulator 4KB page (e.g. an
    // early-termination page descriptor at level A with 32 MB coverage), the
    // real 68030 ATC caches a single entry for the whole range and never
    // re-walks — the guest can clear the page-table root and still execute
    // correctly on real HW (observed in A/UX 3.0.1 boot, which clears
    // $104000 immediately after PMOVE TC while relying on ATC residency).
    // Mirror that by caching the walked descriptor; later faults inside the
    // range fill their page from the cache without re-walking.  Any stale
    // cached block for this range is dropped first so a fresh walk (PLOAD,
    // or a mapping reshaped from block to page tables) always supersedes it.
    atc_invalidate_covering(mmu, logical_addr, supervisor);
    uint32_t ps_bits = result.page_size_bits;
    if (ps_bits > MEM_PAGE_SHIFT && ps_bits < 32) {
        uint32_t log_mask = ~((1u << ps_bits) - 1);
        // The physical range starts at the descriptor's page frame, which need
        // not be aligned to the coverage (see the walk): recover it from the
        // translated address rather than masking it to the range.
        uint32_t phys_range_base = result.physical_addr - (logical_addr & ~log_mask);
        atc_record(mmu, logical_addr & log_mask, log_mask, phys_range_base, result.supervisor_only,
                   result.write_protected, result.modified, supervisor);
    }

    // If the page table had no host page there (unmapped physical), the SoA entry
    // stays zero.  On real hardware, the physical bus access would fail
    // (no device responds) and generate a bus error — see mmu_fault_epilogue.
    return mmu_fault_epilogue(mmu, emu_page, phys_page, write, supervisor);
}

// Handle a TLB miss: perform table walk or TT check, fill SoA entry.
bool mmu_handle_fault(mmu_state_t *mmu, uint32_t logical_addr, bool write, bool supervisor) {
    if (mmu && mmu->m040)
        return mmu040_handle_fault(mmu, logical_addr, write, supervisor);
    return mmu_handle_fault_internal(mmu, logical_addr, write, supervisor, true);
}

void mmu_icache_hold(mmu_state_t *mmu, uint32_t pc, bool supervisor) {
    if (!mmu || mmu->m040 || !mmu->icache_hold_enabled)
        return;
    uint32_t phys = mmu_translate_debug(mmu, pc, supervisor);
    mmu->icache_hold_pc = pc;
    mmu->icache_hold_log = pc & ~(uint32_t)MEM_PAGE_MASK;
    mmu->icache_hold_phys = phys & ~(uint32_t)MEM_PAGE_MASK;
    mmu->icache_hold = phys_resolve(phys, NULL) != NULL;
}

// PLOAD: force a fresh table walk and (re)load the cached translation,
// bypassing the block-descriptor cache — the freshly walked descriptor
// replaces any stale cached block for the range.
bool mmu_pload(mmu_state_t *mmu, uint32_t logical_addr, bool write, bool supervisor) {
    return mmu_handle_fault_internal(mmu, logical_addr, write, supervisor, false);
}

// The MC68851 PSR for a PTEST, from the shared walker's 68030-shaped result
// (MC68851UM 6.1.8; M68000PRM PTEST (MC68851)).  The layouts agree on B, L,
// S, W, I, M (bit 9 on both) and N; they differ in the 851's G and C, and its
// level-0 rules: an ATC
// search reports a translation the table search would refuse as an entry with
// its bus-error bit set (B and I), and never L, S or N.  At levels 1-7, B
// means a bus error during the search, which the walker never meets, so a
// limit violation is I and L alone.  S is a user-FC access meeting a
// supervisor-only descriptor.  A (access levels) is not modelled: always 0.
static uint16_t mmu_psr851(const mmu_walk_result_t *r, bool supervisor, unsigned level) {
    uint16_t walk = r->mmusr;
    uint16_t psr = walk & (MMUSR_W | MMUSR_I);
    bool s_violation = (walk & MMUSR_S) && !supervisor;
    if (level == 0) {
        if ((walk & MMUSR_I) || s_violation)
            psr |= MMUSR_B | MMUSR_I;
    } else {
        psr |= walk & (MMUSR_L | 7u);
        if (s_violation)
            psr |= MMUSR_S;
    }
    if (r->valid) {
        if (r->modified)
            psr |= PSR851_M;
        if (r->gate)
            psr |= PSR851_G;
        if (r->shared)
            psr |= PSR851_C;
    }
    return psr;
}

// PTEST: test address translation without faulting
uint16_t mmu_test_address(mmu_state_t *mmu, uint32_t logical_addr, bool write, bool supervisor,
                          uint32_t *desc_addr_out) {
    return mmu_ptest(mmu, logical_addr, write, supervisor, 0, desc_addr_out);
}

uint16_t mmu_ptest(mmu_state_t *mmu, uint32_t logical_addr, bool write, bool supervisor, unsigned level,
                   uint32_t *desc_addr_out) {
    if (desc_addr_out)
        *desc_addr_out = 0;
    if (!mmu)
        return MMUSR_I;

    // Transparent translation applies to the level-0 (ATC) form only.
    // MC68030UM Table 9-3, T bit: "PTEST, Level 0 -- This bit is set if a
    // match occurred in either (or both) of the transparent translation
    // registers"; "PTEST, Level 1-7 -- This bit is set to zero": a table
    // search ignores TT0/TT1.  Penguin relies on it: it opens TT1 over all of
    // FC 1 so MOVES can read the tables, then PTESTs with FC 1 at level 7.
    if (level == 0 && mmu->enabled && mmu_check_tt(mmu, logical_addr, write, supervisor)) {
        mmu->mmusr = MMUSR_T;
        return MMUSR_T;
    }

    if (!mmu->enabled && level == 0) {
        // MMU disabled: identity mapping, no faults
        mmu->mmusr = 0;
        return 0;
    }

    // Perform table walk (without modifying SoA entries).  M68000PRM PTEST:
    // the instruction "alters neither the used or modified bits of the
    // translation tables nor the address translation cache", so update_um is
    // false -- the opposite default from the 68040, whose PTEST does update
    // them (MC68040UM 3.7.3).  The level-0 form has no ATC model to search, so
    // it walks the whole tree as the ATC would have been loaded from them.
    bool use_srp = TC_SRE(mmu->tc) && supervisor;
    mmu_walk_result_t result =
        mmu_table_walk_from(mmu, use_srp ? mmu->srp : mmu->crp, use_srp ? "srp" : "crp", logical_addr, write,
                            supervisor, /*update_um=*/false, NULL, (int)(level & 7u));

    uint16_t status = mmu->pmmu_model == MMU_PMMU_68851 ? mmu_psr851(&result, supervisor, level) : result.mmusr;
    mmu->mmusr = status;
    if (desc_addr_out)
        *desc_addr_out = result.descriptor_addr;
    return status;
}

// Debug-only translation: resolve logical address to physical without side effects.
// Returns the physical address, or logical_addr if translation fails.
uint32_t mmu_translate_debug(mmu_state_t *mmu, uint32_t logical_addr, bool supervisor) {
    uint32_t pa;
    mmu_translate_checked(mmu, logical_addr, supervisor, &pa); // leaves logical_addr on failure
    return pa;
}

// Validity-reporting sibling of mmu_translate_debug.  Same side-effect-free
// walk, but distinguishes a genuine identity mapping from a failed walk: both
// leave *pa_out == logical_addr, yet only the former returns true.  A failed
// walk MUST fault rather than be mistaken for identity-mapped device I/O.
bool mmu_translate_checked(mmu_state_t *mmu, uint32_t logical_addr, bool supervisor, uint32_t *pa_out) {
    if (!mmu || !mmu->enabled) {
        if (pa_out)
            *pa_out = logical_addr;
        return true; // MMU off: identity, always valid
    }
    if (mmu->m040)
        return mmu040_translate_checked(mmu, logical_addr, supervisor, pa_out);
    if (mmu_check_tt(mmu, logical_addr, false, supervisor)) {
        if (pa_out)
            *pa_out = logical_addr;
        return true; // transparent translation: identity, valid
    }
    mmu_walk_result_t result = mmu_table_walk(mmu, logical_addr, false, supervisor, /*update_um=*/false, NULL);
    if (pa_out)
        *pa_out = result.valid ? result.physical_addr : logical_addr;
    return result.valid;
}

// The debugger's translation (translate / walk / map): side-effect-free, with
// the protection the queried privilege sees and, when `trace` is given, the
// TT check and every table level the walk read.
void mmu_debug_translate(mmu_state_t *mmu, uint32_t logical_addr, bool supervisor, bool fetch, mmu_xlate_t *out,
                         mmu_trace_t *trace) {
    if (!mmu || !mmu->enabled) {
        mmu_xlate_identity(out, logical_addr); // MMU off: identity everywhere
        return;
    }
    if (mmu->m040) {
        mmu040_debug_translate(mmu->m040, mmu, logical_addr, supervisor, fetch, out, trace);
        return;
    }
    out->space = NULL;

    // Transparent translation first: a match bypasses the tables.  The 030's
    // TT match does not distinguish instruction fetches from data.
    mmu_trace_step_t *ts = mmu_trace_step(trace, "tt");
    // A register that matches only writes (RWM = 0, R/W = 0) still names
    // the page here; its read half goes through the tables.
#define TT_HITS(tt)                                                                                                    \
    (tt_matches((tt), logical_addr, false, supervisor) || tt_matches((tt), logical_addr, true, supervisor))
    const char *tt_name = TT_HITS(mmu->tt0) ? "tt0" : TT_HITS(mmu->tt1) ? "tt1" : NULL;
#undef TT_HITS
    if (tt_name) {
        uint32_t tt = tt_name[2] == '0' ? mmu->tt0 : mmu->tt1;
        mmu_trace_str(ts, "name", tt_name);
        mmu_trace_hex(ts, "value", tt);
        mmu_trace_outcome(ts, "hit");
        out->phys = logical_addr;
        out->valid = true;
        out->via = "tt";
        // A TT register with RWM = 0 matches one direction only; the other
        // goes through the tables instead.
        out->access =
            mmu_access(tt_matches(tt, logical_addr, false, supervisor), tt_matches(tt, logical_addr, true, supervisor));
        out->span_bits = 24; // TT registers match on A31-A24
        return;
    }

    mmu_walk_result_t r = mmu_table_walk(mmu, logical_addr, false, supervisor, /*update_um=*/false, trace);
    out->via = "page";
    out->valid = r.valid;
    out->phys = r.valid ? r.physical_addr : logical_addr;
    out->access = mmu_access(!(r.supervisor_only && !supervisor), !r.write_protected);
    out->span_bits = r.page_size_bits;
}

// Translate against an explicit CRP root (e.g. a snapshot of MAE's CRP), as
// a user-mode read or write of that address space would be translated.
// Side-effect-free: a user-mode walk from the supplied root, which leaves the
// MMU's own CRP untouched.  TT checks are skipped for the page offset only
// after the walk to keep the result page-faithful to the supplied CRP.
// A page the process itself could not access that way (supervisor-only, or
// write-protected for a write: a Unix program's text) does not translate.
bool mmu_translate_with_crp(mmu_state_t *mmu, uint32_t logical_addr, uint64_t crp_root, bool write, uint32_t *pa_out) {
    if (!mmu || !pa_out)
        return false;
    // Without a known CRP we cannot reach the target address space.
    if (crp_root == 0)
        return false;
    // If the MMU is disabled, every address is identity-mapped.
    if (!mmu->enabled) {
        *pa_out = logical_addr;
        return true;
    }
    // TT registers do not depend on the CRP, so an early TT match is
    // valid for the supplied address space too.
    if (mmu_check_tt(mmu, logical_addr, write, /*supervisor=*/false)) {
        *pa_out = logical_addr;
        return true;
    }
    // User-mode walk from the supplied root.  The walk reads guest tables
    // through the page table but does not touch the SoA arrays.
    mmu_walk_result_t result = mmu_table_walk_from(mmu, crp_root, "crp", logical_addr, false, /*supervisor=*/false,
                                                   /*update_um=*/false, NULL, 0);
    if (!result.valid)
        return false;
    // The protection the process's own access would meet
    if (result.supervisor_only || (write && result.write_protected))
        return false;
    *pa_out = result.physical_addr;
    return true;
}

// ============================================================================
// The memory map's translation (mem_translate_if_t)
// ============================================================================

// mem_translate_if_t.translate: the side-effect-free walk (data side, TT
// registers first), or on the 68040 the instruction side's ITT registers for
// a fetch; identity, valid, while translation is off.
static bool mmu_xif_translate(void *ctx, uint32_t logical, bool supervisor, bool fetch, uint32_t *phys,
                              const char **space) {
    mmu_state_t *mmu = ctx;
    if (space)
        *space = NULL; // one physical space
    if (fetch && mmu->m040 && mmu->enabled) {
        mmu_xlate_t x;
        mmu_debug_translate(mmu, logical, supervisor, true, &x, NULL);
        *phys = x.valid ? x.phys : logical;
        return x.valid;
    }
    return mmu_translate_checked(mmu, logical, supervisor, phys);
}

// mem_translate_if_t.paging_on: TC's enable bit.
static bool mmu_xif_paging_on(void *ctx) {
    return ((const mmu_state_t *)ctx)->enabled;
}

void mmu_install(memory_map_t *mem, mmu_state_t *mmu) {
    if (!mem)
        return;
    memory_map_set_pmmu(mem, mmu);
    mem_translate_if_t xif = {.ctx = mmu, .translate = mmu_xif_translate, .paging_on = mmu_xif_paging_on};
    memory_map_set_translate(mem, mmu ? &xif : NULL);
}

// ============================================================================
// The machine.cpu.mmu inspectors: the 68030 PMMU and the MC68851
// ============================================================================
//
// The 68030's PMMU (class pmmu030) and the MC68851 in a 68020's socket
// (pmmu851) are one mmu_state_t and walker, so their object-model classes
// live here, next to the state: the registers as attributes, translate /
// walk / map / descriptor / peek, the checkpoint block and the engine build.
// The 68040's class is mmu040.c's.  instance_data on the node is the
// mmu_state_t itself.

// A half of a 64-bit root pointer (CRP, SRP, the 851's DRP): user_data is the
// field's offset times two, plus 1 for the high longword.
static DEF_GETTER(pmmu_attr_root_half) {
    const mmu_state_t *mmu = object_data(self);
    uintptr_t ud = (uintptr_t)m->attr.user_data;
    uint64_t v;
    memcpy(&v, (const uint8_t *)mmu + (ud >> 1), sizeof(v));
    return val_uint(4, (ud & 1) ? (uint32_t)(v >> 32) : (uint32_t)v);
}
#define PMMU_ROOT_HALF(field, hi)                                                                                      \
    .get = pmmu_attr_root_half,                                                                                        \
    .user_data = (const void *)(uintptr_t)(offsetof(mmu_state_t, field) * 2 + (hi) +                                   \
                                           0 * sizeof(char[sizeof(((mmu_state_t *)0)->field) == 8 ? 1 : -1]))

// --- Inspection methods, shared by the 030, 851 and 040 nodes ---
//
// translate, walk, map, descriptor and peek exist on every MMU kind (68030,
// 68040, PowerPC, the Lisa's segment MMU) with the same result shapes
// (debug_mmu.h), so a debugger needs no per-kind code to label an address,
// trace a translation, list the mappings or read memory.  The translation
// itself is mmu_debug_translate, which dispatches to the 68040 walker.

// The 68K MMUs' debugger translation (debug_mmu_xlate_fn).
static void mmu68k_xlate(void *ctx, uint32_t addr, bool supervisor, bool fetch, mmu_xlate_t *out, mmu_trace_t *trace) {
    (void)ctx;
    mmu_debug_translate(g_mmu, addr, supervisor, fetch, out, trace);
}

// translate(addr, [supervisor], [fetch]) -> {phys, valid, via, access}.
// Omitted `supervisor` means the CPU's current state.  `fetch` selects the
// 040's instruction TT registers; the 030 PMMU's TT match does not distinguish.
DEF_METHOD(mmu68k_method_translate) {
    return debug_mmu_translate(mmu68k_xlate, NULL, debug_cpu_is_supervisor(), argc, argv);
}

// walk(addr, [supervisor], [fetch]) -> translate's map plus the steps: the
// TT check, the root pointer, and every table level the walk read.
DEF_METHOD(mmu68k_method_walk) {
    return debug_mmu_walk(mmu68k_xlate, NULL, debug_cpu_is_supervisor(), argc, argv);
}

// map([start], [end], [supervisor], [fetch], [limit]) -> the mapped runs.
// The scan steps one page: TC.PS on the 030 PMMU and the 851 (256 bytes to
// 32 KB; below 4 KB a coarser step would call a run linear when the pages
// between two samples map elsewhere), 4 KB otherwise (the 040's 4 or 8 KB).
DEF_METHOD(mmu68k_method_map) {
    unsigned shift = 12;
    if (g_mmu && !g_mmu->m040 && TC_PS(g_mmu->tc) >= 8 && TC_PS(g_mmu->tc) < 12)
        shift = TC_PS(g_mmu->tc);
    return debug_mmu_map(mmu68k_xlate, NULL, debug_cpu_is_supervisor(), 1ull << 32, shift, argc, argv);
}

// descriptor formats: the 030's two descriptor sizes.
static const char *const mmu030_desc_formats[] = {"short", "long", NULL};

// Index of the `format` argument (argv[2]) in its enum table; `dflt` when omitted.
int mmu68k_desc_format(int argc, const value_t *argv, const char *const *table, int dflt) {
    if (argc <= 2)
        return dflt;
    if (argv[2].kind == VK_ENUM)
        return argv[2].enm.idx;
    if (argv[2].kind == VK_STRING && argv[2].s)
        for (int i = 0; table[i]; i++)
            if (strcmp(argv[2].s, table[i]) == 0)
                return i;
    return dflt;
}

// descriptor(addr, [count], [format]) on the 68030 and the MC68851: decode
// short (4-byte) or long (8-byte) descriptors at a physical address.  A
// descriptor's own type field says page or table; at the last level a table
// type means indirect, whose address is bits 31:2 (`indirect`), where a
// table's is bits 31:4 (`next`).  On the 851 a page descriptor also carries
// G and L, and a long one RAL, WAL and SG (MC68851UM 5.1.5.3).
static DEF_METHOD(mmu030_method_descriptor) {
    if (!g_mmu)
        return val_err("mmu not present");
    uint32_t addr = (uint32_t)argv[0].u;
    uint32_t count = debug_mmu_desc_count(argc, argv);
    bool is_long = mmu68k_desc_format(argc, argv, mmu030_desc_formats, 0) == 1;
    uint32_t ps_mask = (1u << TC_PS(g_mmu->tc)) - 1; // page-address bits below the page size are unused
    bool m851 = mmu_is_68851(g_mmu);
    value_t *items = NULL;
    size_t len = 0, cap = 0;
    for (uint32_t i = 0; i < count; i++, addr += is_long ? 8 : 4) {
        uint32_t hi = memory_phys_read32(addr);
        uint32_t lo = is_long ? memory_phys_read32(addr + 4) : hi;
        uint32_t dt = hi & 3;
        value_map_builder_t *b = val_map_new();
        debug_mmu_put_hex(b, "addr", addr);
        debug_mmu_put_hex(b, "desc", hi);
        if (is_long)
            debug_mmu_put_hex(b, "desc_lo", lo);
        val_map_put(b, "dt", val_uint(4, dt));
        val_map_put(b, "type", val_str(dt == DESC_DT_INVALID ? "invalid" : dt == DESC_DT_PAGE ? "page" : "table"));
        if (dt != DESC_DT_INVALID) {
            debug_mmu_put_bool(b, "wp", (hi >> 2) & 1);
            debug_mmu_put_bool(b, "u", (hi >> 3) & 1);
            if (is_long) {
                debug_mmu_put_bool(b, "s", (hi >> 8) & 1);
                // LIMIT and L/U: a long table descriptor and a long
                // (early-termination) page descriptor both carry them
                val_map_put(b, "limit", val_uint(4, (hi >> 16) & 0x7FFF));
                debug_mmu_put_bool(b, "lower_limit", (hi >> 31) & 1);
                if (m851) {
                    val_map_put(b, "ral", val_uint(1, (hi >> 13) & 7));
                    val_map_put(b, "wal", val_uint(1, (hi >> 10) & 7));
                    debug_mmu_put_bool(b, "sg", (hi >> 9) & 1);
                }
            }
        }
        if (dt == DESC_DT_PAGE) {
            debug_mmu_put_bool(b, "m", (hi >> 4) & 1);
            debug_mmu_put_bool(b, "ci", (hi >> 6) & 1);
            if (m851) {
                debug_mmu_put_bool(b, "g", (hi >> 7) & 1);
                debug_mmu_put_bool(b, "l", (hi >> 5) & 1);
            }
            debug_mmu_put_hex(b, "phys", lo & ~ps_mask & 0xFFFFFFFCu);
        } else if (dt != DESC_DT_INVALID) {
            debug_mmu_put_hex(b, "next", lo & 0xFFFFFFF0u);
            debug_mmu_put_hex(b, "indirect", lo & 0xFFFFFFFCu);
            val_map_put(b, "next_format", val_str(dt == DESC_DT_TABLE8 ? "long" : "short"));
        }
        val_list_push(&items, &len, &cap, val_map_finish(b));
    }
    return val_list(items, len);
}

// One peek read: "logical" reads through the MMU in the CPU's current state;
// "physical" reads the physical address directly.
static value_t mmu68k_peek_read(void *ctx, uint32_t addr, unsigned size, bool physical, uint32_t *out) {
    (void)ctx;
    if (physical) {
        bool ok;
        *out = memory_debug_read_phys(addr, size, &ok);
        return ok ? val_none() : val_err("peek: nothing at physical $%08X", addr);
    }
    *out = size == 1   ? memory_debug_read_uint8(addr)
           : size == 2 ? memory_debug_read_uint16(addr)
                       : memory_debug_read_uint32(addr);
    return val_none();
}

// peek(addr, [size], [space]) -> the value, big-endian (debug_mmu_peek).
DEF_METHOD(mmu68k_method_peek) {
    return debug_mmu_peek(mmu68k_peek_read, NULL, argc, argv);
}

// descriptor's arguments on the 030 and the 851.
static const arg_decl_t mmu030_desc_args[] =
    MMU68K_DESC_ARGS(mmu030_desc_formats, "\"short\" (4-byte) or \"long\" (8-byte) descriptors", "short");
const arg_decl_t mmu68k_peek_args[DEBUG_MMU_PEEK_NARGS] = DEBUG_MMU_PEEK_ARGS("address", "\"logical\" or \"physical\"");

// The attributes both PMMU classes open with: TC and the two root pointers.
// clang-format off
#define PMMU_ROOT_ATTRS                                                                                                \
    {.kind = MK_ATTR,                                                                                                  \
     .name = "tc",                                                                                                     \
     .flags = M_CAT_ADVANCED,                                                                                          \
     .doc = "Translation control: the enable bit, page size, and the initial-shift/table-index split",                 \
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu_state_t, tc), .set = NULL}},           \
    {.kind = MK_ATTR,                                                                                                  \
     .name = "crp_hi",                                                                                                 \
     .flags = M_CAT_ADVANCED,                                                                                          \
     .doc = "CPU root pointer, high longword — descriptor type and limit for the user-space table",                    \
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, PMMU_ROOT_HALF(crp, 1), .set = NULL}},                 \
    {.kind = MK_ATTR,                                                                                                  \
     .name = "crp_lo",                                                                                                 \
     .flags = M_CAT_ADVANCED,                                                                                          \
     .doc = "CPU root pointer, low longword — physical address of the user-space root table",                          \
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, PMMU_ROOT_HALF(crp, 0), .set = NULL}},                 \
    {.kind = MK_ATTR,                                                                                                  \
     .name = "srp_hi",                                                                                                 \
     .flags = M_CAT_ADVANCED,                                                                                          \
     .doc = "Supervisor root pointer, high longword; used only when TC selects a separate supervisor tree",            \
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, PMMU_ROOT_HALF(srp, 1), .set = NULL}},                 \
    {.kind = MK_ATTR,                                                                                                  \
     .name = "srp_lo",                                                                                                 \
     .flags = M_CAT_ADVANCED,                                                                                          \
     .doc = "Supervisor root pointer, low longword — physical address of the supervisor root table",                   \
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, PMMU_ROOT_HALF(srp, 0), .set = NULL}}

// The members both PMMU classes close with: `enabled`, the shared methods and
// the 030/851 descriptor decoder.
#define PMMU_TAIL_MEMBERS                                                                                              \
    {.kind = MK_ATTR,                                                                                                  \
     .name = "enabled",                                                                                                \
     .doc = "Nonzero when TC's enable bit is set and translation is actually in effect",                               \
     .attr = {.type = VK_UINT, OBJ_U8_GET(mmu_state_t, enabled), .set = NULL}},                                        \
    MMU68K_METHODS,                                                                                                    \
    {.kind = MK_METHOD,                                                                                                \
     .name = "descriptor",                                                                                             \
     .examples = EXAMPLES("machine.cpu.mmu.descriptor 0x3000 4", "machine.cpu.mmu.descriptor 0x3000 2 long"),          \
     .doc = "Decode raw PMMU descriptors at a physical address",                                                       \
     .method = {.result_doc = "[{addr, desc, desc_lo?, dt, type, ...}]",                                               \
                .args = mmu030_desc_args,                                                                              \
                .nargs = 3,                                                                                            \
                .result = VK_LIST,                                                                                     \
                .fn = mmu030_method_descriptor}}
// clang-format on

// The 68030 PMMU's members.
static const member_t pmmu030_members[] = {
    PMMU_ROOT_ATTRS,
    {.kind = MK_ATTR,
      .name = "tt0",
      .flags = M_CAT_ADVANCED,
      .doc = "Transparent translation register 0 — an address range that bypasses the page tables entirely",
      .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu_state_t, tt0), .set = NULL}  },
    {.kind = MK_ATTR,
      .name = "tt1",
      .flags = M_CAT_ADVANCED,
      .doc = "Transparent translation register 1 — the second such range",
      .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu_state_t, tt1), .set = NULL}  },
    {.kind = MK_ATTR,
      .name = "mmusr",
      .flags = M_CAT_ADVANCED,
      .doc = "Status of the last PTEST: bus error, resident, write-protected, and the level reached",
      .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U16_GET(mmu_state_t, mmusr), .set = NULL}},
    PMMU_TAIL_MEMBERS,
};

// The MC68851's members: the same mmu_state_t and walker as the 68030 PMMU,
// with the 851's register set -- no transparent-translation registers, the
// DMA root pointer, PCSR and the access-control registers.
static const member_t pmmu851_members[] = {
    PMMU_ROOT_ATTRS,
    {.kind = MK_ATTR,
      .name = "drp_hi",
      .flags = M_CAT_ADVANCED,
      .doc = "DMA root pointer, high longword; translates only DMA masters (function code bit 3), never the CPU",
      .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, PMMU_ROOT_HALF(drp, 1), .set = NULL}         },
    {.kind = MK_ATTR,
      .name = "drp_lo",
      .flags = M_CAT_ADVANCED,
      .doc = "DMA root pointer, low longword — physical address of the DMA root table",
      .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, PMMU_ROOT_HALF(drp, 0), .set = NULL}         },
    {.kind = MK_ATTR,
      .name = "psr",
      .flags = M_CAT_ADVANCED,
      .doc = "PMMU status of the last PTEST: bus error, limit, supervisor, write-protected, invalid, levels",
      .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U16_GET(mmu_state_t, mmusr), .set = NULL}},
    {.kind = MK_ATTR,
      .name = "pcsr",
      .flags = M_CAT_ADVANCED,
      .doc = "PMMU cache status: the task alias of the CPU root pointer, and whether loading it flushed entries",
      .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U16_GET(mmu_state_t, pcsr), .set = NULL} },
    {.kind = MK_ATTR,
      .name = "ac",
      .flags = M_CAT_ADVANCED,
      .doc = "Access control: module control, access-level bits in use, module descriptor size",
      .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U16_GET(mmu_state_t, ac), .set = NULL}   },
    {.kind = MK_ATTR,
      .name = "cal",
      .flags = M_CAT_ADVANCED,
      .doc = "Current access level (bits 7:5)",
      .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U8_GET(mmu_state_t, cal), .set = NULL}   },
    {.kind = MK_ATTR,
      .name = "val",
      .flags = M_CAT_ADVANCED,
      .doc = "Validate access level: the caller's level, for PVALID (bits 7:5)",
      .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U8_GET(mmu_state_t, val), .set = NULL}   },
    {.kind = MK_ATTR,
      .name = "scc",
      .flags = M_CAT_ADVANCED,
      .doc = "Stack change control: which access-level changes switch stacks in a module call",
      .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U8_GET(mmu_state_t, scc), .set = NULL}   },
    PMMU_TAIL_MEMBERS,
};

// The PMMU's registers as its block, in canonical order, for both
// directions.  tlb_was_enabled drives mmu_invalidate_tlb's disabled ->
// disabled early-out, so a restored machine starts from the saved transition
// state.  The ATC block cache and the instruction-cache hold are guest
// state too: guests rely on ATC residency across a table change (A/UX 3.0.1
// boot) and on the hold across PMOVE TC (the V8-family ROMs), so a
// checkpoint taken inside either window must carry them.  The per-page SoA
// fill is not carried: it refills from the tables.
#define MMU030_CP_FIELDS(OP, cp, mmu)                                                                                  \
    CP_FIELD(OP, cp, (mmu)->tc);                                                                                       \
    CP_FIELD(OP, cp, (mmu)->crp);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->srp);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->tt0);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->tt1);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->mmusr);                                                                                    \
    CP_FIELD(OP, cp, (mmu)->enabled);                                                                                  \
    CP_FIELD(OP, cp, (mmu)->tlb_was_enabled);                                                                          \
    CP_ARRAY(OP, cp, (mmu)->atc);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->atc_next);                                                                                 \
    CP_FIELD(OP, cp, (mmu)->icache_hold);                                                                              \
    CP_FIELD(OP, cp, (mmu)->icache_hold_pc);                                                                           \
    CP_FIELD(OP, cp, (mmu)->icache_hold_log);                                                                          \
    CP_FIELD(OP, cp, (mmu)->icache_hold_phys);                                                                         \
    CP_FIELD(OP, cp, (mmu)->last_user_crp)

// The MC68851's own registers (mmu.h), after the shared block: only an 851
// carries them (the model is a construction fact, the same on both sides of
// a checkpoint).
#define MMU851_CP_FIELDS(OP, cp, mmu)                                                                                  \
    CP_FIELD(OP, cp, (mmu)->drp);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->pcsr);                                                                                     \
    CP_FIELD(OP, cp, (mmu)->ac);                                                                                       \
    CP_FIELD(OP, cp, (mmu)->cal);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->val);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->scc);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->bad);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->bac);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->rpt);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->rpt_valid);                                                                                \
    CP_FIELD(OP, cp, (mmu)->rpt_next)

static void pmmu_life_save(void *self, checkpoint_t *cp) {
    mmu_state_t *mmu = self;
    MMU030_CP_FIELDS(system_write_checkpoint_data, cp, mmu);
    if (mmu_is_68851(mmu)) {
        MMU851_CP_FIELDS(system_write_checkpoint_data, cp, mmu);
    }
}
static void pmmu_life_load(void *self, checkpoint_t *cp) {
    mmu_state_t *mmu = self;
    MMU030_CP_FIELDS(system_read_checkpoint_data, cp, mmu);
    if (mmu_is_68851(mmu)) {
        MMU851_CP_FIELDS(system_read_checkpoint_data, cp, mmu);
    }
    // A checkpoint is a user-supplied file: the cursor indexes the ATC.
    if (mmu->atc_next < 0 || mmu->atc_next >= ATC_BLOCKS)
        mmu->atc_next = 0;
    if (mmu->icache_hold > 2)
        mmu->icache_hold = 0;
}
static const object_life_t pmmu_life = {.save = pmmu_life_save, .load = pmmu_life_load};

// The MC68851 is a chip of its own on the board's /RESET net, so the 68020's
// RESET instruction reaches it (MC68851UM 4.1.1); the 68030's PMMU is inside
// the CPU, which that instruction leaves alone.
OBJECT_LIFE_RESET_THUNK(pmmu851_life, mmu_state_t, mmu851_reset)
static const object_life_t pmmu851_life = {
    .save = pmmu_life_save, .load = pmmu_life_load, .reset = pmmu851_life_reset_};

// Built by the engine as the CPU's child (cpu_build_children): the PMMU at
// power-on, the memory map's translation unit (g_mmu) from here on.  The
// board straps it (mmu_set_board_strap) in its own construct.  The class
// says which PMMU: the 68030's own or an MC68851.
static void *pmmu_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    mmu_state_t *mmu = mmu_init();
    if (!mmu)
        return NULL;
    mmu_set_pmmu_model(mmu, object_class(self) == &pmmu851_class ? MMU_PMMU_68851 : MMU_PMMU_68030);
    mmu_install(cfg->memory_map, mmu);
    return mmu;
}
static void pmmu_build_destroy(void *state, config_t *cfg) {
    if (cfg->memory_map)
        mmu_install(cfg->memory_map, NULL);
    mmu_delete(state); // also clears g_mmu if it matches
}
static const object_build_ops_t pmmu_build = {.construct = pmmu_build_construct, .destroy = pmmu_build_destroy};

const class_desc_t pmmu030_class = {
    .build = &pmmu_build,
    .life = &pmmu_life,
    .name = "pmmu030",
    .doc = "The 68030 PMMU: translation registers; translate, walk, map, descriptor and peek",
    .members = pmmu030_members,
    .n_members = sizeof(pmmu030_members) / sizeof(pmmu030_members[0]),
};

const class_desc_t pmmu851_class = {
    .build = &pmmu_build,
    .life = &pmmu851_life,
    .name = "pmmu851",
    .doc = "The MC68851 PMMU: translation and access-control registers; translate, walk, map, descriptor and peek",
    .members = pmmu851_members,
    .n_members = sizeof(pmmu851_members) / sizeof(pmmu851_members[0]),
};
