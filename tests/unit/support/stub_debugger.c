// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Debugger stubs for unit tests
// Provides no-op implementations of debugger functions.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Forward declarations
struct debugger;

void debugger_init(struct debugger *debug) {
    (void)debug;
}

// What a probe does, for a suite that runs probed sprints (NULL: nothing)
int (*stub_debug_probe)(void);

int debug_break_and_trace(void) {
    return stub_debug_probe ? stub_debug_probe() : 0;
}

// Probe sites, while a suite sets g_debug_sites: those stub_debug_site picks
// (NULL: every instruction)
bool g_debug_sites = false;
bool (*stub_debug_site)(uint32_t pc);

bool debug_probe_site(uint32_t pc, const uint8_t *host) {
    (void)host;
    return g_debug_sites && (!stub_debug_site || stub_debug_site(pc));
}

void debug_note_pc(bool ran) {
    (void)ran;
}

// No watchpoints in unit builds
struct debug;
bool debug_take_watch_hit(struct debug *debug) {
    (void)debug;
    return false;
}

// No breakpoints here, so no resume skip for a PC write to drop
void debug_pc_written(uint32_t pc) {
    (void)pc;
}

int debugger_disasm(char *buf, size_t buf_size, uint32_t addr) {
    (void)addr;
    if (buf && buf_size > 0)
        buf[0] = '\0';
    return 0;
}

// Identity translation stubs (real impl in src/core/debug/debug_cpu.c).
// Referenced by the 68K main-CPU debug-if adapter in cpu.c.
uint32_t debug_translate_address(uint32_t logical_addr, bool *is_identity, bool *valid) {
    if (is_identity)
        *is_identity = true;
    if (valid)
        *valid = true;
    return logical_addr;
}

uint32_t debug_translate_pc(uint32_t logical_pc, bool *is_identity, bool *valid) {
    return debug_translate_address(logical_pc, is_identity, valid);
}

// Exception trace ring stub (real impl in src/core/debug/debug.c).
// Unit tests don't link debug.c, but the bus-error paths in cpu_internal.h
// reference this symbol — provide a no-op so they link.
void exc_trace_record(uint32_t vector, uint32_t faulting_pc, uint32_t saved_pc, uint32_t fault_addr, uint32_t rw,
                      uint32_t vbr, uint16_t sr, uint16_t format_frame, int double_fault_kind) {
    (void)vector;
    (void)faulting_pc;
    (void)saved_pc;
    (void)fault_addr;
    (void)rw;
    (void)vbr;
    (void)sr;
    (void)format_frame;
    (void)double_fault_kind;
}

struct object;

// The irq events: nothing logs in the unit build
void debug_irq_level(uint32_t level) {
    (void)level;
}

void debug_irq_level_ppc(struct object *cpu, uint32_t level) {
    (void)cpu;
    (void)level;
}

// PPC flavour of the exception trace ring stub (ppc.c's exception entry).
void exc_trace_record_ppc(uint32_t vector, uint32_t resume_pc, uint32_t dar, uint32_t msr) {
    (void)vector;
    (void)resume_pc;
    (void)dar;
    (void)msr;
}

// Debug-surface helpers the MMU object classes call (debug.h).  Unit suites
// that link cpu.c / ppc.c do not exercise translate/peek; these keep them
// linking without dragging in debug.c or value.c.
#include "value.h"
bool debug_cpu_is_supervisor(void) {
    return true;
}
bool debug_parse_space(int argc, const value_t *argv, int idx, bool *physical) {
    (void)argc;
    (void)argv;
    (void)idx;
    *physical = false;
    return true;
}
// The Lisa's memory views: no machine here has contexts.
bool debug_view_begin(int argc, const value_t *argv, int idx, bool physical, int *prev, value_t *err) {
    (void)argc;
    (void)argv;
    (void)idx;
    (void)physical;
    (void)err;
    *prev = -1;
    return true;
}
void debug_view_end(int prev) {
    (void)prev;
}
// The frame builder the CPU classes' `frame` method calls, and its argument
// table, which the member tables take the address of.
#include "debug.h"
// The `space` argument's values, which the member tables name.
const char *const debug_space_values[] = {"logical", "physical", NULL};
const arg_decl_t debug_frame_args[DEBUG_FRAME_NARGS] = {
    {.name = "addr",   .kind = VK_INT, .validation_flags = OBJ_ARG_OPTIONAL, .doc = "Start address"     },
    {.name = "count",  .kind = VK_INT, .validation_flags = OBJ_ARG_OPTIONAL, .doc = "Number of rows"    },
    {.name = "before", .kind = VK_INT, .validation_flags = OBJ_ARG_OPTIONAL, .doc = "Rows before the PC"},
};
value_t debug_frame_build(const cpu_debug_if_t *dif, const char *who, int argc, const value_t *argv) {
    (void)dif;
    (void)who;
    (void)argc;
    (void)argv;
    return (value_t){.kind = VK_NONE};
}
