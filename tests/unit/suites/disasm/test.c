// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Disassembler test - validates cpu_disasm() against a corpus of expected outputs.

#include "cpu.h"
#include "debug_data.h"
#include "debug_mac.h"
#include "harness.h"
#include "test_assert.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Forward from original monolithic test (trimmed & adapted):
// debug_mac.c's mouse trace is the host input's event type; no host input here
struct host_input;
struct event_type *host_input_trace_event(struct host_input *hi);
struct event_type *host_input_trace_event(struct host_input *hi) {
    (void)hi;
    return NULL;
}

static void trim_line_end(char *s) {
    if (!s)
        return;
    size_t len = strlen(s);
    while (len && (s[len - 1] == '\n' || s[len - 1] == '\r'))
        s[--len] = '\0';
}

static int run_all(void) {
    FILE *f = fopen("disasm.txt", "r");
    if (!f) {
        const char *force = getenv("REQUIRE_DISASM_CORPUS");
        if (force && *force) {
            fprintf(stderr, "[disasm] disasm.txt missing and REQUIRE_DISASM_CORPUS set -> failing.\n");
            return 0; // hard fail
        }
        // If the corpus file isn't present (common in lightweight dev runs),
        // treat as a skipped test rather than hard failure so the rest of the
        // unit suite can still succeed. Report and return success.
        fprintf(stderr, "[disasm] disasm.txt not present; skipping full corpus test.\n");
        return 1; // skip = success
    }
    char line[512];
    int executed = 0;
    int line_no = 0;
    while (fgets(line, sizeof line, f)) {
        ++line_no;
        trim_line_end(line);
        if (!line[0])
            continue; // skip blank
        char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            continue;

        char *endp = NULL;
        long n_words_l = strtol(p, &endp, 10);
        if (p == endp || n_words_l <= 0 || n_words_l > 16) {
            fprintf(stderr, "[disasm] bad count l%d\n", line_no);
            fclose(f);
            return 0;
        }
        int n_words = (int)n_words_l;
        p = endp;
// cpu_disasm may peek at extension words beyond what it claims to
// consume, so unclaimed slots must use the same fill as gen.c used
// when producing disasm.txt — otherwise edge-case opcodes diverge.
#define DISASM_EXT_FILL 0x4E71
        uint16_t words[16];
        for (int w = 0; w < 16; w++)
            words[w] = DISASM_EXT_FILL;
        for (int i = 0; i < n_words; i++) {
            while (*p == ' ' || *p == '\t')
                p++;
            if (!*p) {
                fprintf(stderr, "[disasm] premature EOL l%d\n", line_no);
                fclose(f);
                return 0;
            }
            char *wend = NULL;
            unsigned long wv = strtoul(p, &wend, 16);
            if (p == wend || wv > 0xFFFFUL) {
                fprintf(stderr, "[disasm] bad word l%d\n", line_no);
                fclose(f);
                return 0;
            }
            words[i] = (uint16_t)wv;
            p = wend;
        }
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p) {
            fprintf(stderr, "[disasm] missing asm l%d\n", line_no);
            fclose(f);
            return 0;
        }
        const char *expected = p;
        char got[512];
        memset(got, 0, sizeof(got));
        int used = cpu_disasm(words, got);
        if (used != n_words || strcmp(expected, got) != 0) {
            fprintf(stderr, "[disasm] mismatch l%d n=%d used=%d\n  expected: %s\n  got     : %s\n", line_no, n_words,
                    used, expected, got);
            fclose(f);
            return 0;
        }
        executed++;
    }
    fclose(f);
    fprintf(stderr, "[disasm] executed %d lines (full)\n", executed);
    // Expect the full 65536 line coverage; tolerate >= 65536 in case of header lines (not expected currently).
    if (executed < 65536) {
        fprintf(stderr, "[disasm] expected 65536 lines, saw %d\n", executed);
        return 0;
    }
    return 1;
}

TEST(disasm_all) {
    ASSERT_TRUE(run_all());
}

// Inline 68020+ full-extension-word cases. The 65536-line corpus is
// filled with 0x4E71 which has bit 8 clear (brief extension), so the
// full-extension-word code path is only exercised from this test.
//
// Each case is a fixed-length word vector + expected assembly text. The
// last "used" count is checked so we catch EA word-count bugs.
struct full_ext_case {
    const char *desc;
    uint16_t words[8];
    int n_words;
    int expected_used;
    const char *expected;
};

static const struct full_ext_case full_ext_cases[] = {
    // From note 16: MOVE.B $11004DA6(,D7.W*1),D1
    // opcode = 0x1230 (MOVE.B src=mode 6/reg 0, dst=mode 0/reg 1)
    // ext    = 0x71B0 : D7.W*1 base=A0, full, BS=1, IS=0, BD=long, iis=0
    // BD     = 0x11004DA6
    {"BS=1, BD.L, Xn (D7.W*1)",                      {0x1230, 0x71B0, 0x1100, 0x4DA6}, 4, 4, "MOVE.B\t$11004DA6(,D7.W*1),D1"  },

    // BS=0, IS=1, BD.L -> 32-bit-displacement addressing: $12345678(A0)
    // ext bits: D/A=0 Xn=0 W/L=0 scale=0 full=1 BS=0 IS=1 BDsize=3 iis=0
    //           = 0x100 | 0x40 | 0x30 = 0x0170
    {"BS=0, IS=1, BD.L (pure 32-bit disp on An)",    {0x1030, 0x0170, 0x1234, 0x5678}, 4, 4, "MOVE.B\t$12345678(A0),D0"       },

    // BS=0, IS=0, BD.W, iis=0 -> $1234(A0,D0.L*4)
    // ext bits: D/A=0 Xn=0 W/L=1 scale=2 full=1 BS=0 IS=0 BDsize=2 iis=0
    //           = 0x800 | 0x400 | 0x100 | 0x20 = 0x0D20
    {"BS=0, IS=0, BD.W, iis=0 (no memory indirect)", {0x1030, 0x0D20, 0x1234},         3, 3, "MOVE.B\t$1234(A0,D0.L*4),D0"    },

    // BS=0, IS=0, BD.L, iis=0 -> $11004DA6(A0,D7.W*1)
    // ext = 0x7130 : D7.W*1, full, BS=0, IS=0, BD=long, iis=0
    {"BS=0, IS=0, BD.L, iis=0",                      {0x1030, 0x7130, 0x1100, 0x4DA6}, 4, 4, "MOVE.B\t$11004DA6(A0,D7.W*1),D0"},

    // Pre-indexed memory indirect with word OD: ([$1234,A0,D0.W*1],$5678)
    // ext = 0x0122 : D0.W*1, full, BS=0, IS=0, BD=word, iis=2 (preindex + OD.W)
    {"preindex memory indirect, BD.W, OD.W",
     {0x1030, 0x0122, 0x1234, 0x5678},
     4,                                                                                   4,
     "MOVE.B\t([$1234,A0,D0.W*1],$5678),D0"                                                                                   },

    // Post-indexed memory indirect with long OD: ([$1234,A0],D0.W*1,$56781234)
    // ext = 0x0127 : D0.W*1, full, BS=0, IS=0, BD=word, iis=7 (postindex + OD.L)
    {"postindex memory indirect, BD.W, OD.L",
     {0x1030, 0x0127, 0x1234, 0x5678, 0x1234},
     5,                                                                                   5,
     "MOVE.B\t([$1234,A0],D0.W*1,$56781234),D0"                                                                               },

    // Memory indirect, IS=1 (no index), BD.L, null OD: ([$11004DA6,A0])
    // ext bits: D/A=0 Xn=0 W/L=0 scale=0 full=1 BS=0 IS=1 BDsize=3 iis=1
    //           = 0x100 | 0x40 | 0x30 | 0x1 = 0x0171
    {"IS=1 memory indirect, BD.L",                   {0x1030, 0x0171, 0x1100, 0x4DA6}, 4, 4, "MOVE.B\t([$11004DA6,A0]),D0"    },

    // BS=1 + IS=1 + BD.L + iis=0 -> absolute-like: $11004DA6
    // ext = 0x01F0 with BS=1 -> bit7=1: ext = 0x01F0 | 0x80 = 0x01F0 ^= hmm
    // Let me recompute: bits: d/a=0, xn=unused=0, wl=0, scale=0, full=1, bs=1, is=1, bdsize=11 (long), 0, iis=000
    // -> 0000 0001 1111 0000 = 0x01F0 with BS bit (0x80) -> 0x01F0 | 0x0080 = 0x01F0? no that's wrong
    // 0x01F0 = 0000 0001 1111 0000: bit 8=1 (full), bit 7=1 (BS), bit 6=1 (IS), bits 5-4=11 (BD.L). So that's already
    // BS=1.
    {"BS=1, IS=1, BD.L (absolute)",                  {0x1030, 0x01F0, 0x1100, 0x4DA6}, 4, 4, "MOVE.B\t$11004DA6,D0"           },

    // PC-relative full ext, mode 7 reg 3: $1234(PC,D0.W*1)
    // MOVE.B (d,PC,Xn),D0 = opcode 0x103B
    // ext = 0x0120 : D0.W*1, full, BS=0, IS=0, BD=word, iis=0
    {"PC-rel full ext, BD.W, Xn",                    {0x103B, 0x0120, 0x1234},         3, 3, "MOVE.B\t$1234(PC,D0.W*1),D0"    },

    // MOVE with full-ext source and mode-6 brief dest -- verifies that
    // SRC_EXT_WORDS() correctly advances the dst fetch past the source's
    // BD/OD words. Source = $11004DA6(A0,D7.W*1), dst = $10(A1,D2.W*1).
    // MOVE.L opcode: 00 size(10=L) dstreg dstmode srcmode srcreg
    //   = 0010 001 110 110 000 = 0x23B0
    // src ext = 0x7130 (full, BS=0, IS=0, BD=long, iis=0, D7.W*1)
    // src BD  = 0x1100 0x4DA6
    // dst ext = 0x2010 (brief, D2.W*1, disp=0x10)
    {"MOVE.L with full-ext source, brief dest",
     {0x23B0, 0x7130, 0x1100, 0x4DA6, 0x2010},
     5,                                                                                   5,
     "MOVE.L\t$11004DA6(A0,D7.W*1),$10(A1,D2.W*1)"                                                                            },

    // CHK2 and CMP2 share an opcode; extension bit 11 tells them apart (the
    // corpus fills extension words with $4E71, so it only ever shows CHK2).
    // ext = 0x4071 : D4, bit 11 clear -> CMP2; 0xC800 : A4, bit 11 set -> CHK2
    {"CMP2.B (ext bit 11 clear)",                    {0x00D0, 0x4071},                 2, 2, "CMP2.B\t(A0),D4"                },
    {"CHK2.L with an address register",              {0x04D0, 0xC800},                 2, 2, "CHK2.L\t(A0),A4"                },
};

TEST(disasm_full_ext_words) {
    int fail = 0;
    for (size_t i = 0; i < sizeof(full_ext_cases) / sizeof(full_ext_cases[0]); i++) {
        const struct full_ext_case *c = &full_ext_cases[i];
        uint16_t buf_words[16];
        for (int w = 0; w < 16; w++)
            buf_words[w] = 0;
        for (int w = 0; w < c->n_words; w++)
            buf_words[w] = c->words[w];
        char got[512];
        memset(got, 0, sizeof(got));
        int used = cpu_disasm(buf_words, got);
        if (used != c->expected_used || strcmp(got, c->expected) != 0) {
            fprintf(stderr,
                    "[disasm_full_ext] case %zu (%s) mismatch\n"
                    "  expected: used=%d %s\n"
                    "  got     : used=%d %s\n",
                    i, c->desc, c->expected_used, c->expected, used, got);
            fail = 1;
        }
    }
    ASSERT_TRUE(fail == 0);
}

// MOVEM with an empty register list prints no list, not the previous
// MOVEM's; a long base displacement of $80000000 prints as -$80000000.
TEST(movem_empty_list_and_int32_min_disp) {
    char got[512];
    uint16_t full[] = {0x48E7, 0xFFFE, 0, 0};
    cpu_disasm(full, got);
    ASSERT_TRUE(strstr(got, "D0-A6") != NULL);
    uint16_t empty[] = {0x48E7, 0x0000, 0, 0};
    cpu_disasm(empty, got);
    ASSERT_TRUE(strstr(got, "D0") == NULL);
    // MOVE.B $80000000(A0),D0 via a full extension word: BS=0 IS=1 BD.L
    uint16_t neg[] = {0x1030, 0x0170, 0x8000, 0x0000};
    cpu_disasm(neg, got);
    ASSERT_TRUE(strstr(got, "-$80000000(A0)") != NULL);
}

// 68020+, FPU and PMMU encodings the 0x4E71-filled corpus cannot reach: the
// long multiply/divide forms, FMOVECR, FPU immediates wider than a long,
// FDBcc/PDBcc targets, CAS2's address registers, FSINCOS, the dynamic FMOVEM
// list, the packed k-factor, the 68040 rounded opmodes, the FBcc predicate
// names, MC68851 register-direct PMOVE and FC immediates, unknown PMMU words.
static const struct full_ext_case cop_cases[] = {
    {"MULU.L 32",         {0x4C01, 0x0000},                  2, 2, "MULU.L\tD1,D0"                  },
    {"MULU.L 64",         {0x4C01, 0x0402},                  2, 2, "MULU.L\tD1,D2:D0"               },
    {"MULS.L 32",         {0x4C01, 0x0800},                  2, 2, "MULS.L\tD1,D0"                  },
    {"DIVU.L 32",         {0x4C41, 0x0000},                  2, 2, "DIVU.L\tD1,D0"                  },
    {"DIVUL.L",           {0x4C41, 0x0002},                  2, 2, "DIVUL.L\tD1,D2:D0"              },
    {"DIVS.L 64",         {0x4C41, 0x0C02},                  2, 2, "DIVS.L\tD1,D2:D0"               },
    {"FMOVECR",           {0xF200, 0x5C00},                  2, 2, "FMOVECR\t#$00,FP0"              },
    {"FPU class 001",     {0xF200, 0x2000},                  2, 2, "FPU\t$2000"                     },
    {"FMOVE.D #imm",      {0xF23C, 0x5400, 0x3FF0, 0, 0, 0}, 6, 6, "FMOVE.D\t#$3FF0000000000000,FP0"},
    {"FDBEQ",             {0xF248, 0x0001, 0x000C},          3, 3, "FDBEQ\tD0,*+$0010"              },
    {"CAS2.W",            {0x0CFC, 0x8080, 0x90C1},          3, 3, "CAS2.W\tD0:D1,D2:D3,(A0):(A1)"  },
    {"FSINCOS",           {0xF200, 0x0533},                  2, 2, "FSINCOS\tFP1,FP3:FP2"           },
    {"FMOVEM dynamic",    {0xF227, 0xE800},                  2, 2, "FMOVEM.X\tD0,-(A7)"             },
    {"FMOVE.P static k",  {0xF210, 0x6C03},                  2, 2, "FMOVE.P\tFP0,(A0){#3}"          },
    {"FMOVE.P dynamic k", {0xF210, 0x7C10},                  2, 2, "FMOVE.P\tFP0,(A0){D1}"          },
    {"FSMOVE",            {0xF200, 0x0440},                  2, 2, "FSMOVE\tFP1,FP0"                },
    {"PMOVE D0,TC (851)", {0xF000, 0x4000},                  2, 2, "PMOVE\tD0,TC"                   },
    {"PFLUSH #9 (851)",   {0xF000, 0x3099},                  2, 2, "PFLUSH\t#9,#4"                  },
    {"unknown PMMU",      {0xF000, 0xE000},                  2, 2, "PMMU"                           },
};

TEST(disasm_coprocessor_and_long_forms) {
    int fail = 0;
    for (size_t i = 0; i < sizeof(cop_cases) / sizeof(cop_cases[0]); i++) {
        const struct full_ext_case *c = &cop_cases[i];
        uint16_t w[16] = {0};
        for (int k = 0; k < c->n_words; k++)
            w[k] = c->words[k];
        char got[512] = {0};
        int used = cpu_disasm(w, got);
        if (used != c->expected_used || strcmp(got, c->expected) != 0) {
            fprintf(stderr, "[disasm_cop] %s: expected used=%d '%s', got used=%d '%s'\n", c->desc, c->expected_used,
                    c->expected, used, got);
            fail = 1;
        }
    }
    // FBcc predicate $1E is SNE
    uint16_t fb[16] = {0xF29E, 0x0010};
    char got[512] = {0};
    cpu_disasm(fb, got);
    ASSERT_TRUE(strstr(got, "FBSNE") != NULL && strstr(got, "SNEQ") == NULL);
    ASSERT_TRUE(fail == 0);
}

// Every opcode, with eight extension-word patterns (all zeros, all ones and
// six seeded random runs), fits the buffers the emulator and the disasm tool
// split its text into: the mnemonic (before the tab) under 48 -- the longest
// is a 32-character trap name -- and the whole line under 256.  The fuzz
// harness that measured those bounds, kept as a test.
TEST(every_opcode_fits_its_buffers) {
    char text[4096];
    uint16_t w[16];
    size_t max_pre = 0, max_len = 0;
    srand(1);
    for (int trial = 0; trial < 8; trial++) {
        for (unsigned op = 0; op < 65536; op++) {
            w[0] = (uint16_t)op;
            for (int k = 1; k < 16; k++)
                w[k] = trial == 0 ? 0 : trial == 1 ? 0xFFFF : (uint16_t)rand();
            text[0] = '\0';
            cpu_disasm(w, text);
            size_t len = strlen(text);
            const char *tab = strchr(text, '\t');
            size_t pre = tab ? (size_t)(tab - text) : len;
            if (pre > max_pre)
                max_pre = pre;
            if (len > max_len)
                max_len = len;
        }
    }
    printf("  longest mnemonic %zu, longest line %zu\n", max_pre, max_len);
    ASSERT_TRUE(max_pre < 48);
    ASSERT_TRUE(max_len < 256);
}

// The A-trap table is binary-searched, so it must stay strictly ascending.
TEST(atrap_table_sorted) {
    for (size_t i = 1; i < macos_atraps_count; i++)
        ASSERT_TRUE(macos_atraps[i - 1].trap < macos_atraps[i].trap);
    char buf[8];
    ASSERT_TRUE(strcmp(debug_mac_atrap_name(0xA9A0, buf, sizeof(buf)), "_GetResource") == 0);
    ASSERT_TRUE(strcmp(debug_mac_atrap_name(0xA42E, buf, sizeof(buf)), "_BlockMove") == 0);
    // Unknown traps are formatted into the caller's buffer, not shared state.
    char a[8], b[8];
    const char *na = debug_mac_atrap_name(0xABC3, a, sizeof(a));
    const char *nb = debug_mac_atrap_name(0xABC5, b, sizeof(b));
    ASSERT_TRUE(strcmp(na, "_ABC3") == 0);
    ASSERT_TRUE(strcmp(nb, "_ABC5") == 0);
}

// Every global is found by name; a duplicated name resolves to its first entry.
TEST(mac_global_lookup) {
    for (size_t i = 0; i < mac_global_vars_count; i++) {
        const mac_global_info_t *g = mac_global_find(mac_global_vars[i].name);
        ASSERT_TRUE(g != NULL);
        ASSERT_TRUE(strcmp(g->name, mac_global_vars[i].name) == 0);
        ASSERT_TRUE(g <= &mac_global_vars[i]);
    }
    const mac_global_info_t *t = mac_global_find("TimeSCSIDB");
    ASSERT_TRUE(t && t->address == 0x0B24);
    ASSERT_TRUE(mac_global_find("NoSuchGlobal") == NULL);
    ASSERT_TRUE(mac_global_find(NULL) == NULL);
    ASSERT_TRUE(debug_mac_lookup_global_address("Ticks") == 0x016A);
}

int main(void) {
    // Initialize test harness (creates CPU and memory for us)
    test_context_t *ctx = test_harness_init();
    if (!ctx) {
        fprintf(stderr, "Failed to initialize test harness\n");
        return 1;
    }

    RUN(disasm_all);
    RUN(disasm_full_ext_words);
    RUN(movem_empty_list_and_int32_min_disp);
    RUN(disasm_coprocessor_and_long_forms);
    RUN(every_opcode_fits_its_buffers);
    RUN(atrap_table_sorted);
    RUN(mac_global_lookup);

    test_harness_destroy(ctx);
    return 0;
}
