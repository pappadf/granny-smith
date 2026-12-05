// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint_images.h
// Family-agnostic save/restore of the machine's tracked images into a checkpoint stream.
// The logic is in no way family-specific (it serialises the generic image
// list), so it lives in core for every machine substrate and for the
// restore's own probe (system.c).

#ifndef GS_CORE_STORAGE_CHECKPOINT_IMAGES_H
#define GS_CORE_STORAGE_CHECKPOINT_IMAGES_H

#include "checkpoint.h"
#include "image.h"
#include "system_internal.h"

// Save the image list: the "images" part (count + each image's metadata),
// and each image's storage as its own part, "images.<i>".
void mac_checkpoint_save_images(config_t *cfg, checkpoint_t *cp);

// Restore the image list and re-attach each image to the tracked list.  Fails
// loudly via checkpoint_set_error on partial reads / failed opens.
void mac_checkpoint_restore_images(config_t *cfg, checkpoint_t *cp);

// Restore ONE image (the metadata + storage blob written by image_checkpoint)
// and reopen it as the kind it was saved as (image_open_kind).  Consumes its
// stream bytes even on failure (returns NULL + marks the checkpoint errored) so
// the caller's stream stays aligned.  The caller owns the returned image — it
// is NOT added to the tracked list here, so a device (the Lisa ProFile) can
// attach it directly.
image_t *mac_checkpoint_restore_one_image(checkpoint_t *cp);

// Before a restore touches anything: every image the checkpoint names is
// there to be restored.  A quick checkpoint's base must open and be the same
// source it was saved with, and a reused delta's files must exist; nothing
// is opened writable.  False (the checkpoint flagged, the reason printed)
// when one is not.
bool mac_checkpoint_probe_images(checkpoint_t *cp);

#endif // GS_CORE_STORAGE_CHECKPOINT_IMAGES_H
