// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// dsp3210_fields.h
// Instruction-word field helpers and the CAU register-code table of the AT&T
// DSP3210, shared by the interpreter (dsp3210.c) and the disassembler
// (dsp3210_disasm.c) so both read the encoding one way.

#ifndef DSP3210_FIELDS_H
#define DSP3210_FIELDS_H

#include <stdint.h>

// Extracts bits hi..lo of an instruction word, right-aligned
static inline uint32_t bits(uint32_t w, int hi, int lo) {
    return (w >> lo) & ((hi - lo == 31) ? 0xFFFFFFFFu : ((1u << (hi - lo + 1)) - 1u));
}

// Sign-extends the low 16 bits
static inline int32_t sext16(uint32_t v) {
    return (int32_t)(int16_t)(v & 0xFFFFu);
}

// What a 5-bit CAU register code names
enum { RK_ZERO, RK_REG, RK_PC, RK_PCSH, RK_PLUS, RK_MINUS, RK_RES };

// One CAU register code (IM Table 10-2): its kind, the register index for
// RK_REG, and the disassembler's name.  The map is deliberately
// discontinuous: pc = 15, r15-r19 = 17-21, -n/+n = 22/23, r20-r22 = 24-26,
// pcsh = 30; 16, 27-29 and 31 are reserved.
typedef struct {
    uint8_t kind;
    uint8_t idx;
    const char *name;
} dsp_rc_t;

static const dsp_rc_t k_dsp_rc[32] = {
    {RK_ZERO,  0,  "r0"  },
    {RK_REG,   1,  "r1"  },
    {RK_REG,   2,  "r2"  },
    {RK_REG,   3,  "r3"  },
    {RK_REG,   4,  "r4"  },
    {RK_REG,   5,  "r5"  },
    {RK_REG,   6,  "r6"  },
    {RK_REG,   7,  "r7"  },
    {RK_REG,   8,  "r8"  },
    {RK_REG,   9,  "r9"  },
    {RK_REG,   10, "r10" },
    {RK_REG,   11, "r11" },
    {RK_REG,   12, "r12" },
    {RK_REG,   13, "r13" },
    {RK_REG,   14, "r14" },
    {RK_PC,    0,  "pc"  },
    {RK_RES,   0,  "?r16"},
    {RK_REG,   15, "r15" },
    {RK_REG,   16, "r16" },
    {RK_REG,   17, "r17" },
    {RK_REG,   18, "r18" },
    {RK_REG,   19, "r19" },
    {RK_MINUS, 0,  "-n"  },
    {RK_PLUS,  0,  "+n"  },
    {RK_REG,   20, "r20" },
    {RK_REG,   21, "r21" },
    {RK_REG,   22, "r22" },
    {RK_RES,   0,  "?r27"},
    {RK_RES,   0,  "?r28"},
    {RK_RES,   0,  "?r29"},
    {RK_PCSH,  0,  "pcsh"},
    {RK_RES,   0,  "?r31"},
};

// The seven illegal opcode patterns (IM §7.5.3.2): the reserved formats
// 0a/1a/2a, DA format 1 with M = 111, DA format 2 with M = 11x, and the
// reserved format 2b.  op6 is the word's top six bits.
static inline int dsp3210_opcode_is_illegal(unsigned op6) {
    switch (op6) {
    case 0x00:
    case 0x01:
    case 0x02:
    case 0x0F:
    case 0x16:
    case 0x17:
    case 0x22:
        return 1;
    default:
        return 0;
    }
}

// Whether a DA instruction's 7-bit Z field (p = bits 6-3, i = bits 2-0)
// writes memory: p = 0000 is register-direct, which for Z means no write
// (the IM documents i = 111 there; other i values are reserved).  p = 1111
// is the undocumented "through Y" spelling: the store goes through the Y
// operand's address and Z's i post-modifies Y's pointer register.  Both
// readers resolve that spelling before asking.
static inline int dsp3210_da_z_is_write(unsigned z) {
    return ((z >> 3) & 15u) != 0;
}

// The DA special functions of format 5 (IM Table 4-4): the G code, the
// interpreter's name for it, the disassembler's mnemonic.  Codes 10, 11 and
// 15 are reserved.
#define DSP3210_GFUNCS(X)                                                                                              \
    X(0, IC, "ic")                                                                                                     \
    X(1, OC, "oc")                                                                                                     \
    X(2, FLOAT16, "float16")                                                                                           \
    X(3, INT16, "int16")                                                                                               \
    X(4, ROUND, "round")                                                                                               \
    X(5, IFALT, "ifalt")                                                                                               \
    X(6, IFAEQ, "ifaeq")                                                                                               \
    X(7, IFAGT, "ifagt")                                                                                               \
    X(8, FLOAT32, "float32")                                                                                           \
    X(9, INT32, "int32")                                                                                               \
    X(12, IEEE, "ieee")                                                                                                \
    X(13, DSP, "dsp")                                                                                                  \
    X(14, SEED, "seed")

// Bytes a CA move's W field transfers (the reserved 101/110 move a word).
static inline int dsp3210_w_size(unsigned wsz) {
    switch (wsz & 7) {
    case 0:
    case 1:
    case 4:
        return 1; // byte / char / hbyte
    case 2:
    case 3:
        return 2; // ushort / short
    default:
        return 4; // long (and reserved 101/110)
    }
}

// The spc pseudo-register (I/O register 10): a store to it performs one of
// three pseudo-instructions, chosen by the store's size alone -- a byte is
// sftrst, a halfword bkpt, a word waiti.  The canonical words store r0 with
// W = 000 / 011 / 111; the IM does not say what other words do, and the
// interpreter decides by size, so the disassembler reads them the same way.
enum { DSP3210_SPC_NONE = 0, DSP3210_SPC_SFTRST, DSP3210_SPC_BKPT, DSP3210_SPC_WAITI };
static inline int dsp3210_spc_op(int size) {
    return size == 1 ? DSP3210_SPC_SFTRST : size == 2 ? DSP3210_SPC_BKPT : DSP3210_SPC_WAITI;
}

#endif // DSP3210_FIELDS_H
