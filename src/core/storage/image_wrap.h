// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_wrap.h
// Volume wrapper: presents an HFS volume the ROM cannot boot as a bootable
// SCSI hard disk, or as a bootable CD.  Two shapes are wrapped:
//   - a bare volume (no Driver Descriptor Map, no partition map, no driver —
//     the shape Mini vMac and most archive.org disk images use);
//   - a driverless partitioned disk (a partition map with one Apple_HFS
//     partition but no driver — the shape Disk Copy / SheepShaver images and
//     many archive.org "hard disk" images use), or one whose driver the ROM
//     cannot load: a damaged Driver Descriptor Map, or one made for the
//     other kind of drive.
// A CD is wrapped only when it can start a Macintosh and has no driver of its
// own: any other disc is the guest's own CD-ROM software's business.
// A synthesised prefix — block 0 DDM, a three-entry Apple Partition Map, and
// the in-tree GSDisk 68k driver — is served in front of the untouched volume
// (for a partitioned disk, in place of its own map: the guest sees the HFS
// partition only).  The file is never modified: the prefix lives in memory,
// and every block at or past it maps to the volume's own storage (base +
// delta) unchanged.
// See docs/internals/core/storage/bare-volume-wrapper.md.

#ifndef IMAGE_WRAP_H
#define IMAGE_WRAP_H

#include "image.h"
#include "image_volume.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Blocks of synthesised prefix in front of the volume: DDM (1) + partition
// map (63) + driver partition (32).  Fixed, so the layout of a wrapped disk
// never depends on the driver's size.
#define IMAGE_WRAP_MAP_START     1u
#define IMAGE_WRAP_MAP_BLOCKS    63u
#define IMAGE_WRAP_DRIVER_START  64u
#define IMAGE_WRAP_DRIVER_BLOCKS 32u
#define IMAGE_WRAP_PREFIX_BLOCKS (IMAGE_WRAP_DRIVER_START + IMAGE_WRAP_DRIVER_BLOCKS)

// The largest volume the GSDisk driver can address, in 512-byte blocks: it
// bounds every request by the partition's size in bytes, held in 32 bits
// (as dCtlPosition is), so the volume must be under 4 GiB.  A larger one is
// not wrapped: image_wrap_apply refuses it, and image_wrap_volume refuses a
// bare volume and leaves a partitioned disk as it is, with a notice.
#define IMAGE_WRAP_MAX_VOLUME_BLOCKS (0x800000u - 1u)

// Build the prefix for a volume of `volume_blocks` 512-byte blocks into
// `out` (IMAGE_WRAP_PREFIX_BLOCKS * 512 bytes).  `build_id` (may be NULL)
// is stamped into the driver.  Pure: exposed for the unit suite.
void image_wrap_build_prefix(uint8_t *out, uint64_t volume_blocks, const char *build_id);

// As image_wrap_build_prefix, carrying the boot fields (pmLgBootStart
// through pmProcessor, and the status bits) of the volume's own map entry
// `hfs_entry` (a 512-byte 'PM' block; NULL for none) into the synthesised
// Apple_HFS entry: an Old World Mac's Open Firmware loads Mac OS X's
// BootX from the partition those fields describe.
void image_wrap_build_prefix_boot(uint8_t *out, uint64_t volume_blocks, const char *build_id, const uint8_t *hfs_entry);

// The prefix of a wrapped disk from its parameters, of either kind of drive.
void image_wrap_build_prefix_for(uint8_t *out, const image_wrap_params_t *p, const char *build_id);

// The driver-partition boot checksum the ROM verifies (pmBootCksum): add
// each byte into a 16-bit sum and rotate it left one bit; 0 becomes 0xFFFF.
uint32_t image_wrap_boot_checksum(const uint8_t *code, size_t len);

// The most a truncated volume is extended by: 1 GiB of 512-byte blocks.
#define IMAGE_WRAP_MAX_EXTEND_BLOCKS (2u * 1024u * 1024u)

// Which images the wrapper wraps, and how long a trimmed volume is, are the
// volume classifier's: image_wrap_is_bare_volume,
// image_wrap_find_driverless_hfs, image_wrap_volume_blocks and
// image_wrap_extended_blocks (image_volume.h).

// image_wrap_volume results.
#define IMAGE_WRAP_NONE       0 // not a shape the wrapper handles; left as is
#define IMAGE_WRAP_BARE       1 // a bare volume, wrapped
#define IMAGE_WRAP_DRIVERLESS 2 // the one HFS partition of a disk without a driver, wrapped
#define IMAGE_WRAP_WHOLE      3 // the same with several HFS partitions: the whole disk, each of them mapped

// Wrap an open 512-byte-block image in place when it is a bare volume or a
// partitioned disk without a driver the ROM can load; for a CD-ROM drive
// (`cd`) only when it can start a Macintosh.  Returns one of the above, or a
// negative errno on allocation failure or a bare volume too large.  Afterwards
// disk_size()/raw_size are the prefix plus the volume; image->storage is unchanged.
int image_wrap_volume(image_t *image, bool cd);

// Whether image_wrap_volume would wrap it.
bool image_wrap_needed(image_t *image, bool cd);

// Wrap an open image from parameters image_wrap_volume found (recorded with
// the medium: image_medium_t.wrap), without reading the disk: a restore's
// way, whatever the disk holds by then.  0, or a negative errno when the parameters do not
// fit the image (or out of memory).
int image_wrap_apply(image_t *image, const image_wrap_params_t *params);

#endif // IMAGE_WRAP_H
