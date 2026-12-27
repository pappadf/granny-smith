// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// debug_cpu.c
// The main CPU as the debugger sees it: privilege, registers by name, and
// side-effect-free address translation (see debug_cpu.h).

#include "debug_cpu.h"

#include "alias.h"
#include "cpu.h"
#include "memory.h" // memory_translate: the machine's MMU, whichever kind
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
    return memory_paging_on();
}

// One address through the machine's MMU (memory_translate), the instruction
// side when `fetch`, in the CPU's current privilege.
static uint32_t debug_translate(uint32_t logical, bool fetch, bool *is_identity, bool *valid) {
    uint32_t phys = logical;
    bool ok = memory_translate(logical, debug_cpu_is_supervisor(), fetch, &phys, NULL);
    if (valid)
        *valid = ok;
    if (is_identity)
        *is_identity = ok && phys == logical;
    return ok ? phys : logical;
}

uint32_t debug_translate_address(uint32_t logical_addr, bool *is_identity, bool *valid) {
    return debug_translate(logical_addr, false, is_identity, valid);
}

uint32_t debug_translate_pc(uint32_t logical_pc, bool *is_identity, bool *valid) {
    return debug_translate(logical_pc, true, is_identity, valid);
}
