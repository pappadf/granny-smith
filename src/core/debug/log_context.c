// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// log_context.c
// The logger's view of the running machine, supplied through
// log_set_context_hooks so that log.c itself depends on nothing but libc.
// The decorations describe the running machine, which a build -- a log line
// from a constructor -- leaves as it is (system_running).

#include "log_context.h"

#include "cpu.h" // cpu_get_pc
#include "debug.h" // debug_trace_is_active / debug_trace_capture_log
#include "log.h"
#include "object.h" // the source's path, class, id slot and filter mark
#include "ppc.h" // PowerPC pc / r24 for the PC decoration
#include "scheduler.h" // scheduler_instr_count
#include "system.h" // system_running
#include "system_internal.h" // config_t::cpu / ppc / scheduler
#include "job/job.h" // job_on_emulator_thread

#include <stdio.h>

// The running machine's executed-instruction count (0 when none is running)
static unsigned long long ctx_instr_count(void) {
    config_t *running = system_running();
    return (unsigned long long)scheduler_instr_count(running ? running->scheduler : NULL);
}

// The running machine's guest time in ns (0 when none is running)
static double ctx_time_ns(void) {
    config_t *running = system_running();
    return (running && running->scheduler) ? scheduler_time_ns(running->scheduler) : 0.0;
}

// The guest pc: the PowerPC's on a PowerPC machine, else the 68K's
static uint32_t ctx_pc(void) {
    config_t *running = system_running();
    if (running && running->ppc)
        return (uint32_t)ppc_get_pc(running->ppc);
    return (running && running->cpu) ? cpu_get_pc(running->cpu) : 0;
}

// Writes the PC decoration.  On a PowerPC machine the interesting "PC" for
// driver-level logs is usually the emulated 68k one, which the ROM's
// emulator keeps in r24 while 68k code runs -- show both.
static void ctx_format_pc(char *buf, size_t size) {
    config_t *running = system_running();
    if (running && running->ppc) {
        snprintf(buf, size, "PC=%08x r24=%08x", (unsigned)ppc_get_pc(running->ppc),
                 (unsigned)ppc_get_gpr(running->ppc, 24));
        return;
    }
    uint32_t pc = (running && running->cpu) ? cpu_get_pc(running->cpu) : 0;
    snprintf(buf, size, "PC=%08x", (unsigned)pc);
}

// True while the debug trace records lines
static bool ctx_observing(void) {
    return debug_trace_is_active();
}

// The source's canonical path
static void ctx_source_path(struct object *o, char *buf, size_t size) {
    object_compute_path(o, buf, size);
}

// The source's class name
static const char *ctx_source_class(struct object *o) {
    const class_desc_t *c = object_class(o);
    return c ? c->name : NULL;
}

// Hands each emitted line to the debug trace while it is recording
static void ctx_observe_line(const char *line) {
    if (debug_trace_is_active())
        debug_trace_capture_log(line);
}

// The instance filter's test: marked in the filter's current generation
static bool ctx_source_marked(const struct object *o) {
    return object_log_mark(o) == log_filter_generation();
}

// The hook table (static storage: the logger keeps the pointer)
static const log_context_hooks_t k_hooks = {
    .instr_count = ctx_instr_count,
    .time_ns = ctx_time_ns,
    .pc = ctx_pc,
    .format_pc = ctx_format_pc,
    .observing = ctx_observing,
    .observe_line = ctx_observe_line,
    .on_owner_thread = job_on_emulator_thread,
    .source_path = ctx_source_path,
    .source_class = ctx_source_class,
    .source_slot = object_log_slot,
    .source_marked = ctx_source_marked,
};

void log_context_install(void) {
    log_set_context_hooks(&k_hooks);
}
