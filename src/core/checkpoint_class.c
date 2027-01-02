// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint_class.c
// The `checkpoint` object: its methods and attributes over the checkpoint
// I/O in checkpoint.c and the system layer's save/load.  Split from
// checkpoint.c as storage_class.c is from storage.c, so the format code
// carries no object-model surface.

#include "build_id.h"
#include "checkpoint.h"
#include "checkpoint_machine.h"

#include "object.h"
#include "object_order.h"
#include "platform_hooks.h"
#include "status.h"
#include "system.h"
#include "value.h"

#include <stdbool.h>
#include <stddef.h>

// ============================================================================
// Object-model class descriptor
// ============================================================================
//
// `checkpoint` is a process-singleton (registered by core_init), so its
// methods resolve before any machine has been booted — that matters for
// the `checkpoint.probe` / `checkpoint.load` calls the WASM startup path
// uses to detect and resume from a quick-saved state. None of the methods
// read object_data; they all go through the platform-level helpers.

static DEF_METHOD(checkpoint_method_probe) {
    return val_bool(system_checkpoint_probe());
}

static DEF_METHOD(checkpoint_method_clear) {
    checkpoint_quick_wait(); // a publish in flight lands first, or the clear would race its rename
    return val_bool(system_checkpoint_clear() == 0);
}

// `checkpoint.load([path])` — load the named checkpoint file or, when path is
// omitted/empty, auto-load the latest valid checkpoint for the active machine.
// A path is only ever a path: `checkpoint.load("probe")` loads a file called
// probe (the probe is `checkpoint.probe()` above).
static DEF_METHOD(checkpoint_method_load) {
    const char *path = (argc >= 1 && argv[0].s && *argv[0].s) ? argv[0].s : NULL;
    checkpoint_quick_wait(); // load the file the publish in flight is about to complete
    // A file from another build is the common refusal: say so, rather than
    // the bare false that reached the page as "the operation reported failure".
    if (path && checkpoint_check_build_id(path) == CHECKPOINT_BUILD_MISMATCH)
        return val_err("checkpoint.load: this state was saved by another version of the emulator; "
                       "only the version that made it can restore it");
    return val_bool(system_checkpoint_load(path) == 0);
}

// `checkpoint.save(path)` — write a consolidated checkpoint to the given path.
// A consolidated checkpoint is self-contained: every file and every disk is
// embedded in full.  (A checkpoint that references its disks is a quick one,
// `checkpoint.snapshot`.)
static DEF_METHOD(checkpoint_method_save) {
    if (argc < 1 || !argv[0].s || !*argv[0].s)
        return val_err("checkpoint.save: path is required");
    return val_bool(system_checkpoint(argv[0].s, CHECKPOINT_KIND_CONSOLIDATED) == STATUS_OK);
}

// `checkpoint.snapshot(reason)` — capture a quick (background) checkpoint:
// the machine's one <machine dir>/state.checkpoint, which the next snapshot
// or autosave replaces.  `reason` only names the save in its log lines.
static DEF_METHOD(checkpoint_method_snapshot) {
    return val_bool(system_background_checkpoint(argv[0].s) == 0);
}

// `checkpoint.auto` (VK_BOOL, RW) — exposes the WASM background-checkpoint
// loop's enabled flag.  A platform with no such loop (headless) reads false
// and refuses the set.  It reads false for a machine with more RAM than
// CHECKPOINT_LARGE_RAM_BYTES until it is set true.
static DEF_GETTER(checkpoint_attr_auto_get) {
    return val_bool(platform_checkpoint_auto_get());
}

static DEF_SETTER(checkpoint_attr_auto_set) {
    if (platform_checkpoint_auto_set(in.b) != 0)
        return val_err("checkpoint.auto: not supported on this platform");
    return val_none();
}

// `checkpoint.build` (VK_STRING, RO): the build whose checkpoints this one
// reads, as a manifest's `build.id` names it.
static DEF_GETTER(checkpoint_attr_build_get) {
    return val_str(build_id_get());
}

// `checkpoint.was_running` (VK_BOOL, RO): whether the machine was running
// when the last restored checkpoint was saved.  A restored machine is
// stopped; this is what its caller runs it by.
static DEF_GETTER(checkpoint_attr_was_running_get) {
    return val_bool(system_checkpoint_loaded_was_running());
}

static const arg_decl_t checkpoint_load_args[] = {
    {.name = "path",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Checkpoint path; empty auto-loads the latest"},
};

static const arg_decl_t checkpoint_save_args[] = {
    {.name = "path", .kind = VK_STRING, .presentation_flags = VFLAG_PATH, .doc = "Checkpoint output path"},
};

static const arg_decl_t checkpoint_snapshot_args[] = {
    {.name = "reason", .kind = VK_STRING, .doc = "Why the snapshot is taken, for the log (it does not name the file)"},
};

static const member_t checkpoint_members[] = {
    {.kind = MK_ATTR,
     .name = "auto",
     .doc = "Automatic background checkpoints enabled: the periodic save and the tab-hidden save (WASM only; "
            "off by default for a machine with more than 128 MB of RAM)", .flags = 0,
     .attr = {.type = VK_BOOL, .get = checkpoint_attr_auto_get, .set = checkpoint_attr_auto_set}},
    {.kind = MK_ATTR,
     .name = "build",
     .doc = "This build's id: only checkpoints with the same id load (a manifest's build.id)",
     .attr = {.type = VK_STRING, .get = checkpoint_attr_build_get, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "was_running",
     .doc = "Whether the machine was running when the last restored checkpoint was saved (the caller runs it by this)",
     .attr = {.type = VK_BOOL, .get = checkpoint_attr_was_running_get, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "probe",
     .examples = EXAMPLES("checkpoint.probe"),
     .doc = "True if a valid checkpoint exists for the active machine",
     .method = {.result_doc = "true when one exists",
                .args = NULL,
                .nargs = 0,
                .result = VK_BOOL,
                .fn = checkpoint_method_probe}},
    {.kind = MK_METHOD,
     .name = "clear",
     .examples = EXAMPLES("checkpoint.clear"),
     .doc = "Remove all checkpoint files for the active machine, and the image deltas no open image holds",
     .method = {.args = NULL,
                .nargs = 0,
                .result = VK_BOOL,
                .fn = checkpoint_method_clear,
                .ui_flags = MM_DESTRUCTIVE | MM_MUTATE}},
    {.kind = MK_METHOD,
     .name = "load",
     .examples = EXAMPLES("checkpoint.load", "checkpoint.load \"/opfs/checkpoints/before-install.gscp\""),
     .doc = "Load a checkpoint",
     .method = {.result_doc = "true when it loaded",
                .args = checkpoint_load_args,
                .nargs = 1,
                .result = VK_BOOL,
                .fn = checkpoint_method_load}},
    {.kind = MK_METHOD,
     .name = "save",
     .examples = EXAMPLES("checkpoint.save \"/opfs/checkpoints/before-install.gscp\""),
     .doc = "Save the current machine state to a checkpoint file",
     .method = {.result_doc = "true when it was written",
                .args = checkpoint_save_args,
                .nargs = 1,
                .result = VK_BOOL,
                .fn = checkpoint_method_save}},
    {.kind = MK_METHOD,
     .name = "snapshot",
     .examples = EXAMPLES("checkpoint.snapshot \"before-install\""),
     .doc = "Capture a quick (background) checkpoint now: the machine's one state.checkpoint, replacing the last",
     .method = {.args = checkpoint_snapshot_args, .nargs = 1, .result = VK_BOOL, .fn = checkpoint_method_snapshot}},
};

static const class_desc_t checkpoint_class = {
    .name = "checkpoint",
    .members = checkpoint_members,
    .n_members = sizeof(checkpoint_members) / sizeof(checkpoint_members[0]),
    .doc = "Saves and restores the whole machine state",
};

// ============================================================================
// Lifecycle (process-singleton, idempotent)
// ============================================================================

static struct object *s_checkpoint_object = NULL;

void checkpoint_init(void) {
    if (s_checkpoint_object)
        return;
    s_checkpoint_object = object_new(&checkpoint_class, NULL, "checkpoint");
    if (s_checkpoint_object) {
        object_set_order(s_checkpoint_object, OBJ_ORDER_CHECKPOINT);
        object_attach(object_root(), s_checkpoint_object);
    }
}

void checkpoint_delete(void) {
    object_destroy(&s_checkpoint_object);
}
