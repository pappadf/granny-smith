// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_parts.h
// A machine's checkpoint is the set of its parts: each the block of one
// object, found by the object's path.
//
// Every object whose state a checkpoint carries is a part, built without the
// checkpoint and registered with the functions that write and read its block:
//
//     cfg->scc = scc_init(...);
//     machine_part_object(cfg, cp, scc_object(cfg->scc));
//
// Saving walks the list, each part under its key in the file's index.  A
// restore builds the whole machine first -- from the description, never from
// a block -- then loads every part over it in the order they were registered
// (machine_parts_load); what a restored machine derives from loaded state runs
// as a step queued among the loads (machine_part_step).
// Opening a part on a restore finds it by its key and limits the reads to it,
// so the order a machine is built in need not be the order it was saved in,
// and no load is handed another part's bytes.  A part the file does not have fails the restore, naming it; so
// does a part whose restore reads less or more than its save wrote, and a
// part in the file the build never opened.  Once the checkpoint has an
// error, every later read returns zeros (system_read_checkpoint_data) and
// the restore fails at the end of the build.

#ifndef MACHINE_PARTS_H
#define MACHINE_PARTS_H

#include "checkpoint.h"
#include "common.h"

struct config;

typedef void (*machine_part_save_fn)(void *obj, checkpoint_t *cp);
typedef void (*machine_part_load_fn)(void *obj, checkpoint_t *cp);
typedef void (*machine_part_power_on_fn)(void *obj);
typedef void (*machine_part_step_fn)(void *ctx);

// Register an object built WITHOUT the checkpoint as part `name`, with the
// two sides of its state: `save` writes its block, `load` reads it back over
// the object as built.  On a restore (`cp`) the part is loaded once the
// whole machine is built (machine_parts_load), in the order the parts were
// registered.
void machine_part_obj(struct config *cfg, checkpoint_t *cp, const char *name, machine_part_save_fn save,
                      machine_part_load_fn load, void *obj);

// Register the object `o` as the part named by its path: its class's
// lifecycle (object_life_t) saves and loads it, and powers it on when the
// machine is new.  The key is the node's path when the part is saved or
// loaded, so a node may move to its canonical place after it registers.
struct object;
void machine_part_object(struct config *cfg, checkpoint_t *cp, struct object *o);

// machine_part_obj keyed by `node`'s path (as machine_part_object), for a
// device whose node's class does not carry its block.
void machine_part_node(struct config *cfg, checkpoint_t *cp, struct object *node, machine_part_save_fn save,
                       machine_part_load_fn load, void *obj);
// machine_part_node with a power-on step, as machine_part_device.
void machine_part_node_device(struct config *cfg, checkpoint_t *cp, struct object *node, machine_part_save_fn save,
                              machine_part_load_fn load, machine_part_power_on_fn power_on, void *obj);

// A part whose key its owner computes each time the part is saved or loaded:
// `key` writes the canonical path of the object the block belongs to, where
// that object's node is not in the tree while the machine is built (a slot's
// card).  Otherwise machine_part_obj.
typedef void (*machine_part_key_fn)(void *ctx, char *buf, size_t size);
void machine_part_keyed(struct config *cfg, checkpoint_t *cp, machine_part_key_fn key, void *key_ctx,
                        machine_part_save_fn save, machine_part_load_fn load, void *obj);

// A set of objects that changes while the machine runs (the media in its
// bays): `save` writes one block per object itself, each under the object's
// path (checkpoint_part_begin), and `load` opens each it needs
// (checkpoint_part_open) -- at this entry's place among the parts, after the
// build, like every other load.
void machine_part_blocks(struct config *cfg, checkpoint_t *cp, machine_part_save_fn save, machine_part_load_fn load,
                         void *obj);

// Key the part registered under node `from` by `to` from now on (a block a
// node held until its board said which node it belongs to).
void machine_part_rekey(struct config *cfg, struct object *from, struct object *to);

// machine_part_obj, with what a fresh machine does instead of the load: the
// object's power-on step (a line driven to its idle level, say), run only
// when the machine is not being restored.
void machine_part_device(struct config *cfg, checkpoint_t *cp, const char *name, machine_part_save_fn save,
                         machine_part_load_fn load, machine_part_power_on_fn power_on, void *obj);

// A part-load function for an object whose load function takes its own type:
// MACHINE_PART_LOAD_EXTERN(via, via_load, via_t) defines
// part_load_via(void *, checkpoint_t *).
#define MACHINE_PART_LOAD_EXTERN(name, fn, type)                                                                       \
    void part_load_##name(void *obj, checkpoint_t *cp) {                                                               \
        fn((type *)obj, cp);                                                                                           \
    }

// A step of the build that works on state a restore loads (a re-drive, a
// remap, a line recomputed from registers): a fresh machine runs it now; a
// restore runs it in machine_parts_load, after the parts registered before
// it are loaded and before the ones registered after it.
void machine_part_step(struct config *cfg, checkpoint_t *cp, machine_part_step_fn fn, void *ctx);

// machine_part_step for a restore only: what a restored machine must derive
// from its loaded state (a fresh one was built in it).
void machine_part_restored(struct config *cfg, checkpoint_t *cp, machine_part_step_fn fn, void *ctx);

// machine_part_restored with a copy of `size` bytes at `data` as its context,
// kept until the machine's parts are freed.
void machine_part_restored_copy(struct config *cfg, checkpoint_t *cp, machine_part_step_fn fn, const void *data,
                                size_t size);

// The path of the one node part whose object is `obj` (false: none, or more
// than one): what a saved event names its source by (scheduler_set_source_key).
bool machine_part_source_key(void *cfg, void *obj, char *buf, size_t size);

// Load every registered part over the machine as built and run the steps
// between them, in registration order (a restore, once the build is done).
void machine_parts_load(struct config *cfg, checkpoint_t *cp);

// Write every part, each under its name, in the order they were registered.
void machine_parts_save(struct config *cfg, checkpoint_t *cp);

// Forget the parts (machine teardown).
void machine_parts_free(struct config *cfg);

// A part-save function for an object whose checkpoint function takes its
// own type: MACHINE_PART_SAVE(scc_checkpoint, scc_t) defines
// scc_checkpoint_part(void *, checkpoint_t *).
#define MACHINE_PART_SAVE(fn, type)                                                                                    \
    static void fn##_part(void *obj, checkpoint_t *cp) {                                                               \
        fn((type *)obj, cp);                                                                                           \
    }

// The extern twin, for an adapter other files register:
// MACHINE_PART_SAVE_EXTERN(scc, scc_checkpoint, scc_t) defines
// part_save_scc(void *, checkpoint_t *).  A typed call through the adapter,
// never a cast of fn to machine_part_save_fn (a call through a mismatched
// function type is undefined behaviour).
#define MACHINE_PART_SAVE_EXTERN(name, fn, type)                                                                       \
    void part_save_##name(void *obj, checkpoint_t *cp) {                                                               \
        fn((type *)obj, cp);                                                                                           \
    }

#endif // MACHINE_PARTS_H
