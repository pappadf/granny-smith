// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// debug_cpu.c
// The main CPU as the debugger sees it: privilege, registers by name, and
// side-effect-free address translation (see debug_cpu.h).

#include "debug_cpu.h"

#include "alias.h"
#include "cpu.h"
#include "lisa_mmu.h"
#include "mmu.h"
#include "object.h"
#include "ppc.h"
#include "system.h"
#include "system_internal.h" // config_t::cpu / ppc

#include <ctype.h>
#include <stdio.h>
#include <string.h>

uint32_t debug_machine_pc(const struct config *m, uint32_t *r24) {
    if (r24)
        *r24 = 0;
    if (m && m->ppc) {
        if (r24)
            *r24 = (uint32_t)ppc_get_gpr(m->ppc, 24);
        return (uint32_t)ppc_get_pc(m->ppc);
    }
    return (m && m->cpu) ? cpu_get_pc(m->cpu) : 0;
}

void debug_format_machine_pc(const struct config *m, char *buf, size_t size) {
    uint32_t r24;
    uint32_t pc = debug_machine_pc(m, &r24);
    if (m && m->ppc)
        snprintf(buf, size, "PC=%08x r24=%08x", (unsigned)pc, (unsigned)r24);
    else
        snprintf(buf, size, "PC=%08x", (unsigned)pc);
}

bool debug_cpu_is_supervisor(void) {
    const cpu_debug_if_t *dif = system_cpu_debug_if();
    return (dif && dif->is_supervisor) ? dif->is_supervisor(dif->ctx) : true;
}

bool debug_cpu_register_value(const char *name, uint32_t *value) {
    if (!name || !value || !name[0])
        return false;
    // Register names are the `$reg` aliases each core registers (pc, sp,
    // d0-d7, a0-a7 on the 68K; pc, lr, ctr, r0-r31 on the PowerPC), case
    // folded; the alias names the register's attribute under machine.cpu
    char lower[16];
    size_t n = strlen(name);
    if (n >= sizeof lower)
        return false;
    for (size_t i = 0; i <= n; i++)
        lower[i] = (char)tolower((unsigned char)name[i]);
    char path[OBJ_PATH_MAX];
    alias_kind_t kind;
    if (!alias_lookup_copy(lower, path, sizeof path, &kind))
        return false;
    // Another core's register (a $d0 on a PowerPC) does not resolve here
    node_t node = object_resolve(object_root(), path);
    if (!node_valid(node) || !node.member || node.member->kind != MK_ATTR)
        return false;
    value_t v = node_get(node);
    bool ok = false;
    uint64_t u = val_as_u64(&v, &ok);
    value_free(&v);
    if (!ok)
        return false;
    *value = (uint32_t)u;
    return true;
}

bool debug_cpu_mmu_enabled(void) {
    return g_mmu && g_mmu->enabled;
}

// A core that brings its own translation through the debug interface (the
// PowerPC: BATs and page tables, data and instruction sides apart): its
// answer for `logical`, the instruction side when `fetch`.  False when the
// machine's translation is the 68K PMMU's or the Lisa's (handled below) or
// the core has none.
static bool core_translate(uint32_t logical, bool fetch, uint32_t *phys, bool *ok) {
    if (g_lisa_mmu || g_mmu)
        return false;
    const cpu_debug_if_t *dif = system_cpu_debug_if();
    if (!dif || !dif->arch || strcmp(dif->arch, "m68k") == 0)
        return false;
    uint32_t (*fn)(void *, uint32_t, bool *) = (fetch && dif->translate_code) ? dif->translate_code : dif->translate;
    if (!fn)
        return false;
    *phys = fn(dif->ctx, logical, ok);
    return true;
}

uint32_t debug_translate_address(uint32_t logical_addr, bool *is_identity, bool *tt_hit, bool *valid) {
    if (is_identity)
        *is_identity = true;
    if (tt_hit)
        *tt_hit = false;
    if (valid)
        *valid = true;

    // The PowerPC: its own side-effect-free translation (data side)
    uint32_t core_phys;
    bool core_ok = false;
    if (core_translate(logical_addr, false, &core_phys, &core_ok)) {
        if (valid)
            *valid = core_ok;
        if (is_identity)
            *is_identity = core_ok && core_phys == logical_addr;
        return core_ok ? core_phys : logical_addr;
    }

    // The Lisa's segment MMU: its own translation, not the PMMU's (before,
    // this reported every Lisa address as mapped to itself).
    if (g_lisa_mmu) {
        uint32_t phys = logical_addr;
        bool ok = lisa_mmu_translate(g_lisa_mmu, logical_addr, debug_cpu_is_supervisor(), &phys, NULL);
        if (valid)
            *valid = ok;
        if (is_identity)
            *is_identity = ok && phys == logical_addr;
        return ok ? phys : logical_addr;
    }

    // No MMU or MMU disabled: identity mapping
    if (!g_mmu || !g_mmu->enabled)
        return logical_addr;

    // Translate via the current CPU mode rather than hardcoded supervisor so
    // that under TC.SRE=1 (separate user/supervisor roots) addresses dumped
    // while user code is running resolve through CRP, not SRP.  Also affects
    // breakpoint physical-page matching via the debug_check_pc_break caller.
    bool supervisor = debug_cpu_is_supervisor();

    // Check transparent translation first
    if (mmu_check_tt(g_mmu, logical_addr, false, supervisor)) {
        if (tt_hit)
            *tt_hit = true;
        // TT = identity mapping
        return logical_addr;
    }

    // One side-effect-free walk (68030 table walk or 68040 tree search)
    // yields both validity and the physical address
    uint32_t phys_addr = logical_addr;
    if (!mmu_translate_checked(g_mmu, logical_addr, supervisor, &phys_addr)) {
        // Invalid descriptor or bus error during the walk
        if (valid)
            *valid = false;
        return logical_addr;
    }

    if (is_identity)
        *is_identity = (phys_addr == logical_addr);

    return phys_addr;
}

uint32_t debug_translate_pc(uint32_t logical_pc, bool *is_identity, bool *valid) {
    // The instruction side where the core keeps one apart (PowerPC IBATs)
    uint32_t phys;
    bool ok = false;
    if (core_translate(logical_pc, true, &phys, &ok)) {
        if (valid)
            *valid = ok;
        if (is_identity)
            *is_identity = ok && phys == logical_pc;
        return ok ? phys : logical_pc;
    }
    return debug_translate_address(logical_pc, is_identity, NULL, valid);
}
