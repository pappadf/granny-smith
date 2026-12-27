// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// media.h
// A machine's media in its checkpoint.  The description names each of them
// by its parameters (image_medium_t, as image_medium_value writes them): a
// medium in a bay is the entry "<bay>.image" (class image), an ejected one
// an element of the root's `ejected` list (below).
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

#ifndef GS_CORE_STORAGE_MEDIA_H
#define GS_CORE_STORAGE_MEDIA_H

#include "checkpoint.h"
#include "description.h"
#include "image.h"
#include "image_kind.h"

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

// Restore ONE image from a stream image_checkpoint wrote (its parameters,
// then its storage).  The caller owns it; it is not added to any list.
// NULL, the checkpoint flagged, when it cannot be.
image_t *mac_checkpoint_restore_one_image(checkpoint_t *cp);

// === The ejected media =======================================================
//
// The machine's ejected media: a writable disk ejected with writes in its
// delta is closed cleanly and listed in the machine's description (its
// root's `ejected` list, machine_params.h), as its parameters (image.h's
// image_medium_t: source, kind, geometry, wrapper, delta instance and commit
// generation), so inserting the same file again (same source, same kind) in
// any bay of the machine that takes the kind continues from its current
// state rather than opening a fresh delta.  A checkpoint carries the list
// with the description.

// Hand an image its drive gave up to the list: a writable image with a base
// and at least one block in its delta is closed cleanly and listed; a
// writable one whose delta holds no block is closed and not listed, its
// instance files kept (a quick checkpoint may name them); any other is
// closed.  The image is gone
// either way, and so is the bay's `image` object (its description entry
// with it).
void ejected_release(struct config *cfg, image_t *image);

// The description's entries, oldest first.
int ejected_count(const machine_desc_t *d);
// Entry `i` (a deep copy: image_medium_clear it).  False when there is none
// or it is malformed.
bool ejected_get(const machine_desc_t *d, int i, image_medium_t *out);
// Append an entry (a copy of `m`), or replace entry `i`.  False when out of
// memory.
bool ejected_add(machine_desc_t *d, const image_medium_t *m);
bool ejected_set(machine_desc_t *d, int i, const image_medium_t *m);
void ejected_remove(machine_desc_t *d, int i);

// Reopen entry `i` at its current state, for a save or an export.  The
// caller closes it with image_close_clean.  NULL when it will not open.
image_t *ejected_open(const machine_desc_t *d, int i);

// A bay's insert of `path` as `o` asks (image_open_kind): a writable insert
// of a fresh instance whose source and kind match an entry of the machine's
// list continues the newest such disk, at its current state, and drops the
// entry; anything else opens afresh.  NULL (the reason in `err`) when the
// file cannot be opened.
image_t *media_insert_open(struct config *cfg, const char *path, const image_open_opts_t *o, char *err, size_t err_cap);

// === The drive-activity lights ===============================================
//
// The status bar's HD / FD / CD lights, derived from the per-image I/O
// counters disk_read_data / disk_write_data keep (image.h reads, writes).
// The hot path does one increment per call and nothing else; a host samples
// the per-kind sums once per tick, and this turns them into a light state
// that stays on for a minimum visible time and changes only on an edge --
// so the page hears about a light when it changes, not per block.

// Which light.  Values cross to JS (Module.onDriveActivity) as ints.
typedef enum { DRIVE_KIND_HD = 0, DRIVE_KIND_FD = 1, DRIVE_KIND_CD = 2, DRIVE_KIND_COUNT } drive_kind_t;

typedef enum {
    DRIVE_LIGHT_IDLE = 0,
    DRIVE_LIGHT_READ = 1,
    DRIVE_LIGHT_WRITE = 2,
} drive_light_t;

// A light stays on at least this long after the last transfer, so a single
// block is visible (and a stream of them is one steady light).
#define DRIVE_LIGHT_MIN_MS 100.0

typedef struct drive_activity {
    bool primed; // a first sample has set the baselines
    uint64_t reads[DRIVE_KIND_COUNT]; // the sums at the last sample
    uint64_t writes[DRIVE_KIND_COUNT];
    drive_light_t light[DRIVE_KIND_COUNT];
    double lit_until_ms[DRIVE_KIND_COUNT]; // on until then (any transfer)
    double write_until_ms[DRIVE_KIND_COUNT]; // "write" until then
} drive_activity_t;

// Advance the lights to `now_ms` given the current per-kind counter sums.
// Returns a bitmask (1 << kind) of the lights that changed.  The first call
// only sets the baselines; a sum that went DOWN (an image was closed) is a
// new baseline, not activity.  Writing outranks reading while both happen.
unsigned drive_activity_update(drive_activity_t *a, const uint64_t reads[DRIVE_KIND_COUNT],
                               const uint64_t writes[DRIVE_KIND_COUNT], double now_ms);

#endif // GS_CORE_STORAGE_MEDIA_H
