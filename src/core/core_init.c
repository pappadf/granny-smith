// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// core_init.c
// Process bootstrap (see core_init.h).  This used to be the body of
// shell_init, which is the shell's business only for its own two lines.

#include "core_init.h"

#include "checkpoint.h"
#include "core_singletons.h"
#include "log_context.h"
#include "rom.h"
#include "root.h"
#include "scheduler.h" // pacing_init
#include "shell.h"
#include "vfs_class.h"
#include "job/job.h"
#include "record/record.h"

#include <stdbool.h>

int core_init(void) {
    static bool done = false;
    if (done)
        return 0;

    // Ordering invariants, top to bottom:
    //
    // 1. job_layer_init first: it latches this pthread as the emulator
    //    thread, for the job layer and for the thread-affinity guard
    //    (MODE=debug/sanitize: a node gateway or shell entry from another
    //    thread then aborts).  Everything below runs on this thread, so a
    //    registration that hands work to the emulator thread already finds
    //    the latch set.
    // 2. log_context_install (the logger's PC/count decorations and trace
    //    capture) before anything that logs.
    // 3. shell_init (the script error reporter, the completion provider)
    //    before the root is populated, so a completion landing during init
    //    sees a live provider.
    // 4. root_init before the singletons: it creates the root with its
    //    class (the top-level methods: help, echo, time, quit, ...) before
    //    anything is attached to it, and attaches the shell, predecode and
    //    jit nodes.
    // 5. The singletons in any order among themselves (each attaches only
    //    its own node).
    job_layer_init();
    log_context_install();
    if (shell_init() != 0)
        return -1;

    root_init();

    // Register process-singleton namespace objects that exist
    // independently of any machine instance: rom, machine and catalog
    // all carry pre-boot surfaces (rom.identify, catalog.vroms.identify,
    // machine.boot, catalog.profile) that callers reach for *before*
    // a machine has been created. The WASM URL-media boot path is the
    // canonical case — drag-drop a Plus ROM, ask rom.identify for the
    // compatible models, then call machine.boot with the answer.
    rom_init();
    machine_init();
    checkpoint_init();
    recorder_init();
    pacing_init();
    files_init();
    log_class_init();
    catalog_init();
    // `machine.input` (keyboard and mouse) and `machine.screen` are NOT
    // registered here: they are per machine, made by system_create
    // (host_input.h, debug.h).

    done = true;
    return 0;
}
