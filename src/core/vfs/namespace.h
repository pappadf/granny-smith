// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// namespace.h
// The namespace: something that lists paths and opens their forks as byte
// sources.  A partition map, an HFS/HFS+ or UFS volume and an archive are
// each a namespace over a source (source.h); a file a namespace opens is a
// source another namespace can be opened on.  Alternating the two is all
// nesting is: roms.zip/System 7.sit/Disk.img/partition1/System.
//
// This is the format-facing half of the VFS backend (vfs.h): image_vfs.c
// turns a path into namespace calls and adds the synthetic resource tree
// on top of any namespace whose files have resource forks.
// See docs/internals/core/vfs/namespace.md.

#ifndef GS_NAMESPACE_H
#define GS_NAMESPACE_H

#include "common.h"
#include "fs_hfs.h"
#include "fs_iso9660.h"
#include "fs_mfs.h"
#include "source.h"

#include <stdatomic.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// One directory entry.
typedef struct {
    char name[256]; // UTF-8 leaf name; a '/' inside an HFS name is spelled ':'
    bool is_dir;
    uint64_t data_size, rsrc_size;
    uint32_t mtime; // Unix seconds, 0 if unknown
    uint32_t type, creator; // Mac file type and creator
    uint16_t finder_flags;
    bool has_finder_info; // the file has Finder info (a GS_FORK_FINFO fork)
    source_tier_t tier; // cost of opening this entry's data fork
} ns_dirent_t;

typedef struct ns ns_t;

// Paths are '/'-separated and relative to the namespace root ("" is the
// root).  Every method returns 0 / a count, or a negative errno.
typedef struct {
    const char *kind; // "apm", "hfs", "ufs", "zip", ...: the format shown to users
    // List directory `path` into out[0..cap); *count gets the total number
    // of entries (which may exceed cap: call again with a bigger buffer).
    int (*list)(ns_t *ns, const char *path, ns_dirent_t *out, int cap, int *count);
    int (*stat)(ns_t *ns, const char *path, ns_dirent_t *out);
    // Open one fork of the file at `path`.  NULL with *err.
    source_t *(*open)(ns_t *ns, const char *path, source_fork_t fork, int *err);
    void (*close)(ns_t *ns);
} ns_ops_t;

struct ns {
    const ns_ops_t *ops;
    void *ctx;
    source_t *src; // the source it was opened on (retained)
    atomic_int refs; // the opener's, plus one per source it has handed out (released on any thread)
};

// Allocate a namespace over `src` (retained), with one reference.  NULL on
// OOM (ctx is not freed).
ns_t *ns_new(const ns_ops_t *ops, void *ctx, source_t *src);
// References: a source a namespace opens holds one, so the file outlives
// the mount that listed it.  The last release closes (and releases src).
ns_t *ns_retain(ns_t *ns);
void ns_release(ns_t *ns);
// The opener's release.  NULL-safe.
void ns_close(ns_t *ns);

// Convenience wrappers over the ops.
int ns_list(ns_t *ns, const char *path, ns_dirent_t **out, int *count); // malloc'd array
int ns_stat(ns_t *ns, const char *path, ns_dirent_t *out);
source_t *ns_open(ns_t *ns, const char *path, source_fork_t fork, int *err);

// Register the namespace formats (a disk, and every peeler archive) with
// the format registry.  Idempotent.
void ns_register_formats(void);

// === The namespace formats ==================================================
//
// Each opener takes a source and returns a namespace, or NULL when the
// source is not that format.  The registry (format_registry.h) chooses.

// A disk image: its Apple Partition Map, or a bare volume exposed as one
// synthetic "partition1".  Entries at the root are "partitionN"; inside one
// is that partition's filesystem (HFS/HFS+/UFS), when it holds one we read.
ns_t *ns_open_disk(source_t *src);

// An archive peeler reads (sit, cpt, zip, and the wrappers hqx, bin, gz):
// the member tree, two-fork members with their resource forks and Finder
// info.  `format` is the peeler format name.  Members are named and matched
// as below.
ns_t *ns_open_archive(source_t *src, const char *format);

// One host file with its forks, for `<file>/rsrc` and `<file>/finf`: the root
// lists the file at host path `path` alone, under its own name.  `rsrc` is its
// resource fork (retained).  Holds no file open.
ns_t *ns_open_host_forks(const char *path, source_t *rsrc);

// Whether archive format `format` (a peeler format name) stores member names
// in MacRoman: the Mac formats (sit, cpt, hqx, bin).  Their names are shown
// in UTF-8, a '/' inside one as ':' (mac_name_to_vfs), and matched as the
// Finder matches them (mac_name_eq).  Zip, tar and gzip names are shown as
// stored and matched exactly.
bool ns_archive_names_are_macroman(const char *format);

// The VFS path of peeler entry path `raw` in an archive of `format`, into
// `out` (NUL-terminated, truncated to `cap`).  Each component goes through
// mac_name_to_vfs when the format's names are MacRoman, else is copied.
void ns_archive_member_path(const char *format, const char *raw, char *out, size_t cap);

// Whether member path `vpath` (as ns_archive_member_path spells it) is the
// path `want` (no leading or trailing '/'), component by component.
bool ns_archive_member_eq(const char *format, const char *vpath, const char *want);

// What a namespace is, for listings: a disk's "APM" / "HFS" / "UFS", an
// archive's peeler format ("zip", "sit", "bin", ...).  NULL when `ns` is
// not that kind.
const char *ns_disk_kind(ns_t *ns);
const char *ns_archive_format(ns_t *ns);

// Components a namespace path may have; the VFS resolver's own cap
// (VFS_MAX_COMPONENTS in vfs.h), so no layer refuses a path for depth that
// another accepted.
#define GS_NS_MAX_COMPONENTS 128

// Path helpers for implementations: split `path` into components (at most
// `max`, in `buf`), ignoring empty ones.  Returns the count, or -ENAMETOOLONG.
int ns_split(const char *path, char *buf, size_t buf_cap, const char **comps, int max);

// Finder info (32 bytes: FInfo + FXInfo) with the type, creator and flags
// set, the rest zero -- for formats that record only those.
void ns_finder_info(uint32_t type, uint32_t creator, uint16_t flags, uint8_t out[GS_FINDER_INFO_SIZE]);

// === Filesystems inside a disk namespace =====================================
//
// The disk namespace (ns_open_disk) reads every partition's filesystem
// through one fs_ops_t, so its methods do not branch on HFS vs UFS; each
// reader (fs_hfs.c, fs_mfs.c, fs_ufs.c, fs_iso9660.c) exports its own.

// A looked-up path or directory entry, filesystem-neutral.
typedef struct fs_entry {
    char name[256];
    bool is_dir;
    uint64_t size; // data bytes (files; 0 for directories)
    uint64_t rsrc_size; // resource fork bytes (0: none)
    uint32_t mtime; // modification time, Unix seconds (0: unknown)
    // What opendir and read take: a CNID (HFS), an inode (UFS), an extent
    // and size (ISO 9660, packed), a directory index (MFS).
    uint64_t id;
    hfs_fork_t data_fork; // HFS only
    hfs_fork_t rsrc_fork; // HFS only
    mfs_dirent_t mfs; // MFS only
    iso_dirent_t iso; // ISO 9660 only
    uint8_t finder_info[GS_FINDER_INFO_SIZE]; // HFS, MFS, ISO 9660 (Apple extensions)
    bool has_finder_info;
} fs_entry_t;

// A filesystem reader as the disk namespace drives it.
typedef struct fs_ops {
    const char *name; // "HFS" / "UFS" / "MFS" / "ISO"
    bool forks; // files can have a resource fork
    uint64_t root_id;
    void *(*open)(source_t *src, uint64_t off, uint64_t size);
    void (*close)(void *vol);
    int (*lookup)(void *vol, const char *const *comp, size_t nc, fs_entry_t *out);
    void *(*opendir)(void *vol, uint64_t dir_id);
    int (*readdir)(void *iter, fs_entry_t *out); // 1 = entry, 0 = end, <0 = error
    void (*closedir)(void *iter);
    int (*read)(void *vol, const fs_entry_t *file, source_fork_t fork, uint64_t off, void *buf, size_t n,
                size_t *nread);
} fs_ops_t;

// A Mac (1904-based) date as Unix seconds; 0 -- unknown -- for an unset date
// or one before 1970, which Unix seconds cannot carry.
static inline uint32_t fs_unix_time(uint32_t mac) {
    return mac > MAC_EPOCH_UNIX_OFFSET ? (uint32_t)mac_to_unix64(mac) : 0;
}

// The readers' tables.
extern const fs_ops_t hfs_fs_ops;
extern const fs_ops_t mfs_fs_ops;
extern const fs_ops_t ufs_fs_ops;
extern const fs_ops_t iso_fs_ops;

#endif // GS_NAMESPACE_H
