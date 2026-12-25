// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Unit tests for mac_globals_data.c — the low-memory globals table that
// machine.debug.mac.globals.read/write trust for each global's size.

#include "debug_data.h"
#include "debug_mac.h"
#include "test_assert.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Smallest table address strictly above `addr`, or 0 when none
static uint32_t next_address(uint32_t addr) {
    uint32_t best = 0;
    for (size_t i = 0; i < mac_global_vars_count; i++) {
        uint32_t a = mac_global_vars[i].address;
        if (a > addr && (best == 0 || a < best))
            best = a;
    }
    return best;
}

// True when another entry starts at the same address with a smaller size:
// then this entry names a field complex and its parts (SysParam, KbdVars, ...)
static bool is_region(size_t idx) {
    const mac_global_info_t *g = &mac_global_vars[idx];
    for (size_t i = 0; i < mac_global_vars_count; i++)
        if (i != idx && mac_global_vars[i].address == g->address && mac_global_vars[i].size < g->size)
            return true;
    return false;
}

// A 1/2/4-byte global must end before the next global starts, unless it is a
// region whose parts the table lists too: a wrong size makes globals.write
// corrupt the neighbour.
TEST(test_scalar_globals_do_not_overlap) {
    int bad = 0;
    for (size_t i = 0; i < mac_global_vars_count; i++) {
        const mac_global_info_t *g = &mac_global_vars[i];
        if (g->size != 1 && g->size != 2 && g->size != 4)
            continue;
        uint32_t next = next_address(g->address);
        if (next && g->address + (uint32_t)g->size > next && !is_region(i)) {
            printf("  %s at $%04X, size %d, runs into $%04X\n", g->name, g->address, g->size, next);
            bad++;
        }
    }
    ASSERT_EQ_INT(0, bad);
}

// Size in bytes of a bracketed type in a description, or -1 when none is known
static int bracket_size(const char *desc) {
    const char *b = strchr(desc, '[');
    if (!b)
        return -1;
    int n;
    if (sscanf(b, "[String[%d]]", &n) == 1)
        return n + 1; // length byte + characters
    if (sscanf(b, "[%d handles]", &n) == 1)
        return 4 * n;
    static const struct {
        const char *tag;
        int size;
    } types[] = {
        {"[byte]",    1 },
        {"[short]",   2 },
        {"[word]",    2 },
        {"[long]",    4 },
        {"[handle]",  4 },
        {"[point]",   4 },
        {"[pattern]", 8 },
        {"[bitmap]",  14},
    };
    for (size_t i = 0; i < sizeof types / sizeof types[0]; i++)
        if (strncmp(b, types[i].tag, strlen(types[i].tag)) == 0)
            return types[i].size;
    return -1;
}

// A description that names its type in brackets must agree with the size
TEST(test_bracketed_types_match_sizes) {
    int bad = 0;
    for (size_t i = 0; i < mac_global_vars_count; i++) {
        const mac_global_info_t *g = &mac_global_vars[i];
        int want = bracket_size(g->description);
        if (want >= 0 && want != g->size) {
            printf("  %s: size %d, description says %d (%s)\n", g->name, g->size, want, g->description);
            bad++;
        }
    }
    ASSERT_EQ_INT(0, bad);
}

// Sizes Inside Macintosh prints for globals the table once had wrong
TEST(test_documented_sizes) {
    static const struct {
        const char *name;
        int size;
    } want[] = {
        {"MBarEnable",   2 },
        {"TheMenu",      2 },
        {"DragPattern",  8 },
        {"VCBQHdr",      10},
        {"FSQHdr",       10},
        {"KbdLast",      1 },
        {"SysFontFam",   2 },
        {"AtMenuBottom", 2 },
        {"HFSFlags",     1 },
        {"AppPacks",     32},
        {"MMU32Bit",     1 },
        {"LastFOND",     4 },
        {"FSFCBLen",     2 },
    };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        const mac_global_info_t *g = mac_global_find(want[i].name);
        ASSERT_TRUE(g != NULL);
        ASSERT_EQ_INT(want[i].size, g->size);
    }
}

// The reverse lookup covers the Toolbox globals above $800 too
TEST(test_reverse_lookup_whole_table) {
    ASSERT_TRUE(debug_mac_lookup_global_name(0x0A26) != NULL);
    ASSERT_TRUE(strcmp(debug_mac_lookup_global_name(0x0A26), "TheMenu") == 0);
    ASSERT_TRUE(debug_mac_lookup_global_name(0x016A) != NULL);
    ASSERT_TRUE(debug_mac_lookup_global_name(0x00FFFFFF) == NULL);
}

// Names match regardless of case: scripts spell MMU32bit / LastFond
TEST(test_lookup_ignores_case) {
    ASSERT_TRUE(mac_global_find("MMU32bit") == mac_global_find("MMU32Bit"));
    ASSERT_TRUE(mac_global_find("mmu32bit") != NULL);
    ASSERT_TRUE(mac_global_find("LastFond") == mac_global_find("LastFOND"));
    ASSERT_TRUE(mac_global_find("NoSuchGlobal") == NULL);
}

// The ids the emulator's own code reads resolve to the documented addresses
TEST(test_global_ids) {
    ASSERT_EQ_INT(0x016A, (int)mac_global_addr(MG_TICKS));
    ASSERT_EQ_INT(0x0910, (int)mac_global_addr(MG_CUR_AP_NAME));
    ASSERT_EQ_INT(0x0AF0, (int)mac_global_addr(MG_DS_ERR_CODE));
    ASSERT_EQ_INT(0x02AE, (int)mac_global_addr(MG_ROM_BASE));
    ASSERT_EQ_INT(0x02A6, (int)mac_global_addr(MG_SYS_ZONE));
    ASSERT_EQ_INT(0x02AA, (int)mac_global_addr(MG_APPL_ZONE));
}

int main(void) {
    RUN(test_scalar_globals_do_not_overlap);
    RUN(test_bracketed_types_match_sizes);
    RUN(test_documented_sizes);
    RUN(test_reverse_lookup_whole_table);
    RUN(test_global_ids);
    RUN(test_lookup_ignores_case);
    return 0;
}
