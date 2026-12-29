// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_volume.h
// The one "what is on this disk" classifier: an Apple Partition Map, or a
// bare HFS, HFS Plus, HFSX, MFS, UFS or ISO 9660 volume, from the disk's
// first bytes.  The format registry's disk detector, the VFS disk
// namespace, files.identify, the bare-volume wrapper's sniff and the UDIF
// writer's block-table name all ask it, so a disk one of them claims is one
// the others recognise too.  Each test is the signature check of the
// module that opens that kind (image_apm, and the VFS readers fs_hfs, fs_mfs, fs_ufs,
// fs_iso9660), under the same minimum size, so a disk classified here
// is one its opener does not refuse on sight.

#ifndef IMAGE_VOLUME_H
#define IMAGE_VOLUME_H

#include "image.h"
#include "mac_disk_layout.h"
#include "source.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// What a disk (or a partition) starts with.
typedef enum {
    VOL_NONE = 0,
    VOL_APM, // an Apple Partition Map at block 1
    VOL_HFS, // "BD" at 1024
    VOL_HFSPLUS, // "H+" at 1024
    VOL_HFSX, // "HX" at 1024
    VOL_MFS, // 0xD2D7 at 1024
    VOL_UFS, // the big-endian UFS magic in the superblock at 8192
    VOL_ISO, // an ISO 9660 primary volume descriptor at 32 KiB
} volume_kind_t;

// A classification: the kind, and whether an ISO 9660 descriptor is
// present too (always for VOL_ISO; for an APM or HFS-family disk, a hybrid
// disc with both sides).
typedef struct {
    volume_kind_t kind;
    bool iso;
} volume_sniff_t;

// Bytes of head that answer every test (the ISO descriptor is the last).
#define VOLUME_SNIFF_HEAD (ISO9660_VD_OFF + 2048u)

// Classify a disk or volume of `size` bytes from `len` bytes of its head.
// A test whose bytes lie beyond `len`, or whose kind needs a volume larger
// than `size`, answers no.  Precedence: APM, the HFS family, UFS, MFS,
// then ISO 9660.
volume_sniff_t volume_sniff(const uint8_t *head, size_t len, uint64_t size);

// The same for `size` bytes of `src` at `off` (reads up to
// VOLUME_SNIFF_HEAD bytes).  VOL_NONE when the head cannot be read.
volume_sniff_t volume_sniff_source(source_t *src, uint64_t off, uint64_t size);

// True for VOL_HFS, VOL_HFSPLUS and VOL_HFSX.
bool volume_kind_is_hfs(volume_kind_t kind);

// "APM", "HFS", "HFS+", "HFSX", "MFS", "UFS", "ISO 9660"; NULL for VOL_NONE.
const char *volume_kind_label(volume_kind_t kind);

// The length in 512-byte blocks an HFS, HFS Plus or HFSX volume header
// (`hdr`: the 512 bytes at MAC_VOLUME_HEADER_OFF) says its volume has --
// for HFS the allocation blocks plus the alternate MDB and reserved block
// after them.  0 when `hdr` is no such header or names an allocation block
// size that is not a whole number of 512-byte blocks.
uint64_t volume_hfs_blocks(const uint8_t hdr[512]);

// === The bare-volume wrapper's sniffs (image_wrap.h) ========================
//
// Which images the wrapper wraps, and how long a trimmed volume really is.

// True when the first `len` bytes of an image (at least 1536) look like a
// bare HFS or HFS+ volume: a volume header at 1024 ('BD' or 'H+'), and
// neither a Driver Descriptor Map at 0 nor a partition map at 512.
bool image_wrap_is_bare_volume(const uint8_t *head, size_t len);

// The length, in 512-byte blocks, the volume whose first `len` bytes (at
// least 1536) are at `vol` says it has: for HFS the allocation blocks plus
// the alternate MDB and the reserved block after them, for HFS+ its
// totalBlocks.  0 when there is no volume header there or it is malformed.
// An image cut short of this (a trimmed archive download) is opened at this
// length — see image_wrap_extended_blocks.  Pure: exposed for the unit suite.
uint64_t image_wrap_volume_blocks(const uint8_t *vol, size_t len);

// True when the first `len` bytes of an image (block 0 on) show a partition
// map with no driver — block 0 is not a DDM or is one naming no drivers, and
// no map entry is an Apple_Driver* — and exactly one Apple_HFS partition.
// That partition's start and length (512-byte blocks) are returned through
// `start` / `blocks`.  `len` must cover the whole map (a map longer than the
// buffer is rejected).  Pure: exposed for the unit suite.
bool image_wrap_find_driverless_hfs(const uint8_t *head, size_t len, uint64_t *start, uint64_t *blocks);

// The Apple_HFS partitions a disk's map lists: their extents in `parts`
// (up to `max`), and how many there are.  0 when the map cannot be relied on
// -- none, cut short, or an extent outside the disk -- or belongs to A/UX, which
// reads it itself.
int image_wrap_list_hfs(const uint8_t *head, size_t len, uint64_t raw_blocks, image_wrap_part_t *parts, int max);

// Reads `size` bytes at byte `offset` of an image's own file; false on a
// short read.
typedef bool (*image_wrap_read_fn)(void *ctx, uint64_t offset, uint8_t *buf, size_t size);

// True when the ROM finds a driver on the disk: a Driver Descriptor Map
// counting in the drive's own blocks (`unit` bytes: 512 on a hard disk, 2048
// on a CD-ROM drive), with a descriptor that names code inside the disk.
bool image_wrap_has_driver(image_wrap_read_fn read, void *ctx, uint64_t raw_blocks, uint32_t unit);

// True when the HFS volume at byte `offset` can start a Macintosh: boot
// blocks, and a System Folder named in its header.
bool image_wrap_can_start(image_wrap_read_fn read, void *ctx, uint64_t offset);

// The length, in 512-byte blocks, an image of `raw_blocks` blocks is to be
// opened at.  An HFS volume the wrapper would present (bare, or the HFS
// partition of a driverless disk) whose own header claims more blocks than
// the file holds — an image trimmed of its free tail — gets its claimed
// length, so the guest sees the volume's whole extent; `volume_start` (may
// be NULL) is then where the volume starts (0 for a bare one).  The image
// layer serves the missing tail as zeros with the alternate MDB / volume
// header in its place, the second-last block, and keeps guest writes there
// in the delta like any others (image.c).  Anything else, or an extension
// past IMAGE_WRAP_MAX_EXTEND_BLOCKS, keeps `raw_blocks`.
uint64_t image_wrap_extended_blocks(image_wrap_read_fn read, void *ctx, uint64_t raw_blocks, uint64_t *volume_start);

#endif // IMAGE_VOLUME_H
