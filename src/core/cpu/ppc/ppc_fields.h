// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc_fields.h
// PowerPC instruction-field accessors, in BE bit numbering per the 601UM
// chapter-10 diagrams.
//
// These sixteen macros had two byte-identical copies -- one in ppc_internal.h
// for the emulator, one at the top of ppc_disasm.c for the dependency-free
// disassembler TU that tools/disasm builds standalone.  A comment in
// ppc_internal.h claimed they were "kept in sync with the #ifndef-guarded copy
// in ppc_decode.h", which was wrong twice over: the copy was in ppc_disasm.c,
// and it carried no guard.  Nothing enforced the duplication either way.
//
// This header deliberately depends on nothing but <stdint.h>, so it can be
// included from the standalone disassembler build as well as the emulator.
#ifndef PPC_FIELDS_H
#define PPC_FIELDS_H

#include <stdint.h>

#define PPC_OPCD(iw) ((iw) >> 26)
#define PPC_RT(iw)   (((iw) >> 21) & 31) // also RS, TO, BO, crfD<<2|..
#define PPC_RA(iw)   (((iw) >> 16) & 31) // also BI
#define PPC_RB(iw)   (((iw) >> 11) & 31) // also SH, NB
#define PPC_XO10(iw) (((iw) >> 1) & 0x3FF) // X/XL/XFX-form extended opcode
#define PPC_XO9(iw)  (((iw) >> 1) & 0x1FF) // XO-form (bit 21 = OE)
#define PPC_XO5(iw)  (((iw) >> 1) & 0x1F) // A-form (FP arithmetic)
#define PPC_OE(iw)   (((iw) >> 10) & 1)
#define PPC_RC(iw)   ((iw) & 1)
#define PPC_SIMM(iw) ((int32_t)(int16_t)(iw))
#define PPC_UIMM(iw) ((iw) & 0xFFFFu)
#define PPC_MB(iw)   (((iw) >> 6) & 31)
#define PPC_ME(iw)   (((iw) >> 1) & 31)
#define PPC_FRC(iw)  (((iw) >> 6) & 31) // A-form third operand
#define PPC_CRFD(iw) (((iw) >> 23) & 7)
#define PPC_CRFS(iw) (((iw) >> 18) & 7)
// mfspr/mtspr/mftb: the SPR (TBR) number, its two 5-bit halves swapped
// (601UM mfspr page)
#define PPC_SPR_NUMBER(iw) (PPC_RA(iw) | PPC_RB(iw) << 5)

// b/bl: the target of the I-form branch at ipc (LI sign-extended, AA
// selecting absolute)
static inline uint32_t ppc_b_target(uint32_t iw, uint32_t ipc) {
    int32_t li = ((int32_t)(iw << 6) >> 6) & ~3; // sign-extend the 26-bit field
    return (iw & 2u) ? (uint32_t)li : ipc + (uint32_t)li;
}

// bc: the target of the B-form branch at ipc (BD sign-extended, AA
// selecting absolute)
static inline uint32_t ppc_bc_target(uint32_t iw, uint32_t ipc) {
    int32_t bd = (int32_t)(int16_t)(iw & 0xFFFCu);
    return (iw & 2u) ? (uint32_t)bd : ipc + (uint32_t)bd;
}

#endif // PPC_FIELDS_H
