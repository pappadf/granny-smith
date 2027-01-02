// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc_jit_diag.c
// The PowerPC translation tier's diagnostics and its `jit` node: what a
// person turns on to see inside the tier (jit.trace; docs/internals/core/
// cpu/ppc/ppc_jit.md, "The jit node"), apart from the tier that ships.
// The tier's hot paths -- the dispatcher, the FP helper and the coherence
// hook -- test the one flag (jit.trace nonzero) and call in here; the
// tables and dumps below are all that use them:
//   2, 3     the exits of translated runs, by pc and kind, and their dump
//   1        every entry and exit, printed
//   8, 9     every block invalidation / every code-page write, printed
//   11-13    who writes translated pages: the tables, their dump, snapshots
//   14, 15   the FP helper's calls by opcode, and their dump
//   17, 18   the inline FP arithmetic checked against the C kernel, totals
// (4-7 and 10 are the translator's and the store helper's own prints, beside
// the code they describe in ppc_jit.c.)

#include "common.h"
#include "ppc_jit_internal.h"

#include "ppc_disasm.h"
#include "ppc_softfp.h"

#include "memory.h"
#include "object.h"
#include "object_order.h"
#include "scheduler.h"
#include "value.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// === Exits (jit.trace = 1, 2, 3) =============================================

// jit.trace = 2: a histogram of the pcs translations leave at (jit.trace = 3
// prints it and clears it), to see why translated runs end
#define JIT_XH_SIZE 4096
static ppc_t *s_last_p;
static uint64_t s_xh_tail, s_xh_budget_sum, s_xh_calls;
static uint64_t s_xh_kind[5]; // exits: deopt, same chunk, other chunk, other region, other // exits with < 32 slots
                              // left; entry budgets
static struct {
    uint32_t pc, n, deopt, ea;
} s_xh[JIT_XH_SIZE];
static void exit_hist_add(uint32_t pc, bool deopt, uint32_t ea) {
    uint32_t h = (pc * 2654435761u) >> 20;
    for (uint32_t j = 0; j < JIT_XH_SIZE; j++, h = (h + 1) & (JIT_XH_SIZE - 1)) {
        if (s_xh[h].n && s_xh[h].pc != pc)
            continue;
        s_xh[h].pc = pc;
        s_xh[h].n++;
        s_xh[h].deopt += deopt;
        s_xh[h].ea = ea;
        return;
    }
}
// The EA of a D-form access at p->pc (the deopt histogram)
static uint32_t deopt_ea(ppc_t *p) {
    jit_region_t *R = jit_region_find(jit_region_key(p->pc, p->msr)); // (a diagnostic creates no region)
    jit_slot_t *s = R ? R->slot[(p->pc >> MEM_PAGE_SHIFT) & (JIT_REGION_PAGES - 1)] : NULL;
    if (!s)
        return 0;
    uint32_t w = s->words[(p->pc & MEM_PAGE_MASK) >> 2], op = w >> 26, ra = (w >> 16) & 31u;
    if (op >= 32 && op <= 55) // the D-forms: integer, lmw/stmw, FP
        return (ra ? p->gpr[ra] : 0) + (uint32_t)(int32_t)(int16_t)w;
    return 0;
}
static void exit_kind(ppc_t *p, jit_region_t *R, jit_chunk_t *ch) {
    if (g_ppc_jit_exit == PPC_JIT_EXIT_DEOPT) {
        s_xh_kind[0]++;
        return;
    }
    jit_region_t *T = jit_region_find(jit_region_key(p->pc, p->msr));
    jit_slot_t *s = T ? T->slot[(p->pc >> MEM_PAGE_SHIFT) & (JIT_REGION_PAGES - 1)] : NULL;
    uint8_t o = s ? s->owner[(p->pc & MEM_PAGE_MASK) >> 2] : NONE8;
    if (!s || o == NONE8)
        s_xh_kind[4]++;
    else if (T != R)
        s_xh_kind[3]++;
    else
        s_xh_kind[&T->chunk[o] == ch ? 1 : 2]++;
}
static int exit_hist_cmp(const void *a, const void *b) {
    uint32_t x = ((const uint32_t *)a)[1], y = ((const uint32_t *)b)[1];
    return x < y ? 1 : x > y ? -1 : 0;
}
static void exit_hist_dump(ppc_t *p) {
    qsort(s_xh, JIT_XH_SIZE, sizeof s_xh[0], exit_hist_cmp);
    uint64_t tot = 0;
    for (uint32_t j = 0; j < JIT_XH_SIZE; j++)
        tot += s_xh[j].n;
    printf("jit exits: %llu, %llu with < 32 slots left, mean entry budget %.0f\n", (unsigned long long)tot,
           (unsigned long long)s_xh_tail, s_xh_calls ? (double)s_xh_budget_sum / s_xh_calls : 0.0);
    printf("  kinds: deopt %llu, same chunk %llu, other chunk %llu, other region %llu, no block %llu\n",
           (unsigned long long)s_xh_kind[0], (unsigned long long)s_xh_kind[1], (unsigned long long)s_xh_kind[2],
           (unsigned long long)s_xh_kind[3], (unsigned long long)s_xh_kind[4]);
    memset(s_xh_kind, 0, sizeof s_xh_kind);
    s_xh_tail = s_xh_budget_sum = s_xh_calls = 0;
    uint32_t msr = p->msr;
    for (uint32_t j = 0; j < 40 && s_xh[j].n; j++) {
        uint32_t pc = s_xh[j].pc;
        jit_region_t *R = jit_region_find(jit_region_key(pc, msr)); // (a diagnostic creates no region)
        jit_slot_t *s = R ? R->slot[(pc >> MEM_PAGE_SHIFT) & (JIT_REGION_PAGES - 1)] : NULL;
        const char *why = "no member";
        uint32_t w = 0;
        if (s) {
            uint32_t i = (pc & MEM_PAGE_MASK) >> 2;
            jit_chunk_t *ch;
            uint16_t b;
            w = s->words[i];
            pd_entry_t e;
            uint16_t id = jit_classify_word(w, pc, s->lpage, !ppc_is_604(p), &e);
            why = s->volatile_                                                                          ? "volatile"
                  : jit_region_entry(R, s, (pc >> MEM_PAGE_SHIFT) & (JIT_REGION_PAGES - 1), i, &ch, &b) ? "block"
                  : !jit_translatable(id, w, pc)                                                        ? "untranslated"
                                                                                                        : "no block";
        }
        printf("  %08x %9u (%5.1f%%) deopt=%u %-12s %08x", pc, s_xh[j].n, 100.0 * s_xh[j].n / (tot ? tot : 1),
               s_xh[j].deopt, why, w);
        if (s_xh[j].deopt) {
            uint32_t ea = s_xh[j].ea;
            uintptr_t re = g_active_read[(ea & g_address_mask) >> MEM_PAGE_SHIFT];
            printf(" ea=%08x r=%lx w=%lx%s", ea, (unsigned long)re,
                   (unsigned long)g_active_write[(ea & g_address_mask) >> MEM_PAGE_SHIFT],
                   MEM_ENTRY_IS_RAM(re) && memory_host_is_code(MEM_ENTRY_HOST(re, ea & g_address_mask)) ? " code page"
                                                                                                        : "");
        }
        printf("\n");
    }
    // The untranslated instructions translations stopped at, by opcode
    // (primary << 10 | extended for 19/31/59/63): what to translate next
    static struct {
        uint32_t key, n, word;
    } agg[256];
    uint32_t na = 0;
    for (uint32_t j = 0; j < JIT_XH_SIZE; j++) {
        if (!s_xh[j].n || s_xh[j].deopt)
            continue;
        uint32_t pc = s_xh[j].pc;
        jit_slot_t *s = NULL; // (whichever fetch mode has the page)
        for (uint32_t m = 0; m < 4 && !s; m++) {
            jit_region_t *R = jit_region_find((pc & ~(uint32_t)((1u << JIT_REGION_SHIFT) - 1)) | m);
            s = R ? R->slot[(pc >> MEM_PAGE_SHIFT) & (JIT_REGION_PAGES - 1)] : NULL;
        }
        if (!s)
            continue;
        uint32_t i = (pc & MEM_PAGE_MASK) >> 2, w = LOAD_BE32(s->host + 4 * i);
        if (jit_translatable(s->ids[i], w, pc) && !s->unstable[i])
            continue;
        uint32_t op = w >> 26, k = op << 10;
        if (op == 19 || op == 31 || op == 59 || op == 63)
            k |= (w >> 1) & 0x3FFu;
        uint32_t a = 0;
        while (a < na && agg[a].key != k)
            a++;
        if (a == na) {
            if (na == 256)
                continue;
            agg[na++] = (typeof(agg[0])){k, 0, w};
        }
        agg[a].n += s_xh[j].n;
    }
    for (uint32_t a = 0; a < na; a++)
        printf("  untranslated op %2u xo %4u: %9u exits (e.g. %08x)\n", agg[a].key >> 10, agg[a].key & 0x3FFu, agg[a].n,
               agg[a].word);
    memset(s_xh, 0, sizeof s_xh);
}

// Before a run of translated code: jit.trace = 1 prints the entry and any
// word of the block that changed since it was translated
void jit_diag_enter(ppc_t *p, jit_region_t *R, jit_chunk_t *ch, jit_slot_t *s, uint32_t idx, uint16_t b,
                    uint32_t budget) {
    if (g_trace != 1)
        return;
    printf("jit: enter pc=%08x budget=%u chunk=%u block=%u\n", p->pc, budget, (unsigned)(ch - R->chunk), b);
    for (uint32_t i = idx; i < idx + 16 && i < JIT_PAGE_INSNS; i++) {
        uint32_t live = LOAD_BE32(s->host + 4 * i);
        if (live != s->words[i])
            printf("jit:   stale word %08x: translated %08x, live %08x\n", s->lpage + 4 * i, s->words[i], live);
    }
}

// After it: jit.trace = 2 counts the exit, 1 prints it
void jit_diag_exit(ppc_t *p, jit_region_t *R, jit_chunk_t *ch, uint32_t budget, int32_t left) {
    if (g_trace == 2) {
        bool deopt = g_ppc_jit_exit == PPC_JIT_EXIT_DEOPT;
        exit_hist_add(p->pc, deopt, deopt ? deopt_ea(p) : 0);
        s_last_p = p;
        s_xh_tail += left < 32;
        s_xh_budget_sum += budget;
        s_xh_calls++;
        exit_kind(p, R, ch);
    } else if (g_trace == 1) {
        printf("jit: exit  pc=%08x left=%d reason=%u\n", p->pc, left, g_ppc_jit_exit);
    }
}

// === The FP helper (jit.trace = 14, 15, 17, 18) ==============================

// jit.trace = 14: the FP helper's calls by opcode (op << 10 | the extended
// opcode; the five-bit one for A-forms), printed at jit.trace = 15 -- what
// the inline FP paths leave to it
static struct {
    uint32_t key, n;
} s_fph[256];
// An arithmetic word's operands, why the inline path left it: 1 a zero
// operand, 2 another special one (denormal, infinity, NaN), 0 neither (the
// exponent envelope's edges, a double-rounding tie, a long product)
static uint32_t fph_reason(const ppc_t *p, uint32_t iw, uint32_t kind) {
    uint32_t r = 0;
    uint32_t regs[3] = {PPC_RA(iw), PPC_RB(iw), PPC_FRC(iw)};
    bool use[3] = {true, kind != PPC_SF_MUL, kind == PPC_SF_MUL || kind >= PPC_SF_MADD};
    for (int i = 0; i < 3; i++) {
        if (!use[i])
            continue;
        uint64_t x = p->fpr[regs[i]];
        uint32_t e = (uint32_t)(x >> 52) & 0x7FFu;
        if ((x & 0x7FFFFFFFFFFFFFFFull) == 0)
            r = 1;
        else if ((e == 0 || e == 0x7FFu) && r == 0)
            r = 2;
    }
    return r;
}
static void fph_note(ppc_t *p, uint32_t iw) {
    uint32_t op = PPC_OPCD(iw), xo5 = PPC_XO5(iw); // A-forms: op 59, and op 63 with xo5 >= 18
    uint32_t key = op << 10 | (op == 59 || xo5 >= 18 ? xo5 : PPC_XO10(iw));
    uint32_t kind = jit_fp_kind(iw); // (a compare: no kind)
    if (jit_fp_inline_op(kind) >= 0)
        key |= (1u + fph_reason(p, iw, kind)) << 16; // 1 other, 2 zero, 3 special
    for (uint32_t h = (key * 2654435761u) >> 24, j = 0; j < 256; j++, h = (h + 1) & 255u)
        if (!s_fph[h].n || s_fph[h].key == key) {
            s_fph[h].key = key;
            s_fph[h].n++;
            return;
        }
}
static int fph_cmp(const void *a, const void *b) {
    uint32_t x = ((const uint32_t *)a)[1], y = ((const uint32_t *)b)[1];
    return x < y ? 1 : x > y ? -1 : 0;
}
static void fph_dump(void) {
    qsort(s_fph, 256, sizeof s_fph[0], fph_cmp);
    uint64_t tot = 0;
    for (uint32_t j = 0; j < 256; j++)
        tot += s_fph[j].n;
    printf("jit fp helper: %llu calls\n", (unsigned long long)tot);
    for (uint32_t j = 0; j < 20 && s_fph[j].n; j++)
        printf("  op %2u xo %4u %-8s: %10u (%4.1f%%)\n", (s_fph[j].key >> 10) & 63u, s_fph[j].key & 0x3FFu,
               (const char *[]){"", "other", "zero", "special"}[s_fph[j].key >> 16], s_fph[j].n,
               100.0 * s_fph[j].n / (double)(tot ? tot : 1));
    memset(s_fph, 0, sizeof s_fph);
}

// jit.trace = 17 (set before the code is translated): every inline FP
// arithmetic word checks itself against the C kernel -- mode 2 before it
// runs (the kernel's result and FPSCR noted, the state restored), mode 3
// after (compared); mismatches are printed, the totals with jit.trace = 18
static struct {
    bool valid;
    uint32_t iw;
    uint64_t in[3], t, fpscr0; // the operands, the kernel's result
    uint32_t fpscr;
    uint64_t checks, bad;
} s_fpchk;
static int32_t fp_check(ppc_t *p, uint32_t iw, uint32_t mode) {
    uint32_t rt = PPC_RT(iw);
    if (mode == 2) {
        s_fpchk.valid = (p->msr & (PPC_MSR_FP | PPC_MSR_FE0 | PPC_MSR_FE1)) == PPC_MSR_FP;
        if (!s_fpchk.valid)
            return 0;
        uint64_t t0 = p->fpr[rt];
        uint32_t f0 = p->fpscr;
        s_fpchk.iw = iw;
        s_fpchk.in[0] = p->fpr[PPC_RA(iw)], s_fpchk.in[1] = p->fpr[PPC_RB(iw)], s_fpchk.in[2] = p->fpr[PPC_FRC(iw)];
        s_fpchk.fpscr0 = f0;
        ppc_jit_fp(iw, 0, 0);
        s_fpchk.t = p->fpr[rt], s_fpchk.fpscr = p->fpscr;
        p->fpr[rt] = t0, p->fpscr = f0;
        return 0;
    }
    if (!s_fpchk.valid || s_fpchk.iw != iw)
        return 0;
    s_fpchk.valid = false;
    s_fpchk.checks++;
    if (p->fpr[rt] != s_fpchk.t || p->fpscr != s_fpchk.fpscr) {
        if (s_fpchk.bad++ < 64)
            printf("jit fp check: %08x a=%016llx b=%016llx c=%016llx fpscr=%08x: inline %016llx %08x, kernel "
                   "%016llx %08x\n",
                   iw, (unsigned long long)s_fpchk.in[0], (unsigned long long)s_fpchk.in[1],
                   (unsigned long long)s_fpchk.in[2], (uint32_t)s_fpchk.fpscr0, (unsigned long long)p->fpr[rt],
                   p->fpscr, (unsigned long long)s_fpchk.t, s_fpchk.fpscr);
    }
    return 0;
}

void jit_diag_fp_helper(ppc_t *p, uint32_t iw) {
    if (g_trace == 14)
        fph_note(p, iw);
}

int32_t jit_diag_fp_check(ppc_t *p, uint32_t iw, uint32_t mode) {
    return fp_check(p, iw, mode);
}

// === Writes into translated pages (jit.trace = 8, 9, 11, 12, 13) ==============

// jit.trace = 11: what writes reach translated pages (debugging).  Per
// written guest word: the writes, the ones that invalidated a valid block,
// whether the value changed (read back at the next write to any code
// page), who wrote it (the predecoded loop's store pc, a store from
// translated code, or a host-side writer -- DMA -- by length); per writer pc
// the same.  jit.trace = 12 prints the tables.
#define WA_SIZE 65536u
typedef struct {
    uint32_t addr; // guest logical word address | 1 when user mode (0: empty)
    uint32_t writes, invals, changed, same;
    uint32_t src[3]; // cpu, translated code, host-side (len >= 8)
    uint32_t pc[4], pcn[4]; // the writers seen most
    uint32_t page_writes; // (pc table: distinct words, roughly)
    const uint8_t *host; // (word table) the word's bytes
} wa_ent_t;
static wa_ent_t *s_wa_words, *s_wa_pcs;
static struct {
    wa_ent_t *e;
    const uint8_t *host;
    uint32_t before;
} s_wa_pend[64];
static uint32_t s_wa_npend;
static uint64_t s_wa_hooks, s_wa_hook_bytes, s_wa_len[4];
// Hook calls per code page (region, page): whether the tier has a member
// there, and how many came from translated code (ppc_jit_code_store)
#define WA_PAGES 1024u
static struct {
    const uint8_t *page;
    int region;
    uint32_t pg, n, from_jit;
    bool member;
} s_wa_pg[WA_PAGES];
static void wa_page_note(int r, uint32_t pg, const uint8_t *page) {
    uint32_t h = (uint32_t)(((uintptr_t)page >> MEM_PAGE_SHIFT) * 2654435761u) >> 22;
    for (uint32_t j = 0; j < WA_PAGES; j++, h = (h + 1) & (WA_PAGES - 1)) {
        if (s_wa_pg[h].page && s_wa_pg[h].page != page)
            continue;
        if (!s_wa_pg[h].page) {
            s_wa_pg[h].page = page, s_wa_pg[h].region = r, s_wa_pg[h].pg = pg;
            for (jit_slot_t *s = g_by_host[jit_host_hash(page)]; s; s = s->next_host)
                s_wa_pg[h].member |= s->host == page;
        }
        s_wa_pg[h].n++;
        s_wa_pg[h].from_jit += g_wa_src == 1;
        return;
    }
}
static int wa_page_cmp(const void *a, const void *b) {
    uint32_t x = ((const typeof(s_wa_pg[0]) *)a)->n, y = ((const typeof(s_wa_pg[0]) *)b)->n;
    return x < y ? 1 : x > y ? -1 : 0;
}
static void wa_page_dump(void) {
    qsort(s_wa_pg, WA_PAGES, sizeof s_wa_pg[0], wa_page_cmp);
    printf("hook calls by code page (region:offset, the RAM region's offset is the physical address):\n");
    for (uint32_t j = 0; j < 30 && s_wa_pg[j].n; j++)
        printf("  %d:%08x %10u calls, %10u from translated code, %s\n", s_wa_pg[j].region,
               s_wa_pg[j].pg << MEM_PAGE_SHIFT, s_wa_pg[j].n, s_wa_pg[j].from_jit,
               s_wa_pg[j].member ? "a member page" : "not translated");
}
// Invalidating writes per million guest instructions since jit.trace = 11
#define WA_TL 4096u
static uint64_t s_wa_t0 = UINT64_MAX;
static struct {
    uint32_t invals, lo, hi;
} s_wa_tl[WA_TL];

static wa_ent_t *wa_find(wa_ent_t *t, uint32_t key) {
    uint32_t i = (key * 2654435761u) >> 16;
    for (uint32_t n = 0; n < WA_SIZE; n++, i = (i + 1) & (WA_SIZE - 1)) {
        if (t[i].addr == key)
            return &t[i];
        if (!t[i].addr) {
            t[i].addr = key;
            return &t[i];
        }
    }
    return NULL;
}
static void wa_pc(wa_ent_t *e, uint32_t pc) {
    int lo = 0;
    for (int k = 0; k < 4; k++) {
        if (e->pc[k] == pc) {
            e->pcn[k]++;
            return;
        }
        if (e->pcn[k] < e->pcn[lo])
            lo = k;
    }
    e->pc[lo] = pc; // (a replaced entry's count carries over: a rough top 4)
    e->pcn[lo]++;
}
static void wa_resolve(void) {
    for (uint32_t i = 0; i < s_wa_npend; i++) {
        if (LOAD_BE32(s_wa_pend[i].host) != s_wa_pend[i].before)
            s_wa_pend[i].e->changed++;
        else
            s_wa_pend[i].e->same++;
    }
    s_wa_npend = 0;
}
static void wa_note(uint32_t laddr, bool user, const uint8_t *word_host, bool inval, uint32_t len) {
    if (!s_wa_words) {
        s_wa_words = calloc(WA_SIZE, sizeof *s_wa_words);
        s_wa_pcs = calloc(WA_SIZE, sizeof *s_wa_pcs);
        if (!s_wa_words || !s_wa_pcs)
            return;
    }
    wa_ent_t *e = wa_find(s_wa_words, (laddr & ~3u) | (user ? 1u : 0u) | 2u);
    if (!e)
        return;
    int src = len >= 8 ? 2 : g_wa_src ? 1 : 0;
    uint32_t pc = src == 0 && g_wa_p ? g_wa_p->pc - 4 : src == 1 ? 1u : 3u;
    if (inval) {
        uint64_t now = cpu_instr_count();
        if (s_wa_t0 == UINT64_MAX)
            s_wa_t0 = now;
        uint64_t m = (now - s_wa_t0) / 1000000u;
        if (m < WA_TL) {
            if (!s_wa_tl[m].invals || laddr < s_wa_tl[m].lo)
                s_wa_tl[m].lo = laddr;
            if (laddr > s_wa_tl[m].hi)
                s_wa_tl[m].hi = laddr;
            s_wa_tl[m].invals++;
        }
    }
    e->writes++;
    e->invals += inval;
    e->src[src]++;
    e->host = word_host;
    wa_pc(e, pc);
    wa_ent_t *w = wa_find(s_wa_pcs, pc | 2u);
    if (w) {
        w->writes++;
        w->invals += inval;
        w->src[src]++;
        wa_pc(w, laddr & ~3u);
    }
    if (s_wa_npend < 64) {
        s_wa_pend[s_wa_npend].e = e;
        s_wa_pend[s_wa_npend].host = word_host;
        s_wa_pend[s_wa_npend].before = LOAD_BE32(word_host);
        s_wa_npend++;
    }
}
static int wa_cmp(const void *a, const void *b) {
    const wa_ent_t *x = a, *y = b;
    if (x->invals != y->invals)
        return x->invals < y->invals ? 1 : -1;
    return x->writes < y->writes ? 1 : x->writes > y->writes ? -1 : 0;
}
// jit.trace = 13: append every translated page's words to jitsnap.bin
// (per snapshot: "SNAP", the instruction count, the slot count; per slot:
// region key, logical page, volatile flag, 4 KB of the page as it is now)
static void wa_snapshot(void) {
    FILE *f = fopen("jitsnap.bin", "ab");
    if (!f)
        return;
    uint32_t nslots = 0;
    for (uint32_t h = 0; h < JIT_HASH; h++)
        for (jit_region_t *R = g_regions[h]; R; R = R->next)
            for (uint32_t k = 0; k < JIT_REGION_PAGES; k++)
                nslots += R->slot[k] != NULL;
    uint64_t now = cpu_instr_count();
    fwrite("SNAP", 1, 4, f);
    fwrite(&now, 8, 1, f);
    fwrite(&nslots, 4, 1, f);
    for (uint32_t h = 0; h < JIT_HASH; h++)
        for (jit_region_t *R = g_regions[h]; R; R = R->next)
            for (uint32_t k = 0; k < JIT_REGION_PAGES; k++) {
                jit_slot_t *sl = R->slot[k];
                if (!sl)
                    continue;
                uint32_t hdr[3] = {R->key, sl->lpage, (uint32_t)sl->volatile_ | ((uint32_t)sl->vol_count << 8)};
                fwrite(hdr, 4, 3, f);
                fwrite(sl->host, 1, MEM_PAGE_SIZE, f);
            }
    fclose(f);
}

static void wa_dump(void) {
    wa_resolve();
    if (!s_wa_words)
        return;
    printf("timeline (invalidating writes per million instructions, lowest and highest word):\n");
    for (uint32_t m = 0; m < WA_TL; m++)
        if (s_wa_tl[m].invals)
            printf("  t=%4uM %6u  %08x-%08x\n", m, s_wa_tl[m].invals, s_wa_tl[m].lo, s_wa_tl[m].hi);
    printf("jit writes: %llu hook calls, %llu bytes; lengths 1-4: %llu, 8-31: %llu, 32: %llu, >32: %llu\n",
           (unsigned long long)s_wa_hooks, (unsigned long long)s_wa_hook_bytes, (unsigned long long)s_wa_len[0],
           (unsigned long long)s_wa_len[1], (unsigned long long)s_wa_len[2], (unsigned long long)s_wa_len[3]);
    wa_page_dump();
    for (int t = 0; t < 2; t++) {
        wa_ent_t *tab = t ? s_wa_pcs : s_wa_words;
        qsort(tab, WA_SIZE, sizeof *tab, wa_cmp);
        uint64_t W = 0, I = 0, C = 0, S = 0, n = 0;
        for (uint32_t i = 0; i < WA_SIZE && tab[i].addr; i++)
            W += tab[i].writes, I += tab[i].invals, C += tab[i].changed, S += tab[i].same, n++;
        printf("%s: %llu entries, %llu writes, %llu invalidating, %llu changed the word, %llu wrote the same value\n",
               t ? "by writer pc" : "by word", (unsigned long long)n, (unsigned long long)W, (unsigned long long)I,
               (unsigned long long)C, (unsigned long long)S);
        for (uint32_t i = 0; i < 60 && i < WA_SIZE && tab[i].addr; i++) {
            wa_ent_t *e = &tab[i];
            printf("  %08x%s writes %6u inval %6u chg %6u same %6u cpu/jit/dma %u/%u/%u  top: %08x:%u %08x:%u %08x:%u "
                   "%08x:%u\n",
                   e->addr & ~3u,
                   t               ? "  "
                   : (e->addr & 1) ? " U"
                                   : " S",
                   e->writes, e->invals, e->changed, e->same, e->src[0], e->src[1], e->src[2], e->pc[0], e->pcn[0],
                   e->pc[1], e->pcn[1], e->pc[2], e->pcn[2], e->pc[3], e->pcn[3]);
        }
        if (t)
            continue;
        // Per 4 KB page: the words written, the writes and the invalidating
        // ones (the word table, sorted by invalidations, is still in place)
        static struct {
            uint32_t page, words, iwords, writes, invals, chg;
        } pg[512];
        uint32_t npg = 0;
        for (uint32_t i = 0; i < WA_SIZE && tab[i].addr; i++) {
            uint32_t a = tab[i].addr & ~0xFFFu, k;
            for (k = 0; k < npg && pg[k].page != a; k++)
                ;
            if (k == npg) {
                if (npg == 512)
                    continue;
                memset(&pg[npg], 0, sizeof pg[0]);
                pg[npg++].page = a;
            }
            pg[k].words++;
            pg[k].iwords += tab[i].invals != 0;
            pg[k].writes += tab[i].writes;
            pg[k].invals += tab[i].invals;
            pg[k].chg += tab[i].changed;
        }
        printf("by page (%u pages):\n", npg);
        for (uint32_t k = 0; k < npg; k++)
            printf("  %08x %s words %4u (%4u invalidated) writes %9u invals %6u changed %9u\n", pg[k].page & ~3u,
                   (pg[k].page & 1) ? "U" : "S", pg[k].words, pg[k].iwords, pg[k].writes, pg[k].invals, pg[k].chg);
        // What the most invalidated word and the most written word hold now
        for (int which = 0; which < 2; which++) {
            wa_ent_t *e = &tab[0];
            if (which)
                for (uint32_t i = 0; i < WA_SIZE && tab[i].addr; i++)
                    if (tab[i].writes > e->writes)
                        e = &tab[i];
            if (!e->host)
                continue;
            printf("%s %08x, now:\n", which ? "most written" : "most invalidated", e->addr & ~3u);
            for (int d = -24; d <= 24; d++) {
                const uint8_t *h = e->host + 4 * d;
                uint32_t a = (e->addr & ~3u) + 4 * d;
                if (((uintptr_t)(e->host) & ~(uintptr_t)0xFFF) != ((uintptr_t)h & ~(uintptr_t)0xFFF) &&
                    ((a ^ (e->addr & ~3u)) & ~0xFFFu))
                    continue; // stay on the page
                ppc_insn ins;
                uint32_t w = LOAD_BE32(h);
                ppc_disassemble(w, a, &ins);
                printf("  %08x%s %08x  %s\n", a, d ? " " : "*", w, ins.text);
            }
        }
    }
    fflush(stdout);
}

// A call of the coherence hook (ppc_jit_code_written): jit.trace = 11
// settles the last writes and counts this one, 9 prints it
void jit_diag_written(const uint8_t *host, uint32_t len, int region, uint32_t pg, const uint8_t *page) {
    if (g_trace == 11) {
        wa_resolve();
        s_wa_hooks++;
        s_wa_hook_bytes += len;
        s_wa_len[len <= 4 ? 0 : len < 32 ? 1 : len == 32 ? 2 : 3]++;
        if (region >= 0)
            wa_page_note(region, pg, page);
    } else if (g_trace == 9) {
        printf("jit: hook host+%u len %u region %d\n",
               region >= 0 ? (uint32_t)(host - g_mem_code_regions[region].base) : 0, len, region);
    }
}

// One written word of a member page, before the hook invalidates its block:
// jit.trace = 11 notes it, 9 prints it, 8 prints it when it invalidates one
void jit_diag_word(jit_region_t *R, jit_slot_t *s, uint32_t w, uint32_t len) {
    uint8_t c = s->owner[w];
    uint16_t b = s->cov[w];
    bool has = c != NONE8 && b != NONE16 && c < R->nchunks && R->chunk[c].bvalid;
    bool valid = has && R->chunk[c].bvalid[b];
    if (g_trace == 11)
        wa_note(s->lpage + 4 * w, (R->key & 1u) != 0, s->host + 4 * w, valid, len);
    else if (g_trace == 9)
        printf("jit: write %08x owner=%u cov=%u nchunks=%u valid=%d vol=%d\n", s->lpage + 4 * w, c, b, R->nchunks,
               has ? R->chunk[c].bvalid[b] : -1, s->volatile_);
    else if (g_trace == 8 && valid)
        printf("jit: inval %08x old %08x new %08x\n", s->lpage + 4 * w, s->words[w], LOAD_BE32(s->host + 4 * w));
}

// === 4. The `jit` node ======================================================

enum {
    JA_ENABLED,
    JA_AVAILABLE,
    JA_THRESHOLD,
    JA_COOLDOWN,
    JA_QUIET,
    JA_SUPERVISOR,
    JA_REGIONS,
    JA_COMPILES,
    JA_FUNCTIONS,
    JA_CHUNK_CAP,
    JA_TRACE,
    JA_BYTES,
    JA_CALLS,
    JA_DEOPTS,
    JA_BLOCK_INVALS,
    JA_COMPILE_US,
    JA_INSNS,
    JA_LOOKUPS,
    JA_DEFERRED,
    JA_RFI_SKIPS,
    JA_DIRECT,
    JA_ASYNC,
    JA_BUDGET,
    JA_REGS,
    JA_CHURN_OK,
    JA_INLINE
};

static value_t jit_attr_get(struct object *self, const member_t *m) {
    (void)self;
    switch ((int)(uintptr_t)m->attr.user_data) {
    case JA_ENABLED:
        return val_uint(1, g_ppc_jit_on);
    case JA_THRESHOLD:
        return val_uint(4, g_threshold);
    case JA_COOLDOWN:
        return val_uint(4, g_cooldown);
    case JA_QUIET:
        return val_uint(4, g_quiet);
    case JA_SUPERVISOR:
        return val_uint(1, g_supervisor);
    case JA_CHUNK_CAP:
        return val_uint(4, g_chunk_cap);
    case JA_TRACE:
        return val_uint(4, g_trace);
    case JA_BUDGET:
        return val_uint(4, g_budget_pct);
    case JA_CHURN_OK:
        return val_uint(4, g_churn_ok);
    case JA_INLINE:
        return val_uint(4, g_inl);
    case JA_AVAILABLE: // (a build with the tier, on an engine that runs its code)
        return val_uint(1, jit_engine_ok() ? 1 : 0);
    case JA_REGIONS:
        return val_uint(8, g_st.regions);
    case JA_COMPILES:
        return val_uint(8, g_st.compiles);
    case JA_FUNCTIONS:
        return val_uint(8, g_st.functions);
    case JA_BYTES:
        return val_uint(8, g_st.bytes);
    case JA_CALLS:
        return val_uint(8, g_st.calls);
    case JA_DEOPTS:
        return val_uint(8, g_st.deopts);
    case JA_BLOCK_INVALS:
        return val_uint(8, g_st.block_invals);
    case JA_COMPILE_US:
        return val_uint(8, (uint64_t)(g_st.compile_ms * 1000.0));
    case JA_INSNS:
        return val_uint(8, g_st.insns);
    case JA_REGS:
        return val_uint(4, g_fn_regs);
    case JA_LOOKUPS:
        return val_uint(8, g_st.lookups);
    case JA_DEFERRED:
        return val_uint(8, g_st.deferred);
    case JA_RFI_SKIPS:
        return val_uint(8, g_st.rfi_skips);
    case JA_DIRECT:
        return val_uint(4, g_direct);
    case JA_ASYNC:
        return val_uint(4, g_async);
    default:
        return val_uint(1, 0);
    }
}

static value_t jit_attr_set(struct object *self, const member_t *m, value_t in) {
    (void)self;
    switch ((int)(uintptr_t)m->attr.user_data) {
    case JA_ENABLED:
#ifdef __EMSCRIPTEN__
        g_ppc_jit_on = in.u != 0;
        if (!g_ppc_jit_on)
            ppc_jit_reset();
        return val_none();
#else
        if (in.u)
            return val_err("jit: no code generation in this build (wasm only)");
        return val_none();
#endif
    case JA_THRESHOLD:
        g_threshold = (uint32_t)in.u;
        return val_none();
    case JA_COOLDOWN:
        g_cooldown = (uint32_t)in.u;
        return val_none();
    case JA_QUIET:
        g_quiet = (uint32_t)in.u;
        return val_none();
    case JA_SUPERVISOR:
        g_supervisor = in.u ? 1 : 0;
        return val_none();
    case JA_CHUNK_CAP:
        if (in.u < 64 || in.u > 65536)
            return val_err("chunk_cap must be 64..65536 instructions");
        g_chunk_cap = (uint32_t)in.u;
        return val_none();
    case JA_ASYNC:
        g_async = in.u ? 1 : 0;
        g_async_set = true;
        return val_none();
    case JA_BUDGET:
        if (in.u > 100)
            return val_err("budget is a percentage (100: no limit)");
        g_budget_pct = (uint32_t)in.u;
        return val_none();
    case JA_REGS:
        g_fn_regs = in.u ? 1 : 0;
        ppc_jit_reset();
        return val_none();
    case JA_INLINE:
        if (in.u > JIT_INL_SEGS)
            return val_err("inline is the number of stretches a block may have, 0..16");
        g_inl = (uint32_t)in.u;
        ppc_jit_reset();
        return val_none();
    case JA_CHURN_OK:
        g_churn_ok = in.u ? 1 : 0;
        ppc_jit_reset(); // (pages already volatile, words already unstable: start over)
        return val_none();
    case JA_DIRECT:
        g_direct = in.u ? 1 : 0;
        ppc_jit_reset();
        return val_none();
    case JA_TRACE:
        if (in.u == 3 && s_last_p) {
            exit_hist_dump(s_last_p);
            return val_none();
        }
        if (in.u == 12) {
            wa_dump();
            return val_none();
        }
        if (in.u == 15) {
            fph_dump();
            return val_none();
        }
        if (in.u == 18) {
            printf("jit fp check: %llu checked, %llu mismatches\n", (unsigned long long)s_fpchk.checks,
                   (unsigned long long)s_fpchk.bad);
            return val_none();
        }
        if (in.u == 13) {
            wa_snapshot();
            return val_none();
        }
        g_trace = (uint32_t)in.u;
        return val_none();
    default:
        return val_err("read-only jit attribute");
    }
}

static value_t jit_method_reset(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    (void)argc;
    (void)argv;
    ppc_jit_reset();
    return val_none();
}

#define JIT_ATTR(name_, id_, doc_, set_)                                                                               \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = name_, .doc = doc_, .attr = {                                                         \
            .type = VK_UINT,                                                                                           \
            .get = jit_attr_get,                                                                                       \
            .set = set_,                                                                                               \
            .user_data = (const void *)(uintptr_t)(id_)                                                                \
        }                                                                                                              \
    }

static const member_t jit_members[] = {
    JIT_ATTR("enabled", JA_ENABLED, "1 = hot PowerPC code runs as generated WebAssembly (wasm builds only)",
             jit_attr_set),
    JIT_ATTR("available", JA_AVAILABLE, "1 when this build can generate code", NULL),
    JIT_ATTR("threshold", JA_THRESHOLD,
             "instructions the predecoded tier runs in a page before it joins its region's translation", jit_attr_set),
    JIT_ATTR("cooldown", JA_COOLDOWN,
             "entries between two translations of one region, doubling per translation (0: no initial wait)",
             jit_attr_set),
    JIT_ATTR("quiet", JA_QUIET, "entries after a code write before its region is retranslated", jit_attr_set),
    JIT_ATTR("supervisor", JA_SUPERVISOR,
             "1 = also translate supervisor code running with data translation on (Mac OS X's kernel)", jit_attr_set),
    JIT_ATTR("regions", JA_REGIONS, "regions created", NULL),
    JIT_ATTR("compiles", JA_COMPILES, "region translations", NULL),
    JIT_ATTR("functions", JA_FUNCTIONS, "functions generated (a region translates into chunks of chunk_cap)", NULL),
    JIT_ATTR("chunk_cap", JA_CHUNK_CAP, "the most instructions one generated function translates", jit_attr_set),
    JIT_ATTR("inline", JA_INLINE,
             "the most stretches of code a block runs through: past an unconditional direct branch, with a copy "
             "of the code at its target (0, 1: every branch ends its block)",
             jit_attr_set),
    JIT_ATTR("churn_ok", JA_CHURN_OK,
             "1 = also translate code that keeps changing (experiments; 0: it is left to the predecoded tier)",
             jit_attr_set),
    JIT_ATTR("trace", JA_TRACE, "1 = print every entry into and exit from translated code (debugging)", jit_attr_set),
    JIT_ATTR("bytes", JA_BYTES, "bytes of WebAssembly generated", NULL),
    JIT_ATTR("calls", JA_CALLS, "entries into translated code", NULL),
    JIT_ATTR("deopts", JA_DEOPTS, "exits at an access that missed the memory fast path", NULL),
    JIT_ATTR("block_invals", JA_BLOCK_INVALS, "translated blocks invalidated by code writes", NULL),
    JIT_ATTR("compile_us", JA_COMPILE_US, "time spent translating and compiling, microseconds", NULL),
    JIT_ATTR("instructions", JA_INSNS, "budget slots consumed inside translated code", NULL),
    JIT_ATTR("lookups", JA_LOOKUPS, "times the predecoded loop asked for a translation", NULL),
    JIT_ATTR("deferred", JA_DEFERRED, "translations the governor put off (jit.budget)", NULL),
    JIT_ATTR("rfi_skips", JA_RFI_SKIPS, "entries not counted: the word an rfi returned to", NULL),
    JIT_ATTR("async", JA_ASYNC, "1 = compile off the core thread, install between ticks (default except under Node)",
             jit_attr_set),
    JIT_ATTR("budget", JA_BUDGET, "the share of time, in percent, translating may take (100: no limit)", jit_attr_set),
    JIT_ATTR("regs", JA_REGS, "0 = guest registers in locals per block, 1 = per function", jit_attr_set),
    JIT_ATTR("direct", JA_DIRECT,
             "1 = a forward branch inside a chunk goes to its block directly, 0 = through the dispatcher",
             jit_attr_set),
    {.kind = MK_METHOD,
       .name = "reset",
       .doc = "Drop every translation",
       .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = jit_method_reset, .ui_flags = MM_MUTATE}},
};

static const class_desc_t jit_class = {
    .name = "jit",
    .doc = "The PowerPC translation tier: hot code as generated WebAssembly (wasm builds)",
    .members = jit_members,
    .n_members = GS_ARRAY_LEN(jit_members),
};

static struct object *s_jit_object;

void ppc_jit_object_install(void) {
    if (s_jit_object)
        return;
#ifdef __EMSCRIPTEN__ // (no tier to tell about code writes otherwise)
    g_pd_tier_written_hook = ppc_jit_code_written;
    g_pd_tier_reset_hook = ppc_jit_reset;
#endif
    s_jit_object = object_new(&jit_class, NULL, "jit");
    if (s_jit_object) {
        object_set_label(s_jit_object, "JIT");
        object_set_order(s_jit_object, OBJ_ORDER_JIT);
        object_set_category(s_jit_object, M_CAT_ADVANCED);
        object_attach(object_root(), s_jit_object);
    }
}
