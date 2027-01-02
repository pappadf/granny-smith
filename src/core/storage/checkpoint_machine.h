// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint_machine.h
// Process-global "current machine" identity, which roots all per-machine
// checkpoint state under /opfs/checkpoints/<machine_id>-<created>/.

#ifndef CHECKPOINT_MACHINE_H
#define CHECKPOINT_MACHINE_H

#include <stdbool.h>

// Set the active machine for path derivation of state.checkpoint, the
// manifest, and writable image deltas.  Creates
// /opfs/checkpoints/<machine_id>-<created>/ if it does not exist.
//
// Called exactly once per process lifetime.  A second call is a programming
// error and returns failure; the C side does not support rotating to a
// different machine mid-process.  Rotation is a JS-driven page reload, which
// gives a fresh C context.
//
// `created` is "YYYYMMDDTHHMMSSZ" and is opaque to the C side.  Returns 0 on
// success, non-zero on failure.
int checkpoint_machine_set(const char *machine_id, const char *created);

// Returns the current machine directory, e.g.
// "/opfs/checkpoints/a3f1b8c204e7d59a-20260430T153045Z" — or NULL when no
// machine has been set.
const char *checkpoint_machine_dir(void);

// Override the parent directory that hosts machine subdirectories.  Default
// is "/opfs/checkpoints".  Test harnesses use this to redirect the entire
// tree to a temp location.  Only before checkpoint_machine_set: once the
// machine directory exists (and images may keep deltas in it) a new root is
// refused, a negative errno; else 0.
int checkpoint_machine_set_root(const char *root);

// Set the active machine directory explicitly (no <machine_id>-<created>
// suffix).  Used by headless callers that pass --checkpoint-dir directly.
// Creates the directory if it does not exist.  Returns 0 on success.
int checkpoint_machine_set_dir(const char *dir);

// Write manifest.json in the current machine directory, describing `cfg`
// (its model, RAM and images).  Called exactly once, at the end of machine
// creation, once the machine's bays hold their images (it walks the image
// nodes).  The manifest is
// informational only: failure is logged but not fatal.
struct config;
int checkpoint_machine_write_manifest(const struct config *cfg);

// === The machine's checkpoints in its directory (checkpoint_machine.c) ===
#include "status.h"
#include <stdbool.h>

// Checkpoints of the running machine in its directory, the same on every
// platform.  0 on success, non-zero on failure.
//
//   system_quick_checkpoint(reason, verbose, rate_limit)
//                            — save state.checkpoint in the machine's
//                              directory (tmp + rename), at most once per
//                              750 ms when rate-limited.  A status_t.
//   system_background_checkpoint(reason)
//                            — the same, unthrottled and verbose.
//   system_checkpoint_clear()    — delete the machine's checkpoint files.
//   system_register_machine(id, created)
//                            — set the machine identity that scopes its
//                              checkpoint directory.
status_t system_quick_checkpoint(const char *reason, bool verbose, bool rate_limit);
// Whether the last quick checkpoint was not written
bool system_quick_checkpoint_failed(void);
int system_background_checkpoint(const char *reason);
int system_checkpoint_clear(void);
int system_register_machine(const char *machine_id, const char *created);

// The path of the active machine's current valid quick checkpoint
// (<machine_dir>/state.checkpoint from this build), in a static buffer, or
// NULL when there is none.
const char *find_valid_checkpoint_path(void);
// True when a valid quick checkpoint exists to load.
bool system_checkpoint_probe(void);

#endif // CHECKPOINT_MACHINE_H
