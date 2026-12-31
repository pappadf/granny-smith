// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cpu_pd_ids.h
// The 68K predecoded-executor id space and the per-id property table the
// flag-liveness pass consults.
//
// Layout of the 16-bit id space:
//   0..15         control ids (predecode.h)
//   16..T1_END-1  flattened-generic ids, one per decode-tree leaf
//                 (generated: build/gen/cpu_pd_t1_ids.h)
//   T1_END..      specialized (T0) ids, allocated in FAMILIES below
//
// A family is one operation at one size over a fixed list of operand
// shapes; each shape occupies one id (single) or an adjacent PAIR (full-
// flags id, no-flags twin at id + 1) when the operation's condition-code
// result can be elided.  The executor stamps its handlers from the same
// family list, so ids and cases cannot drift.

#ifndef CPU_PD_IDS_H
#define CPU_PD_IDS_H

#include "predecode.h"

#include "cpu_pd_t1_ids.h" // generated: T1_<leaf> ids and T1_END

// Operand shapes.  A family's ids are laid out in this order; the classifier
// computes `family + PD_SHAPE_STRIDE * shape` (+1 for the no-flags twin).
enum {
    PD_SH_D = 0, // Dn or An by register offset (the value, not an address)
    PD_SH_IND, // (An)
    PD_SH_INC, // (An)+
    PD_SH_DEC, // -(An)
    PD_SH_D16, // (d16,An)
    PD_SH_ABS, // (xxx).L or (d16,PC): the resolved absolute address in c
    PD_SH_IMM, // #imm in c
    PD_SH_COUNT
};

// Family kinds: what the shape list and the id stride are.
//   S7P  seven source shapes (D..IMM), pairs        — ea,Dn operations
//   S7S  seven source shapes, singles                — MOVEA/ADDA/SUBA/DIV
//   D6P  six destination shapes (D..ABS), pairs      — Dn,ea / #imm,ea / CLR / ADDQ
//   D6S  six destination shapes, singles             — (unused today)
//   P1   one pair                                    — register-only ops
//   S1   one single
//   N(n) n singles                                   — branches, misc
#define PD_S7P_SLOTS 14
#define PD_S7S_SLOTS 7
#define PD_D6P_SLOTS 12
#define PD_D6S_SLOTS 6

// Property kinds: the flag-liveness facts (§5.1) of every id in a family,
// declared on the family itself so a family cannot be added without them.
//   MOVE_R  MOVE to Dn: pairs, an overwriter; can fault on a memory source
//   MOVE_M  MOVE to memory: pairs, an overwriter that always reaches memory
//   S7P     ea,Dn op (and TST, CMPA, MULU/MULS): pairs, an overwriter; can
//           fault on a memory source
//   D6P     Dn,ea / #imm,ea op (and CLR, ADDQ/SUBQ): pairs, an overwriter;
//           can fault on a memory destination
//   CMPM    (Ay)+,(Ax)+: pairs, an overwriter that always reaches memory
//   BIT     BTST/BCHG/BCLR/BSET on Dn: pairs, writes Z only (no overwriter)
//   P1      register-only op (NEG/NOT/EXT/SWAP/MOVEQ/shifts): pairs, an
//           overwriter, never faults
//   S7      MOVEA/ADDA/SUBA: singles, no flag result; can fault on a
//           memory source
//   FAULT   singles with no flag result to elide that can reach memory,
//           raise or trap (DIV, BSR/JSR/RTS/RTD, LINK/UNLK, PEA, MOVEM, traps)
//   NONE    singles with no flag result that never fault (branches, LEA,
//           EXG, ABCD/SBCD, Scc, ADDQ/SUBQ to An, NOP)
// A family whose kind is missing or misspelled does not compile, and one
// whose slot count does not match its kind's shape list fails an assert.
enum {
    PD_K_MOVE_R,
    PD_K_MOVE_M,
    PD_K_S7P,
    PD_K_D6P,
    PD_K_CMPM,
    PD_K_BIT,
    PD_K_P1,
    PD_K_S7,
    PD_K_FAULT,
    PD_K_NONE,
};

// The slot count each kind's shape list implies (0: any).
#define PD_K_SLOTS_MOVE_R PD_S7P_SLOTS
#define PD_K_SLOTS_MOVE_M PD_S7P_SLOTS
#define PD_K_SLOTS_S7P    PD_S7P_SLOTS
#define PD_K_SLOTS_D6P    PD_D6P_SLOTS
#define PD_K_SLOTS_CMPM   2
#define PD_K_SLOTS_BIT    2
#define PD_K_SLOTS_P1     2
#define PD_K_SLOTS_S7     PD_S7S_SLOTS
#define PD_K_SLOTS_FAULT  0
#define PD_K_SLOTS_NONE   0

// The family list: X(name, slots, kind).  Order is the id order; keep the
// executor's stamping in sync (cpu_pd_run.h uses the same names).
// clang-format off
#define PD_FAMILIES(X) \
    /* MOVE.sz src→dst: one family per destination shape (14 source slots each) */ \
    X(MOVE_B_D, PD_S7P_SLOTS, MOVE_R) X(MOVE_B_IND, PD_S7P_SLOTS, MOVE_M) X(MOVE_B_INC, PD_S7P_SLOTS, MOVE_M) \
    X(MOVE_B_DEC, PD_S7P_SLOTS, MOVE_M) X(MOVE_B_D16, PD_S7P_SLOTS, MOVE_M) X(MOVE_B_ABS, PD_S7P_SLOTS, MOVE_M) \
    X(MOVE_W_D, PD_S7P_SLOTS, MOVE_R) X(MOVE_W_IND, PD_S7P_SLOTS, MOVE_M) X(MOVE_W_INC, PD_S7P_SLOTS, MOVE_M) \
    X(MOVE_W_DEC, PD_S7P_SLOTS, MOVE_M) X(MOVE_W_D16, PD_S7P_SLOTS, MOVE_M) X(MOVE_W_ABS, PD_S7P_SLOTS, MOVE_M) \
    X(MOVE_L_D, PD_S7P_SLOTS, MOVE_R) X(MOVE_L_IND, PD_S7P_SLOTS, MOVE_M) X(MOVE_L_INC, PD_S7P_SLOTS, MOVE_M) \
    X(MOVE_L_DEC, PD_S7P_SLOTS, MOVE_M) X(MOVE_L_D16, PD_S7P_SLOTS, MOVE_M) X(MOVE_L_ABS, PD_S7P_SLOTS, MOVE_M) \
    /* MOVEA.W/L src→An */ \
    X(MOVEA_W, PD_S7S_SLOTS, S7) X(MOVEA_L, PD_S7S_SLOTS, S7) \
    /* ea,Dn arithmetic/logic/compare (pairs) */ \
    X(ADD_B_EA_DN, PD_S7P_SLOTS, S7P) X(ADD_W_EA_DN, PD_S7P_SLOTS, S7P) X(ADD_L_EA_DN, PD_S7P_SLOTS, S7P) \
    X(SUB_B_EA_DN, PD_S7P_SLOTS, S7P) X(SUB_W_EA_DN, PD_S7P_SLOTS, S7P) X(SUB_L_EA_DN, PD_S7P_SLOTS, S7P) \
    X(AND_B_EA_DN, PD_S7P_SLOTS, S7P) X(AND_W_EA_DN, PD_S7P_SLOTS, S7P) X(AND_L_EA_DN, PD_S7P_SLOTS, S7P) \
    X(OR_B_EA_DN, PD_S7P_SLOTS, S7P)  X(OR_W_EA_DN, PD_S7P_SLOTS, S7P)  X(OR_L_EA_DN, PD_S7P_SLOTS, S7P) \
    X(CMP_B_EA_DN, PD_S7P_SLOTS, S7P) X(CMP_W_EA_DN, PD_S7P_SLOTS, S7P) X(CMP_L_EA_DN, PD_S7P_SLOTS, S7P) \
    /* Dn,ea read-modify-write (pairs; shape D is EOR Dn,Dn) */ \
    X(ADD_B_DN_EA, PD_D6P_SLOTS, D6P) X(ADD_W_DN_EA, PD_D6P_SLOTS, D6P) X(ADD_L_DN_EA, PD_D6P_SLOTS, D6P) \
    X(SUB_B_DN_EA, PD_D6P_SLOTS, D6P) X(SUB_W_DN_EA, PD_D6P_SLOTS, D6P) X(SUB_L_DN_EA, PD_D6P_SLOTS, D6P) \
    X(AND_B_DN_EA, PD_D6P_SLOTS, D6P) X(AND_W_DN_EA, PD_D6P_SLOTS, D6P) X(AND_L_DN_EA, PD_D6P_SLOTS, D6P) \
    X(OR_B_DN_EA, PD_D6P_SLOTS, D6P)  X(OR_W_DN_EA, PD_D6P_SLOTS, D6P)  X(OR_L_DN_EA, PD_D6P_SLOTS, D6P) \
    X(EOR_B_DN_EA, PD_D6P_SLOTS, D6P) X(EOR_W_DN_EA, PD_D6P_SLOTS, D6P) X(EOR_L_DN_EA, PD_D6P_SLOTS, D6P) \
    /* #imm,ea (pairs) */ \
    X(ADDI_B, PD_D6P_SLOTS, D6P) X(ADDI_W, PD_D6P_SLOTS, D6P) X(ADDI_L, PD_D6P_SLOTS, D6P) \
    X(SUBI_B, PD_D6P_SLOTS, D6P) X(SUBI_W, PD_D6P_SLOTS, D6P) X(SUBI_L, PD_D6P_SLOTS, D6P) \
    X(ANDI_B, PD_D6P_SLOTS, D6P) X(ANDI_W, PD_D6P_SLOTS, D6P) X(ANDI_L, PD_D6P_SLOTS, D6P) \
    X(ORI_B, PD_D6P_SLOTS, D6P)  X(ORI_W, PD_D6P_SLOTS, D6P)  X(ORI_L, PD_D6P_SLOTS, D6P) \
    X(EORI_B, PD_D6P_SLOTS, D6P) X(EORI_W, PD_D6P_SLOTS, D6P) X(EORI_L, PD_D6P_SLOTS, D6P) \
    X(CMPI_B, PD_D6P_SLOTS, D6P) X(CMPI_W, PD_D6P_SLOTS, D6P) X(CMPI_L, PD_D6P_SLOTS, D6P) \
    /* ADDQ/SUBQ #q,ea (pairs) and #q,An (singles, no flags) */ \
    X(ADDQ_B, PD_D6P_SLOTS, D6P) X(ADDQ_W, PD_D6P_SLOTS, D6P) X(ADDQ_L, PD_D6P_SLOTS, D6P) \
    X(SUBQ_B, PD_D6P_SLOTS, D6P) X(SUBQ_W, PD_D6P_SLOTS, D6P) X(SUBQ_L, PD_D6P_SLOTS, D6P) \
    X(ADDQ_AN, 1, NONE) X(SUBQ_AN, 1, NONE) \
    /* ADDA/SUBA (singles) and CMPA (pairs) */ \
    X(ADDA_W, PD_S7S_SLOTS, S7) X(ADDA_L, PD_S7S_SLOTS, S7) X(SUBA_W, PD_S7S_SLOTS, S7) X(SUBA_L, PD_S7S_SLOTS, S7) \
    X(CMPA_W, PD_S7P_SLOTS, S7P) X(CMPA_L, PD_S7P_SLOTS, S7P) \
    /* TST (pairs, pure flag), CLR (pairs) */ \
    X(TST_B, PD_S7P_SLOTS, S7P) X(TST_W, PD_S7P_SLOTS, S7P) X(TST_L, PD_S7P_SLOTS, S7P) \
    X(CLR_B, PD_D6P_SLOTS, D6P) X(CLR_W, PD_D6P_SLOTS, D6P) X(CLR_L, PD_D6P_SLOTS, D6P) \
    /* register-only unaries (pairs) */ \
    X(NEG_B_D, 2, P1) X(NEG_W_D, 2, P1) X(NEG_L_D, 2, P1) X(NOT_B_D, 2, P1) X(NOT_W_D, 2, P1) X(NOT_L_D, 2, P1) \
    X(EXT_W, 2, P1) X(EXT_L, 2, P1) X(EXTB_L, 2, P1) X(SWAP, 2, P1) X(MOVEQ, 2, P1) \
    /* shifts and rotates by immediate (pairs) and by register (pairs) */ \
    X(ASL_B_I, 2, P1) X(ASL_W_I, 2, P1) X(ASL_L_I, 2, P1) X(ASR_B_I, 2, P1) X(ASR_W_I, 2, P1) X(ASR_L_I, 2, P1) \
    X(LSL_B_I, 2, P1) X(LSL_W_I, 2, P1) X(LSL_L_I, 2, P1) X(LSR_B_I, 2, P1) X(LSR_W_I, 2, P1) X(LSR_L_I, 2, P1) \
    X(ROL_B_I, 2, P1) X(ROL_W_I, 2, P1) X(ROL_L_I, 2, P1) X(ROR_B_I, 2, P1) X(ROR_W_I, 2, P1) X(ROR_L_I, 2, P1) \
    X(ASL_B_R, 2, P1) X(ASL_W_R, 2, P1) X(ASL_L_R, 2, P1) X(ASR_B_R, 2, P1) X(ASR_W_R, 2, P1) X(ASR_L_R, 2, P1) \
    X(LSL_B_R, 2, P1) X(LSL_W_R, 2, P1) X(LSL_L_R, 2, P1) X(LSR_B_R, 2, P1) X(LSR_W_R, 2, P1) X(LSR_L_R, 2, P1) \
    X(ROL_B_R, 2, P1) X(ROL_W_R, 2, P1) X(ROL_L_R, 2, P1) X(ROR_B_R, 2, P1) X(ROR_W_R, 2, P1) X(ROR_L_R, 2, P1) \
    /* multiply (pairs) and divide (singles) */ \
    X(MULU_W, PD_S7P_SLOTS, S7P) X(MULS_W, PD_S7P_SLOTS, S7P) X(DIVU_W, PD_S7S_SLOTS, FAULT) X(DIVS_W, PD_S7S_SLOTS, FAULT) \
    /* bit operations on Dn (pairs) */ \
    X(BTST_I_D, 2, BIT) X(BCHG_I_D, 2, BIT) X(BCLR_I_D, 2, BIT) X(BSET_I_D, 2, BIT) \
    X(BTST_D_D, 2, BIT) X(BCHG_D_D, 2, BIT) X(BCLR_D_D, 2, BIT) X(BSET_D_D, 2, BIT) \
    /* CMPM (pairs), EXG / ABCD / SBCD (singles) */ \
    X(CMPM_B, 2, CMPM) X(CMPM_W, 2, CMPM) X(CMPM_L, 2, CMPM) X(EXG_DD, 1, NONE) X(EXG_AA, 1, NONE) X(EXG_DA, 1, NONE) X(ABCD_DD, 1, NONE) X(SBCD_DD, 1, NONE) \
    /* branches: Bcc.B/W by condition (0 = BRA; 2..15), each _IN and _OUT */ \
    X(BCC_B_IN, 16, NONE) X(BCC_B_OUT, 16, NONE) X(BCC_W_IN, 16, NONE) X(BCC_W_OUT, 16, NONE) \
    X(BSR_B_IN, 1, FAULT) X(BSR_B_OUT, 1, FAULT) X(BSR_W_IN, 1, FAULT) X(BSR_W_OUT, 1, FAULT) \
    X(DBF_IN, 1, NONE) X(DBF_OUT, 1, NONE) X(DBCC_IN, 1, NONE) X(DBCC_OUT, 1, NONE) \
    X(JMP_IND, 1, NONE) X(JMP_D16, 1, NONE) X(JMP_ABS, 1, NONE) X(JSR_IND, 1, FAULT) X(JSR_D16, 1, FAULT) X(JSR_ABS, 1, FAULT) \
    X(RTS, 1, FAULT) X(RTD, 1, FAULT) X(NOP, 1, NONE) X(UNLK, 1, FAULT) X(LINK_W, 1, FAULT) X(LINK_L, 1, FAULT) \
    X(PEA_IND, 1, FAULT) X(PEA_D16, 1, FAULT) X(PEA_ABS, 1, FAULT) X(LEA_IND, 1, NONE) X(LEA_D16, 1, NONE) X(LEA_ABS, 1, NONE) \
    /* MOVEM.W/L: registers→memory (predec, (An), (d16,An)) and memory→registers (postinc, (An), (d16,An)) */ \
    X(MOVEM_W_R_DEC, 1, FAULT) X(MOVEM_W_R_IND, 1, FAULT) X(MOVEM_W_R_D16, 1, FAULT) X(MOVEM_W_INC_R, 1, FAULT) X(MOVEM_W_IND_R, 1, FAULT) X(MOVEM_W_D16_R, 1, FAULT) \
    X(MOVEM_L_R_DEC, 1, FAULT) X(MOVEM_L_R_IND, 1, FAULT) X(MOVEM_L_R_D16, 1, FAULT) X(MOVEM_L_INC_R, 1, FAULT) X(MOVEM_L_IND_R, 1, FAULT) X(MOVEM_L_D16_R, 1, FAULT) \
    /* Scc Dn (condition in b), A-line trap, TRAP #n */ \
    X(SCC_D, 1, NONE) X(ATRAP, 1, FAULT) X(TRAP, 1, FAULT) \
    /* a flag setter fused with the in-page BNE (slot 2k) or BEQ (2k + 1) behind it; stamped by decode, never classified */ \
    X(FUSED_CMP_B_EA_DN, PD_S7P_SLOTS, NONE) X(FUSED_CMP_W_EA_DN, PD_S7P_SLOTS, NONE) X(FUSED_CMP_L_EA_DN, PD_S7P_SLOTS, NONE) \
    X(FUSED_CMPA_W, PD_S7P_SLOTS, NONE) X(FUSED_CMPA_L, PD_S7P_SLOTS, NONE) \
    X(FUSED_TST_B, PD_S7P_SLOTS, NONE) X(FUSED_TST_W, PD_S7P_SLOTS, NONE) X(FUSED_TST_L, PD_S7P_SLOTS, NONE) \
    X(FUSED_AND_W_EA_DN, PD_S7P_SLOTS, NONE) X(FUSED_AND_L_EA_DN, PD_S7P_SLOTS, NONE) \
    X(FUSED_MOVE_B_D, PD_S7P_SLOTS, NONE) X(FUSED_MOVE_W_D, PD_S7P_SLOTS, NONE) X(FUSED_MOVE_L_D, PD_S7P_SLOTS, NONE) \
    X(FUSED_CMPI_B, PD_D6P_SLOTS, NONE) X(FUSED_CMPI_W, PD_D6P_SLOTS, NONE) X(FUSED_CMPI_L, PD_D6P_SLOTS, NONE) \
    X(FUSED_SUBQ_W, PD_D6P_SLOTS, NONE) X(FUSED_SUBQ_L, PD_D6P_SLOTS, NONE) X(FUSED_ADDQ_W, PD_D6P_SLOTS, NONE)

// The setters that fuse, by operand layout: Y(family, bits, body).  These are
// the ones Mac software puts in front of BEQ/BNE often enough to pay for
// their handlers; PDF_FUSED_<family> has the slots of PDF_<family>.
#define PD_FUSED_S7P(Y) \
    Y(CMP_B_EA_DN, 8, PD_B_CMP_EA_DN) Y(CMP_W_EA_DN, 16, PD_B_CMP_EA_DN) Y(CMP_L_EA_DN, 32, PD_B_CMP_EA_DN) \
    Y(CMPA_W, 16, PD_B_CMPA) Y(CMPA_L, 32, PD_B_CMPA) \
    Y(TST_B, 8, PD_B_TST) Y(TST_W, 16, PD_B_TST) Y(TST_L, 32, PD_B_TST) \
    Y(AND_W_EA_DN, 16, PD_B_AND_EA_DN) Y(AND_L_EA_DN, 32, PD_B_AND_EA_DN)
#define PD_FUSED_MOVE(Y) Y(MOVE_B_D, 8) Y(MOVE_W_D, 16) Y(MOVE_L_D, 32)
#define PD_FUSED_IMM(Y) Y(CMPI_B, 8, PD_B_CMPI) Y(CMPI_W, 16, PD_B_CMPI) Y(CMPI_L, 32, PD_B_CMPI)
#define PD_FUSED_Q(Y) Y(SUBQ_W, 16, PD_B_SUBQ) Y(SUBQ_L, 32, PD_B_SUBQ) Y(ADDQ_W, 16, PD_B_ADDQ)
// clang-format on

// The id enum: PDF_<family> is the family's first id; PDF_<family>_END its last.
enum {
    PD_T0_FIRST = T1_END - 1, // so the first family starts at T1_END
#define X(name, slots, kind) PDF_##name, PDF_##name##_END = PDF_##name + (slots) - 1,
    PD_FAMILIES(X)
#undef X
        PD_ID_END, // one past the last id
};

// Every family's slot count matches the shape list its kind implies.
#define X(name, slots, kind)                                                                                           \
    _Static_assert(PD_K_SLOTS_##kind == 0 || PD_K_SLOTS_##kind == (slots),                                             \
                   #name ": slot count does not match kind " #kind);
PD_FAMILIES(X)
#undef X

_Static_assert(PD_ID_END < 65536, "68K predecode id space overflow");
#define PD_ID_COUNT ((uint32_t)PD_ID_END)

// Shape → id within a paired seven/six-shape family.
#define PD_ID_S7P(fam, shape) ((uint16_t)(PDF_##fam + 2 * (shape)))
#define PD_ID_D6P(fam, shape) ((uint16_t)(PDF_##fam + 2 * (shape)))
#define PD_ID_S7S(fam, shape) ((uint16_t)(PDF_##fam + (shape)))

// === Per-id properties (the elision pass, §5.1) ===
// Declared per family by its kind in PD_FAMILIES (cpu.c expands the list
// into the table); T1 and control ids carry the conservative bits.
enum {
    PD_P_WNZVC = 1 << 0, // writes N,Z,V,C unconditionally and reads none of them (an overwriter)
    PD_P_CANFAULT = 1 << 1, // may reach memory, raise or trap before its flags are written
    PD_P_ELIDABLE = 1 << 2, // has a no-flags twin at id + 1
    PD_P_TWIN = 1 << 3, // IS the no-flags twin of id - 1
    PD_P_MEMDEF = 1 << 4, // the twin touches memory: E2 only (slow-path guard)
};
extern uint8_t g_cpu_pd_prop[];

// Fusion maps: a setter's full-flags id to its fused BNE id (0: does not
// fuse), and a fused id back to its setter's.  The fused families come last.
extern uint16_t g_cpu_pd_fused[];
extern uint16_t g_cpu_pd_unfused[];
#define PD_FUSED_FIRST PDF_FUSED_CMP_B_EA_DN
_Static_assert(PDF_FUSED_ADDQ_W_END + 1 == PD_ID_END, "the fused families must come last");
#define PD_ID_UNFUSED(id) ((id) >= PD_FUSED_FIRST ? g_cpu_pd_unfused[(id) - PD_FUSED_FIRST] : (id))

// Build g_cpu_pd_prop from the family list (idempotent; cpu_init calls it).
void cpu_pd_prop_init(void);

#endif // CPU_PD_IDS_H
