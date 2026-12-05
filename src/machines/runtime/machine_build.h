// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_build.h
// The build engine: a machine is built from its classes, one object at a time.
//
//     build(parent, name, class, params):
//         obj = new object of class, under parent
//         class.children(params, emit = build(obj, ...))   -- recurse
//         class.construct(obj)                             -- its own state
//         class.connect(obj)                               -- its descendants' wiring
//
// One pass: an object's children are built before its own construct, and its
// connect runs once its whole subtree exists.  children() is the only way the
// engine's objects come to exist, and it is pure, so running it without
// building (machine_describe) lists exactly the objects a build makes: what a
// restore checks the checkpoint's blocks against before it touches anything.
//
// The root step: the machine node exists; a build gives it the family's build
// operations and the machine's description as parameters, and runs them as for
// any other object.  A construct reaches the machine's infrastructure (its
// scheduler, memory map, CPU) through machine_build_config(), the machine under
// construction.

#ifndef MACHINE_BUILD_H
#define MACHINE_BUILD_H

#include "machine_profile.h"
#include "object.h"
#include "system_internal.h"

#include <stddef.h>

// --- Emitting children (what a class's children() is handed) ----------------

// A child object named `name` of class `cls` with parameters `params` (the
// class's params_size bytes, copied).
void object_emit_child(struct object_emit *e, const char *name, const class_desc_t *cls, const void *params);

// Entry `index` of the indexed collection `collection` (scsi[0], pci_bridge[1]).
void object_emit_entry(struct object_emit *e, const char *collection, int index, const class_desc_t *cls,
                       const void *params);

// A child built by `ops` rather than its class's own: for a class several
// devices share (a sound surface, a chip node), each device builds its object.
void object_emit_with(struct object_emit *e, const char *name, const class_desc_t *cls, const object_build_ops_t *ops,
                      size_t params_size, const void *params);

// object_emit_child for a child its family moves, once the family's own
// nodes exist, under `place` -- a path under the machine node, such as
// "board.amic".  It is built where it is emitted; the dry run, and with it a
// restore's validation and the debug consistency pass, name it where it ends up.
void object_emit_child_at(struct object_emit *e, const char *place, const char *name, const class_desc_t *cls,
                          const void *params);

// --- Building ---------------------------------------------------------------

// The root step and its parameters, machine_build and machine_build_params_t,
// are declared with the substrate (machine_profile.h), which the system calls
// them through.

// The machine under construction: valid during machine_build, for a class's
// construct and connect.
config_t *machine_build_config(void);

// The build's checkpoint (a restore's; NULL for a new machine), for a
// construct that registers a block of a node it makes itself (a device's
// sub-node with state of its own).
checkpoint_t *machine_build_checkpoint(void);

// What the construct of a built object made: of the node `node`, or of the
// child `name` of `parent` (NULL: none).  A parent's construct and connect
// reach their children's devices this way.
void *machine_built_state(config_t *cfg, struct object *node);
void *machine_built_child(config_t *cfg, struct object *parent, const char *name);

// Whether `state` is what a construct of the engine made: the engine destroys
// it (machine_build_destroy), so a family's own teardown leaves it alone.
bool machine_build_owns(const config_t *cfg, const void *state);

// Say that a construct failed (it returns NULL and calls this): the build
// stops after the current object.
void machine_build_fail(const char *why);

// --- The /RESET net ----------------------------------------------------------

// Reset each child of `board` named in `net` (NULL-terminated) that the
// machine has: its class's reset (object_life_t.reset), the state the chip's
// /RESET pin gives it.  A family's bus reset names its net; a name the
// machine was built without is skipped.
void machine_reset_net(config_t *cfg, struct object *board, const char *const *net);

// --- The dry run ------------------------------------------------------------

// Every object a build of `family` with `params` would make, without making
// any: its canonical path, class and parameters, in build order.
typedef void (*machine_describe_fn)(void *ud, const char *path, const class_desc_t *cls, const void *params);
void machine_describe(const object_build_ops_t *family, const void *params, machine_describe_fn fn, void *ud);

#endif // MACHINE_BUILD_H
