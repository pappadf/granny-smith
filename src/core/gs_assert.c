// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// gs_assert.c
// The emulator's handlers behind gs_assert.h: GS_ASSERT / GS_ASSERTF and
// GS_UNIMPLEMENTED print what the host and the guest were doing, stop the
// machine and return control to the shell, then tell the platform through
// its failure hook.  (The standalone tools and the unit tier link
// src/platform/gs_assert_abort.c instead, which aborts.)

#include "gs_assert.h"

#include "debug_mac.h"
#include "out.h"
#include "platform.h"
#include "platform_hooks.h"
#include "scheduler.h"
#include "system.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>

// ============================================================================
// Static Helpers
// ============================================================================

// The platform's hook (gs_assert_set_failure_hook); one per process
static gs_assert_failure_hook_fn s_failure_hook;

// Shared tail of gs_assert_fail and unimplemented_fail: dump what the host
// and the guest were doing, stop the machine, and hand the shell back.  Neither
// aborts -- a stopped machine with a message on it is worth more than a dead
// process, and in the browser it is the difference between a diagnosable page
// and a blank one.
static void diagnose_and_halt(const char *kind, const char *expr, const char *file, int line, const char *func) {
    platform_print_host_callstack();
    debug_mac_print_target_backtrace();
    debug_mac_print_process_info_header();

    out_printf("================================================\n\n");

    bool paused = false;
    scheduler_t *sched = system_scheduler();
    if (sched && scheduler_is_running(sched)) {
        scheduler_stop_reason(sched, SCHED_STOP_ASSERT);
        paused = true;
    }

    if (paused)
        out_printf("Emulation paused (%s); returning control to shell.\n", kind);
    else
        out_printf("Handled %s while scheduler idle; shell remains available.\n", kind);
    fflush(stdout);

    // Notify the platform layer (the browser tells its test harness; headless
    // fails the run).  Guarded against re-entry: a hook that itself trips an
    // assertion (a harness re-asserting during cleanup) would otherwise
    // recurse through gs_assert_fail without bound.
    static bool in_failure_hook = false;
    if (s_failure_hook && in_failure_hook) {
        out_printf("(%s raised inside the failure hook; not re-entering it)\n", kind);
    } else if (s_failure_hook) {
        in_failure_hook = true;
        s_failure_hook(kind, expr, file, line, func);
        in_failure_hook = false;
    }
}

// Prints the ASSERT banner: the failed expression and where it sits
static void print_assert_header(const char *expr, const char *file, int line, const char *func) {
    out_printf("\n\n==================== ASSERT ====================\n");
    if (expr && *expr)
        out_printf("Assertion failed: (%s)\n", expr);
    else
        out_printf("Assertion failed\n");
    out_printf("at %s:%d in %s\n", file ? file : "<unknown>", line, func ? func : "<unknown>");
}

// Main assertion failure handler (GS_ASSERT) - prints diagnostics and pauses execution
void gs_assert_fail(const char *expr, const char *file, int line, const char *func) {
    print_assert_header(expr, file, line, func);
    diagnose_and_halt("assertion", expr, file, line, func);
}

// Assertion failure handler with a message (GS_ASSERTF)
void gs_assert_failf(const char *expr, const char *file, int line, const char *func, const char *fmt, ...) {
    print_assert_header(expr, file, line, func);

    // Optional message
    if (fmt) {
        out_printf("Message: ");
        va_list ap;
        va_start(ap, fmt);
        out_vprintf(fmt, ap);
        va_end(ap);
        out_printf("\n");
    }

    diagnose_and_halt("assertion", expr, file, line, func);
}

// The unimplemented-function handler.  Same diagnostics and the same halt --
// what differs is the claim being made, so the banner says so and nothing here
// is compiled out by GS_FAST (see GS_UNIMPLEMENTED in gs_assert.h for why a
// release build is exactly where this one matters).
//
// The banner goes to stderr, unbuffered: if a platform's failure hook
// aborts -- the unit harness does -- a buffered stdout banner is lost at the
// moment it was written for.
void unimplemented_fail(const char *file, int line, const char *func, const char *fmt, ...) {
    fprintf(stderr, "\n\n============= UNIMPLEMENTED =============\n");
    if (fmt) {
        fprintf(stderr, "  ");
        va_list ap;
        va_start(ap, fmt);
        vfprintf(stderr, fmt, ap);
        va_end(ap);
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "  at %s:%d in %s()\n", file ? file : "<unknown>", line, func ? func : "<unknown>");
    fprintf(stderr, "\n  The guest's request is legal for the hardware being emulated.\n");
    fprintf(stderr, "  This is a gap in Granny Smith, not a fault in the guest.\n");
    fflush(stderr);

    diagnose_and_halt("unimplemented function", NULL, file, line, func);
}

// ============================================================================
// Operations (Public API)
// ============================================================================

void gs_assert_set_failure_hook(gs_assert_failure_hook_fn fn) {
    s_failure_hook = fn;
}
