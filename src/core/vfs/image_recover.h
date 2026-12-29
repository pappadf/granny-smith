// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_recover.h
// Recovery of a damaged Macintosh disk image: finds the HFS volume an image
// holds by the evidence of the volume itself, and serves the disk with what
// is missing around it put back -- in memory; the file is never written.
//
// It runs as the last step of format_unwrap, so everything that opens an
// image (a drive, the Filesystem tab, files.*) sees the same disk.  What a
// volume needs to be a disk the ROM can start from (a partition map, a
// driver) is the wrapper's business (image_wrap.h); this layer gives it a
// sound volume at a known place.
//
// Repairs, each only when the volume proves itself by a consistent Master
// Directory Block and a readable catalog:
//   - a volume whose map is missing or damaged, or behind foreign bytes, is
//     found by its MDB and served alone;
//   - a damaged MDB is replaced from the alternate MDB, or its signature put
//     back;
//   - boot blocks without their "LK" signature get it back; missing ones are
//     replaced by the copy the volume's own System file carries ('boot' 1);
//   - a volume that names no System Folder, but has exactly one, gets it
//     named;
//   - a file cut inside its last sector is filled up, and a floppy image
//     longer or shorter than its volume gets the floppy's size.
// A sound image comes back untouched, and so does any disk that is not HFS.
// See docs/internals/core/vfs/image_recover.md.

#ifndef IMAGE_RECOVER_H
#define IMAGE_RECOVER_H

#include "source.h"

#include <stddef.h>

// The disk `disk` (a decoded image: no container layers) with its damage
// repaired, as a new source, or NULL when nothing was to be repaired.
// `note` gets what was found, in plain words for the user: what was repaired,
// or -- also when NULL comes back -- why a system the disk holds cannot start.
// "" when there is nothing to say.
source_t *image_recover(source_t *disk, char *note, size_t note_cap);

#endif // IMAGE_RECOVER_H
