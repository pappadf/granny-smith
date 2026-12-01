// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_hfs.h
// Read-only HFS / HFS+ catalog walker.  Given an image_t plus the byte
// offset and size of a partition, opens the volume (classic HFS Master
// Directory Block or an HFS Plus Volume Header), loads the catalog file
// into RAM, and exposes path-lookup, directory-enumerate, and fork-read
// entry points for the image_vfs backend.  HFS and HFS+ share the same
// opaque handle and public types; hfs_open_source sniffs the on-disk signature
// and routes to the right parser, so callers don't distinguish the two.
//
// Scope:
//   - 400K / 800K / 1.4M floppies with no partition map (partition_offset=0).
//   - HFS and HFS+ partitions inside an APM image, plus HFS+ embedded in a
//     classic HFS wrapper (drEmbedSigWord) and bare HFS+/HFSX volumes.
//   - Data and resource forks via the inline file-record extents (3 for
//     HFS, 8 for HFS+) plus the extents-overflow file for fragmented forks.
//   - MacRoman (HFS) / UTF-16 (HFS+) -> UTF-8 transcoding on enumeration.

#pragma once

#ifndef IMAGE_HFS_H
#define IMAGE_HFS_H

#include "image.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Root directory CNID per HFS convention.
#define HFS_ROOT_ID 2

// Volume signature words at offset 0 of the MDB / Volume Header.
#define HFS_SIG_BD 0x4244 // "BD" — classic HFS Master Directory Block
#define HFS_SIG_HP 0x482B // "H+" — HFS Plus Volume Header
#define HFS_SIG_HX 0x4858 // "HX" — HFSX Volume Header

// Inline extents captured in a catalog file record: HFS uses exactly 3,
// HFS+ uses 8.  HFS_FORK_EXTENTS sizes the fork descriptor's array so a
// single shared type holds both; classic HFS leaves the trailing 5 zero.
#define HFS_INLINE_EXTENTS 3
#define HFS_FORK_EXTENTS   8

// Fork descriptor extracted from a catalog file record.  `file_id` and
// `fork_type` are needed so hfs_read_fork can look up the rest of a
// fragmented fork's extents in the Extents Overflow file when the inline
// extents don't cover the whole logical_size.  fork_type uses the HFS
// convention shared by HFS+: 0x00 = data fork, 0xFF = resource fork.
typedef struct hfs_fork {
    uint64_t logical_size;
    uint32_t file_id; // CNID of the owning file (0 for ad-hoc forks)
    uint8_t fork_type; // 0x00 = data, 0xFF = resource
    struct {
        uint32_t start_ablock; // allocation block number within volume
        uint32_t num_ablocks;
    } extents[HFS_FORK_EXTENTS];
} hfs_fork_t;

// One catalog entry as seen by VFS-level callers.  `name` is UTF-8.
typedef struct hfs_dirent {
    char name[256];
    bool is_dir;
    uint32_t cnid; // folder or file CNID
    uint32_t valence; // directory entry count (dirs only)
    hfs_fork_t data_fork; // files only
    hfs_fork_t rsrc_fork; // files only
    uint8_t finder_info[32]; // 16 bytes FInfo + 16 bytes FXInfo (files)
    uint32_t mod_date; // modification date, Mac seconds since 1904 (0 if unset)
} hfs_dirent_t;

// Opaque volume handle.
typedef struct hfs_volume hfs_volume_t;

// Open an HFS or HFS+ volume over a byte source holding the disk (retained
// by the volume): an image (image_source), a file inside another volume,
// an archive member.  `partition_byte_offset` is the byte offset within the
// disk at which the volume starts (0 for a bare floppy; start_block*512 for
// an APM partition).  `partition_byte_size` caps reads.  Returns NULL on any
// error (not HFS, malformed catalog, OOM).
typedef struct peel_source source_t; // source.h's byte source, without peeler.h
hfs_volume_t *hfs_open_source(source_t *src, uint64_t partition_byte_offset, uint64_t partition_byte_size);

// Release a volume and all cached state.  Safe on NULL.
void hfs_close(hfs_volume_t *vol);

// Retrieve the on-disk volume name (UTF-8).  Valid for the volume's lifetime.
const char *hfs_volume_name(const hfs_volume_t *vol);

// How many B-tree leaf records (catalog and extents overflow) the open
// dropped as malformed; each tree also logs its count.  The files or
// extents they describe are not reachable.
size_t hfs_malformed_records(const hfs_volume_t *vol);

// Look up a file or folder by path components (UTF-8).  `nc == 0` returns the
// root folder record.  Returns 0 on hit and populates *out, -ENOENT on miss,
// or a negated errno on error.
int hfs_lookup(hfs_volume_t *vol, const char *const *components, size_t nc, hfs_dirent_t *out);

// Directory iterator.  Caller must pair opendir_cnid with closedir_iter.
typedef struct hfs_dir_iter hfs_dir_iter_t;

hfs_dir_iter_t *hfs_opendir_cnid(hfs_volume_t *vol, uint32_t parent_cnid);
int hfs_readdir_next(hfs_dir_iter_t *iter, hfs_dirent_t *out); // 1=entry, 0=eof, <0 err
void hfs_closedir_iter(hfs_dir_iter_t *iter);

// Read `n` bytes from a fork starting at logical offset `off`.  Bytes past
// the fork's logical size read as zero.  Returns 0 on success with *nread
// set to the number of bytes filled (may be less than `n` near EOF);
// returns a negated errno on read failure.
int hfs_read_fork(hfs_volume_t *vol, const hfs_fork_t *fork, uint64_t off, void *buf, size_t n, size_t *nread);

// Every extent of every file on the volume, for an index from disk
// blocks back to files (fs_layout.h): files in catalog order (parent
// folder, then name: the order a folder's files are opened in at start-up),
// each file's data fork then its resource fork, each fork's extents in
// logical order (inline, then the extents-overflow file's), and last the
// catalog and extents-overflow files themselves (fork HFS_EXTENT_META, cnid
// 4 and 3, parent 0).  `disk_off` is a byte offset in the source the
// volume was opened over; an extent is clipped to its fork's logical size.
#define HFS_EXTENT_DATA 0
#define HFS_EXTENT_RSRC 1
#define HFS_EXTENT_META 2
typedef void (*hfs_extent_fn)(void *ctx, uint32_t cnid, uint32_t parent, uint8_t fork, uint64_t logical_off,
                              uint64_t disk_off, uint64_t len);
int hfs_foreach_extent(hfs_volume_t *vol, hfs_extent_fn fn, void *ctx);

#endif // IMAGE_HFS_H
