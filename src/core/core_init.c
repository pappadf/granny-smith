// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// core_init.c
// Process bootstrap (see core_init.h).  This used to be the body of
// shell_init, which is the shell's business only for its own two lines.

#include "core_init.h"

#include "appletalk.h"
#include "build_id.h"
#include "checkpoint.h"
#include "core_singletons.h"
#include "description.h"
#include "log.h"
#include "log_context.h"
#include "object.h"
#include "out.h"
#include "rom.h"
#include "root.h"
#include "scheduler.h" // pacing_init
#include "shell.h"
#include "system.h"
#include "system_internal.h"
#include "vfs_class.h"
#include "job/job.h"
#include "record/record.h"

#include <errno.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>

LOG_USE_CLASS(machine);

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
        return -EINVAL;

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

// === Process start-up beside the core's own ==================================

// The parameters of object `o`: its entry in the running machine's
// description, by its canonical path (object_set_params_provider).
static const value_t *described_params(struct object *o) {
    config_t *cfg = system_running(); // read while the machine is built
    if (!cfg || !cfg->desc)
        return NULL;
    char path[DESC_PATH_MAX];
    object_compute_path(o, path, sizeof path);
    desc_node_t *n = path[0] ? desc_find(cfg->desc, path) : NULL;
    return n ? desc_params(n) : NULL;
}

// Process start-up: the banner, the AppleTalk network and the description's
// parameter provider.
void system_init(void) {
    out_printf("Granny Smith build %s\n", build_id_get());

    // Built-in machine profiles are a static const array in machine.c
    // (machine_find / machine_list walk it) — no runtime registration needed.

    // The AppleTalk network: host state, one per process.  Machines plug into
    // it as they are built (atalk_conn_new) and never tear it down.
    appletalk_network_init();

    // An object's construction parameters read back as its attributes: its
    // entry in the running machine's description
    object_set_params_provider(described_params);
}

// The default AppleShare volume.  The platform names its path once, at
// startup, after system_init (the browser: /opfs/shared; headless:
// --shared-dir or $GS_SHARED_DIR), and the network publishes it then: a
// share is the network's, so it is there for every machine that plugs in.
// A failure is a logged warning, never a startup error -- a user who removed
// the directory still gets a running emulator.
#define GS_DEFAULT_SHARE_NAME "Shared"

void system_set_default_share(const char *path) {
    if (!path || !*path || atalk_afp_volume_find(GS_DEFAULT_SHARE_NAME) >= 0)
        return;
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        LOG(1, "warning: default share: cannot create %s: %s", path, strerror(errno));
        return;
    }
    char err[192];
    if (atalk_afp_volume_add(GS_DEFAULT_SHARE_NAME, path, err, sizeof(err)) < 0)
        LOG(1, "warning: default share: %s", err);
}
