// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// media_ejected.h
// The machine's ejected media: a writable disk ejected with writes in its
// delta is closed cleanly and listed here, as its parameters (image.h's
// image_medium_t: source, kind, geometry, wrapper, delta instance and commit
// generation), so inserting the same file again (same source, same kind) in
// any bay of the machine that takes the kind continues from its current
// state rather than opening a fresh delta.  A checkpoint carries the list in
// its description's media section (checkpoint_images.h).

#ifndef GS_CORE_STORAGE_MEDIA_EJECTED_H
#define GS_CORE_STORAGE_MEDIA_EJECTED_H

#include "image.h"
#include "image_kind.h"

#include <stdbool.h>
#include <stddef.h>

struct config;

// Hand an image its drive gave up to the list: a writable image with a base
// and at least one block in its delta is closed cleanly and listed; a
// writable one whose delta holds no block is closed and its instance files
// (delta and journal) deleted; any other is closed.  The image is gone
// either way.
void ejected_release(struct config *cfg, image_t *image);

// Append an entry (a copy of `m`).  False when out of memory.
bool ejected_add(struct config *cfg, const image_medium_t *m);

// The entries, oldest first.  An entry may be updated in place (a quick save
// records its new commit generation).
int ejected_count(const struct config *cfg);
image_medium_t *ejected_at(const struct config *cfg, int i);

// Drop every entry (the machine ends; the deltas stay where they are).
void ejected_free(struct config *cfg);

// Reopen entry `i` at its current state, for a save or an export.  The
// caller closes it with image_close_clean.  NULL when it will not open.
image_t *ejected_open(const struct config *cfg, int i);

// A bay's insert of `path` as `o` asks (image_open_kind): a writable insert
// of a fresh instance whose source and kind match an entry of the machine's
// list continues the newest such disk, at its current state, and drops the
// entry; anything else opens afresh.  NULL (the reason in `err`) when the
// file cannot be opened.
image_t *media_insert_open(struct config *cfg, const char *path, const image_open_opts_t *o, char *err, size_t err_cap);

#endif // GS_CORE_STORAGE_MEDIA_EJECTED_H
