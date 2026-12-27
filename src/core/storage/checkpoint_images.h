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

// Restore ONE image from a stream image_checkpoint wrote (its parameters,
// then its storage).  The caller owns it; it is not added to any list.
// NULL, the checkpoint flagged, when it cannot be.
image_t *mac_checkpoint_restore_one_image(checkpoint_t *cp);

// === The running machine's media: drives, bays, attach, insert ===
#include "drive_activity.h" // DRIVE_KIND_COUNT
#include "image_kind.h"

struct scsi;
struct floppy;

// The running machine's floppy module (its IWM, SWIM, SWIM III or New Age),
// found by role; NULL on a machine with none or with its own (the Lisa's FDC).
struct floppy *system_floppy(void);

// Open `path` as a medium of `kind` (IMAGE_KIND_HD, _CD or _PROFILE) for a
// bay and fill in `slot`: the image handle plus, for a SCSI or ATAPI target,
// the identity the device presents -- a hard disk as the closest catalog
// drive over a base+delta image (wrapped when it is a bare volume), a CD-ROM
// read-only at 2048-byte blocks in the profile's drive, a ProFile at its
// 532-byte block.  slot->unit is left 0 for the caller.  False (and says
// why) when the file cannot be opened.
struct media_slot;
bool system_media_open(image_kind_t kind, const char *path, struct media_slot *slot);
// Attach one opened medium to a SCSI bus at slot->unit.  0 attached (the
// bus owns the handle); <0 refused (the caller closes it).
int system_media_attach_scsi_bus(config_t *cfg, struct scsi *bus, const struct media_slot *slot);

// Why a hard disk cannot come out of its bay now, or NULL when it can: once
// the machine has run an instruction its guest may have the disk mounted,
// and pulling it out from under the Mac crashes it (E4-07).  Before the
// first instruction (a machine being configured) the bay's eject is the
// host's detach.  A disc and a floppy are the guest's to eject (and lock).
const char *system_hd_eject_refusal(void);

// Per-kind (DRIVE_KIND_*) sums of the attached images' read / write call
// counters, for the drive-activity lights (storage/drive_activity.h).
void system_drive_io_counts(uint64_t reads[DRIVE_KIND_COUNT], uint64_t writes[DRIVE_KIND_COUNT]);

// Attach a read-only CD-ROM image on `bus` at `scsi_id`: opens the image,
// registers it as a SCSI device and prints the "Attaching CD-ROM" line.  The
// bus is explicit because a machine can have more than one -- the Apple
// Network Servers' two fast/wide 53C825A channels, where
// `machine.board.pci_bridge[0].scsi[1].bus.attach_cdrom` lands on the second.
// NULL bus: refused (no SCSI).
bool system_attach_scsi_cdrom(struct config *restrict config, struct scsi *bus, const char *filename, int scsi_id);
// Attach a writable SCSI hard disk image (base + delta) on `bus` at `scsi_id`,
// presented as the closest catalog drive.  NULL bus: refused (no SCSI).
bool system_attach_scsi_hd(struct config *restrict config, struct scsi *bus, const char *filename, int scsi_id);

// Typed object-model entry points for disk operations. The typed
// methods (floppy.drives[N].insert, scsi.attach_hd)
// call these directly. Each returns 0 on success, negative on error.
// `writable` is FD_WRITABLE_DEFAULT, 0 or 1: the default mounts writable
// unless the medium records its own write protection (a MOOF capture's
// INFO flag); 0 and 1 are the user's explicit choice and override it.
#define FD_WRITABLE_DEFAULT (-1)
int system_fd_insert(const char *path, int drive, int writable);
int system_hd_attach_on(struct scsi *bus, const char *path, int scsi_id);

// A bus's run-time attach_hd / attach_cdrom configured a device in the bay
// at canonical path `bay`, taking media of `type` (STORAGE_DEV_*): the
// description gains that bay (machine_params.h), so it stays when the
// medium is ejected and a checkpoint rebuilds it.  A bay the description
// already has is left as it is.  False when the description is full.
bool system_storage_add_bay(struct config *cfg, const char *bay, unsigned type);

// Find the first floppy image in `dir_path`, optionally copy it to `dest`,
// and print its path.  0 found, non-zero none (or an I/O error).
int system_find_media(const char *dir_path, const char *dest);

// True when `path` is the delta or journal of an image the machine's bays
// hold open: clearing the checkpoint directory must not pull it away.
bool media_file_in_use(const char *path);

#endif // GS_CORE_STORAGE_CHECKPOINT_IMAGES_H
