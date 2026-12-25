// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cpu_disasm.c
// Motorola 68000/68020/68030/68040 (with FPU and PMMU) instruction disassembler
// for debugging output.

#include "cpu.h"
#include "cpu_ea.h"
#include "debug_mac.h"
#include "pmmu_ext.h"

#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// Read the word after the opcode at fetch_pos without advancing (a peek)
static uint16_t disasm_peek_16(uint16_t *fetch_pos) {
    return fetch_pos[1];
}

// Read the long after the opcode at fetch_pos without advancing (a peek)
static uint32_t disasm_peek_32(uint16_t *fetch_pos) {
    // Widen before the shift: a promoted int shifted past its sign bit is
    // undefined for any word at or above $8000.
    return (uint32_t)fetch_pos[1] << 16 | fetch_pos[2];
}

static uint16_t disasm_fetch_16(uint16_t **fetch_pos, int offset) {
    *fetch_pos += 1 + offset;

    uint16_t v = **fetch_pos;

    (*fetch_pos)++;

    return v;
}

static uint32_t disasm_fetch_32(uint16_t **fetch_pos, int offset) {
    *fetch_pos += 1 + offset;

    uint16_t v1 = **fetch_pos;

    (*fetch_pos)++;

    uint16_t v2 = **fetch_pos;

    (*fetch_pos)++;

    return (uint32_t)v1 << 16 | v2;
}

static const char *an[] = {"A0", "A1", "A2", "A3", "A4", "A5", "A6", "A7"};
static const char *dn[] = {"D0", "D1", "D2", "D3", "D4", "D5", "D6", "D7"};
static const char *cc[] = {"T",  "F",  "HI", "LS", "CC", "CS", "NE", "EQ",
                           "VC", "VS", "PL", "MI", "GE", "LT", "GT", "LE"};
static const char *bcc[] = {"RA", "?",  "HI", "LS", "CC", "CS", "NE", "EQ",
                            "VC", "VS", "PL", "MI", "GE", "LT", "GT", "LE"};

// Format into the next slot of a small ring of static buffers, so several
// formatted operands can be live at once without the caller managing storage.
static const char *tmp_buf_printf(const char *fmt, ...) {
    // Worst case, checked against disasm_ea_full: one full-extension-word
    // operand keeps at most 4 slots live (index, BD, OD, the assembled
    // string), and no instruction has more than two EA operands, so 8 slots
    // are live before the outer sprintf consumes them.  Branch
    // displacements (format_pc_displacement) take one slot and never share
    // an instruction with a full-extension EA.  16 slots is double the need.
    enum { N = 160, SLOTS = 16 };
    static char b[SLOTS][N];
    static unsigned idx;
    char *s = b[idx++ & (SLOTS - 1)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, N, fmt, ap);
    va_end(ap);
    return s;
}

// Format a PC-relative branch displacement as "*+$XXXX" / "*-$XXXX".  Uses the
// tmp_buf_printf ring like every other operand formatter, so two calls in one
// line do not share a buffer.  The magnitude is computed in unsigned
// arithmetic, so INT32_MIN negates without overflow.
static const char *format_pc_displacement(int32_t disp) {
    if (disp >= 0)
        return tmp_buf_printf("*+$%04X", (unsigned)disp);
    return tmp_buf_printf("*-$%04X", 0u - (uint32_t)disp);
}

// Count how many 16-bit words a 68020+ full extension word consumes
// (including the extension word itself). Returns 1 for a brief extension.
static int full_ext_word_count(uint16_t ext) {
    if ((ext & 0x0100) == 0)
        return 1; // brief
    int n = 1;
    int bd_size = (ext >> 4) & 3;
    if (bd_size == 2)
        n += 1; // word BD
    else if (bd_size == 3)
        n += 2; // long BD
    // Outer displacement size lives in the low 2 bits of I/IS (for both
    // IS=0 and IS=1 encodings): 10 = word, 11 = long.
    int od_sel = ext & 3;
    if (od_sel == 2)
        n += 1;
    else if (od_sel == 3)
        n += 2;
    return n;
}

// Format a signed displacement as "$X" / "-$X" (no leading zeroes).
static const char *format_hex_signed(int32_t v) {
    if (v >= 0)
        return tmp_buf_printf("$%X", (int)v);
    return tmp_buf_printf("-$%X", 0u - (uint32_t)v); // unsigned negate: INT32_MIN has no positive int
}

// Render a 68020+ full extension word EA (mode 6 or mode 7/3).
// `pos` points at the extension word; on return it points past any BD/OD
// words consumed. `base_label` is "An" for mode 6 or "PC" for mode 7/3.
// Returns "<illegal>" for the reserved encodings (BD size 0, IS=1 with
// iis >= 4, or iis == 4 when IS=0).
static const char *disasm_ea_full(uint16_t **pos_ptr, const char *base_label) {
    uint16_t *pos = *pos_ptr;
    uint16_t ext = *pos++;

    int bd_size = (ext >> 4) & 3;
    if (bd_size == 0)
        return "<illegal>"; // reserved

    bool bs = (ext & 0x0080) != 0;
    bool is = (ext & 0x0040) != 0;
    int iis = ext & 7;

    if (is) {
        if (iis >= 4)
            return "<illegal>";
    } else {
        if (iis == 4)
            return "<illegal>";
    }

    // Base displacement
    int32_t bd = 0;
    bool has_bd = (bd_size >= 2);
    if (bd_size == 2) {
        bd = (int32_t)(int16_t)*pos++;
    } else if (bd_size == 3) {
        bd = (int32_t)((uint32_t)pos[0] << 16 | pos[1]);
        pos += 2;
    }

    // Memory-indirect mode / outer displacement
    // iis (with IS=0): 0=no indirect, 1-3=pre-indexed, 5-7=post-indexed
    // iis (with IS=1): 0=no indirect, 1-3=indirect (no index)
    int indirect = 0; // 0 = none, 1 = pre-indexed / indirect-no-index, 2 = post-indexed
    int od_size = 0; // 0 = none, 2 = word, 3 = long
    if (iis == 0) {
        indirect = 0;
    } else if (is) {
        indirect = 1;
        od_size = iis & 3;
    } else if (iis <= 3) {
        indirect = 1;
        od_size = iis & 3;
    } else { // iis 5..7
        indirect = 2;
        od_size = iis & 3;
    }

    int32_t od = 0;
    bool has_od = (od_size >= 2);
    if (od_size == 2) {
        od = (int32_t)(int16_t)*pos++;
    } else if (od_size == 3) {
        od = (int32_t)((uint32_t)pos[0] << 16 | pos[1]);
        pos += 2;
    }

    *pos_ptr = pos;

    // Strings for each field
    const char *base_str = bs ? NULL : base_label;

    const char *idx_str = NULL;
    if (!is) {
        const char *xreg = (ext & 0x8000) ? an[(ext >> 12) & 7] : dn[(ext >> 12) & 7];
        const char *sz = (ext & 0x0800) ? "L" : "W";
        int scale = 1 << ((ext >> 9) & 3);
        idx_str = tmp_buf_printf("%s.%s*%d", xreg, sz, scale);
    }

    const char *bd_str = has_bd ? format_hex_signed(bd) : NULL;
    const char *od_str = has_od ? format_hex_signed(od) : NULL;

    // Assemble. Empty fields are omitted with commas preserved so the
    // result is always parseable back to a unique encoding.
    if (indirect == 0) {
        // non-indirect: bd(base,index)
        if (!base_str && !idx_str) {
            // Both suppressed -- just the BD (absolute-like)
            return bd_str ? bd_str : "$0";
        }
        if (!idx_str) {
            // (bd,An) with IS=1
            if (bd_str)
                return tmp_buf_printf("%s(%s)", bd_str, base_str);
            return tmp_buf_printf("(%s)", base_str);
        }
        if (!base_str) {
            // bd(,Xn) with BS=1
            if (bd_str)
                return tmp_buf_printf("%s(,%s)", bd_str, idx_str);
            return tmp_buf_printf("(,%s)", idx_str);
        }
        // bd(An,Xn)
        if (bd_str)
            return tmp_buf_printf("%s(%s,%s)", bd_str, base_str, idx_str);
        return tmp_buf_printf("(%s,%s)", base_str, idx_str);
    }

    // Build the inner "[bd,base,index]" or "[bd,base]" bracketed part
    // and the post-bracket "index,od" tail, with commas preserved for
    // suppressed fields.
    const char *empty_bd = bd_str ? bd_str : "";
    const char *empty_base = base_str ? base_str : "";
    const char *empty_idx = idx_str ? idx_str : "";
    const char *empty_od = od_str ? od_str : "";

    if (indirect == 1) {
        // pre-indexed (index inside brackets) -- or indirect-no-index if IS=1
        if (is) {
            // ([bd,An],od)
            if (has_od)
                return tmp_buf_printf("([%s,%s],%s)", empty_bd, empty_base, empty_od);
            return tmp_buf_printf("([%s,%s])", empty_bd, empty_base);
        }
        if (has_od)
            return tmp_buf_printf("([%s,%s,%s],%s)", empty_bd, empty_base, empty_idx, empty_od);
        return tmp_buf_printf("([%s,%s,%s])", empty_bd, empty_base, empty_idx);
    }

    // indirect == 2: post-indexed ([bd,base],index,od)
    if (has_od)
        return tmp_buf_printf("([%s,%s],%s,%s)", empty_bd, empty_base, empty_idx, empty_od);
    return tmp_buf_printf("([%s,%s],%s)", empty_bd, empty_base, empty_idx);
}

static const char *disasm_ea(int size, int mode, int reg, uint16_t **fetch_pos, int ext_words,
                             ea_mode_t supported_modes) {
    const char *buf = "<illegal>";
    if (!((supported_modes) & 1u << (mode + (mode == 7 ? reg : 0))))
        return buf;

    uint16_t *pos = *fetch_pos;

    pos += ext_words + 1;

    switch (mode) {
    case 0: // Dn
        buf = tmp_buf_printf("D%d", (int)(reg));
        break;
    case 1: // An
        buf = tmp_buf_printf("A%d", (int)(reg));
        break;
    case 2: // (An)
        buf = tmp_buf_printf("(A%d)", (int)(reg));
        break;
    case 3: // (An)+
        buf = tmp_buf_printf("(A%d)+", (int)(reg));
        break;
    case 4: // -(An)
        buf = tmp_buf_printf("-(A%d)", (int)(reg));
        break;
    case 5: // (d16,An)
        buf = tmp_buf_printf("%s$%X(A%d)", (int16_t)*pos >= 0 ? "" : "-",
                             (int16_t)*pos >= 0 ? (int)(int16_t)*pos : 0 - (int16_t)*pos, (int)(reg));
        pos += 1;
        break;
    case 6: // (d8,An,Xn) brief, or 68020+ full extension word
        if (*pos & 0x0100) {
            buf = disasm_ea_full(&pos, an[reg]);
        } else {
            if (*pos & 0x0800)
                buf = tmp_buf_printf("%s$%X(%s,%s.L*%d)", (int8_t)*pos >= 0 ? "" : "-",
                                     (int8_t)*pos >= 0 ? (int)(int8_t)*pos : 0 - (int8_t)*pos, an[reg],
                                     *pos & 0x8000 ? an[*pos >> 12 & 7] : dn[*pos >> 12 & 7], 1 << (*pos >> 9 & 3));
            else
                buf = tmp_buf_printf("%s$%X(%s,%s.W*%d)", (int8_t)*pos >= 0 ? "" : "-",
                                     (int8_t)*pos >= 0 ? (int)(int8_t)*pos : 0 - (int8_t)*pos, an[reg],
                                     *pos & 0x8000 ? an[*pos >> 12 & 7] : dn[*pos >> 12 & 7], 1 << (*pos >> 9 & 3));
            pos++;
        }
        break;
    case 0x7:
        switch (reg) {
        case 0: // (xxx).W
            buf = tmp_buf_printf("$%04X", (int)(int16_t)*pos);
            pos++;
            break;
        case 1: // (xxx).L
            buf = tmp_buf_printf("$%08X", (int)((uint32_t)pos[0] << 16 | pos[1]));
            pos += 2;
            break;
        case 2: { // (d16,PC)
            int32_t pc_off = (int32_t)(int16_t)*pos + 2 + 2 * ext_words;
            buf = tmp_buf_printf("*%s$%X", pc_off >= 0 ? "+" : "-", pc_off >= 0 ? (int)pc_off : (int)(0 - pc_off));
            pos++;
            break;
        }
        case 3: { // (d8,PC,Xn) brief, or 68020+ full extension word
            if (*pos & 0x0100) {
                buf = disasm_ea_full(&pos, "PC");
            } else {
                int32_t pc_off8 = (int32_t)(int8_t)*pos + 2 + 2 * ext_words;
                if (*pos & 0x0800)
                    buf = tmp_buf_printf("*%s$%04X(%s.L*%d)", pc_off8 >= 0 ? "+" : "-",
                                         pc_off8 >= 0 ? (int)pc_off8 : (int)(0 - pc_off8),
                                         *pos & 0x8000 ? an[*pos >> 12 & 7] : dn[*pos >> 12 & 7], 1 << (*pos >> 9 & 3));
                else
                    buf = tmp_buf_printf("*%s$%04X(%s.W*%d)", pc_off8 >= 0 ? "+" : "-",
                                         pc_off8 >= 0 ? (int)pc_off8 : (int)(0 - pc_off8),
                                         *pos & 0x8000 ? an[*pos >> 12 & 7] : dn[*pos >> 12 & 7], 1 << (*pos >> 9 & 3));
                pos++;
            }
            break;
        }
        case 4: // #data
            if (size == 4) {
                buf = tmp_buf_printf("#$%X", (int)((uint32_t)(pos[0]) << 16 | pos[1]));
                pos += 2;
            } else if (size == 2) {
                buf = tmp_buf_printf("#$%X", (int)pos[0]);
                pos++;
            } else if (size == 1) {
                // A byte immediate occupies the low byte of its word; the high
                // byte is padding and not part of the operand.
                buf = tmp_buf_printf("#$%X", (int)(pos[0] & 0xFF));
                pos++;
            } else if (size == 8 || size == 12) {
                // FPU double, extended and packed immediates (and FMOVEM.L of
                // two or three control registers): the words as one hex string
                if (size == 8)
                    buf = tmp_buf_printf("#$%04X%04X%04X%04X", pos[0], pos[1], pos[2], pos[3]);
                else
                    buf = tmp_buf_printf("#$%04X%04X%04X%04X%04X%04X", pos[0], pos[1], pos[2], pos[3], pos[4], pos[5]);
                pos += size / 2;
            } else {
                // Unknown immediate size — return an obvious placeholder so the
                // disassembler stays alive on malformed input rather than aborting.
                buf = "<illegal-size>";
            }
            break;
        }
    }

    // Ensure we always advance the caller's fetch position
    *fetch_pos = pos;

    return buf;
}

// `first_ext` must be the extension word at the position the EA's own
// extension words would begin (used to distinguish brief vs full format
// for mode 6 / mode 7 reg 3). Callers that cannot be at mode 6 / mode 7
// reg 3 may pass 0.
static int ea_words(int mode, int reg, int size, uint16_t first_ext) {
    switch (mode) {
    case 0: // Dn
    case 1: // An
    case 2: // (An)
    case 3: // (An)+
    case 4: // -(An)
        return 0;
    case 5: // (d16,An)
        return 1;
    case 6: // (d8,An,Xn) or full extension word
        return full_ext_word_count(first_ext);
    case 0x7:
        switch (reg) {
        case 0: // (xxx).W
            return 1;
        case 1: // (xxx).L
            return 2;
        case 2: // (d16,PC)
            return 1;
        case 3: // (d8,PC,Xn) or full extension word
            return full_ext_word_count(first_ext);
        case 4: // #data
            return size > 2 ? 2 : 1;
        }
    }

    return 0;
}

// Reverse a 16-bit MOVEM register mask.  MOVEM's predecrement form numbers its
// mask the other way round (M68000PRM MOVEM, register list mask), and this is
// the only caller in the tree -- it used to be defined five times over, once in
// each target's platform.h, for this one use.
static inline uint16_t reverse16(uint16_t x) {
    x = (uint16_t)((x & 0x5555) << 1 | (x & 0xAAAA) >> 1);
    x = (uint16_t)((x & 0x3333) << 2 | (x & 0xCCCC) >> 2);
    x = (uint16_t)((x & 0x0F0F) << 4 | (x & 0xF0F0) >> 4);
    x = (uint16_t)((x & 0x00FF) << 8 | (x & 0xFF00) >> 8);
    return x;
}

static char *asm_movem(uint16_t opcode, uint16_t mask) {

    // for the predecrement mode, register mask is reversed
    if ((opcode >> 3 & 7) == 4)
        mask = reverse16(mask);

    int i, j;

    static char s[100]; // 100 bytes should be plenty
    int n = 100;
    s[0] = 0; // an empty mask prints nothing, not the previous call's list

    for (i = 0; i < 16; i++) {

        if (mask & 1 << i) {
            n -= snprintf(s + 100 - n, n, "%c%d", i > 7 ? 'A' : 'D', i & 7);
            for (j = i; j < 16; j++)
                if (~mask & 1 << j)
                    break;
            if (i < j - 1)
                n -= snprintf(s + 100 - n, n, "-%c%d", j - 1 > 7 ? 'A' : 'D', (j - 1) & 7);
            n -= snprintf(s + 100 - n, n, "/");
            i = j;
        }
    }

    // Strip the trailing '/' separator if one was appended. Guard against an
    // empty buffer (mask == 0): `strlen(s) - 1` would wrap to SIZE_MAX.
    size_t len = strlen(s);
    if (len > 0 && s[len - 1] == '/')
        s[len - 1] = 0;

    return s;
}

static const char *movec_cr_name(uint16_t code) {
    static const char *cr_names[8] = {"SFC", "DFC", "CACR", "TC", "ITT0", "ITT1", "DTT0", "DTT1"};
    static const char *cr_names_800[8] = {"USP", "VBR", "CAAR", "MSP", "ISP", "MMUSR", "URP", "SRP"};
    if ((code & 0xFF8) == 0x000)
        return cr_names[code & 0x7];
    if ((code & 0xFF8) == 0x800)
        return cr_names_800[code & 0x7];
    return NULL;
}

static const char *disasm_pbcc(unsigned c) {
    static const char *fcond[16] = {"BS", "BC", "LS", "LC", "SS", "SC", "AS", "AC",
                                    "WS", "WC", "IS", "IC", "GS", "GC", "CS", "CC"};
    return fcond[c & 0xF];
}

static const char *disasm_fbcc(unsigned c) {
    static const char *fbcc[32] = {"F",   "EQ",  "OGT",  "OGE", "OLT", "OLE", "OGL", "OR",  "UN",  "UEQ", "UGT",
                                   "UGE", "ULT", "ULE",  "NE",  "T",   "SF",  "SEQ", "GT",  "GE",  "LT",  "LE",
                                   "GL",  "GLE", "NGLE", "NGL", "NLE", "NLT", "NGE", "NGT", "SNE", "ST"};

    return fbcc[c & 0x1F];
}

static const char *disasm_caches(unsigned c) {
    static const char *caches[4] = {"NC", "DC", "IC", "BC"};
    return caches[c & 3];
}

// format FC specifier from 5-bit PMMU encoding
static const char *disasm_pmmu_fc(uint16_t fc5) {
    if (fc5 & 0x10)
        return tmp_buf_printf("#%d", (int)(fc5 & 0xF)); // the 68030's is #0-7, the MC68851's #0-15
    if (fc5 & 0x08)
        return tmp_buf_printf("D%d", (int)(fc5 & 7));
    if (fc5 == 0)
        return "SFC";
    if (fc5 == 1)
        return "DFC";
    return tmp_buf_printf("FC?$%02X", (int)fc5);
}

// disassemble CpID=0 type=0 MMU instruction (PMOVE/PFLUSH/PTEST/PLOAD)
static void disasm_pmmu(uint16_t opcode, uint16_t ext, char *buf, size_t cap, uint16_t **fetch_src) {
    pmmu_ext_t x = pmmu_ext_decode(ext); // the executor's decode of the same fields
    uint32_t ea_m = (opcode >> 3) & 7u;
    uint32_t ea_r = opcode & 7u;

    switch (x.op) {
    case PMMU_OP_PMOVE_TT: {
        uint32_t preg = x.sel;
        uint32_t rw = x.rw;
        uint32_t fd = x.fd;
        const char *mnem = fd ? "PMOVEFD" : "PMOVE";
        const char *rname;
        if (preg == 2)
            rname = "TT0";
        else if (preg == 3)
            rname = "TT1";
        else {
            snprintf(buf, cap, "PMMU");
            *fetch_src += 2; // the opcode and the extension word
            return;
        }
        const char *ea = disasm_ea(4, ea_m, ea_r, fetch_src, 1, (ea_memory & ea_alterable));
        if (rw)
            snprintf(buf, cap, "%s\t%s,%s", mnem, rname, ea);
        else
            snprintf(buf, cap, "%s\t%s,%s", mnem, ea, rname);
        break;
    }
    case PMMU_OP_PLOAD_PFLUSH: {
        uint32_t mode = x.sel;
        if (mode == 0) {
            // PLOAD
            uint32_t rw = x.rw;
            const char *fc = disasm_pmmu_fc(x.fc5);
            const char *ea = disasm_ea(4, ea_m, ea_r, fetch_src, 1, (ea_control & ea_alterable));
            snprintf(buf, cap, "%s\t%s,%s", rw ? "PLOADR" : "PLOADW", fc, ea);
        } else if (mode == 1) {
            // PFLUSHA
            snprintf(buf, cap, "PFLUSHA");
            *fetch_src += 2;
        } else if (mode == 4) {
            // PFLUSH FC,#MASK (by FC only)
            const char *fc = disasm_pmmu_fc(x.fc5);
            uint32_t mask = x.mask;
            snprintf(buf, cap, "PFLUSH\t%s,#%d", fc, (int)mask);
            *fetch_src += 2;
        } else if (mode == 6) {
            // PFLUSH FC,#MASK,<ea> (by FC and EA)
            const char *fc = disasm_pmmu_fc(x.fc5);
            uint32_t mask = x.mask;
            const char *ea = disasm_ea(4, ea_m, ea_r, fetch_src, 1, (ea_control & ea_alterable));
            snprintf(buf, cap, "PFLUSH\t%s,#%d,%s", fc, (int)mask, ea);
        } else if (mode == 5 || mode == 7) {
            // MC68851 PFLUSHS FC,#MASK[,<ea>]: shared entries too; a four-bit mask
            const char *fc = disasm_pmmu_fc(x.fc5);
            unsigned mask = (ext >> 5) & 0xFu;
            if (mode == 7) {
                const char *ea = disasm_ea(4, ea_m, ea_r, fetch_src, 1, (ea_control & ea_alterable));
                snprintf(buf, cap, "PFLUSHS\t%s,#%u,%s", fc, mask, ea);
            } else {
                snprintf(buf, cap, "PFLUSHS\t%s,#%u", fc, mask);
                *fetch_src += 2;
            }
        } else if (ext == 0x2800u || (ext & 0xFFF8u) == 0x2C00u) {
            // MC68851 PVALID VAL,<ea> / PVALID An,<ea>
            const char *src = ext == 0x2800u ? "VAL" : an[ext & 7u];
            const char *ea = disasm_ea(4, ea_m, ea_r, fetch_src, 1, (ea_control & ea_alterable));
            snprintf(buf, cap, "PVALID\t%s,%s", src, ea);
        } else {
            snprintf(buf, cap, "PMMU");
            *fetch_src += 2; // the opcode and the extension word
        }
        break;
    }
    case PMMU_OP_PMOVE_ROOT: {
        uint32_t preg = x.sel;
        uint32_t rw = x.rw;
        uint32_t fd = x.fd;
        const char *mnem = fd ? "PMOVEFD" : "PMOVE";
        const char *rname;
        // TC, the MC68851's DRP, SRP, CRP, then the 851's CAL, VAL, SCC, AC
        static const char *const pregs[8] = {"TC", "DRP", "SRP", "CRP", "CAL", "VAL", "SCC", "AC"};
        rname = pregs[preg & 7u];
        // Memory alterable (the manual says control alterable, but a 68030
        // runs PMOVE TC,(A7)+, see cpu_68030.c); the MC68851 also moves TC, CAL, VAL,
        // SCC and AC to and from Dn/An (the root pointers are 64-bit).  The
        // disassembler has no CPU model, so it lists the 851's register-direct
        // forms for both (on a 68030 they are F-line encodings).
        ea_mode_t modes = ea_memory & ea_alterable;
        if (preg == 0 || preg >= 4)
            modes |= ea_dn | ea_an;
        const char *ea = disasm_ea(4, ea_m, ea_r, fetch_src, 1, modes);
        if (rw)
            snprintf(buf, cap, "%s\t%s,%s", mnem, rname, ea);
        else
            snprintf(buf, cap, "%s\t%s,%s", mnem, ea, rname);
        break;
    }
    case PMMU_OP_PMOVE_MMUSR: {
        // MMUSR (the MC68851's PSR); the 851's PCSR, BADx and BACx
        uint32_t rw = x.rw;
        unsigned num = (ext >> 2) & 7u;
        const char *rname = x.sel == 1   ? "PCSR"
                            : x.sel == 4 ? tmp_buf_printf("BAD%u", num)
                            : x.sel == 5 ? tmp_buf_printf("BAC%u", num)
                                         : "MMUSR";
        const char *ea = disasm_ea(2, ea_m, ea_r, fetch_src, 1, (ea_memory & ea_alterable));
        if (rw)
            snprintf(buf, cap, "PMOVE\t%s,%s", rname, ea);
        else
            snprintf(buf, cap, "PMOVE\t%s,%s", ea, rname);
        break;
    }
    case PMMU_OP_PTEST: {
        uint32_t level = x.sel;
        uint32_t rw = x.rw;
        uint32_t a_field = x.fd;
        uint32_t a_reg = x.mask;
        const char *fc = disasm_pmmu_fc(x.fc5);
        const char *ea = disasm_ea(4, ea_m, ea_r, fetch_src, 1, (ea_control & ea_alterable));
        if (a_field)
            snprintf(buf, cap, "%s\t%s,%s,#%d,A%d", rw ? "PTESTR" : "PTESTW", fc, ea, (int)level, (int)a_reg);
        else
            snprintf(buf, cap, "%s\t%s,%s,#%d", rw ? "PTESTR" : "PTESTW", fc, ea, (int)level);
        break;
    }
    case 5:
        if (ext == 0xA000u) {
            // MC68851 PFLUSHR <ea>: a quad-word root pointer operand
            const char *ea = disasm_ea(8, ea_m, ea_r, fetch_src, 1, ea_memory);
            snprintf(buf, cap, "PFLUSHR\t%s", ea);
            break;
        }
        snprintf(buf, cap, "PMMU");
        *fetch_src += 2; // the opcode and the extension word
        break;
    default:
        snprintf(buf, cap, "PMMU");
        *fetch_src += 2; // the opcode and the extension word
        break;
    }
}

// disassemble a cpID 0 type 1 instruction, the MC68851's PDBcc / PTRAPcc /
// PScc; false for a condition word the 851 does not define (data, then)
static bool disasm_pmmu_sccdbcc(uint16_t opcode, uint16_t ext, char *buf, size_t cap, uint16_t **fetch_src) {
    if (ext > 0x0Fu)
        return false;
    unsigned ea_m = (opcode >> 3) & 7u;
    unsigned ea_r = opcode & 7u;
    const char *pcc = disasm_pbcc(ext);
    if (ea_m == 1) {
        // PDBcc Dn,<displacement>
        int16_t disp = (int16_t)(*fetch_src)[2];
        *fetch_src += 3;
        // relative to the displacement word, instruction + 4 (as the executor)
        snprintf(buf, cap, "PDB%s\t%s,%s", pcc, dn[ea_r], format_pc_displacement(disp + 4));
    } else if (ea_m == 7 && ea_r == 2) {
        // PTRAPcc.W #<data>
        uint16_t data = (*fetch_src)[2];
        *fetch_src += 3;
        snprintf(buf, cap, "PTRAP%s.W\t#$%04X", pcc, (unsigned)data);
    } else if (ea_m == 7 && ea_r == 3) {
        // PTRAPcc.L #<data>
        uint32_t data = ((uint32_t)(*fetch_src)[2] << 16) | (*fetch_src)[3];
        *fetch_src += 4;
        snprintf(buf, cap, "PTRAP%s.L\t#$%08X", pcc, (unsigned)data);
    } else if (ea_m == 7 && ea_r == 4) {
        // PTRAPcc (no operand)
        *fetch_src += 2;
        snprintf(buf, cap, "PTRAP%s", pcc);
    } else {
        // PScc <ea>
        const char *ea = disasm_ea(1, ea_m, ea_r, fetch_src, 1, ea_alterable & ea_data);
        snprintf(buf, cap, "PS%s\t%s", pcc, ea);
    }
    return true;
}

// FPU arithmetic opcode → mnemonic
static const char *disasm_fpu_opname(unsigned op) {
    switch (op) {
    case 0x00:
        return "FMOVE";
    case 0x01:
        return "FINT";
    case 0x02:
        return "FSINH";
    case 0x03:
        return "FINTRZ";
    case 0x04:
        return "FSQRT";
    case 0x06:
        return "FLOGNP1";
    case 0x08:
        return "FETOXM1";
    case 0x09:
        return "FTANH";
    case 0x0A:
        return "FATAN";
    case 0x0C:
        return "FASIN";
    case 0x0D:
        return "FATANH";
    case 0x0E:
        return "FSIN";
    case 0x0F:
        return "FTAN";
    case 0x10:
        return "FETOX";
    case 0x11:
        return "FTWOTOX";
    case 0x12:
        return "FTENTOX";
    case 0x14:
        return "FLOGN";
    case 0x15:
        return "FLOG10";
    case 0x16:
        return "FLOG2";
    case 0x18:
        return "FABS";
    case 0x19:
        return "FCOSH";
    case 0x1A:
        return "FNEG";
    case 0x1C:
        return "FACOS";
    case 0x1D:
        return "FCOS";
    case 0x1E:
        return "FGETEXP";
    case 0x1F:
        return "FGETMAN";
    case 0x20:
        return "FDIV";
    case 0x21:
        return "FMOD";
    case 0x22:
        return "FADD";
    case 0x23:
        return "FMUL";
    case 0x24:
        return "FSGLDIV";
    case 0x25:
        return "FREM";
    case 0x26:
        return "FSCALE";
    case 0x27:
        return "FSGLMUL";
    case 0x28:
        return "FSUB";
    case 0x38:
        return "FCMP";
    case 0x3A:
        return "FTST";
    // The 68040's single- and double-rounded forms
    case 0x40:
        return "FSMOVE";
    case 0x44:
        return "FDMOVE";
    case 0x41:
        return "FSSQRT";
    case 0x45:
        return "FDSQRT";
    case 0x58:
        return "FSABS";
    case 0x5C:
        return "FDABS";
    case 0x5A:
        return "FSNEG";
    case 0x5E:
        return "FDNEG";
    case 0x60:
        return "FSDIV";
    case 0x64:
        return "FDDIV";
    case 0x62:
        return "FSADD";
    case 0x66:
        return "FDADD";
    case 0x63:
        return "FSMUL";
    case 0x67:
        return "FDMUL";
    case 0x68:
        return "FSSUB";
    case 0x6C:
        return "FDSUB";
    default:
        if (op >= 0x30 && op <= 0x37)
            return "FSINCOS";
        return NULL;
    }
}

// FPU format suffix; 7 is packed with a dynamic k-factor (FMOVE.P out only)
static const char *disasm_fpu_fmt(unsigned f) {
    static const char *fmts[] = {"L", "S", "X", "P", "W", "D", "B", "P"};
    return fmts[f & 7];
}

// FPU format → operand size in bytes (what an immediate source occupies)
static int disasm_fpu_ea_size(unsigned f) {
    static const int sizes[] = {4, 4, 12, 12, 2, 8, 1, 12};
    return sizes[f & 7];
}

// Format FPU data register list from 8-bit mask (bit 7 = FP0)
static const char *disasm_fpu_reglist(uint8_t mask) {
    static char s[48];
    int n = 0;
    s[0] = '\0';
    for (int i = 0; i < 8; i++) {
        if (mask & (1 << (7 - i))) {
            if (n > 0)
                s[n++] = '/';
            n += snprintf(s + n, (int)sizeof(s) - n, "FP%d", i);
        }
    }
    return s;
}

// Format FPU control register list from 3-bit select (bit2=FPCR, bit1=FPSR, bit0=FPIAR)
static const char *disasm_fpu_crlist(unsigned sel) {
    static const char *names[] = {"",     "FPIAR",      "FPSR",      "FPSR/FPIAR",
                                  "FPCR", "FPCR/FPIAR", "FPCR/FPSR", "FPCR/FPSR/FPIAR"};
    return names[sel & 7];
}

// disassemble CpID=1 type=0 general FPU instruction
static void disasm_fpu_general(uint16_t opcode, uint16_t ext, char *buf, size_t cap, uint16_t **fetch_src) {
    unsigned top3 = (ext >> 13) & 7u;
    unsigned src_spec = (ext >> 10) & 7u;
    unsigned dst_reg = (ext >> 7) & 7u;
    unsigned fp_op = ext & 0x7Fu;
    unsigned ea_m = (opcode >> 3) & 7u;
    unsigned ea_r = opcode & 7u;

    // FSINCOS writes the cosine to FPc (opmode bits 2:0) and the sine to FPs
    char dst_buf[16];
    if (fp_op >= 0x30 && fp_op <= 0x37)
        snprintf(dst_buf, sizeof dst_buf, "FP%u:FP%u", fp_op & 7u, dst_reg);
    else
        snprintf(dst_buf, sizeof dst_buf, "FP%u", dst_reg);

    switch (top3) {
    case 0: { // reg-to-reg: FOP.X FPs,FPd
        const char *name = disasm_fpu_opname(fp_op);
        if (!name) {
            snprintf(buf, cap, "FPU\t$%04X", (unsigned)ext);
            *fetch_src += 2;
            break;
        }
        if (fp_op == 0x3A) // FTST — single operand
            snprintf(buf, cap, "%s\tFP%d", name, src_spec);
        else
            snprintf(buf, cap, "%s\tFP%d,%s", name, src_spec, dst_buf);
        *fetch_src += 2;
        break;
    }
    case 2: { // EA-to-register: FOP.fmt <ea>,FPd; source specifier 7 is FMOVECR
        if (src_spec == 7) {
            snprintf(buf, cap, "FMOVECR\t#$%02X,FP%d", fp_op, dst_reg);
            *fetch_src += 2;
            break;
        }
        const char *name = disasm_fpu_opname(fp_op);
        const char *fmt = disasm_fpu_fmt(src_spec);
        int sz = disasm_fpu_ea_size(src_spec);
        const char *ea = disasm_ea(sz, ea_m, ea_r, fetch_src, 1, ea_any);
        if (!name) {
            snprintf(buf, cap, "FPU.%s\t%s,FP%d", fmt, ea, dst_reg);
            break;
        }
        if (fp_op == 0x3A)
            snprintf(buf, cap, "%s.%s\t%s", name, fmt, ea);
        else
            snprintf(buf, cap, "%s.%s\t%s,%s", name, fmt, ea, dst_buf);
        break;
    }
    case 3: { // FMOVE FPn → <ea>; packed takes a static (3) or dynamic (7) k-factor
        const char *fmt = disasm_fpu_fmt(src_spec);
        int sz = disasm_fpu_ea_size(src_spec);
        const char *ea = disasm_ea(sz, ea_m, ea_r, fetch_src, 1, ea_alterable);
        if (src_spec == 3)
            snprintf(buf, cap, "FMOVE.P\tFP%d,%s{#%d}", dst_reg, ea, (int)(int8_t)(uint8_t)(fp_op << 1) >> 1);
        else if (src_spec == 7)
            snprintf(buf, cap, "FMOVE.P\tFP%d,%s{D%u}", dst_reg, ea, (fp_op >> 4) & 7u);
        else
            snprintf(buf, cap, "FMOVE.%s\tFP%d,%s", fmt, dst_reg, ea);
        break;
    }
    case 4:
    case 5: { // FMOVEM control registers
        const char *crlist = disasm_fpu_crlist(src_spec);
        unsigned count = ((src_spec >> 2) & 1u) + ((src_spec >> 1) & 1u) + (src_spec & 1u);
        const char *ea = disasm_ea(4 * (int)(count ? count : 1), ea_m, ea_r, fetch_src, 1, ea_any);
        if (top3 == 5) // CR → EA (save)
            snprintf(buf, cap, "FMOVEM.L\t%s,%s", crlist, ea);
        else // EA → CR (restore)
            snprintf(buf, cap, "FMOVEM.L\t%s,%s", ea, crlist);
        break;
    }
    case 6:
    case 7: { // FMOVEM data registers: dr (bit 13): 0 = mem→reg (restore), 1 = reg→mem (save)
        const char *regs;
        if (ext & 0x0800) {
            regs = dn[(ext >> 4) & 7u]; // dynamic list: the mask is in Dn
        } else {
            uint8_t mask = (uint8_t)(ext & 0xFF);
            // -(An) uses a reversed register list (bit i = FPi); all other modes use bit 7 = FP0
            if (ea_m == 4) {
                uint8_t rev = 0;
                for (int i = 0; i < 8; i++)
                    if (mask & (1 << i))
                        rev |= (uint8_t)(1 << (7 - i));
                mask = rev;
            }
            regs = disasm_fpu_reglist(mask);
        }
        const char *ea = disasm_ea(4, ea_m, ea_r, fetch_src, 1,
                                   top3 == 7 ? ((ea_control | ea_min_an) & ea_alterable) : (ea_control | ea_an_plus));
        if (top3 == 7) // reg → mem (save)
            snprintf(buf, cap, "FMOVEM.X\t%s,%s", regs, ea);
        else // mem → reg (restore)
            snprintf(buf, cap, "FMOVEM.X\t%s,%s", ea, regs);
        break;
    }
    default: // class 001 is no instruction
        snprintf(buf, cap, "FPU\t$%04X", (unsigned)ext);
        *fetch_src += 2;
        break;
    }
}

// disassemble CpID=1 type=1 instruction (FScc/FDBcc/FTRAPcc)
static void disasm_fpu_sccdbcc(uint16_t opcode, uint16_t ext, char *buf, size_t cap, uint16_t **fetch_src) {
    unsigned ea_m = (opcode >> 3) & 7u;
    unsigned ea_r = opcode & 7u;
    unsigned cond = ext & 0x3Fu;
    const char *fcc = disasm_fbcc(cond);

    if (ea_m == 1) {
        // FDBcc Dn,<displacement>
        int16_t disp = (int16_t)(*fetch_src)[2];
        *fetch_src += 3;
        // relative to the displacement word, instruction + 4 (as the executor)
        snprintf(buf, cap, "FDB%s\t%s,%s", fcc, dn[ea_r], format_pc_displacement(disp + 4));
    } else if (ea_m == 7 && ea_r == 2) {
        // FTRAPcc.W #<data>
        uint16_t data = (*fetch_src)[2];
        *fetch_src += 3;
        snprintf(buf, cap, "FTRAP%s.W\t#$%04X", fcc, (unsigned)data);
    } else if (ea_m == 7 && ea_r == 3) {
        // FTRAPcc.L #<data>
        uint32_t data = ((uint32_t)(*fetch_src)[2] << 16) | (*fetch_src)[3];
        *fetch_src += 4;
        snprintf(buf, cap, "FTRAP%s.L\t#$%08X", fcc, (unsigned)data);
    } else if (ea_m == 7 && ea_r == 4) {
        // FTRAPcc (no operand)
        *fetch_src += 2;
        snprintf(buf, cap, "FTRAP%s", fcc);
    } else {
        // FScc <ea>
        const char *ea = disasm_ea(1, ea_m, ea_r, fetch_src, 1, ea_alterable & ea_data);
        snprintf(buf, cap, "FS%s\t%s", fcc, ea);
    }
}

// CAS2's memory pointer Rn from one of its extension words: D/A in bit 15,
// the register in bits 14:12 (an address register, normally)
static const char *cas2_rn(uint32_t ext) {
    return (ext & 0x8000u) ? an[(ext >> 12) & 7] : dn[(ext >> 12) & 7];
}

// MULx.L / DIVx.L: one decode leaf each; the extension word selects signed
// (bit 11) and the 64-bit form (bit 10).  MULx.L <ea>,Dl or <ea>,Dh:Dl;
// DIVx.L <ea>,Dq, DIVxL.L <ea>,Dr:Dq (32-bit, Dr != Dq) or <ea>,Dr:Dq (64-bit).
static void disasm_muldiv_l(char *buf, size_t cap, bool div, uint16_t ext, const char *ea) {
    char s = (ext & 0x0800) ? 'S' : 'U';
    const char *dq = dn[(ext >> 12) & 7], *dr = dn[ext & 7];
    bool wide = (ext & 0x0400) != 0;
    if (!div)
        snprintf(buf, cap, wide ? "MUL%c.L\t%s,%s:%s" : "MUL%c.L\t%s,%s%s", s, ea, wide ? dr : "", dq);
    else if (wide)
        snprintf(buf, cap, "DIV%c.L\t%s,%s:%s", s, ea, dr, dq);
    else if ((ext & 7) != ((ext >> 12) & 7))
        snprintf(buf, cap, "DIV%cL.L\t%s,%s:%s", s, ea, dr, dq);
    else
        snprintf(buf, cap, "DIV%c.L\t%s,%s", s, ea, dq);
}

#define DISASM

// An A-line opcode's text: its trap name, or "_XXXX" when the table lacks it
// -- on a Macintosh.  Elsewhere (a Lisa running its own OS, whose line-A
// words are not Macintosh traps) the raw word, as LINEA $Axxx.
static void disasm_atrap(uint16_t opcode, char *buf, size_t cap) {
    char name_buf[8];
    if (!debug_mac_naming_active()) {
        snprintf(buf, cap, "LINEA\t$%04X", opcode);
        return;
    }
    snprintf(buf, cap, "%s", debug_mac_atrap_name(opcode, name_buf, sizeof(name_buf)));
}

// Every line is written bounded, into the caller's `cap` bytes
#define ASM(...)                                                                                                       \
    { snprintf(buf, cap, __VA_ARGS__); }
#define INSTR(x)

#define EXT_WORD (int)disasm_peek_16(fetch_pos_src)

#define EXT_LONG (int)disasm_peek_32(fetch_pos_src)

#define SRC_WORD (int)disasm_fetch_16(&fetch_pos_src, 0)

#define SRC_LONG (int)disasm_fetch_32(&fetch_pos_src, 0)

#define DST_WORD (int)disasm_fetch_16(&fetch_pos_dst, 0)
// A byte immediate: the low byte of its extension word (the high byte is padding)
#define SRC_BYTE (SRC_WORD & 0xFF)
#define DST_LONG (int)disasm_fetch_32(&fetch_pos_dst, 0)

#define DST_EA(size, offset, mode) disasm_ea(size, opcode >> 3 & 7, opcode & 7, &fetch_pos_dst, offset, mode)

#define SRC_EA(size, offset, mode) disasm_ea(size, opcode >> 3 & 7, opcode & 7, &fetch_pos_src, offset, mode)

#define AD(ad, reg) (ad ? an[reg] : dn[reg])
#define RN          AD(ext_word >> 15 & 1, ext_word >> 12 & 7)

// CHK2 and CMP2 share an opcode: extension bit 11 picks CHK2.  Both take a
// control EA only (the bounds pair is in memory), as the executor's
// VALID_EA(ea_control) enforces.
#define CHK2_NAME (ext_word & 0x0800 ? "CHK2" : "CMP2")

#define RC movec_cr_name(SRC_WORD & 0x0FFF)

#define IMM ((((opcode >> 9 & 7) - 1) & 7) + 1)

// A MOVE destination is data alterable (VALID_EA_MOVE in the executor): An as
// a destination is MOVEA, decoded apart for .W/.L and illegal for .B.
#define MOVE_DST(size)                                                                                                 \
    disasm_ea(size, opcode >> 6 & 7, opcode >> 9 & 7, &fetch_pos_dst, SRC_EXT_WORDS(size), (ea_data & ea_alterable))

#define LIST asm_movem(opcode, ext_word)

#define CC  cc[opcode >> 8 & 0xF]
#define BCC bcc[opcode >> 8 & 0xF]

#define PBCC disasm_pbcc(opcode & 0x3F)
#define FBCC disasm_fbcc(opcode & 0x3F)

#define DX dn[opcode >> 9 & 7]
#define DY dn[opcode & 7]

#define AX an[opcode >> 9 & 7]
#define AY an[opcode & 7]

#define DN dn[opcode >> 9 & 7]
#define AN an[opcode >> 9 & 7]

#define DC dn[EXT_WORD & 7]
#define DU dn[EXT_WORD >> 6 & 7]

#define DC1 dn[EXT_LONG >> 16 & 7]
#define DU1 dn[EXT_LONG >> 22 & 7]
#define RN1 cas2_rn((uint32_t)EXT_LONG >> 16)
#define DC2 dn[EXT_LONG & 7]
#define DU2 dn[EXT_LONG >> 6 & 7]
#define RN2 cas2_rn((uint32_t)DST_LONG)

#define SRC_EXT_WORDS(size) ea_words(opcode >> 3 & 7, opcode & 7, size, ext_word)

#define SHORT_PC_DISP format_pc_displacement((int8_t)(opcode & 0xFF) + 2)
#define LONG_PC_DISP  format_pc_displacement(disasm_fetch_32(&fetch_pos_src, 0) + 2)
#define PC_DISP       format_pc_displacement((int16_t)SRC_WORD + 2)

#define CACHES disasm_caches(opcode >> 6 & 3)

#define BF_OFFSET_STR (ext_word & 0x0800 ? dn[(ext_word >> 6) & 7] : tmp_buf_printf("#$%X", (ext_word >> 6) & 31))
#define BF_WIDTH_STR                                                                                                   \
    (ext_word & 0x0020 ? dn[ext_word & 7] : tmp_buf_printf("#$%X", (ext_word & 31) ? (ext_word & 31) : 32))
#define BF_DREG_STR dn[(ext_word >> 12) & 7]

#define BF_OPERANDS(ea_mode) tmp_buf_printf("%s{%s:%s}", DST_EA(4, 1, ea_mode), BF_OFFSET_STR, BF_WIDTH_STR)
#define BF_OPERANDS_DREG(ea_mode)                                                                                      \
    tmp_buf_printf("%s{%s:%s},%s", DST_EA(4, 1, ea_mode), BF_OFFSET_STR, BF_WIDTH_STR, BF_DREG_STR)
#define BF_OPERANDS_SREG(ea_mode)                                                                                      \
    tmp_buf_printf("%s,%s{%s:%s}", BF_DREG_STR, DST_EA(4, 1, ea_mode), BF_OFFSET_STR, BF_WIDTH_STR)

#define OP_ABCD_DY_DX         ASM("ABCD\t%s,%s", DY, DX)
#define OP_ABCD_AY_AX         ASM("ABCD\t-(%s),-(%s)", AY, AX)
#define OP_ADD_B_EA_DN        ASM("ADD.B\t%s,%s", SRC_EA(1, 0, ea_any - ea_an), DN);
#define OP_ADD_W_EA_DN        ASM("ADD.W\t%s,%s", SRC_EA(2, 0, ea_any), DN);
#define OP_ADD_L_EA_DN        ASM("ADD.L\t%s,%s", SRC_EA(4, 0, ea_any), DN);
#define OP_ADD_B_DN_EA        ASM("ADD.B\t%s,%s", DN, DST_EA(1, 0, (ea_data & ea_alterable)));
#define OP_ADD_W_DN_EA        ASM("ADD.W\t%s,%s", DN, DST_EA(2, 0, (ea_data & ea_alterable)));
#define OP_ADD_L_DN_EA        ASM("ADD.L\t%s,%s", DN, DST_EA(4, 0, (ea_data & ea_alterable)));
#define OP_ADDA_L_EA_AN       ASM("ADDA.L\t%s,%s", SRC_EA(4, 0, ea_any), AN);
#define OP_ADDA_W_EA_AN       ASM("ADDA.W\t%s,%s", SRC_EA(2, 0, ea_any), AN);
#define OP_ADDI_B_DATA_EA     ASM("ADDI.B\t#$%X,%s", SRC_BYTE, DST_EA(1, 1, (ea_data & ea_alterable)));
#define OP_ADDI_L_DATA_EA     ASM("ADDI.L\t#$%X,%s", SRC_LONG, DST_EA(4, 2, (ea_data & ea_alterable)));
#define OP_ADDI_W_DATA_EA     ASM("ADDI.W\t#$%X,%s", SRC_WORD, DST_EA(2, 1, (ea_data & ea_alterable)));
#define OP_ADDQ_B_DATA_EA     ASM("ADDQ.B\t#$%X,%s", (int)IMM, DST_EA(1, 0, ea_alterable & ~ea_an))
#define OP_ADDQ_L_DATA_AN     ASM("ADDQ.L\t#$%X,%s", (int)IMM, DST_EA(4, 0, ea_an))
#define OP_ADDQ_L_DATA_EA     ASM("ADDQ.L\t#$%X,%s", (int)IMM, DST_EA(4, 0, ea_alterable & ~ea_an))
#define OP_ADDQ_W_DATA_AN     ASM("ADDQ.W\t#$%X,%s", (int)IMM, DST_EA(2, 0, ea_an))
#define OP_ADDQ_W_DATA_EA     ASM("ADDQ.W\t#$%X,%s", (int)(IMM), DST_EA(2, 0, ea_alterable & ~ea_an))
#define OP_ADDX_B_AY_AX       ASM("ADDX.B\t-(%s),-(%s)", AY, AX);
#define OP_ADDX_B_DY_DX       ASM("ADDX.B\t%s,%s", DY, DX);
#define OP_ADDX_L_AY_AX       ASM("ADDX.L\t-(%s),-(%s)", AY, AX);
#define OP_ADDX_L_DY_DX       ASM("ADDX.L\t%s,%s", DY, DX);
#define OP_ADDX_W_AY_AX       ASM("ADDX.W\t-(%s),-(%s)", AY, AX);
#define OP_ADDX_W_DY_DX       ASM("ADDX.W\t%s,%s", DY, DX);
#define OP_AND_B_DN_EA        ASM("AND.B\t%s,%s", DN, DST_EA(1, 0, (ea_memory & ea_alterable)))
#define OP_AND_B_EA_DN        ASM("AND.B\t%s,%s", SRC_EA(1, 0, ea_data), DN)
#define OP_AND_L_DN_EA        ASM("AND.L\t%s,%s", DN, DST_EA(4, 0, (ea_memory & ea_alterable)))
#define OP_AND_L_EA_DN        ASM("AND.L\t%s,%s", SRC_EA(4, 0, ea_data), DN)
#define OP_AND_W_DN_EA        ASM("AND.W\t%s,%s", DN, DST_EA(2, 0, (ea_memory & ea_alterable)))
#define OP_AND_W_EA_DN        ASM("AND.W\t%s,%s", SRC_EA(2, 0, ea_data), DN)
#define OP_ANDI_B_DATA_CCR    ASM("ANDI.B\t#$%02X,CCR", SRC_BYTE)
#define OP_ANDI_B_DATA_EA     ASM("ANDI.B\t#$%X,%s", SRC_BYTE, DST_EA(1, 1, (ea_data & ea_alterable)))
#define OP_ANDI_L_DATA_EA     ASM("ANDI.L\t#$%08X,%s", SRC_LONG, DST_EA(4, 2, (ea_data & ea_alterable)))
#define OP_ANDI_W_DATA_EA     ASM("ANDI.W\t#$%04X,%s", SRC_WORD, DST_EA(2, 1, (ea_data & ea_alterable)))
#define OP_ANDI_W_DATA_SR     ASM("ANDI.W\t#$%04X,SR", SRC_WORD)
#define OP_ASL_B_DATA_DY      ASM("ASL.B\t#$%X,%s", (int)(IMM), DY);
#define OP_ASL_B_DX_DY        ASM("ASL.B\t%s,%s", DX, DY);
#define OP_ASL_L_DATA_DY      ASM("ASL.L\t#$%X,%s", (int)(IMM), DY);
#define OP_ASL_L_DX_DY        ASM("ASL.L\t%s,%s", DX, DY);
#define OP_ASL_W_DATA_DY      ASM("ASL.W\t#$%X,%s", (int)(IMM), DY);
#define OP_ASL_W_DX_DY        ASM("ASL.W\t%s,%s", DX, DY);
#define OP_ASL_W_EA           ASM("ASL.W\t%s", DST_EA(2, 0, (ea_memory & ea_alterable)));
#define OP_ASR_B_DATA_DY      ASM("ASR.B\t#$%X,%s", (int)(IMM), DY);
#define OP_ASR_B_DX_DY        ASM("ASR.B\t%s,%s", DX, DY);
#define OP_ASR_L_DATA_DY      ASM("ASR.L\t#$%X,%s", (int)(IMM), DY);
#define OP_ASR_L_DX_DY        ASM("ASR.L\t%s,%s", DX, DY);
#define OP_ASR_W_DATA_DY      ASM("ASR.W\t#$%X,%s", (int)(IMM), DY);
#define OP_ASR_W_DX_DY        ASM("ASR.W\t%s,%s", DX, DY);
#define OP_ASR_W_EA           ASM("ASR.W\t%s", DST_EA(2, 0, (ea_memory & ea_alterable)));
#define OP_ATRAP              disasm_atrap(opcode, buf, cap)
#define OP_BCC_B_DISPLACEMENT ASM("B%s.S\t%s", BCC, SHORT_PC_DISP);
#define OP_BCC_L_DISPLACEMENT ASM("B%s.L\t%s", BCC, LONG_PC_DISP);
#define OP_BCC_W_DISPLACEMENT ASM("B%s\t%s", BCC, PC_DISP);
#define OP_BCHG_B_DATA_EA     ASM("BCHG\t#$%X,%s", SRC_WORD, DST_EA(1, 1, (ea_data & ea_alterable)))
#define OP_BCHG_B_DN_EA       ASM("BCHG\t%s,%s", DN, DST_EA(1, 0, (ea_data & ea_alterable)))
#define OP_BCHG_L_DATA_DN     ASM("BCHG\t#$%X,%s", SRC_WORD, DY)
#define OP_BCHG_L_DX_DY       ASM("BCHG\t%s,%s", DX, DY)
#define OP_BCLR_B_DATA_EA     ASM("BCLR\t#$%X,%s", SRC_WORD, DST_EA(1, 1, (ea_data & ea_alterable)))
#define OP_BCLR_B_DN_EA       ASM("BCLR\t%s,%s", DN, DST_EA(1, 0, (ea_data & ea_alterable)))
#define OP_BCLR_L_DATA_DN     ASM("BCLR\t#$%X,%s", SRC_WORD, DST_EA(4, 1, (ea_data & ea_alterable)))
#define OP_BCLR_L_DX_DY       ASM("BCLR\t%s,%s", DX, DY)
#define OP_BKPT_DATA          ASM("BKPT\t#$%01x", (int)(opcode & 7))
#define OP_BSET_B_DATA_EA     ASM("BSET\t#$%X,%s", SRC_WORD, DST_EA(1, 1, (ea_data & ea_alterable)))
#define OP_BSET_B_DN_EA       ASM("BSET\t%s,%s", DN, DST_EA(1, 0, (ea_data & ea_alterable)))
#define OP_BSET_L_DATA_DN     ASM("BSET\t#$%X,%s", SRC_WORD, DST_EA(1, 1, (ea_data & ea_alterable)))
#define OP_BSET_L_DX_DY       ASM("BSET\t%s,%s", DX, DY)
#define OP_BSR_B_LABEL        ASM("BSR.S\t%s", SHORT_PC_DISP);
#define OP_BSR_L_LABEL        ASM("BSR.L\t%s", LONG_PC_DISP);
#define OP_BSR_W_LABEL        ASM("BSR\t%s", PC_DISP);
#define OP_BTST_B_DATA_EA     ASM("BTST\t#$%X,%s", SRC_WORD, DST_EA(1, 1, ea_data & ~ea_xxx))
#define OP_BTST_B_DN_EA       ASM("BTST\t%s,%s", DN, DST_EA(1, 0, ea_data))
#define OP_BTST_L_DATA_DN     ASM("BTST\t#$%X,%s", SRC_WORD, DST_EA(1, 1, ea_data & ~ea_xxx))
#define OP_BTST_L_DX_DY       ASM("BTST\t%s,%s", DX, DY)
#define OP_BFTST_EA           ASM("BFTST\t%s", BF_OPERANDS(ea_control))
#define OP_BFTST_DN           ASM("BFTST\t%s", BF_OPERANDS(ea_dn))
#define OP_BFCHG_EA           ASM("BFCHG\t%s", BF_OPERANDS((ea_control & ea_alterable)))
#define OP_BFCHG_DN           ASM("BFCHG\t%s", BF_OPERANDS(ea_dn))
#define OP_BFCLR_EA           ASM("BFCLR\t%s", BF_OPERANDS((ea_control & ea_alterable)))
#define OP_BFCLR_DN           ASM("BFCLR\t%s", BF_OPERANDS(ea_dn))
#define OP_BFSET_EA           ASM("BFSET\t%s", BF_OPERANDS((ea_control & ea_alterable)))
#define OP_BFSET_DN           ASM("BFSET\t%s", BF_OPERANDS(ea_dn))
#define OP_BFEXTS_EA          ASM("BFEXTS\t%s", BF_OPERANDS_DREG(ea_control))
#define OP_BFEXTS_DN          ASM("BFEXTS\t%s", BF_OPERANDS_DREG(ea_dn))
#define OP_BFEXTU_EA          ASM("BFEXTU\t%s", BF_OPERANDS_DREG(ea_control))
#define OP_BFEXTU_DN          ASM("BFEXTU\t%s", BF_OPERANDS_DREG(ea_dn))
#define OP_BFFFO_EA           ASM("BFFFO\t%s", BF_OPERANDS_DREG(ea_control))
#define OP_BFFFO_DN           ASM("BFFFO\t%s", BF_OPERANDS_DREG(ea_dn))
#define OP_BFINS_EA           ASM("BFINS\t%s", BF_OPERANDS_SREG((ea_control & ea_alterable)))
#define OP_BFINS_DN           ASM("BFINS\t%s", BF_OPERANDS_SREG(ea_dn))
#define OP_CALLM_DATA_EA      ASM("CALLM\t#$%X,%s", SRC_WORD, DST_EA(4, 1, ea_control))
#define OP_CAS_B_DC_DU_EA     ASM("CAS.B\t%s,%s,%s", DC, DU, DST_EA(1, 1, (ea_memory & ea_alterable)))
#define OP_CAS_L_DC_DU_EA     ASM("CAS.L\t%s,%s,%s", DC, DU, DST_EA(4, 1, (ea_memory & ea_alterable)))
#define OP_CAS_W_DC_DU_EA     ASM("CAS.W\t%s,%s,%s", DC, DU, DST_EA(2, 1, (ea_memory & ea_alterable)))
#define OP_CAS2_L_DC_DU_RN    ASM("CAS2.L\t%s:%s,%s:%s,(%s):(%s)", DC1, DC2, DU1, DU2, RN1, RN2)
#define OP_CAS2_W_DC_DU_RN    ASM("CAS2.W\t%s:%s,%s:%s,(%s):(%s)", DC1, DC2, DU1, DU2, RN1, RN2)
#define OP_CHK_L_EA_DN        ASM("CHK.L\t%s,%s", SRC_EA(4, 0, ea_any), DN)
#define OP_CHK_W_EA_DN        ASM("CHK.W\t%s,%s", SRC_EA(2, 0, ea_any), DN)
#define OP_CHK2_B_EA_DN       ASM("%s.B\t%s,%s", CHK2_NAME, SRC_EA(1, 1, ea_control), RN)
#define OP_CHK2_L_EA_DN       ASM("%s.L\t%s,%s", CHK2_NAME, SRC_EA(1, 1, ea_control), RN)
#define OP_CHK2_W_EA_DN       ASM("%s.W\t%s,%s", CHK2_NAME, SRC_EA(1, 1, ea_control), RN)
#define OP_CLR_B_EA           ASM("CLR.B\t%s", DST_EA(1, 0, (ea_data & ea_alterable)))
#define OP_CLR_L_EA           ASM("CLR.L\t%s", DST_EA(4, 0, (ea_data & ea_alterable)))
#define OP_CLR_W_EA           ASM("CLR.W\t%s", DST_EA(2, 0, (ea_data & ea_alterable)))
#define OP_CMP_B_EA_DN        ASM("CMP.B\t%s,%s", SRC_EA(1, 0, ea_any & ~ea_an), DN);
#define OP_CMP_L_EA_DN        ASM("CMP.L\t%s,%s", SRC_EA(4, 0, ea_any), DN);
#define OP_CMP_W_EA_DN        ASM("CMP.W\t%s,%s", SRC_EA(2, 0, ea_any), DN);
#define OP_CMPA_W_EA_AN       ASM("CMPA.W\t%s,%s", SRC_EA(2, 0, ea_any), AN);
#define OP_CMPI_B_DATA_EA     ASM("CMPI.B\t#$%X,%s", SRC_BYTE, DST_EA(1, 1, ea_data & ~ea_xxx))
#define OP_CMPI_L_DATA_EA     ASM("CMPI.L\t#$%08X,%s", SRC_LONG, DST_EA(4, 2, ea_data & ~ea_xxx))
#define OP_CMPI_W_DATA_EA     ASM("CMPI.W\t#$%X,%s", SRC_WORD, DST_EA(2, 1, ea_data & ~ea_xxx))
#define OP_CMPM_B_AY_AX       ASM("CMPM.B\t(%s)+,(%s)+", AY, AX);
#define OP_CMPM_L_AY_AX       ASM("CMPM.L\t(%s)+,(%s)+", AY, AX);
#define OP_CMPA_L_EA_AN       ASM("CMPA.L\t%s,%s", SRC_EA(4, 0, ea_any), AN);
#define OP_CMPM_W_AY_AX       ASM("CMPM.W\t(%s)+,(%s)+", AY, AX);
#define OP_DBCC_DN_LABEL      ASM("DB%s\t%s,%s", CC, DY, PC_DISP)
#define OP_DIVS_L_EA_DR_DQ    disasm_muldiv_l(buf, cap, true, (uint16_t)ext_word, SRC_EA(4, 1, ea_data))
#define OP_DIVS_W_EA_DN       ASM("DIVS.W\t%s,%s", SRC_EA(2, 0, ea_data), DN)
#define OP_DIVU_W_EA_DN       ASM("DIVU.W\t%s,%s", SRC_EA(2, 0, ea_data), DN)
#define OP_EOR_B_DN_EA        ASM("EOR.B\t%s,%s", DN, DST_EA(1, 0, (ea_data & ea_alterable)));
#define OP_EOR_L_DN_EA        ASM("EOR.L\t%s,%s", DN, DST_EA(4, 0, (ea_data & ea_alterable)));
#define OP_EOR_W_DN_EA        ASM("EOR.W\t%s,%s", DN, DST_EA(2, 0, (ea_data & ea_alterable)));
#define OP_EORI_B_DATA_CCR    ASM("EORI.B\t#$%02X,CCR", SRC_BYTE)
#define OP_EORI_B_DATA_EA     ASM("EORI.B\t#$%X,%s", SRC_BYTE, DST_EA(1, 1, (ea_data & ea_alterable)))
#define OP_EORI_L_DATA_EA     ASM("EORI.L\t#$%08X,%s", SRC_LONG, DST_EA(4, 2, (ea_data & ea_alterable)))
#define OP_EORI_W_DATA_EA     ASM("EORI.W\t#$%04X,%s", SRC_WORD, DST_EA(2, 1, (ea_data & ea_alterable)))
#define OP_EORI_W_DATA_SR     ASM("EORI.W\t#$%04X,SR", SRC_WORD)
#define OP_EXG_AX_AY          ASM("EXG\t%s,%s", AX, AY)
#define OP_EXG_DX_AY          ASM("EXG\t%s,%s", DX, AY)
#define OP_EXG_DX_DY          ASM("EXG\t%s,%s", DX, DY)
#define OP_EXT_L_DN           ASM("EXT.L\t%s", DY)
#define OP_EXT_W_DN           ASM("EXT.W\t%s", DY)
// Jumps to the `illegal:` label that CPU_DECODER_EPILOGUE below plants in the
// generated cpu_disasm() -- valid because cpu_decode.h expands the whole
// table, and this epilogue, into that one function.
#define OP_UNDEFINED                                                                                                   \
    do {                                                                                                               \
        goto illegal;                                                                                                  \
    } while (0)
#define OP_ILLEGAL ASM("ILLEGAL")
#define OP_JMP_EA  ASM("JMP\t%s", DST_EA(4, 0, ea_control))
#define OP_JSR_EA  ASM("JSR\t%s", DST_EA(4, 0, ea_control))
// EXTB.L Dn (68020+) is encoded in the LEA <ea>,A4 slot with a data-register
// EA, which no LEA can have: the cores execute it as EXTB.L (cpu_ops.h), and
// the listing says so instead of the impossible "LEA D0,A4".
#define OP_LEA_EA_AN                                                                                                   \
    do {                                                                                                               \
        if ((opcode & 0x0E38) == 0x0800)                                                                               \
            ASM("EXTB.L\t%s", DY)                                                                                      \
        else                                                                                                           \
            ASM("LEA\t%s,%s", SRC_EA(4, 0, ea_any), AN)                                                                \
    } while (0)
#define OP_LINK             ASM("LINK\t%s,#$%X", AY, DST_WORD)
#define OP_LINK_L_AN_DISP   ASM("LINK.L\t%s,#$%08X", AY, SRC_LONG)
#define OP_LSL_B_DATA_DY    ASM("LSL.B\t#$%X,%s", (int)IMM, DY);
#define OP_LSL_B_DX_DY      ASM("LSL.B\t%s,%s", DX, DY);
#define OP_LSL_L_DATA_DY    ASM("LSL.L\t#$%X,%s", (int)IMM, DY);
#define OP_LSL_L_DX_DY      ASM("LSL.L\t%s,%s", DX, DY);
#define OP_LSL_W_DATA_DY    ASM("LSL.W\t#$%X,%s", (int)IMM, DY);
#define OP_LSL_W_DX_DY      ASM("LSL.W\t%s,%s", DX, DY);
#define OP_LSL_W_EA         ASM("LSL.W\t%s", DST_EA(2, 0, (ea_memory & ea_alterable)));
#define OP_LSR_B_DATA_DY    ASM("LSR.B\t#$%X,%s", (int)IMM, DY);
#define OP_LSR_B_DX_DY      ASM("LSR.B\t%s,%s", DX, DY);
#define OP_LSR_L_DATA_DY    ASM("LSR.L\t#$%X,%s", (int)IMM, DY);
#define OP_LSR_L_DX_DY      ASM("LSR.L\t%s,%s", DX, DY);
#define OP_LSR_W_DATA_DY    ASM("LSR.W\t#$%X,%s", (int)IMM, DY);
#define OP_LSR_W_DX_DY      ASM("LSR.W\t%s,%s", DX, DY);
#define OP_LSR_W_EA         ASM("LSR.W\t%s", DST_EA(2, 0, (ea_memory & ea_alterable)));
#define OP_MOVE_AN_USP      ASM("MOVE\t%s,USP", AY)
#define OP_MOVE_B_CCR_EA    ASM("MOVE\tCCR,%s", DST_EA(2, 0, (ea_data & ea_alterable)));
#define OP_MOVE_B_EA_CCR    ASM("MOVE\t%s,CCR", SRC_EA(2, 0, ea_any));
#define OP_MOVE_B_EA_EA     ASM("MOVE.B\t%s,%s", SRC_EA(1, 0, ea_any - ea_an), MOVE_DST(1))
#define OP_MOVE_EA_SR       ASM("MOVE\t%s,SR", SRC_EA(2, 0, ea_any))
#define OP_MOVE_L_EA_EA     ASM("MOVE.L\t%s,%s", SRC_EA(4, 0, ea_any), MOVE_DST(4))
#define OP_MOVE_USP_AN      ASM("MOVE\tUSP,%s", AY)
#define OP_MOVE_W_EA_EA     ASM("MOVE.W\t%s,%s", SRC_EA(2, 0, ea_any), MOVE_DST(2))
#define OP_MOVEA_L_EA_AN    ASM("MOVEA.L\t%s,%s", SRC_EA(4, 0, ea_any), AN);
#define OP_MOVEA_W_EA_AN    ASM("MOVEA.W\t%s,%s", SRC_EA(2, 0, ea_any), AN)
#define OP_MOVE_W_SR_EA     ASM("MOVE\tSR,%s", DST_EA(2, 0, (ea_data & ea_alterable)))
#define OP_MOVEC_RC_RN      ASM("MOVEC\t%s,%s", RC, RN)
#define OP_MOVEC_RN_RC      ASM("MOVEC\t%s,%s", RN, RC)
#define OP_MOVEM_L_EA_LIST  ASM("MOVEM.L\t%s,%s", SRC_EA(4, 1, ea_control | ea_an_plus), LIST)
#define OP_MOVEM_L_LIST_EA  ASM("MOVEM.L\t%s,%s", LIST, DST_EA(4, 1, (ea_control & ea_alterable) | ea_min_an))
#define OP_MOVEM_W_EA_LIST  ASM("MOVEM.W\t%s,%s", SRC_EA(2, 1, ea_control | ea_an_plus), LIST)
#define OP_MOVEM_W_LIST_EA  ASM("MOVEM.W\t%s,%s", LIST, DST_EA(2, 1, (ea_control & ea_alterable) | ea_min_an))
#define OP_MOVEP_L_D16AY_DX ASM("MOVEP.L\t$%04X(%s),%s", SRC_WORD, AY, DX)
#define OP_MOVEP_L_DX_D16AY ASM("MOVEP.L\t%s,$%04X(%s)", DX, SRC_WORD, AY)
#define OP_MOVEP_W_D16AY_DX ASM("MOVEP.W\t$%04X(%s),%s", SRC_WORD, AY, DX)
#define OP_MOVEP_W_DX_D16AY ASM("MOVEP.W\t%s,$%04X(%s)", DX, SRC_WORD, AY)
#define OP_MOVEQ_L_DATA_DN  ASM("MOVEQ\t#$%02X,%s", (int)(uint8_t)(opcode & 0xFF), DN)
#define OP_MOVES_B_EA_RN    ASM("MOVES.B\t%s,%s", SRC_EA(1, 1, (ea_memory & ea_alterable)), RN)
#define OP_MOVES_B_RN_EA    ASM("MOVES.B\t%s,%s", RN, DST_EA(1, 1, (ea_memory & ea_alterable)))
#define OP_MOVES_L_EA_RN    ASM("MOVES.L\t%s,%s", SRC_EA(4, 1, (ea_memory & ea_alterable)), RN)
#define OP_MOVES_L_RN_EA    ASM("MOVES.L\t%s,%s", RN, DST_EA(4, 1, (ea_memory & ea_alterable)))
#define OP_MOVES_W_EA_RN    ASM("MOVES.W\t%s,%s", SRC_EA(2, 1, (ea_memory & ea_alterable)), RN)
#define OP_MOVES_W_RN_EA    ASM("MOVES.W\t%s,%s", RN, DST_EA(2, 1, (ea_memory & ea_alterable)))
#define OP_MULS_L_EA_DH_DL  disasm_muldiv_l(buf, cap, false, (uint16_t)ext_word, SRC_EA(4, 1, ea_data))
#define OP_MULS_W_EA_DN     ASM("MULS.W\t%s,%s", SRC_EA(2, 0, ea_any), DN)
#define OP_MULU_W_EA_DN     ASM("MULU.W\t%s,%s", SRC_EA(2, 0, ea_data), DN)
#define OP_NBCD_B_EA        ASM("NBCD\t%s", DST_EA(1, 0, (ea_data & ea_alterable)))
#define OP_NEG_B_EA         ASM("NEG.B\t%s", DST_EA(1, 0, (ea_data & ea_alterable)))
#define OP_NEG_L_EA         ASM("NEG.L\t%s", DST_EA(4, 0, (ea_data & ea_alterable)))
#define OP_NEG_W_EA         ASM("NEG.W\t%s", DST_EA(2, 0, (ea_data & ea_alterable)))
#define OP_NEGX_B_EA        ASM("NEGX.B\t%s", DST_EA(1, 0, (ea_data & ea_alterable)))
#define OP_NEGX_L_EA        ASM("NEGX.L\t%s", DST_EA(4, 0, (ea_data & ea_alterable)))
#define OP_NEGX_W_EA        ASM("NEGX.W\t%s", DST_EA(2, 0, (ea_data & ea_alterable)))
#define OP_NOP              ASM("NOP")
#define OP_NOT_B_EA         ASM("NOT.B\t%s", DST_EA(1, 0, (ea_data & ea_alterable)))
#define OP_NOT_L_EA         ASM("NOT.L\t%s", DST_EA(4, 0, (ea_data & ea_alterable)))
#define OP_NOT_W_EA         ASM("NOT.W\t%s", DST_EA(2, 0, (ea_data & ea_alterable)))
#define OP_OR_B_DN_EA       ASM("OR.B\t%s,%s", DN, DST_EA(1, 0, (ea_memory & ea_alterable)))
#define OP_OR_B_EA_DN       ASM("OR.B\t%s,%s", SRC_EA(1, 0, ea_data), DN)
#define OP_OR_L_DN_EA       ASM("OR.L\t%s,%s", DN, DST_EA(4, 0, (ea_memory & ea_alterable)))
#define OP_OR_L_EA_DN       ASM("OR.L\t%s,%s", SRC_EA(4, 0, ea_data), DN)
#define OP_OR_W_DN_EA       ASM("OR.W\t%s,%s", DN, DST_EA(2, 0, (ea_memory & ea_alterable)))
#define OP_OR_W_EA_DN       ASM("OR.W\t%s,%s", SRC_EA(2, 0, ea_data), DN)
#define OP_ORI_B_DATA_CCR   ASM("ORI.B\t#$%02X,CCR", SRC_BYTE)
#define OP_ORI_B_DATA_EA    ASM("ORI.B\t#$%X,%s", SRC_BYTE, DST_EA(1, 1, (ea_data & ea_alterable)))
#define OP_ORI_L_DATA_EA    ASM("ORI.L\t#$%08X,%s", SRC_LONG, DST_EA(4, 2, (ea_data & ea_alterable)))
#define OP_ORI_W_DATA_EA    ASM("ORI.W\t#$%04X,%s", SRC_WORD, DST_EA(2, 1, (ea_data & ea_alterable)))
#define OP_ORI_W_DATA_SR    ASM("ORI.W\t#$%04X,SR", SRC_WORD)
#define OP_PEA_EA           ASM("PEA\t%s", DST_EA(4, 0, ea_control))
#define OP_RESET            ASM("RESET")
#define OP_ROL_B_DATA_DY    ASM("ROL.B\t#$%X,%s", (int)IMM, DY);
#define OP_ROL_B_DX_DY      ASM("ROL.B\t%s,%s", DX, DY);
#define OP_ROL_L_DATA_DY    ASM("ROL.L\t#$%X,%s", (int)IMM, DY);
#define OP_ROL_L_DX_DY      ASM("ROL.L\t%s,%s", DX, DY);
#define OP_ROL_W_DATA_DY    ASM("ROL.W\t#$%X,%s", (int)IMM, DY);
#define OP_ROL_W_DX_DY      ASM("ROL.W\t%s,%s", DX, DY);
#define OP_ROL_W_EA         ASM("ROL.W\t%s", DST_EA(2, 0, (ea_memory & ea_alterable)));
#define OP_ROR_B_DATA_DY    ASM("ROR.B\t#$%X,%s", (int)IMM, DY);
#define OP_ROR_B_DX_DY      ASM("ROR.B\t%s,%s", DX, DY);
#define OP_ROR_L_DATA_DY    ASM("ROR.L\t#$%X,%s", (int)IMM, DY);
#define OP_ROR_L_DX_DY      ASM("ROR.L\t%s,%s", DX, DY);
#define OP_ROR_W_DATA_DY    ASM("ROR.W\t#$%X,%s", (int)IMM, DY);
#define OP_ROR_W_DX_DY      ASM("ROR.W\t%s,%s", DX, DY);
#define OP_ROR_W_EA         ASM("ROR.W\t%s", DST_EA(2, 0, (ea_memory & ea_alterable)));
#define OP_ROXL_B_DATA_DY   ASM("ROXL.B\t#$%X,%s", (int)(IMM), DY);
#define OP_ROXL_B_DX_DY     ASM("ROXL.B\t%s,%s", DX, DY);
#define OP_ROXL_L_DATA_DY   ASM("ROXL.L\t#$%X,%s", (int)(IMM), DY);
#define OP_ROXL_L_DX_DY     ASM("ROXL.L\t%s,%s", DX, DY);
#define OP_ROXL_W_DATA_DY   ASM("ROXL.W\t#$%X,%s", (int)(IMM), DY);
#define OP_ROXL_W_DX_DY     ASM("ROXL.W\t%s,%s", DX, DY);
#define OP_ROXL_W_EA        ASM("ROXL.W\t%s", DST_EA(2, 0, (ea_memory & ea_alterable)));
#define OP_ROXR_B_DATA_DY   ASM("ROXR.B\t#$%X,%s", (int)(IMM), DY);
#define OP_ROXR_B_DX_DY     ASM("ROXR.B\t%s,%s", DX, DY);
#define OP_ROXR_L_DATA_DY   ASM("ROXR.L\t#$%X,%s", (int)(IMM), DY);
#define OP_ROXR_L_DX_DY     ASM("ROXR.L\t%s,%s", DX, DY);
#define OP_ROXR_W_DATA_DY   ASM("ROXR.W\t#$%X,%s", (int)(IMM), DY);
#define OP_ROXR_W_DX_DY     ASM("ROXR.W\t%s,%s", DX, DY);
#define OP_ROXR_W_EA        ASM("ROXR.W\t%s", DST_EA(2, 0, (ea_memory & ea_alterable)));
#define OP_RTD_DISPLACEMENT ASM("RTD\t#$%X", DST_WORD)
#define OP_RTE              ASM("RTE")
#define OP_RTM_RN           ASM("RTM\t%s", opcode & 8 ? AY : DY)
#define OP_RTR              ASM("RTR")
#define OP_RTS              ASM("RTS")
#define OP_SBCD_AX_AY       ASM("SBCD\t-(%s),-(%s)", AY, AX)
#define OP_SBCD_DX_DY       ASM("SBCD\t%s,%s", DY, DX)
#define OP_PACK_DY_DX       ASM("PACK\t%s,%s,#$%04X", DY, DX, SRC_WORD)
#define OP_PACK_AY_AX       ASM("PACK\t-(%s),-(%s),#$%04X", AY, AX, SRC_WORD)
#define OP_UNPK_DY_DX       ASM("UNPK\t%s,%s,#$%04X", DY, DX, SRC_WORD)
#define OP_UNPK_AY_AX       ASM("UNPK\t-(%s),-(%s),#$%04X", AY, AX, SRC_WORD)
#define OP_SCC_EA           ASM("S%s\t%s", CC, DST_EA(1, 0, (ea_data & ea_alterable)));
#define OP_STOP_DATA        ASM("STOP\t#$%X", SRC_WORD)
#define OP_SUB_B_DN_EA      ASM("SUB.B\t%s,%s", DN, DST_EA(1, 0, (ea_memory & ea_alterable)));
#define OP_SUB_B_EA_DN      ASM("SUB.B\t%s,%s", SRC_EA(1, 0, ea_any & ~ea_an), DN);
#define OP_SUB_L_DN_EA      ASM("SUB.L\t%s,%s", DN, DST_EA(4, 0, (ea_memory & ea_alterable)));
#define OP_SUB_L_EA_DN      ASM("SUB.L\t%s,%s", SRC_EA(4, 0, ea_any), DN);
#define OP_SUB_W_DN_EA      ASM("SUB.W\t%s,%s", DN, DST_EA(2, 0, (ea_memory & ea_alterable)));
#define OP_SUB_W_EA_DN      ASM("SUB.W\t%s,%s", SRC_EA(2, 0, ea_any), DN);
#define OP_SUBA_L_EA_AN     ASM("SUBA.L\t%s,%s", SRC_EA(4, 0, ea_any), AN);
#define OP_SUBA_W_EA_AN     ASM("SUBA.W\t%s,%s", SRC_EA(2, 0, ea_any), AN);
#define OP_SUBI_B_DATA_EA   ASM("SUBI.B\t#$%X,%s", SRC_BYTE, DST_EA(1, 1, (ea_data & ea_alterable)));
#define OP_SUBI_L_DATA_EA   ASM("SUBI.L\t#$%08X,%s", SRC_LONG, DST_EA(4, 2, (ea_data & ea_alterable)));
#define OP_SUBI_W_DATA_EA   ASM("SUBI.W\t#$%04X,%s", SRC_WORD, DST_EA(2, 1, (ea_data & ea_alterable)));
#define OP_SUBQ_B_DATA_EA   ASM("SUBQ.B\t#$%X,%s", (int)IMM, DST_EA(1, 0, ea_alterable & ~ea_an))
#define OP_SUBQ_L_DATA_AN   ASM("SUBQ.L\t#$%X,%s", (int)IMM, AY)
#define OP_SUBQ_L_DATA_EA   ASM("SUBQ.L\t#$%X,%s", (int)IMM, DST_EA(4, 0, ea_alterable & ~ea_an))
#define OP_SUBQ_W_DATA_AN   ASM("SUBQ.W\t#$%X,%s", (int)IMM, AY)
#define OP_SUBQ_W_DATA_EA   ASM("SUBQ.W\t#$%X,%s", (int)IMM, DST_EA(2, 0, ea_alterable & ~ea_an))
#define OP_SUBX_B_AX_AY     ASM("SUBX.B\t-(%s),-(%s)", AY, AX);
#define OP_SUBX_B_DX_DY     ASM("SUBX.B\t%s,%s", DY, DX);
#define OP_SUBX_L_AX_AY     ASM("SUBX.L\t-(%s),-(%s)", AY, AX);
#define OP_SUBX_L_DX_DY     ASM("SUBX.L\t%s,%s", DY, DX);
#define OP_SUBX_W_AX_AY     ASM("SUBX.W\t-(%s),-(%s)", AY, AX);
#define OP_SUBX_W_DX_DY     ASM("SUBX.W\t%s,%s", DY, DX);
#define OP_SWAP_DN          ASM("SWAP\t%s", DY)
#define OP_TAS_B_EA         ASM("TAS\t%s", DST_EA(1, 0, (ea_data & ea_alterable)))
#define OP_TRAP_VECTOR      ASM("TRAP\t#$%X", (int)(opcode & 0xF))
#define OP_TRAPV            ASM("TRAPV")
#define OP_TRAPCC           ASM("T%s", CC)
#define OP_TRAPCC_W_DATA    ASM("TP%s.W\t#$%X", CC, (int)SRC_WORD)
#define OP_TRAPCC_L_DATA    ASM("TP%s.L\t#$%08X", CC, (int)SRC_LONG)
#define OP_TST_B_EA         ASM("TST.B\t%s", DST_EA(1, 0, ea_any))
#define OP_TST_L_EA         ASM("TST.L\t%s", DST_EA(4, 0, ea_any))
#define OP_TST_W_EA         ASM("TST.W\t%s", DST_EA(2, 0, ea_any))
#define OP_UNLK             ASM("UNLK\t%s", AY)
#define OP_PBCC_W           ASM("PB%s\t%s", PBCC, PC_DISP)
#define OP_PBCC_L           ASM("PB%s.L\t%s", PBCC, LONG_PC_DISP)
#define OP_PSAVE_EA         ASM("PSAVE\t%s", DST_EA(4, 0, (ea_control | ea_min_an) & ea_alterable))
#define OP_PRESTORE_EA      ASM("PRESTORE\t%s", DST_EA(4, 0, (ea_control | ea_an_plus)))
#define OP_FBCC_W_DISPLACEMENT                                                                                         \
    do {                                                                                                               \
        if (opcode & 0x20)                                                                                             \
            goto illegal;                                                                                              \
        ASM("FB%s\t%s", FBCC, PC_DISP);                                                                                \
    } while (0)
#define OP_FBCC_L_DISPLACEMENT                                                                                         \
    do {                                                                                                               \
        if (opcode & 0x20)                                                                                             \
            goto illegal;                                                                                              \
        ASM("FB%s.L\t%s", FBCC, LONG_PC_DISP);                                                                         \
    } while (0)
#define OP_FSAVE_EA          ASM("FSAVE\t%s", DST_EA(4, 0, (ea_control | ea_min_an) & ea_alterable))
#define OP_FRESTORE_EA       ASM("FRESTORE\t%s", DST_EA(4, 0, (ea_control | ea_an_plus)))
#define OP_FPU_GENERAL       disasm_fpu_general(opcode, ext_word, buf, cap, &fetch_pos_src)
#define OP_FPU_SCCDBCC       disasm_fpu_sccdbcc(opcode, ext_word, buf, cap, &fetch_pos_src)
#define OP_CINVL_CACHES_AN   ASM("CINVL\t%s,(%s)", CACHES, AY)
#define OP_CINVP_CACHES_AN   ASM("CINVP\t%s,(%s)", CACHES, AY)
#define OP_CINVA_CACHES      ASM("CINVA\t%s", CACHES)
#define OP_CPUSHL_CACHES_AN  ASM("CPUSHL\t%s,(%s)", CACHES, AY)
#define OP_CPUSHP_CACHES_AN  ASM("CPUSHP\t%s,(%s)", CACHES, AY)
#define OP_CPUSHA_CACHES     ASM("CPUSHA\t%s", CACHES)
#define OP_PFLUSH_AN         ASM("PFLUSH\t(%s)", AY)
#define OP_PFLUSHN_AN        ASM("PFLUSHN\t(%s)", AY)
#define OP_PFLUSHA           ASM("PFLUSHA")
#define OP_PFLUSHAN          ASM("PFLUSHAN")
#define OP_PTESTR_AN         ASM("PTESTR\t(%s)", AY)
#define OP_PTESTW_AN         ASM("PTESTW\t(%s)", AY)
#define OP_MOVE16_AN_P_XXX_L ASM("MOVE16\t(%s)+,$%08X", AY, DST_LONG)
#define OP_MOVE16_XXX_L_AN_P ASM("MOVE16\t$%08X,(%s)+", SRC_LONG, AY)
#define OP_MOVE16_AN_XXX_L   ASM("MOVE16\t(%s),$%08X", AY, DST_LONG)
#define OP_MOVE16_XXX_L_AN   ASM("MOVE16\t$%08X,(%s)", SRC_LONG, AY)
#define OP_MOVE16_AN_P_AN_P  ASM("MOVE16\t(%s)+,(%s)+", AY, an[SRC_WORD >> 12 & 7])
#define OP_PMMU_GENERAL      disasm_pmmu(opcode, ext_word, buf, cap, &fetch_pos_src)
#define OP_PMMU_SCCDBCC                                                                                                \
    do {                                                                                                               \
        if (!disasm_pmmu_sccdbcc(opcode, ext_word, buf, cap, &fetch_pos_src))                                          \
            goto illegal;                                                                                              \
    } while (0)
#define OP_FTRAP OP_UNDEFINED

// The disassembler has the full instruction in a buffer, so it reads the
// MOVES direction bit from there rather than through a live CPU.
#define CPU_MOVES_DIR()         (ext_word & 0x0800)
#define CPU_DECODER_NAME        cpu_disasm_n
#define CPU_DECODER_RETURN_TYPE int
#define CPU_DECODER_ARGS        uint16_t *instr, char *buf, size_t cap
#define CPU_DECODER_PROLOGUE                                                                                           \
    uint16_t opcode = instr[0];                                                                                        \
    uint16_t ext_word = instr[1];                                                                                      \
    uint16_t *fetch_pos_dst = instr;                                                                                   \
    uint16_t *fetch_pos_src = instr;                                                                                   \
    if (cap)                                                                                                           \
        buf[0] = '\0';
#define CPU_DECODER_EPILOGUE                                                                                           \
    if (0) {                                                                                                           \
    illegal:;                                                                                                          \
    }                                                                                                                  \
    if (cap && (buf[0] == '\0' || strstr(buf, "<illegal>") != NULL)) {                                                 \
        snprintf(buf, cap, "DC.W\t$%04X", (unsigned int)instr[0]);                                                     \
        return 1;                                                                                                      \
    }                                                                                                                  \
    if (fetch_pos_dst > fetch_pos_src)                                                                                 \
        return (int)MAX(fetch_pos_dst - instr, 1);                                                                     \
    else                                                                                                               \
        return (int)MAX(fetch_pos_src - instr, 1);

#include "cpu_decode.h"

// The unbounded-signature entry point: buf must hold CPU_DISASM_BUF_SIZE bytes
int cpu_disasm(uint16_t *instr, char *buf) {
    return cpu_disasm_n(instr, buf, CPU_DISASM_BUF_SIZE);
}
