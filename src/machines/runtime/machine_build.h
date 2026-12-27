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

// The emit functions a class's children() calls (object_emit_child, ...) are
// declared with object_build_ops_t (object.h).

// --- Building ---------------------------------------------------------------

// The root step and its parameters, machine_build and machine_build_params_t,
// are declared with the profile (machine_profile.h), which the system calls
// them through.

// The machine under construction: valid during machine_build, for a class's
// construct and connect.
config_t *machine_build_config(void);

// What the construct of a built object made: of the node `node`, or of the
// child `name` of `parent` (NULL: none) -- a child it emitted, wherever that
// was placed.  A parent's construct and connect reach their children's
// devices this way.
void *machine_built_state(config_t *cfg, struct object *node);
void *machine_built_child(config_t *cfg, struct object *parent, const char *name);
// The node of the built child `name` of `parent` (NULL: none).
struct object *machine_built_node(config_t *cfg, struct object *parent, const char *name);

// Say that a construct failed (it returns NULL and calls this): the build
// stops after the current object.
void machine_build_fail(const char *why);

// --- The dry run ------------------------------------------------------------

// Every object a build of `family` with `params` and the description `desc`
// would make, without making any: its canonical path, class and parameters,
// in build order (the media the description carries last, as the build
// makes them).
// `life` is what saves the object's block: its build operations' where they
// carry one, else its class's.
// `made`: an object a construct makes itself (object_build_ops_t.made),
// which the engine does not build.
// `ops`: what builds it (its field table says what its entry holds).
typedef void (*machine_describe_fn)(void *ud, const char *path, const class_desc_t *cls, const object_build_ops_t *ops,
                                    const object_life_t *life, const void *params, bool made);
void machine_describe(const object_build_ops_t *family, const void *params, const machine_desc_t *desc,
                      machine_describe_fn fn, void *ud);

// === Indexed nodes (machine_build.c) ===

// Move `node` under `parent`, renamed `name` (NULL keeps its name): a node
// a family places once its own nodes exist.
void machine_node_move(struct object *node, struct object *parent, const char *name);

// The indexed node `name` under `parent`, made on first use: its entries
// are name[0], name[1], ... (machine_indexed_put).
struct object *machine_indexed_node(struct config *cfg, struct object *parent, const char *name);

// Move `node` to entry `index` of the indexed node `name` under `parent`.
void machine_indexed_put(struct config *cfg, struct object *parent, const char *name, int index, struct object *node);

// Entry `index` of the indexed node `name` under `parent` (NULL when none).
struct object *machine_indexed_entry(struct config *cfg, struct object *parent, const char *name, int index);

#endif // MACHINE_BUILD_H
