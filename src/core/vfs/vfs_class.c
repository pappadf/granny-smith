// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// vfs_class.c
// The directory-level file methods of the `files` node (files.ls / .list /
// .mkdir / .cat); the member table lives with the rest of `files` in
// storage/storage_class.c.  Split out from vfs.c so unit tests linking the
// core path-resolver don't pull in object-model dependencies.

#include "vfs_class.h"
#include "out.h"
#include "vfs.h"

#include "image_vfs.h"
#include "object.h"
#include "value.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Each method delegates to the vfs core API.

value_t files_method_ls(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    const char *path = (argc >= 1 && argv[0].s && *argv[0].s) ? argv[0].s : vfs_get_cwd();
    vfs_dir_t *dir = NULL;
    const vfs_backend_t *be = NULL;
    int rc = vfs_opendir(path, &dir, &be);
    if (rc < 0)
        return val_err("files.ls: cannot open directory '%s': %s", path, strerror(-rc));
    vfs_dirent_t entry;
    int r;
    while ((r = be->readdir(dir, &entry)) > 0)
        out_printf("%s\n", entry.name);
    be->closedir(dir);
    // Surface readdir errors instead of silently truncating the listing.
    if (r < 0)
        return val_err("files.ls: readdir error in '%s': %s", path, strerror(-r));
    // The listing is the answer: nothing to print after it
    return val_none();
}

// `files.list([path])` — like `files.ls`, but returns a structured listing the
// GUI can render instead of printing names to stdout. Result is a list of
//   {name: "...", kind: "file"|"directory", size: <bytes>, rsrc_size: <bytes>,
//    mtime: <secs>, expandable: <bool>}
// maps.  `size` is a Mac file's data fork and `rsrc_size` its resource fork
// (0 where there is none, and on every host file).  `mtime` is the modification time in Unix seconds, 0 when the
// backend does not know it.  `expandable` is true for a file the format registry recognises as an
// image or archive the VFS can descend into -- the GUI routes on it rather
// than guessing from the file's extension.  Descends into disk images and
// archives through the same resolver as `files.ls`, so a bare image path
// lists its partitions and a partition path lists the HFS/UFS volume.
// Read-only throughout. Returns VK_ERROR (falsy via the bridge) when the path
// can't be opened as a directory.
value_t files_method_list(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    const char *path = (argc >= 1 && argv[0].s && *argv[0].s) ? argv[0].s : vfs_get_cwd();
    vfs_dir_t *dir = NULL;
    const vfs_backend_t *be = NULL;
    int rc = vfs_opendir(path, &dir, &be);
    if (rc < 0)
        return val_err("files.list: cannot open directory '%s': %s", path, strerror(-rc));

    value_t *items = NULL;
    size_t len = 0, cap = 0;

    // The directory resolved once for the entries' expandability probes
    // (the open directory holds its mount meanwhile).
    vfs_listing_t listing;
    bool have_listing = vfs_listing_init(&listing, path) == 0;

    vfs_dirent_t entry;
    int r;
    while ((r = be->readdir(dir, &entry)) > 0) {
        // The image backend fills `st` during readdir; the host backend leaves
        // has_stat=false, so stat the child path to classify it (dir vs file)
        // and read its size and mtime.
        uint32_t mode = 0;
        uint64_t size = 0, rsrc_size = 0;
        int64_t mtime = 0;
        char child[VFS_PATH_MAX]; // the entry's path, built once
        bool have_child = snprintf(child, sizeof(child), "%s/%s", path, entry.name) < (int)sizeof(child);
        if (entry.has_stat) {
            mode = entry.st.mode;
            size = entry.st.size;
            rsrc_size = entry.st.rsrc_size;
            mtime = entry.st.mtime;
        } else if (have_child) {
            vfs_stat_t st;
            if (vfs_stat(child, &st) == 0) {
                mode = st.mode;
                size = st.size;
                rsrc_size = st.rsrc_size;
                mtime = st.mtime;
            }
        }
        // Expandable: a non-empty file the registry recognises, read from a
        // bounded probe of its head and tail.  A compressed archive member
        // would have to be decoded to find out: it is left unknown, and
        // files.expandable decides it when the user opens it.
        int expandable = 0;
        if (!(mode & VFS_MODE_DIR) && size > 0) {
            if (have_listing)
                expandable = vfs_listing_expandable(&listing, entry.name);
            else if (have_child)
                expandable = vfs_is_expandable(child) ? 1 : 0;
        }
        value_map_builder_t *b = val_map_new();
        val_map_put(b, "name", val_str(entry.name));
        val_map_put(b, "kind", val_str((mode & VFS_MODE_DIR) ? "directory" : "file"));
        val_map_put(b, "size", val_int((int64_t)size));
        val_map_put(b, "rsrc_size", val_int((int64_t)rsrc_size));
        val_map_put(b, "mtime", val_int(mtime));
        // true / false, or nil when only a decode can tell (files.expandable
        // decides it when the entry is opened)
        val_map_put(b, "expandable", expandable == VFS_EXPANDABLE_UNKNOWN ? val_none() : val_bool(expandable == 1));
        val_list_push(&items, &len, &cap, val_map_finish(b));
    }
    be->closedir(dir);

    if (r < 0) {
        // readdir failed mid-iteration — discard the partial listing and
        // surface the error rather than returning a truncated one.
        value_t partial = val_list(items, len);
        value_free(&partial);
        return val_err("files.list: readdir error in '%s': %s", path, strerror(-r));
    }

    return val_list(items, len);
}

value_t files_method_expandable(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    (void)argc;
    const char *path = argv[0].s;
    if (!path || !*path)
        return val_err("files.expandable: expected a non-empty path");
    return val_bool(vfs_is_expandable(path));
}

value_t files_method_mkdir(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    (void)argc;
    const char *dir = argv[0].s;
    if (!dir || !*dir)
        return val_err("files.mkdir: expected a non-empty path");
    // Success prints nothing and answers nothing; a failure is an error.  A
    // directory already there is success (mkdir -p), so a caller making sure a
    // directory exists needs no check first; anything else in the way, or
    // a refusal, is an error naming why.
    int rc = vfs_mkdir(dir);
    if (rc == -EEXIST) {
        vfs_stat_t st;
        if (vfs_stat(dir, &st) == 0 && (st.mode & VFS_MODE_DIR))
            rc = 0;
    }
    if (rc < 0)
        return val_err("files.mkdir: cannot create directory '%s': %s", dir, strerror(-rc));
    return val_none();
}

value_t files_method_cat(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    (void)argc;
    const char *path = argv[0].s;
    if (!path || !*path)
        return val_err("files.cat: expected a non-empty path");
    vfs_file_t *f = NULL;
    const vfs_backend_t *be = NULL;
    int rc = vfs_open(path, &f, &be);
    if (rc < 0)
        return val_err("files.cat: cannot open '%s': %s", path, strerror(-rc));
    // A heap chunk: this runs at the bottom of a deep shell call chain, and
    // a WASM stack is small.
    enum { CAT_CHUNK = 4096 };
    uint8_t *buf = malloc(CAT_CHUNK);
    if (!buf) {
        be->close(f);
        return val_err("files.cat: out of memory");
    }
    uint64_t off = 0;
    int rr = 0;
    for (;;) {
        size_t got = 0;
        rr = be->read(f, off, buf, CAT_CHUNK, &got);
        if (rr < 0)
            break;
        if (got == 0)
            break;
        // The sink (out.h): the job's output, or stdout.
        out_write((const char *)buf, got);
        off += got;
    }
    free(buf);
    be->close(f);
    if (rr < 0)
        return val_err("files.cat: read error on '%s': %s", path, strerror(-rr));
    // The contents are the answer: nothing to print after them
    return val_none();
}

// `files.cd(path)` -- make a directory the current one: the directory
// relative paths start from, and what files.ls / files.list show when
// given no path.
value_t files_method_cd(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    (void)argc;
    int rc = vfs_set_cwd(argv[0].s);
    if (rc == -ENAMETOOLONG)
        return val_err("files.cd: path too long");
    if (rc == -ENOTDIR)
        return val_err("files.cd: not a directory '%s'", argv[0].s);
    if (rc < 0)
        return val_err("files.cd: no such directory '%s'", argv[0].s);
    return val_none();
}

// `files.pwd()` -- the current directory.
value_t files_method_pwd(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    (void)argc;
    (void)argv;
    return val_str(vfs_get_cwd());
}
