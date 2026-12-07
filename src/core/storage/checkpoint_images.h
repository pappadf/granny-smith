// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint_images.h
// A machine's media in its checkpoint.  The description names each of them
// by its parameters (image_medium_t, as image_medium_value writes them): a
// medium in a bay is the entry "<bay>.image" (class image), an ejected one
// an element of the root's `ejected` list (media_ejected.h).
//
// Where each medium's disk is:
//   - a writable attached image's storage is its image object's block
//     (image_class.c): in a quick checkpoint the commit generation the save
//     made, in a consolidated one every block of the disk;
//   - a read-only attached image has no block: a quick checkpoint names its
//     base, a consolidated one carries the disk once, as a file of its own
//     ("medium.<id>"), however many bays hold it;
//   - an ejected medium is no object's: a quick save commits its delta and
//     records the generation in its entry, a consolidated one carries its
//     disk as the file "ejected.<i>".
// Family-agnostic, so it lives in core for every machine and for the
// restore's own probe (system.c).

#ifndef GS_CORE_STORAGE_CHECKPOINT_IMAGES_H
#define GS_CORE_STORAGE_CHECKPOINT_IMAGES_H

#include "checkpoint.h"
#include "description.h"
#include "image.h"
#include "system_internal.h"

// Saving.  media_save_begin brings the description's media up to the
// moment: a quick save commits each writable medium -- the attached images'
// deltas and each ejected one's (reopened, committed, closed cleanly) -- and
// records the generation the checkpoint's disk is at in its entry.
// media_save_end writes the files a consolidated checkpoint carries its
// media in (with `cp`, after the description and before any block): each
// read-only attached disk once, and each ejected disk.  NULL (having said
// why) when a medium cannot be described.
typedef struct media_save media_save_t;
media_save_t *media_save_begin(config_t *cfg, checkpoint_t *cp);
void media_save_end(media_save_t *ms, checkpoint_t *cp);

// Before a restore touches anything: every medium the description names is
// there to be restored.  A quick checkpoint's base must open and be the same
// source and geometry it was saved with, and a reused delta must exist and
// be at the commit generation the checkpoint recorded; nothing is opened
// writable.  False (the checkpoint flagged, the reason printed) when one is
// not.
bool media_probe(checkpoint_t *cp, const machine_desc_t *d);

// A restore, after the destroy and before the build: bring each ejected
// medium the description lists to the checkpoint's state -- a quick
// checkpoint's delta rolled back to the commit it recorded, a consolidated
// one's built afresh and filled from its file (its new instance recorded in
// the entry).  Touches no object.  Fails via checkpoint_set_error.
void media_restore_ejected(machine_desc_t *d, checkpoint_t *cp);

// Build the image a restore's description names at `path` (an image entry):
// a quick checkpoint's over its delta at the recorded commit, a consolidated
// one's afresh, filled from the file the checkpoint carries a read-only disk
// in.  NULL, the checkpoint flagged, when it cannot be.
image_t *media_restore_image(checkpoint_t *cp, const image_medium_t *m, const char *path);

// A restore, once the machine is built and before its blocks load: build
// each attached medium the description names and hand it to its bay.
void media_restore_hold(config_t *cfg, checkpoint_t *cp);

// Restore ONE image from a stream image_checkpoint wrote (its parameters,
// then its storage).  The caller owns it; it is not added to any list.
// NULL, the checkpoint flagged, when it cannot be.
image_t *mac_checkpoint_restore_one_image(checkpoint_t *cp);

#endif // GS_CORE_STORAGE_CHECKPOINT_IMAGES_H
