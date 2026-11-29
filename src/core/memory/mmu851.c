// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mmu851.c
// MC68851 PMMU state machinery over the shared mmu_state_t -- see mmu851.h.
// Everything that translates is mmu.c's; this file holds what only the 851
// has: the root pointer table behind PCSR, its reset, PFLUSHR, the PMMU
// conditions and the PSAVE/PRESTORE frames.

#include "mmu851.h"

#include <string.h>

// TC.E (bit 31)
#define TC_E_BIT 0x80000000u

// Coprocessor format word of the 851's frames: format (version) $C0, then the
// length of the frame after its first longword (MC68851UM Figures 6-10..6-12).
#define FRAME_VERSION 0xC0u

void mmu_set_pmmu_model(mmu_state_t *mmu, mmu_pmmu_model_t model) {
    if (!mmu)
        return;
    mmu->pmmu_model = (uint8_t)model;
    if (model != MMU_PMMU_68030) {
        // Neither the 851 nor an empty socket has transparent-translation
        // registers: nothing may leave one armed, a board's power-on TT1 included.
        mmu->tt0 = mmu->tt1 = mmu->tt1_board = 0;
    }
}

void mmu851_reset(mmu_state_t *mmu) {
    if (!mmu)
        return;
    mmu->tc &= ~TC_E_BIT;
    mmu->enabled = false;
    for (int i = 0; i < 8; i++)
        mmu->bac[i] &= (uint16_t)~BAC851_BPE;
    mmu->ac &= (uint16_t)~AC851_ALC_MASK;
    // The ATC's valid bits and the root pointer table go with the reset: the
    // 851 comes up idle with nothing cached.
    mmu->rpt_valid = 0;
    mmu->rpt_next = 0;
    mmu_invalidate_tlb(mmu);
}

// The fields of a root pointer the root pointer table matches a new CRP on:
// L/U (bit 63) and the table address (bits 31:4).  Limit and DT may differ
// (MC68851UM 5.3.1).
static uint64_t rpt_key(uint64_t root) {
    return root & 0x80000000FFFFFFF0ull;
}

void mmu851_crp_loaded(mmu_state_t *mmu) {
    if (!mmu)
        return;
    uint64_t crp = mmu->crp;
    int alias = -1;
    bool flushed = true;
    for (int i = 0; i < RPT851_ENTRIES; i++) {
        if (!(mmu->rpt_valid & (1u << i)) || rpt_key(mmu->rpt[i]) != rpt_key(crp))
            continue;
        alias = i;
        // The very value: the task's ATC entries are still good, F clear.
        // Same table, other limit or DT: the entry is rewritten and its
        // task's entries flushed.
        flushed = mmu->rpt[i] != crp;
        break;
    }
    if (alias < 0) {
        // No match: an invalid entry if there is one, else the replacement
        // cursor (standing in for the pseudo-LRU choice).
        for (int i = 0; i < RPT851_ENTRIES && alias < 0; i++)
            if (!(mmu->rpt_valid & (1u << i)))
                alias = i;
        if (alias < 0) {
            alias = mmu->rpt_next;
            mmu->rpt_next = (uint8_t)((mmu->rpt_next + 1) % RPT851_ENTRIES);
        }
    }
    mmu->rpt[alias] = crp;
    mmu->rpt_valid |= (uint8_t)(1u << alias);
    mmu->pcsr = (uint16_t)((flushed ? PCSR851_F : 0) | (unsigned)alias);
    // The SoA holds one user translation set, the CPU root's: any CRP load
    // replaces it.  Over-flushing is invisible to the guest (the ATC may drop
    // any unlocked entry at any time, MC68851UM 5.2.1.3).
    mmu_invalidate_tlb(mmu);
}

void mmu851_pflushr(mmu_state_t *mmu, uint64_t root) {
    if (!mmu)
        return;
    for (int i = 0; i < RPT851_ENTRIES; i++) {
        if ((mmu->rpt_valid & (1u << i)) && mmu->rpt[i] == root) {
            mmu->rpt_valid &= (uint8_t) ~(1u << i);
            mmu_invalidate_tlb(mmu);
            return;
        }
    }
}

bool mmu851_condition(const mmu_state_t *mmu, unsigned cond) {
    // The PSR bit each condition pair tests, in condition order (B, L, S, A,
    // W, I, G, C); the odd condition of each pair is the "clear" sense.
    static const uint16_t bit[8] = {MMUSR_B, MMUSR_L, MMUSR_S, PSR851_A, MMUSR_W, MMUSR_I, PSR851_G, PSR851_C};
    bool set = mmu && (mmu->mmusr & bit[(cond >> 1) & 7u]) != 0;
    return (cond & 1u) ? !set : set;
}

// The longword a frame carries PSR, SCC, CAL and VAL in: PSR in bits 31:16,
// SCC in 15:8, CAL's three bits in 7:5 and VAL's in 3:1 (Figure 6-10).
static uint32_t frame_status(const mmu_state_t *mmu) {
    return ((uint32_t)mmu->mmusr << 16) | ((uint32_t)mmu->scc << 8) | (mmu->cal & 0xE0u) |
           ((uint32_t)(mmu->val & 0xE0u) >> 4);
}

// True while any breakpoint is enabled: PSAVE then writes the breakpoint frame
static bool any_breakpoint(const mmu_state_t *mmu) {
    for (int i = 0; i < 8; i++)
        if (mmu->bac[i] & BAC851_BPE)
            return true;
    return false;
}

// Store the PSR/SCC/CAL/VAL longword and the root pointers at `w` (the frame's
// longword index of the status longword); SRP then CRP follow, each low
// longword first (the frame order of Figures 6-10..6-12).
static void frame_put_regs(const mmu_state_t *mmu, uint32_t *frame, unsigned w) {
    frame[w] = frame_status(mmu);
    frame[w + 1] = (uint32_t)mmu->srp;
    frame[w + 2] = (uint32_t)(mmu->srp >> 32);
    frame[w + 3] = (uint32_t)mmu->crp;
    frame[w + 4] = (uint32_t)(mmu->crp >> 32);
}

uint32_t mmu851_psave(const mmu_state_t *mmu, uint32_t frame[MMU851_FRAME_MAX_LONGS]) {
    memset(frame, 0, MMU851_FRAME_MAX_LONGS * sizeof(uint32_t)); // the internal words read as zero
    if (any_breakpoint(mmu)) {
        frame[0] = (FRAME_VERSION << 24) | ((MMU851_FRAME_BKPT_BYTES - 4u) << 16);
        for (int i = 0; i < 8; i++)
            frame[1 + i] = ((uint32_t)mmu->bac[i] << 16) | mmu->bad[i];
        frame_put_regs(mmu, frame, 11);
        return MMU851_FRAME_BKPT_BYTES;
    }
    frame[0] = (FRAME_VERSION << 24) | ((MMU851_FRAME_IDLE_BYTES - 4u) << 16);
    frame_put_regs(mmu, frame, 1);
    return MMU851_FRAME_IDLE_BYTES;
}

uint32_t mmu851_frame_bytes(uint32_t format) {
    uint32_t version = format >> 24;
    uint32_t length = (format >> 16) & 0xFFu;
    if (version == 0)
        return 4; // the null (reset) frame
    if (version != FRAME_VERSION)
        return 0;
    switch (length + 4u) {
    case MMU851_FRAME_IDLE_BYTES:
    case MMU851_FRAME_MID_BYTES:
    case MMU851_FRAME_BKPT_BYTES:
        return length + 4u;
    default:
        return 0;
    }
}

void mmu851_prestore(mmu_state_t *mmu, const uint32_t *frame, uint32_t bytes) {
    if (!mmu || bytes <= 4)
        return; // the null frame: idle, no register altered
    // Where the status longword sits in each frame
    unsigned w = bytes == MMU851_FRAME_BKPT_BYTES ? 11 : bytes == MMU851_FRAME_MID_BYTES ? 3 : 1;
    if (bytes == MMU851_FRAME_BKPT_BYTES) {
        for (int i = 0; i < 8; i++) {
            mmu->bac[i] = (uint16_t)((frame[1 + i] >> 16) & BAC851_WRITABLE);
            mmu->bad[i] = (uint16_t)frame[1 + i];
        }
    } else {
        // The idle and mid-coprocessor frames restore "no breakpoints enabled"
        for (int i = 0; i < 8; i++)
            mmu->bac[i] &= (uint16_t)~BAC851_BPE;
    }
    uint32_t status = frame[w];
    mmu->mmusr = (uint16_t)(status >> 16);
    mmu->scc = (uint8_t)(status >> 8);
    mmu->cal = (uint8_t)(status & 0xE0u);
    mmu->val = (uint8_t)((status << 4) & 0xE0u);
    mmu->srp = ((uint64_t)frame[w + 2] << 32) | frame[w + 1];
    mmu->crp = ((uint64_t)frame[w + 4] << 32) | frame[w + 3];
    // New root pointers replace every translation built from the old ones;
    // the CRP goes through the root pointer table and PCSR (MC68851UM 6.1.2).
    mmu851_crp_loaded(mmu);
}
