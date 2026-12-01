// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// fs_layout.h
// Which file a disk block belongs to, and what comes after it: the index
// the disk thread's file-aware read-ahead uses (disk_io.h).  Built once per
// disk from the file-system readers that already exist -- the partition
// map, then each HFS / HFS+ volume through hfs_foreach_extent -- so it is
// another view of what those readers load, not a second parser.
//
// Offsets are bytes of the disk the source holds.  A stale index (the
// guest has written the catalog since) is safe: it can only mispredict.

#ifndef GS_FS_LAYOUT_H
#define GS_FS_LAYOUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct peel_source source_t; // source.h's byte source, without peeler.h

// The forks an extent can belong to.
enum { LAYOUT_DATA = 0, LAYOUT_RSRC = 1, LAYOUT_META = 2 };

// One extent: `len` bytes at `disk_off`, `logical_off` bytes into fork
// `fork` of file `file` (an index into the layout's files).
typedef struct {
    uint64_t disk_off, len;
    uint64_t logical_off;
    uint32_t file;
    uint8_t fork;
} layout_extent_t;

// One file: its folder, and its extents per fork (a run of the layout's
// extents in logical order).  Files are in catalog order: a folder's files
// are adjacent, in name order.
typedef struct {
    uint32_t dir; // parent folder's id; 0 for the file system's own files
    uint32_t first[3], count[3]; // per fork (LAYOUT_DATA / RSRC / META)
} layout_file_t;

typedef struct fs_layout {
    layout_extent_t *ext; // in file order: file, fork, logical offset
    size_t n_ext;
    uint32_t *by_disk; // indices into ext, sorted by disk_off
    layout_file_t *files;
    size_t n_files;
    size_t volumes; // file systems indexed
} fs_layout_t;

// Index every HFS / HFS+ volume of the disk `src` holds: a bare volume, or
// the partitions of an Apple partition map.  NULL when there is nothing to
// index (no volume a reader opens) or on allocation failure.
fs_layout_t *fs_layout_build(source_t *src);
void fs_layout_free(fs_layout_t *l);

// The extent holding disk byte `off`, or NULL.
const layout_extent_t *fs_layout_find(const fs_layout_t *l, uint64_t off);

// Add the disk ranges holding fork `fork` of file `file` from logical offset
// `from` for up to `window` bytes, calling `fn` per range.
typedef void (*layout_range_fn)(void *ctx, uint64_t disk_off, uint64_t len);
void fs_layout_fork_ranges(const fs_layout_t *l, uint32_t file, uint8_t fork, uint64_t from, uint64_t window,
                           layout_range_fn fn, void *ctx);

#endif // GS_FS_LAYOUT_H
