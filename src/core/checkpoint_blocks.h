// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint_blocks.h
// A machine's checkpoint blocks: one per object whose lifecycle saves one,
// keyed by the object's path.  Nothing registers a block: saving walks the
// tree under the machine node and writes the block of every object that has
// a `save` (object_life_t), under its canonical path; a restore walks the
// same tree -- the build made exactly the tree that was saved -- and each
// such object reads its own block by its path.
//
// The walk is children first (an object after its whole subtree), the order
// the build makes objects in.  A restore walks again after its loads, for an
// object a loaded block shows (a SCSI target its bus's block records), until
// every object it reaches has read its block.  A block the file does not have fails the
// restore, naming it; so does one whose load reads less or more than its
// save wrote.  Once the checkpoint has an error every later read returns
// zeros (system_read_checkpoint_data) and the walk stops.

#ifndef CHECKPOINT_BLOCKS_H
#define CHECKPOINT_BLOCKS_H

#include "checkpoint.h"

#include <stdbool.h>

struct object;
struct object_life;

// The lifecycle that saves and loads object `o`'s block, and the instance it
// is called with (*self).  NULL: the object has no block.  NULL as the
// function itself: the object's class's life, called with its data.
typedef const struct object_life *(*checkpoint_block_life_fn)(void *ctx, struct object *o, void **self);

// Write the block of every object under `root` (root included) that has one.
void checkpoint_blocks_save(struct object *root, checkpoint_t *cp, checkpoint_block_life_fn life, void *ctx);

// Read every such object's block over it.
void checkpoint_blocks_load(struct object *root, checkpoint_t *cp, checkpoint_block_life_fn life, void *ctx);

#endif // CHECKPOINT_BLOCKS_H
