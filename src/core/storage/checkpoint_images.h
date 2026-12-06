// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint_images.h
// A machine's media in its checkpoint.  The checkpoint's description lists
// them (what the machine is built with): each attached image's parameters
// and the image node of the bay that holds it, then the ejected media
// (media_ejected.h).  An attached image's storage is that node's block
// (image_class.c); an ejected medium's is a file of the checkpoint's own,
// "ejected.<i>", since it is no object's.  Family-agnostic, so it lives in
// core for every machine and for the restore's own probe (system.c).

#ifndef GS_CORE_STORAGE_CHECKPOINT_IMAGES_H
#define GS_CORE_STORAGE_CHECKPOINT_IMAGES_H

#include "checkpoint.h"
#include "image.h"
#include "system_internal.h"

// One medium as the description names it.  `block` is the path of the object
// whose block an attached image's storage is (NULL for an ejected medium).
typedef struct media_entry {
    char *name;
    uint8_t flags; // IMAGE_CKPT_*
    uint8_t kind; // image_kind_t
    uint64_t raw_size;
    char *instance;
    char *key; // the base's source key
    uint32_t capture_crc;
    char *block;
} media_entry_t;

typedef struct media_list {
    uint32_t n_images;
    media_entry_t *images;
    uint32_t n_ejected;
    media_entry_t *ejected;
} media_list_t;

// Read the description's media section (`len` bytes): NULL when it is
// malformed or a count is out of range.  media_list_free frees it.
media_list_t *media_list_parse(const uint8_t *data, size_t len);
void media_list_free(media_list_t *m);

// Saving.  media_save_begin describes the machine's media as the
// description's media section (*tail, malloc'd, the caller's): each image a
// bay holds, with that bay's image node; it reopens each ejected medium to
// describe it.  media_save_end writes each
// ejected medium's storage as the checkpoint's file "ejected.<i>" (with `cp`,
// after the description and before any part) and closes them cleanly.  NULL
// (having said why) when a medium cannot be described.
typedef struct media_save media_save_t;
media_save_t *media_save_begin(config_t *cfg, uint8_t **tail, size_t *tail_len);
void media_save_end(media_save_t *ms, checkpoint_t *cp);

// The restore's side, once the machine is built and before its blocks load:
// open each attached medium the description lists and hand it to the bay
// whose image node its entry names (image_node_hold; its storage is that
// node's block), and restore each ejected one from its file onto the
// machine's ejected list.  Fails loudly via checkpoint_set_error.
void media_restore_hold(config_t *cfg, checkpoint_t *cp, const media_list_t *m);

// Restore ONE image from a stream image_checkpoint wrote (its metadata, then
// its storage), reopened as the kind it was saved as.  The caller owns it; it
// is not added to any list.  NULL, the checkpoint flagged, when it cannot be.
image_t *mac_checkpoint_restore_one_image(checkpoint_t *cp);

// Before a restore touches anything: every medium the description names is
// there to be restored.  A quick checkpoint's base must open and be the same
// source it was saved with, and a reused delta's files must exist; nothing
// is opened writable.  False (the checkpoint flagged, the reason printed)
// when one is not.
bool mac_checkpoint_probe_images(checkpoint_t *cp, const media_list_t *m);

#endif // GS_CORE_STORAGE_CHECKPOINT_IMAGES_H
