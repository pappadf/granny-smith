// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// test.c — the PowerPC translation tier one instruction at a time
// (ppc_jit.c, through its unit-suite seam in ppc_jit.h).
//
// A sweep over every primary and extended opcode, the other fields
// pseudo-random (the same every run), finds the words the translator takes
// on each model: each is translated as a block of its own -- the word, then
// `sc`, which the tier never translates, so the block ends after it -- and
//   - everywhere, the module is validated: its sections, the control
//     structure of every function, each branch's label depth, the local,
//     function, type and table indices (an emitter that miscounts depths
//     produces a module the engine refuses only at run time);
//   - where generated code runs (the wasm build, under node), the block runs
//     from a set of random states, and the state it leaves is compared with
//     the interpreter's after the same one instruction: registers, FPRs and
//     FPSCR, the machine state, the reservation, and the bytes of a data
//     window the loads and stores reach.  A run that leaves at the word
//     without executing it (a deopt) is counted, not compared.

#include "ppc_internal.h"

#include "harness.h"
#include "memory.h"
#include "ppc_jit.h"
#include "predecode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_ASSERT_COUNTING
#include "test_assert.h"

#define CODE       0x00010000u // the page the words are translated at
#define WIN        0x00100000u // the data window the accesses reach
#define WIN_SZ     0x00020000u
#define SC         0x44000002u // sc: never translated, so a block stops before it
#define PAGE_WORDS (MEM_PAGE_SIZE / 4)

static ppc_t *P;

// === A deterministic generator (xorshift32) ===

static uint32_t g_rng = 0x2545F491u;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

// === Module validation ===

// The cursor over a module being read; `bad` names the first fault.
typedef struct {
    const uint8_t *b;
    uint32_t n, at;
    const char *bad;
} rd_t;

static uint8_t rd_u8(rd_t *r) {
    if (r->at >= r->n) {
        r->bad = r->bad ? r->bad : "read past the end";
        return 0;
    }
    return r->b[r->at++];
}
static uint32_t rd_uleb(rd_t *r) {
    uint32_t v = 0;
    for (int sh = 0; sh < 35; sh += 7) {
        uint8_t x = rd_u8(r);
        v |= (uint32_t)(x & 0x7F) << sh;
        if (!(x & 0x80))
            return v;
    }
    r->bad = r->bad ? r->bad : "overlong LEB128";
    return v;
}
static void rd_sleb(rd_t *r, int bits) {
    for (int sh = 0; sh < bits + 7; sh += 7)
        if (!(rd_u8(r) & 0x80))
            return;
    r->bad = r->bad ? r->bad : "overlong signed LEB128";
}

#define MAX_TYPES 8
#define MAX_FUNCS 16

// One function body: every opcode the emitter writes, with its immediates;
// labels balanced and every branch's depth inside them; locals, called
// functions and the indirect call's type and table in range.
static void check_body(rd_t *r, uint32_t end, uint32_t nlocals_params, uint32_t nfuncs, uint32_t ntypes) {
    uint32_t groups = rd_uleb(r);
    uint32_t locals = nlocals_params;
    for (uint32_t g = 0; g < groups && !r->bad; g++) {
        locals += rd_uleb(r);
        uint8_t t = rd_u8(r);
        if (t != 0x7F && t != 0x7E && t != 0x7C && t != 0x7D)
            r->bad = "bad local type";
    }
    uint32_t depth = 1; // the function's own label
    while (!r->bad && r->at < end) {
        uint8_t o = rd_u8(r);
        switch (o) {
        case 0x02: // block
        case 0x03: // loop
        case 0x04: { // if
            uint8_t bt = rd_u8(r);
            if (bt != 0x40 && bt != 0x7F && bt != 0x7E && bt != 0x7C)
                r->bad = "bad block type";
            depth++;
            break;
        }
        case 0x05: // else
            break;
        case 0x0B: // end
            if (depth == 0)
                r->bad = "end with no open label";
            depth--;
            break;
        case 0x0C: // br
        case 0x0D: // br_if
            if (rd_uleb(r) >= depth)
                r->bad = "branch depth outside the open labels";
            break;
        case 0x0E: { // br_table
            uint32_t n = rd_uleb(r);
            for (uint32_t i = 0; i <= n && !r->bad; i++)
                if (rd_uleb(r) >= depth)
                    r->bad = "br_table depth outside the open labels";
            break;
        }
        case 0x0F: // return
        case 0x1A: // drop
        case 0x1B: // select
            break;
        case 0x10: // call
            if (rd_uleb(r) >= nfuncs)
                r->bad = "call to no function";
            break;
        case 0x13: // return_call_indirect
            if (rd_uleb(r) >= ntypes)
                r->bad = "indirect call through no type";
            if (rd_uleb(r) != 0)
                r->bad = "indirect call through no table";
            break;
        case 0x20: // local.get
        case 0x21: // local.set
        case 0x22: // local.tee
            if (rd_uleb(r) >= locals)
                r->bad = "local index out of range";
            break;
        case 0x41: // i32.const
            rd_sleb(r, 32);
            break;
        case 0x42: // i64.const
            rd_sleb(r, 64);
            break;
        case 0x44: // f64.const
            for (int i = 0; i < 8; i++)
                rd_u8(r);
            break;
        default:
            if (o >= 0x28 && o <= 0x3E) { // loads and stores: align, offset
                rd_uleb(r);
                rd_uleb(r);
            } else if (o >= 0x45 && o <= 0xC4) {
                // the numeric instructions: no immediates
            } else {
                r->bad = "an opcode the emitter does not write";
            }
            break;
        }
    }
    if (!r->bad && depth != 0)
        r->bad = "a function's labels left open";
    if (!r->bad && r->at != end)
        r->bad = "a body ran past its size";
}

// The whole module: the header, then the sections in order, each read to
// exactly its size; the type, import, function, export and code sections
// as the translator writes them.
static const char *check_module(const uint8_t *b, uint32_t n) {
    static const uint8_t hdr[8] = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
    if (n < 8 || memcmp(b, hdr, 8) != 0)
        return "bad header";
    rd_t r = {b, n, 8, NULL};
    uint32_t nparams[MAX_TYPES] = {0}, ntypes = 0, nimp_funcs = 0, nfuncs = 0;
    uint32_t ftype[MAX_FUNCS] = {0};
    bool code = false;
    while (r.at < n && !r.bad) {
        uint8_t id = rd_u8(&r);
        uint32_t size = rd_uleb(&r);
        uint32_t end = r.at + size;
        if (end > n)
            return "a section runs past the module";
        switch (id) {
        case 1: // types: func (params) -> (results)
            ntypes = rd_uleb(&r);
            for (uint32_t t = 0; t < ntypes && !r.bad; t++) {
                if (rd_u8(&r) != 0x60)
                    r.bad = "a type that is not a function";
                uint32_t np = rd_uleb(&r);
                if (t < MAX_TYPES)
                    nparams[t] = np;
                for (uint32_t i = 0; i < np; i++)
                    rd_u8(&r);
                uint32_t nr = rd_uleb(&r);
                for (uint32_t i = 0; i < nr; i++)
                    rd_u8(&r);
            }
            break;
        case 2: { // imports
            uint32_t ni = rd_uleb(&r);
            for (uint32_t i = 0; i < ni && !r.bad; i++) {
                for (int s = 0; s < 2; s++) {
                    uint32_t len = rd_uleb(&r);
                    r.at += len;
                }
                uint8_t kind = rd_u8(&r);
                if (kind == 0x00) { // a function: its type
                    if (rd_uleb(&r) >= ntypes)
                        r.bad = "an import of no type";
                    if (nimp_funcs < MAX_FUNCS)
                        ftype[nimp_funcs] = 1; // the helpers' type
                    nimp_funcs++;
                } else if (kind == 0x02) { // the memory: limits
                    uint8_t fl = rd_u8(&r);
                    rd_uleb(&r);
                    if (fl & 1)
                        rd_uleb(&r);
                } else if (kind == 0x01) { // the table: reftype, limits
                    rd_u8(&r);
                    uint8_t fl = rd_u8(&r);
                    rd_uleb(&r);
                    if (fl & 1)
                        rd_uleb(&r);
                } else {
                    r.bad = "an import of an unexpected kind";
                }
            }
            break;
        }
        case 3: { // functions: their types
            uint32_t nf = rd_uleb(&r);
            for (uint32_t i = 0; i < nf && !r.bad; i++) {
                uint32_t t = rd_uleb(&r);
                if (t >= ntypes)
                    r.bad = "a function of no type";
                if (nimp_funcs + i < MAX_FUNCS)
                    ftype[nimp_funcs + i] = t;
            }
            nfuncs = nimp_funcs + nf;
            break;
        }
        case 10: { // code
            code = true;
            uint32_t nb = rd_uleb(&r);
            if (nb != nfuncs - nimp_funcs)
                r.bad = "the code section's count differs from the functions'";
            for (uint32_t i = 0; i < nb && !r.bad; i++) {
                uint32_t bsize = rd_uleb(&r);
                uint32_t bend = r.at + bsize;
                if (bend > end) {
                    r.bad = "a body runs past its section";
                    break;
                }
                uint32_t fi = nimp_funcs + i;
                uint32_t t = fi < MAX_FUNCS ? ftype[fi] : 0;
                check_body(&r, bend, t < MAX_TYPES ? nparams[t] : 0, nfuncs, ntypes);
            }
            break;
        }
        default: // exports, names: skipped by their size
            break;
        }
        if (r.bad)
            break;
        if (r.at > end)
            return "a section read past its size";
        r.at = end;
    }
    if (r.bad)
        return r.bad;
    return code ? NULL : "no code section";
}

// The validator itself: a minimal module passes, and each fault the
// translator could make is caught -- a branch past the open labels, a label
// left open, a local out of range, a body that overruns its section.
static void test_validator(void) {
    // header, type 0: () -> i32, function 0 of type 0, its body
    uint8_t m[] = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60, 0x00, 0x01,
                   0x7F, 0x03, 0x02, 0x01, 0x00, 0x0A, 0x06, 0x01, 0x04, 0x00, 0x41, 0x00, 0x0B};
    const uint32_t body = sizeof m - 3; // the body's three code bytes
    CHECK(check_module(m, sizeof m) == NULL);
    uint8_t bad[sizeof m];
    memcpy(bad, m, sizeof m);
    bad[body] = 0x0C, bad[body + 1] = 0x01; // br 1: past the function's own label
    CHECK(check_module(bad, sizeof bad) != NULL);
    memcpy(bad, m, sizeof m);
    bad[body] = 0x02, bad[body + 1] = 0x40; // block with no end
    CHECK(check_module(bad, sizeof bad) != NULL);
    memcpy(bad, m, sizeof m);
    bad[body] = 0x20, bad[body + 1] = 0x00; // local.get 0 with no local
    CHECK(check_module(bad, sizeof bad) != NULL);
    memcpy(bad, m, sizeof m);
    bad[body - 2] = 0x05; // the body's size past its section
    CHECK(check_module(bad, sizeof bad) != NULL);
}

// === The words the translator takes ===

// One translatable word per model, as the sweep found it
#define MAX_WORDS 16384
static uint32_t g_words[MAX_WORDS];
static uint32_t g_nwords;

static uint32_t g_page[PAGE_WORDS];
static uint8_t g_lead[PAGE_WORDS];

// Translate `iw` alone at CODE (then sc); the module's validation verdict in
// *why (NULL: valid).  The number of blocks: 0 when the word is not taken.
static uint32_t translate_one(uint32_t iw, const char **why) {
    g_page[0] = iw;
    const uint8_t *m;
    uint32_t len;
    uint32_t nb = ppc_jit_test_translate(P, CODE, g_page, g_lead, &m, &len);
    *why = nb ? check_module(m, len) : NULL;
    return nb;
}

// Reset into `model`: EP clear (vectors low), translation off, FP on.
static void fresh(int model) {
    P->wire.cpu_model = model;
    ppc_reset(P);
    P->msr = PPC_MSR_ME | PPC_MSR_FP;
    ppc_update_active_maps(P);
}

// The sweep: every primary opcode, and every extended opcode of 19, 31, 59
// and 63, with pseudo-random other fields.  Every module the translator
// produces must validate; the words it takes are kept for the run below.
static void sweep(int model, const char *name) {
    fresh(model);
    g_nwords = 0;
    uint32_t tried = 0, taken = 0, invalid = 0;
    for (uint32_t op = 0; op < 64; op++) {
        bool ext = op == 19 || op == 31 || op == 59 || op == 63;
        uint32_t nxo = ext ? 1024 : 1;
        uint32_t per = ext ? 6 : 192;
        for (uint32_t xo = 0; xo < nxo; xo++)
            for (uint32_t k = 0; k < per; k++) {
                uint32_t iw = op << 26 | (rnd() & 0x03FFFFFFu);
                if (ext)
                    iw = (iw & ~(0x3FFu << 1)) | xo << 1;
                if (iw == SC)
                    continue;
                tried++;
                const char *why;
                if (!translate_one(iw, &why))
                    continue;
                taken++;
                if (why) {
                    if (invalid++ < 8)
                        printf("FAIL %s: the module for %08X is invalid: %s\n", name, iw, why);
                    continue;
                }
                if (g_nwords < MAX_WORDS)
                    g_words[g_nwords++] = iw;
            }
    }
    printf("%s: %u words tried, %u translated, %u invalid modules\n", name, tried, taken, invalid);
    CHECK(taken > 1000u);
    CHECK_EQ(invalid, 0);
}

// === The differential (where generated code runs) ===

// What one instruction leaves: the processor state and the data window.
typedef struct {
    ppc_t st; // (the processor-state prefix only)
    uint8_t win[WIN_SZ];
} snap_t;
static snap_t g_ref, g_jit;
// The window's bytes in and out, a word at a time
static void win_put(const uint8_t *src) {
    for (uint32_t i = 0; i < WIN_SZ; i += 4)
        memory_write_uint32(WIN + i, (uint32_t)src[i] << 24 | (uint32_t)src[i + 1] << 16 | (uint32_t)src[i + 2] << 8 |
                                         src[i + 3]);
}
static void win_get(uint8_t *dst) {
    for (uint32_t i = 0; i < WIN_SZ; i += 4) {
        uint32_t v = memory_read_uint32(WIN + i);
        dst[i] = (uint8_t)(v >> 24), dst[i + 1] = (uint8_t)(v >> 16), dst[i + 2] = (uint8_t)(v >> 8),
        dst[i + 3] = (uint8_t)v;
    }
}
static ppc_t g_in; // (the state before, for a failure's report)
static uint8_t g_win0[WIN_SZ];

// A random value with the edges well represented
static uint32_t rv32(void) {
    static const uint32_t edge[] = {0, 1, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 0x8000u, 0xFFFFu, 0x10000u};
    uint32_t c = rnd() & 7;
    return c < 2 ? edge[rnd() & 7] : rnd();
}
static uint64_t rv_double(void) {
    static const uint64_t edge[] = {
        0,
        0x8000000000000000ull, // -0
        0x3FF0000000000000ull, // 1
        0x7FF0000000000000ull, // inf
        0xFFF0000000000000ull, // -inf
        0x7FF8000000000000ull, // QNaN
        0x7FF0000000000001ull, // SNaN
        0x0000000000000001ull, // the smallest denormal
        0x41DFFFFFFFC00000ull, // 2^31 - 1
        0xC1E0000000000000ull, // -2^31
    };
    uint32_t c = rnd() & 7;
    if (c < 3)
        return edge[rnd() % (sizeof edge / sizeof edge[0])];
    if (c < 6) { // a modest normal number, so arithmetic lands in range
        uint64_t sign = (uint64_t)(rnd() & 1) << 63;
        uint64_t exp = (uint64_t)(1023 - 40 + (rnd() % 80)) << 52;
        return sign | exp | (((uint64_t)rnd() << 20 ^ rnd()) & 0x000FFFFFFFFFFFFFull);
    }
    return (uint64_t)rnd() << 32 | rnd();
}

// A state for `iw`: random registers, CR, XER, LR, CTR, FPRs and FPSCR, and
// base registers that put a load's or store's EA in the data window.
static void make_state(uint32_t iw) {
    for (int r = 0; r < 32; r++)
        P->gpr[r] = rv32();
    for (int r = 0; r < 32; r++)
        P->fpr[r] = rv_double();
    P->cr = rnd();
    P->xer = rnd() & (PPC_XER_SO | PPC_XER_OV | PPC_XER_CA | PPC_XER_BYTES);
    P->lr = rv32();
    P->ctr = rv32();
    // Rounding mode, sticky bits and, now and then, an enable bit
    P->fpscr = ppc_fpscr_derive(rnd() & ((rnd() & 3) ? 0x9FF80003u : 0x9FF800FBu));
    P->reserve = rnd() & 1;
    P->reserve_addr = WIN;
    uint32_t op = iw >> 26, ra = (iw >> 16) & 31u, rb = (iw >> 11) & 31u;
    if (op >= 32 && op <= 55 && ra) // D-form: EA = (rA) + d, in the window (a multiple's 128 bytes too)
        P->gpr[ra] = WIN + 0x800u - (uint32_t)(int32_t)(int16_t)iw;
    if (op == 31) { // X-form: (rA|0) + (rB)
        if (ra)
            P->gpr[ra] = WIN + 0x400u;
        if (rb && rb != ra)
            P->gpr[rb] = rnd() & ((rnd() & 3) ? 0x3FCu : 0x3FFu);
    }
}

// The fields a translation and the interpreter must leave alike
static void compare(uint32_t iw, int model) {
    const ppc_t *a = &g_ref.st, *b = &g_jit.st;
    static uint32_t shown;
    char what[64] = "";
#define DIFF(field)                                                                                                    \
    if (!what[0] && memcmp(&a->field, &b->field, sizeof a->field) != 0)                                                \
        snprintf(what, sizeof what, "%s", #field);
    DIFF(gpr);
    DIFF(pc);
    DIFF(cr);
    DIFF(xer);
    DIFF(lr);
    DIFF(ctr);
    DIFF(fpr);
    DIFF(fpscr);
    DIFF(msr);
    DIFF(srr0);
    DIFF(srr1);
    DIFF(dar);
    DIFF(dsisr);
    DIFF(reserve);
#undef DIFF
    if (!what[0] && memcmp(g_ref.win, g_jit.win, WIN_SZ) != 0)
        snprintf(what, sizeof what, "the data window");
    checks++;
    if (what[0]) {
        failures++;
        if (shown++ < 24) {
            printf(
                "FAIL model %d: %08X: the translation's %s differs from the interpreter's (the word at the pc: %08X)\n",
                model, iw, what, memory_read_uint32(CODE));
            for (int r = 0; r < 32; r++)
                if (a->gpr[r] != b->gpr[r])
                    printf("    r%d: before %08X, interpreter %08X, translation %08X\n", r, g_in.gpr[r], a->gpr[r],
                           b->gpr[r]);
            for (int r = 0; r < 32; r++)
                if (a->fpr[r] != b->fpr[r])
                    printf("    f%d: interpreter %016llX, translation %016llX\n", r, (unsigned long long)a->fpr[r],
                           (unsigned long long)b->fpr[r]);
            printf("    rA (r%u) before %08X, rB before %08X\n", (iw >> 16) & 31u, g_in.gpr[(iw >> 16) & 31u],
                   g_in.gpr[(iw >> 11) & 31u]);
            printf("    pc %08X/%08X cr %08X/%08X xer %08X/%08X fpscr %08X/%08X msr %08X/%08X\n", a->pc, b->pc, a->cr,
                   b->cr, a->xer, b->xer, a->fpscr, b->fpscr, a->msr, b->msr);
        }
    }
}

// Run every kept word from `states` random states on both tiers.  False
// when this build runs no generated code (native): nothing is compared.
static bool differential(int model, const char *name, uint32_t states) {
    uint32_t ran = 0, deopts = 0, refused = 0;
    for (uint32_t w = 0; w < g_nwords; w++) {
        uint32_t iw = g_words[w];
        const char *why;
        fresh(model);
        if (!translate_one(iw, &why) || why)
            continue;
        uint16_t blk = ppc_jit_test_block(0);
        memory_write_uint32(CODE, iw);
        memory_write_uint32(CODE + 4, SC);
        for (uint32_t s = 0; s < states; s++) {
            uint32_t seed = g_rng;
            // The interpreter: exactly one instruction
            fresh(model);
            make_state(iw);
            win_put(g_win0);
            P->pc = CODE;
            memcpy(&g_in, P, offsetof(ppc_t, wire));
            CHECK(memory_read_uint32(CODE) == iw);
            uint32_t budget = 1;
            ppc_run(P, &budget);
            memcpy(&g_ref.st, P, offsetof(ppc_t, wire));
            win_get(g_ref.win);
            // The translation, from the same state
            g_rng = seed;
            fresh(model);
            make_state(iw);
            win_put(g_win0);
            P->pc = CODE;
            int exit = 0;
            int32_t left = ppc_jit_test_run(P, blk, 16, 16, &exit);
            if (left < 0) {
                if (refused++ == 0 && ran == 0)
                    return false; // no generated code runs in this build
                continue;
            }
            if (exit == PPC_JIT_EXIT_DEOPT || P->pc == CODE) {
                deopts++; // left at the word: the predecoded loop runs it
                continue;
            }
            memcpy(&g_jit.st, P, offsetof(ppc_t, wire));
            win_get(g_jit.win);
            ran++;
            compare(iw, model);
        }
    }
    printf("%s: %u runs compared, %u left at the word, %u refused\n", name, ran, deopts, refused);
    CHECK_EQ(refused, 0);
    CHECK(ran > 1000u);
    return true;
}

int main(void) {
    // 8 MB of RAM at 0 (the words at CODE, the data window at WIN)
    test_context_t *ctx = calloc(1, sizeof(test_context_t));
    ctx->memory = memory_map_init(NULL, 32, 0x800000, 0x20000, MEMORY_BUS_ERR_NONE, NULL);
    if (!ctx->memory) {
        printf("FAIL: memory_map_init\n");
        return 1;
    }
    memory_map_power_on(ctx->memory);
    memory_populate_pages(ctx->memory, 0x40800000u, 0x40820000u); // the RAM's claim (and a ROM, unused)
    test_set_active_context(ctx);
    predecode_set_enabled(false); // the reference is the switch interpreter
    P = ppc_init(NULL, CPU_MODEL_PPC601);
    if (!P) {
        printf("FAIL: ppc_init\n");
        return 1;
    }
    for (uint32_t i = 0; i < PAGE_WORDS; i++)
        g_page[i] = SC;
    g_lead[0] = 1;
    for (uint32_t i = 0; i < WIN_SZ; i++)
        g_win0[i] = (uint8_t)rnd();

    static const struct {
        int model;
        const char *name;
    } models[] = {
        {CPU_MODEL_PPC601, "601"},
        {CPU_MODEL_PPC604, "604"},
        {CPU_MODEL_PPC750, "750"},
    };
    test_validator();
    bool runs = true;
    for (unsigned m = 0; m < sizeof models / sizeof models[0]; m++) {
        sweep(models[m].model, models[m].name);
        if (runs)
            runs = differential(models[m].model, models[m].name, 4);
    }
    if (!runs)
        printf("ppc_jit: this build runs no generated code: modules validated only (the wasm32 run executes them)\n");
    ppc_delete(P);
    return CHECK_SUMMARY("ppc_jit");
}
