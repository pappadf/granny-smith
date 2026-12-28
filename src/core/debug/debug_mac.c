// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// debug_mac.c
// Mac-specific debugging utilities: trap names, global variable lookup, and process inspection.

#include "debug_mac.h"
#include "out.h"

#include "cpu.h"
#include "debug.h"
#include "debug_data.h"
#include "mac_mem.h"
#include "memory.h"
#include "rtc.h"
#include "scheduler.h"
#include "shell.h"
#include "system.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

// debug_mac_atrap_name() lives in mac_traps_data.c, beside the table it reads.
uint32_t debug_mac_lookup_global_address(const char *name) {
    const mac_global_info_t *g = mac_global_find(name);
    return g ? g->address : 0; // 0 = not found
}

// Every 68k-world address in this file resolves through the mac-world
// translation first: identity on 68K machines, the user-data view on PDM
// (mem_translate_if_t.translate_world, memory.h).
uint32_t debug_mac_xlate(uint32_t addr) {
    const mem_translate_if_t *xif = memory_translate_if();
    uint32_t pa;
    if (xif && xif->translate_world && xif->translate_world(xif->ctx, addr, &pa))
        return pa;
    return addr;
}

// Read the Pascal string (length byte, then that many characters) at addr
// into buffer as a C string, truncated to fit.  Returns the stored length.
static size_t read_pstring(uint32_t addr, char *buffer, size_t max_length) {
    if (max_length == 0)
        return 0; // No room for NUL terminator
    size_t length = mac_read8(addr);
    if (length > max_length - 1)
        length = max_length - 1;
    for (size_t i = 0; i < length; i++)
        buffer[i] = (char)mac_read8(addr + 1 + (uint32_t)i);
    buffer[length] = '\0';
    return length;
}

// Read the 32-bit low-memory global `name`; *found reports whether the
// globals table knows it (the value is 0 when it does not).
static uint32_t read_global32(const char *name, bool *found) {
    uint32_t addr = debug_mac_lookup_global_address(name);
    *found = addr != 0;
    return addr ? mac_read32(addr) : 0;
}

// Print the current application's name and memory layout from the
// low-memory globals (CurApName, ApplZone, ApplLimit, CurrentA5,
// CurStackBase).
void debug_mac_print_process_info(void) {
    out_printf("--- Current Application Info ---\n");

    // 1. The application name: CurApName is a Pascal string (Str31)
    char app_name[64] = "";
    uint32_t addr_name = debug_mac_lookup_global_address("CurApName");
    if (addr_name)
        read_pstring(addr_name, app_name, sizeof(app_name));
    out_printf("Name: %s\n", app_name);

    // 2. The application's memory map
    out_printf("\n--- Memory Map ---\n");

    bool have_zone, have_limit, have_a5, have_stack;
    uint32_t heap_start_ptr = read_global32("ApplZone", &have_zone);
    uint32_t heap_limit_ptr = read_global32("ApplLimit", &have_limit);
    uint32_t a5_world_ptr = read_global32("CurrentA5", &have_a5);
    uint32_t stack_base_ptr = read_global32("CurStackBase", &have_stack);
    if (!have_zone || !have_limit || !have_a5 || !have_stack) {
        out_printf("(ApplZone/ApplLimit/CurrentA5/CurStackBase missing from the globals table)\n");
        return;
    }

    out_printf("Application Partition Start: $%08X\n", heap_start_ptr);
    out_printf("Application Partition Limit: $%08X\n", heap_limit_ptr);
    out_printf("  Heap Start:                $%08X\n", heap_start_ptr);
    out_printf("  A5 World (CurrentA5):      $%08X\n", a5_world_ptr);
    out_printf("  Stack Base:                $%08X (grows downwards)\n", stack_base_ptr);
    if (heap_limit_ptr >= heap_start_ptr) {
        uint32_t partition_size_bytes = heap_limit_ptr - heap_start_ptr;
        out_printf("Total Partition Size:        %u bytes (%u.%u KB)\n", partition_size_bytes,
                   partition_size_bytes / 1024, (partition_size_bytes % 1024) * 10 / 1024);
    } else {
        out_printf("Total Partition Size:        <invalid: heap limit $%08X < start $%08X>\n", heap_limit_ptr,
                   heap_start_ptr);
    }
}

// ────────────────────────────────────────────────────────────────────────────
// Target (68K) backtrace and diagnostic functions
// ────────────────────────────────────────────────────────────────────────────

#define BACKTRACE_MAX_FRAMES 16

// Print target 68K backtrace by walking stack frames.  Frame #0 is the
// instruction at the PC, disassembled; the rest are return addresses, shown
// as addresses only (a return address points mid-routine, so disassembling
// there tells nothing about the frame).
void debug_mac_print_target_backtrace(void) {
    out_printf("\n=== Target 68K backtrace ===\n");
    cpu_t *cpu = system_cpu();
    if (!cpu) {
        // system_cpu() is the 68K: a PowerPC machine has none to walk
        const cpu_debug_if_t *dif = system_cpu_debug_if();
        if (dif && dif->arch && strcmp(dif->arch, "m68k") != 0)
            out_printf("(not available on %s: the frame walk follows the 68K A6 chain)\n", dif->arch);
        else
            out_printf("(CPU not initialized)\n");
        return;
    }

    // Frame-walk using A6 as frame pointer, printing return addresses
    uint32_t pc = cpu_get_pc(cpu);
    char linebuf[160];
    debugger_disasm(linebuf, sizeof(linebuf), pc);
    out_printf("#0  %s\n", linebuf);

    // Frame pointers already walked: a chain that comes back to any of them
    // (A -> B -> A, not just A -> A) is a cycle, and the walk stops.
    uint32_t visited[BACKTRACE_MAX_FRAMES];
    int n_visited = 0;
    uint32_t a6 = cpu_get_an(cpu, 6);
    for (int depth = 1; depth <= BACKTRACE_MAX_FRAMES; depth++) {
        if (a6 == 0)
            break; // end of chain
        // A frame pointer is word-aligned, above the vectors and inside the
        // address space; anything else is not a frame (e.g. A6 used as a
        // scratch register just before a LINK).
        if (a6 < 0x100 || a6 > g_mem_active.address_mask || (a6 & 1))
            break;
        for (int i = 0; i < n_visited; i++)
            if (visited[i] == a6)
                return; // cycle
        visited[n_visited++] = a6;
        // Standard 68K frame: [0]: previous A6, [4]: return address
        uint32_t prev_a6 = mac_read32(a6 + 0);
        uint32_t ret = mac_read32(a6 + 4);
        if (ret == 0 || ret > g_mem_active.address_mask)
            break;
        out_printf("#%d  $%08X  (frame $%08X)\n", depth, ret, a6);
        a6 = prev_a6;
    }
}

// Print current Mac application process info (wrapper for diagnostic output)
void debug_mac_print_process_info_header(void) {
    out_printf("\n=== Current Mac application ===\n");
    debug_mac_print_process_info();
}
