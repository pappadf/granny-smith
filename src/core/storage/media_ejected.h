// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// media_ejected.h
// The machine's ejected media: a writable disk ejected with writes in its
// delta is closed cleanly and listed here, so inserting the same file again
// (same source, same kind) continues from its current state rather than
// opening a fresh delta.  A checkpoint carries the list in its description's
// media section, and each entry's storage as its file "ejected.<i>"
// (checkpoint_images.h).

#ifndef GS_CORE_STORAGE_MEDIA_EJECTED_H
#define GS_CORE_STORAGE_MEDIA_EJECTED_H

#include "image.h"
#include "image_kind.h"

#include <stdbool.h>

struct config;

// One ejected medium: the path it was opened from (a hint), the key of the
// source that path opened, the kind it was held as, and its delta instance.
typedef struct ejected_entry {
    char *name;
    char *key;
    image_kind_t kind;
    char *instance;
} ejected_entry_t;

// Hand an image its drive gave up to the list: a writable image with a base
// and at least one block in its delta is closed cleanly and listed; any
// other is closed.  The image is gone either way.
void ejected_release(struct config *cfg, image_t *image);

// Append an entry (copies the strings).  False when out of memory.
bool ejected_add(struct config *cfg, const char *name, const char *key, image_kind_t kind, const char *instance);

// The entries, oldest first.
int ejected_count(const struct config *cfg);
const ejected_entry_t *ejected_at(const struct config *cfg, int i);

// Remove the newest entry for `key` and `kind` and return its instance
// (malloc'd; the caller frees), or NULL when none matches.
char *ejected_take(struct config *cfg, const char *key, image_kind_t kind);

// Drop every entry (the machine ends; the deltas stay where they are).
void ejected_free(struct config *cfg);

// Reopen entry `i` writable at its current state, for a save or an export.
// The caller closes it with image_close_clean.  NULL when it will not open.
image_t *ejected_open(const struct config *cfg, int i);

// Install the insert hook (image_kind_set_ejected_lookup) that consults the
// running machine's list.
void ejected_install_lookup(void);

#endif // GS_CORE_STORAGE_MEDIA_EJECTED_H
