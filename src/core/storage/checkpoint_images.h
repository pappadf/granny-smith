// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint_images.h
// A machine's media in its checkpoint.  The checkpoint's description lists
// them (what the machine is built with), each as its parameters
// (image_medium_t): every attached image with the image node of the bay
// that holds it, then the ejected media (media_ejected.h).
//
// Where each medium's disk is:
//   - a writable attached image's storage is its image node's block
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
#include "image.h"
#include "system_internal.h"

// One attached medium as the description names it: its parameters and the
// path of the image node of the bay that holds it.
typedef struct media_entry {
    image_medium_t m;
    char *block;
} media_entry_t;

typedef struct media_list {
    uint32_t n_images;
    media_entry_t *images;
    uint32_t n_ejected;
    image_medium_t *ejected;
} media_list_t;

// Read the description's media section (`len` bytes): NULL when it is
// malformed or a count is out of range.  media_list_free frees it.
media_list_t *media_list_parse(const uint8_t *data, size_t len);
void media_list_free(media_list_t *m);

// Saving.  media_save_begin describes the machine's media as the
// description's media section (*tail, malloc'd, the caller's).  A quick save
// commits each writable medium first -- the attached images' deltas and each
// ejected one's (reopened, committed, closed cleanly) -- so the description
// records the generation the checkpoint's disk is at.  media_save_end writes
// the files a consolidated checkpoint carries its media in (with `cp`, after
// the description and before any part): each read-only attached disk once,
// and each ejected disk.  NULL (having said why) when a medium cannot be
// described.
typedef struct media_save media_save_t;
media_save_t *media_save_begin(config_t *cfg, checkpoint_t *cp, uint8_t **tail, size_t *tail_len);
void media_save_end(media_save_t *ms, checkpoint_t *cp);

// The restore's side, once the machine is built and before its blocks load:
// build each attached medium the description lists and hand it to the bay
// whose image node its entry names (image_node_hold; a writable one's
// storage is that node's block, a read-only one's is its base or the file
// the checkpoint carries it in), and bring each ejected one to the
// checkpoint's state onto the machine's ejected list.  Fails loudly via
// checkpoint_set_error.
void media_restore_hold(config_t *cfg, checkpoint_t *cp, const media_list_t *m);

// Restore ONE image from a stream image_checkpoint wrote (its parameters,
// then its storage).  The caller owns it; it is not added to any list.
// NULL, the checkpoint flagged, when it cannot be.
image_t *mac_checkpoint_restore_one_image(checkpoint_t *cp);

// Before a restore touches anything: every medium the description names is
// there to be restored.  A quick checkpoint's base must open and be the same
// source and geometry it was saved with, and a reused delta must exist and
// be at the commit generation the checkpoint recorded; nothing is opened
// writable.  False (the checkpoint flagged, the reason printed) when one is
// not.
bool mac_checkpoint_probe_images(checkpoint_t *cp, const media_list_t *m);

#endif // GS_CORE_STORAGE_CHECKPOINT_IMAGES_H
