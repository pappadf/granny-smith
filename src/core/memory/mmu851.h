// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mmu851.h
// The MC68851 PMMU's own state machinery, over the shared mmu_state_t: the
// root pointer table behind PCSR, reset, PFLUSHR, the PMMU conditions the
// PBcc/PDBcc/PScc/PTRAPcc family tests, and the PSAVE/PRESTORE state frames.
// Translation itself -- the table walk, the ATC model, the SoA fill, PTEST's
// search and PLOAD -- is mmu.c's, shared with the 68030's PMMU; mmu_ptest
// reports in the 851's PSR layout when the state is an 851.  The instructions
// that drive all of it are cpu_68020.c's (MC68851UM sections 5-6; M68000PRM
// section 6).

#ifndef MMU851_H
#define MMU851_H

#include "mmu.h"

#include <stdbool.h>
#include <stdint.h>

// Make `mmu` model `model` (mmu_pmmu_model_t).  A board calls this once, at
// construction, before any guest code runs.
void mmu_set_pmmu_model(mmu_state_t *mmu, mmu_pmmu_model_t model);

// The MC68851's response to RESET (MC68851UM 4.1.1): TC.E, each BACx.E and
// AC.ALC cleared, translation off, the ATC and the root pointer table empty.
void mmu851_reset(mmu_state_t *mmu);

// A new CRP was loaded (PMOVE or PRESTORE): search the root pointer table for
// it, set PCSR's task alias and F bit (MC68851UM 5.3.1), and flush the
// translations the user tree supplied.
void mmu851_crp_loaded(mmu_state_t *mmu);

// PFLUSHR: invalidate the root pointer table entry holding `root` and the
// translations of that task; no effect when the table does not hold it
// (M68000PRM PFLUSHR).
void mmu851_pflushr(mmu_state_t *mmu, uint64_t root);

// True when MC68851 condition `cond` (0-15: BS, BC, LS, LC, SS, SC, AS, AC,
// WS, WC, IS, IC, GS, GC, CS, CC) holds for the current PSR (MC68851UM 6.2.6).
bool mmu851_condition(const mmu_state_t *mmu, unsigned cond);

// PSAVE state frames (MC68851UM 6.2.7.3, Figures 6-10 and 6-12; M68000PRM
// PSAVE).  The model is never mid-instruction, so a save is the idle frame
// (36 bytes), or the breakpoint frame (76 bytes) while a breakpoint is
// enabled.
#define MMU851_FRAME_IDLE_BYTES 0x24u
#define MMU851_FRAME_MID_BYTES  0x2Cu
#define MMU851_FRAME_BKPT_BYTES 0x4Cu
#define MMU851_FRAME_MAX_LONGS  (MMU851_FRAME_BKPT_BYTES / 4)

// Fill `frame` (big-endian longwords, the format word first) with the state a
// PSAVE stores; returns its length in bytes.
uint32_t mmu851_psave(const mmu_state_t *mmu, uint32_t frame[MMU851_FRAME_MAX_LONGS]);

// The length in bytes of the frame whose first longword is `format`, or 0
// when the 851 does not recognise it (PRESTORE then takes a format error).
// The null frame (format byte $00) is 4 bytes.
uint32_t mmu851_frame_bytes(uint32_t format);

// PRESTORE of a frame mmu851_frame_bytes accepted: load the registers it
// carries (PSR, SCC, CAL, VAL, SRP, CRP and, in the breakpoint frame, the
// breakpoint registers).  The null frame changes no register (MC68851UM
// 6.2.7.3).
void mmu851_prestore(mmu_state_t *mmu, const uint32_t *frame, uint32_t bytes);

#endif // MMU851_H
