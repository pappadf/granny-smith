// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// vfs_class.c
// The `files` node: the object surface of paths, host files and mounts --
// its member table and files_init; the directory methods (ls, list, mkdir,
// cat, cd, pwd); copies, removes and moves; identify, find_media and the
// path probes; the transfer window's methods and the download cache; and
// the files.mounts collection.  The storage layer's tools under `files`
// (create, partmap, the UDIF writer, convert, verify, files.cache) are
// storage/storage_class.c, listed here through storage_class.h;
// files.archive is archive.c.

#include "vfs_class.h"

#include "archive.h"
#include "checkpoint.h"
#include "format_registry.h"
#include "fs_hfs.h"
#include "fs_iso9660.h"
#include "host_file.h"
#include "image.h"
#include "image_apm.h"
#include "image_internal.h"
#include "image_kind.h"
#include "image_udif.h"
#include "image_vfs.h"
#include "image_volume.h"
#include "image_wrap.h"
#include "media.h" // system_find_media, ejected_moved
#include "object.h"
#include "object_order.h"
#include "out.h"
#include "platform_hooks.h"
#include "rom.h"
#include "root.h"
#include "shell.h"
#include "storage_class.h"
#include "system.h"
#include "value.h"
#include "vbuf.h"
#include "vfs.h"
#include "io/io_leaf.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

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

// Whether host directory `path` has any "._" companion file (AppleDouble),
// so that its files are worth asking for a resource fork.
static bool has_companions(const vfs_backend_t *be, const char *path) {
    vfs_dir_t *dir = NULL;
    const vfs_backend_t *dbe = NULL;
    if (vfs_opendir(path, &dir, &dbe) < 0 || dbe != be)
        return false;
    vfs_dirent_t entry;
    bool found = false;
    while (!found && be->readdir(dir, &entry) > 0)
        found = strncmp(entry.name, "._", 2) == 0;
    be->closedir(dir);
    return found;
}

// `files.list([path])` — like `files.ls`, but returns a structured listing the
// GUI can render instead of printing names to stdout. Result is a list of
//   {name: "...", kind: "file"|"directory", size: <bytes>, rsrc_size: <bytes>,
//    mtime: <secs>, expandable: <bool>}
// maps.  `size` is a Mac file's data fork and `rsrc_size` its resource fork
// (0 where there is none; a host file's is in its "._" companion).  `mtime` is the modification time in Unix seconds, 0
// when the backend does not know it.  `expandable` is true for a file the format registry recognises as an image or
// archive the VFS can descend into -- the GUI routes on it rather than guessing from the file's extension.  Descends
// into disk images and archives through the same resolver as `files.ls`, so a bare image path lists its partitions and
// a partition path lists the HFS/UFS volume. Read-only throughout. Returns VK_ERROR (falsy via the bridge) when the
// path can't be opened as a directory.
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

    bool companions = be == vfs_host_backend() && has_companions(be, path);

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
                if (companions && (mode & VFS_MODE_FILE) && strncmp(entry.name, "._", 2) != 0)
                    rsrc_size = source_host_sidecar_rsrc_size(child);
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

// `files.import(host_path, dst_path)` — copy `host_path` to `dst_path`
// through the VFS, e.g. into "/opfs/images/hd/foo.img".  The destination is
// the caller's to choose: the core does not pick where media lives.
//
// === Work whose cost is the size of a file: I/O jobs ==========================
//
// A copy, an export or a blank image is proportional to a file, not to
// the machine, so it runs on the I/O worker as an I/O leaf (io_leaf.h):
// the answer comes when the work ends, progress along the way, and a
// cancel stops it at its next chunk.

// A destination under a device is never written over (E_BUSY): the guest
// is using it.
static bool destination_attached(const char *dst) {
    return image_path_is_open_writable(dst);
}

static void read_disk_release(const char *path); // the download cache (files.xfer_read_disk)

// `path` made absolute against the current directory (`cd`), with `.` and
// `..` resolved, in `buf` (VFS_PATH_MAX): the copy, move and remove methods
// write through plain host calls, which would read a relative path against
// the process's directory instead.  `path` itself when it is empty or does
// not fit.
static const char *files_abs_path(const char *path, char *buf) {
    if (!path || !*path || vfs_normalise_path(path, buf, VFS_PATH_MAX) < 0)
        return path;
    return buf;
}

static int work_cp(io_leaf_t *j) {
    return shell_cp_to_host(j->a, j->b, j->flag, j->err, sizeof j->err);
}

static value_t answer_import(io_leaf_t *j) {
    return val_str(j->b);
}

static int work_export_raw(io_leaf_t *j) {
    return vfs_export_raw_image(j->a, j->b, j->err, sizeof j->err);
}

// The answer of a leaf whose method returns nothing (files.rm).
static value_t answer_none(io_leaf_t *j) {
    (void)j;
    return val_none();
}

// files.mv's answer, on the emulator thread once the move is done: a disk the
// machine ejected follows its file.
static value_t answer_mv(io_leaf_t *j) {
    ejected_moved(j->a, j->b);
    return val_none();
}

// files.rm's work: the tree at `a`, gone.
static int work_rm(io_leaf_t *j) {
    int rc = rm_tree(j->a);
    if (rc < 0)
        snprintf(j->err, sizeof j->err, "files.rm: cannot remove '%s': %s", j->a, strerror(-rc));
    return rc < 0 ? rc : 0;
}

// files.mv's work: rename() (fast and atomic on one volume), else a
// recursive copy and the source removed.
static int work_mv(io_leaf_t *j) {
    if (rename(j->a, j->b) == 0)
        return 0;
    char err[256] = {0};
    if (shell_cp_to_host(j->a, j->b, true, err, sizeof(err)) < 0) {
        snprintf(j->err, sizeof j->err, "files.mv: %s", err[0] ? err : "move failed");
        return -EIO;
    }
    // The copy succeeded; if the source can't be fully removed the operation
    // is a copy, not a move -- report that instead of pretending success.
    int rc = rm_tree(j->a);
    if (rc < 0) {
        snprintf(j->err, sizeof j->err, "files.mv: copied, but failed to remove source '%s': %s", j->a, strerror(-rc));
        return rc;
    }
    return 0;
}

// Returns the destination path as a VK_STRING.
static DEF_METHOD(files_method_import) {
    const char *host_path = argv[0].s;
    const char *dst_path = argv[1].s;
    if (!dst_path || !*dst_path)
        return val_err("files.import: a destination path is required");

    if (destination_attached(dst_path))
        return val_err("files.import: '%s' is attached to a device (E_BUSY)", dst_path);
    // The copy is an I/O job; its answer, the destination path, comes when
    // it ends.
    io_leaf_t *j = io_leaf_new(host_path, dst_path);
    if (!j)
        return val_err("files.import: out of memory");
    j->work = work_cp;
    j->answer = answer_import;
    return io_leaf_dispatch(j);
}

static const arg_decl_t files_import_args[] = {
    ARG_PATH("host_path", "Host path to read"),
    ARG_PATH("dst_path", "Destination path (e.g. under /opfs/images/<category>/)"),
};

// `files.list_dir(path)` — list directory entries via the VFS as a
// VK_LIST<VK_STRING>. Used by url-media.js to enumerate ROMs in OPFS.
static DEF_METHOD(files_method_list_dir) {
    vfs_dir_t *d = NULL;
    const vfs_backend_t *be = NULL;
    int rc = vfs_opendir(argv[0].s, &d, &be);
    if (rc < 0 || !d || !be)
        return val_list(NULL, 0); // empty list (treat unreadable dirs as no entries)
    value_t *items = NULL;
    size_t n = 0, cap = 0;
    vfs_dirent_t ent;
    while (be->readdir(d, &ent) > 0) {
        if (ent.name[0] == '.' && (ent.name[1] == '\0' || (ent.name[1] == '.' && ent.name[2] == '\0')))
            continue;
        if (!val_list_push(&items, &n, &cap, val_str(ent.name))) {
            for (size_t i = 0; i < n; i++)
                value_free(&items[i]);
            free(items);
            be->closedir(d);
            return val_err("files.list_dir: out of memory");
        }
    }
    be->closedir(d);
    return val_list(items, n);
}

static const arg_decl_t files_list_dir_args[] = {
    ARG_PATH("path", "Directory path"),
};

// === Disk-image probe / mount surface =======================================
//
// The methods below copy, remove and move files and images, and keep the
// cached image-VFS mount table out of their way.

// Drop the cached image-VFS mounts of `path` and of anything under it before
// it is removed, moved or overwritten.  A mount holds its file open, and OPFS
// refuses to remove or rename an open file (Linux allows it, so native runs
// never see this): an archive files.archive.extract left mounted made the
// page's move of the disk unpacked over it fail ("copied, but failed to
// remove source").  A mount with live handles stays, and the operation fails
// as it would have.
static void release_cached_mounts(const char *path) {
    if (!path || !*path)
        return;
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/')
        n--;
    for (int s = image_vfs_next_serial(-1); s >= 0; s = image_vfs_next_serial(s)) {
        image_vfs_mount_info_t info;
        if (!image_vfs_mount_info(s, &info))
            continue;
        if (strncmp(info.path, path, n) == 0 && (info.path[n] == '\0' || info.path[n] == '/'))
            image_vfs_unmount(info.path);
    }
}

// A disk attached writable is read through a mount of its live view, which
// only the emulator thread can take (image_vfs.h): resolve a source path
// here, before an I/O job reads it on the worker, so the job finds that
// mount and reads the disk as the guest has it now.
static void prime_read(const char *src) {
    vfs_stat_t st;
    (void)vfs_stat(src, &st);
}

// True when `path` lies inside a disk image or archive (an attached disk's
// included): the image VFS is read-only, so nothing there is created,
// replaced, moved or removed.  The host-file operations below would
// otherwise answer "Not a directory" for it.
static bool path_inside_image(const char *path) {
    char resolved[VFS_PATH_MAX];
    const vfs_backend_t *be = NULL;
    void *ctx = NULL;
    const char *tail = NULL;
    return vfs_resolve(path, resolved, sizeof resolved, &be, &ctx, &tail) == 0 && (be->flags & VFS_BE_RDONLY);
}

// `files.cp(src, dst, [recursive])` — copy host/VFS file to a VFS path.
static DEF_METHOD(files_method_cp) {
    char src_abs[VFS_PATH_MAX], dst_abs[VFS_PATH_MAX];
    const char *src = files_abs_path(argv[0].s, src_abs);
    const char *dst = files_abs_path(argv[1].s, dst_abs);
    bool recursive = argc > 2 && argv[2].kind == VK_BOOL && argv[2].b;
    if (destination_attached(dst))
        return val_err("files.cp: '%s' is attached to a device (E_BUSY)", dst);
    if (path_inside_image(dst))
        return val_err("files.cp: cannot write '%s': %s", dst, strerror(EROFS));
    release_cached_mounts(dst);
    read_disk_release(dst);
    prime_read(src);
    io_leaf_t *j = io_leaf_new(src, dst);
    if (!j)
        return val_err("files.cp: out of memory");
    j->flag = recursive;
    j->work = work_cp;
    return io_leaf_dispatch(j);
}

// `files.export_raw(src, dst)` — write a disk image referenced by a VFS
// path (a host raw/DC42 image, or an image nested inside a mounted image such
// as an NDIF `.img` in a Toast CD) as a flat, decoded RAW image on the host.
// Unlike `cp` — which copies a file's data fork verbatim (for an NDIF `.img`
// that is the still-compressed data fork) — this decodes the image and emits
// its logical block device, ready to re-mount or `dd`.  Refuses to overwrite.
static DEF_METHOD(files_method_export_raw) {
    const char *src = argv[0].s;
    const char *dst = argv[1].s;
    if (destination_attached(dst))
        return val_err("files.export_raw: '%s' is attached to a device (E_BUSY)", dst);
    prime_read(src);
    io_leaf_t *j = io_leaf_new(src, dst);
    if (!j)
        return val_err("files.export_raw: out of memory");
    j->work = work_export_raw;
    return io_leaf_dispatch(j);
}

// `files.find_media(dir, [dst])` — search a directory for a recognised
// floppy image; if `dst` is given, the image is copied there.
static DEF_METHOD(files_method_find_media) {
    const char *dir = argv[0].s;
    if (!dir || !*dir)
        return val_err("files.find_media: expected a non-empty directory path");
    const char *dst = (argc >= 2 && argv[1].s && *argv[1].s) ? argv[1].s : NULL;
    int rc = system_find_media(dir, dst);
    if (rc != 0)
        return val_err("files.find_media: no recognised media found under '%s'", dir);
    return val_bool(true);
}

// `p` made absolute (against the working directory) and normalised
// lexically -- repeated slashes, "." and ".." resolved -- then through
// realpath() when it exists, so every spelling of a path ("/opfs/.",
// "//opfs", "/opfs/../opfs", a relative path, a symlink) reduces to one.
// False when it does not fit.
static bool files_path_canon(const char *p, char *out, size_t cap) {
    char abs[PATH_MAX];
    if (p[0] == '/')
        snprintf(abs, sizeof abs, "%s", p);
    else {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof cwd))
            return false;
        if ((size_t)snprintf(abs, sizeof abs, "%s/%s", cwd, p) >= sizeof abs)
            return false;
    }
    // Lexical: copy component by component.
    size_t o = 0;
    out[o++] = '/';
    for (const char *c = abs; *c;) {
        while (*c == '/')
            c++;
        const char *e = c;
        while (*e && *e != '/')
            e++;
        size_t len = (size_t)(e - c);
        if (len == 0 || (len == 1 && c[0] == '.')) {
            // nothing
        } else if (len == 2 && c[0] == '.' && c[1] == '.') {
            while (o > 1 && out[o - 1] != '/')
                o--;
            if (o > 1)
                o--; // the slash before the dropped component
        } else {
            if (o + (o > 1) + len + 1 > cap)
                return false;
            if (o > 1)
                out[o++] = '/';
            memcpy(out + o, c, len);
            o += len;
        }
        c = e;
    }
    out[o] = '\0';
    char *real = realpath(out, NULL);
    if (real) {
        if (strlen(real) < cap)
            strcpy(out, real);
        free(real);
    }
    return true;
}

// Paths files.rm / files.mv must never destroy: the filesystem root and
// the OPFS mount root (all persisted browser state lives under /opfs — a
// recursive rm there wipes every ROM, image and checkpoint).  Checked on
// the canonical path, so no other spelling of either slips past.
static bool files_path_is_protected(const char *p) {
    if (!p || !*p)
        return true;
    char canon[PATH_MAX];
    if (!files_path_canon(p, canon, sizeof canon))
        return true;
    return strcmp(canon, "/") == 0 || strcmp(canon, "/opfs") == 0;
}

// `files.rm(path)` — recursively remove a file or directory. Routing the
// web UI's deletes through here (the worker) instead of the browser's
// main-thread OPFS API keeps the worker's WasmFS inode cache coherent, so a
// later worker-side create at the same path (e.g. re-copying a file out of an
// image after deleting it) doesn't hit a dangling inode.
static DEF_METHOD(files_method_rm) {
    checkpoint_quick_wait(); // a checkpoint publish in flight lands before anything moves or goes
    (void)self;
    (void)m;
    (void)argc;
    char abs[VFS_PATH_MAX];
    const char *path = files_abs_path(argv[0].s, abs);
    if (files_path_is_protected(path))
        return val_err("files.rm: refusing to remove '%s'", path ? path : "(null)");
    if (image_path_holds_open_files(path))
        return val_err("files.rm: '%s' is (or holds) a disk attached to a device (E_BUSY)", path);
    if (system_path_holds_rom(path))
        return val_err("files.rm: '%s' is (or holds) the running machine's ROM: shut the machine down first (E_BUSY)",
                       path);
    if (path_inside_image(path))
        return val_err("files.rm: cannot remove '%s': %s", path, strerror(EROFS));
    // Nothing there is an error, as for any rm: a mistyped name must not
    // pass as removed.
    struct stat st;
    if (lstat(path, &st) != 0)
        return val_err("files.rm: cannot remove '%s': %s", path, strerror(errno));
    release_cached_mounts(path);
    read_disk_release(path);
    // The removal itself is an I/O job: a directory tree is as large as the
    // files in it
    io_leaf_t *j = io_leaf_new(path, NULL);
    if (!j)
        return val_err("files.rm: out of memory");
    j->work = work_rm;
    j->answer = answer_none;
    return io_leaf_dispatch(j);
}

// `files.mv(src, dst)` — move/rename within the host filesystem. Like
// files.rm, routing the web UI's moves through the worker (rather than the
// browser's main-thread OPFS API) keeps WasmFS coherent. Tries rename() first
// (fast / atomic on the same volume); falls back to a recursive copy + remove.
static DEF_METHOD(files_method_mv) {
    checkpoint_quick_wait(); // a checkpoint publish in flight lands before anything moves or goes
    (void)self;
    (void)m;
    (void)argc;
    char src_abs[VFS_PATH_MAX], dst_abs[VFS_PATH_MAX];
    const char *src = files_abs_path(argv[0].s, src_abs);
    const char *dst = files_abs_path(argv[1].s, dst_abs);
    if (!src || !*src || !dst || !*dst)
        return val_err("files.mv: expected (src, dst)");
    if (files_path_is_protected(src) || files_path_is_protected(dst))
        return val_err("files.mv: refusing to move '%s'", src);
    if (image_path_holds_open_files(src))
        return val_err("files.mv: '%s' is (or holds) a disk attached to a device (E_BUSY)", src);
    if (system_path_holds_rom(src))
        return val_err("files.mv: '%s' is (or holds) the running machine's ROM: shut the machine down first (E_BUSY)",
                       src);
    // Moving a directory into its own subtree would recurse forever in the
    // copy fallback (the copy lists the source after creating dst inside it).
    size_t sl = strlen(src);
    if (strncmp(dst, src, sl) == 0 && (dst[sl] == '/' || dst[sl] == '\0'))
        return val_err("files.mv: cannot move '%s' into itself", src);
    if (path_inside_image(src) || path_inside_image(dst))
        return val_err("files.mv: cannot move '%s' to '%s': %s", src, dst, strerror(EROFS));
    // Refuse an existing destination outright. rename() would overwrite a
    // file silently, and the copy fallback would nest a directory under an
    // existing same-named one (dst/X/X) — both surprise the user; make them
    // delete the target first.
    vfs_stat_t st;
    if (vfs_stat(dst, &st) == 0)
        return val_err("files.mv: destination '%s' already exists", dst);
    release_cached_mounts(src);
    read_disk_release(src);
    // The move itself is an I/O job: its fallback copies the whole tree
    io_leaf_t *j = io_leaf_new(src, dst);
    if (!j)
        return val_err("files.mv: out of memory");
    j->work = work_mv;
    j->answer = answer_mv;
    return io_leaf_dispatch(j);
}

// The filesystem a partition's volume header names, or NULL.
static const char *partition_volume_kind(image_t *img, uint64_t size, const apm_partition_t *p) {
    uint64_t at = p->start_block * APM_BLOCK_SIZE;
    if (at >= size)
        return NULL;
    // The partition as far as the disk holds it.
    uint64_t len = p->size_blocks * APM_BLOCK_SIZE;
    if (len > size - at)
        len = size - at;
    source_t *src = image_source(img);
    volume_kind_t kind = volume_sniff_source(src, at, len).kind;
    source_release(src);
    // A map inside a partition is no volume of its own.
    return kind == VOL_APM ? NULL : volume_kind_label(kind);
}

// The Mac OS volumes `img` offers as startup partitions, numbered as a
// machine sees the disk once it is attached: a driverless disk or bare
// volume behind the GSDisk map and driver (image_wrap), so its volume is
// partition 3 whatever the file's own map says.  The number is what an Open
// Firmware path names (`@0:3`).  Wraps `img`: its other facts first.
static value_t identify_volumes(image_t *img) {
    value_t *items = NULL;
    size_t len = 0, cap = 0;
    // The same presentation attach gives the disk (system_media_open).
    if (image_wrap_volume(img, false) < 0)
        return val_list(NULL, 0);
    uint64_t size = disk_size(img);
    source_t *src = image_source(img);
    apm_table_t *table = image_apm_parse_source(src, NULL);
    for (uint32_t i = 0; table && i < table->n_partitions; i++) {
        const apm_partition_t *p = &table->partitions[i];
        if (p->fs_kind != APM_FS_HFS)
            continue;
        const char *fs = partition_volume_kind(img, size, p);
        if (!fs)
            continue; // an Apple_HFS entry with no volume in it
        hfs_volume_t *vol = hfs_open_source(src, p->start_block * APM_BLOCK_SIZE, p->size_blocks * APM_BLOCK_SIZE);
        const char *vname = vol ? hfs_volume_name(vol) : NULL;
        value_map_builder_t *b = val_map_new();
        val_map_put(b, "partition", val_uint(4, p->index));
        val_map_put(b, "name", val_str(vname && vname[0] ? vname : p->name));
        val_map_put(b, "filesystem", val_str(fs));
        val_map_put(b, "powerpc_booter", val_bool(apm_partition_boots_powerpc(p)));
        if (vol)
            hfs_close(vol);
        val_list_push(&items, &len, &cap, val_map_finish(b));
    }
    source_release(src);
    image_apm_free(table);
    return val_list(items, len);
}

// The bytes of the file at `path` (its data fork), or 0.
static uint64_t identify_file_size(const char *path) {
    int err = 0;
    source_t *s = source_open_path(path, GS_FORK_DATA, &err);
    uint64_t n = s ? source_size(s) : 0;
    source_release(s);
    return n;
}

// The floppy layouts' wire names (files.identify's `floppy`).
static const char *identify_floppy_name(image_layout_t l) {
    switch (l) {
    case IMAGE_LAYOUT_GCR400:
        return "gcr400";
    case IMAGE_LAYOUT_GCR800:
        return "gcr800";
    case IMAGE_LAYOUT_MFM720:
        return "mfm720";
    case IMAGE_LAYOUT_MFM1440:
        return "mfm1440";
    default:
        return "";
    }
}

// The largest CPU ROM in the ROM table: a file over it is no ROM.
#define IDENTIFY_ROM_MAX_BYTES (4u * 1024u * 1024u)

// The ROM table's row for the `size` bytes `img` holds, or NULL when they
// are no known ROM (or `size` is 0 or over IDENTIFY_ROM_MAX_BYTES).
static const rom_info_t *identify_rom(image_t *img, uint64_t size) {
    if (!img || !size || size > IDENTIFY_ROM_MAX_BYTES)
        return NULL;
    source_t *src = image_source(img);
    uint8_t *data = NULL;
    size_t len = 0;
    const rom_info_t *row = NULL;
    // The bytes the drive would see: a ROM wrapped in a container counts too.
    if (src && source_read_all(src, IDENTIFY_ROM_MAX_BYTES, &data, &len) == 0 && data)
        row = rom_identify_data(data, len, NULL);
    free(data);
    source_release(src);
    return row;
}

// What the file at `path` is when it is one nothing here reads, as a
// `refusal` ("a 7-Zip archive, ..."), or NULL: an archive format with no
// reader, or a zip whose end, where its directory is, is missing, or an encrypted UDIF.
// `arch` is the archive it was recognised as, or NULL.
static const char *identify_unreadable(const char *path, const char *arch) {
    if (arch)
        return NULL;
    int err = 0;
    source_t *s = source_open_path(path, GS_FORK_DATA, &err);
    uint8_t head[8] = {0};
    int64_t n = s ? source_read(s, 0, head, sizeof head) : 0;
    source_release(s);
    if (n != (int64_t)sizeof head)
        return NULL;
    if (memcmp(head, "encrcdsa", 8) == 0)
        return "an encrypted disk image, which Granny Smith cannot open: convert it to one without encryption on a Mac "
               "first";
    if (memcmp(head, "7z\xBC\xAF\x27\x1C", 6) == 0)
        return "a 7-Zip archive, which Granny Smith cannot open: extract it on your computer first";
    if (memcmp(head, "Rar!\x1A\x07", 6) == 0)
        return "a RAR archive, which Granny Smith cannot open: extract it on your computer first";
    if (memcmp(head, "PK\x03\x04", 4) == 0)
        return "an incomplete or damaged zip archive: download or copy it again";
    return NULL;
}

// `files.identify(path)` -- what a file is, as one map: whether the image
// layer opens it (and why not), the archive it is, its wrapper layers, its
// size and tags, the floppy layout its size implies, its partition map and
// volumes, and which kinds of drive take it (image_kind_fits).  The one
// answer to "what is this file", for any drive; answers before a machine
// exists.  A file that is no image is a map with opens false, not an error.
static DEF_METHOD(files_method_identify) {
    const char *path = argv[0].s;
    value_map_builder_t *b = val_map_new();
    const char *arch = archive_identify_file(path);
    uint64_t file_size = identify_file_size(path);
    // Not opened as raw sectors when it is a known kind of something else.
    const char *unreadable = identify_unreadable(path, arch);
    image_t *img = unreadable ? NULL : image_open_readonly(path);
    char error[256];
    snprintf(error, sizeof error, "%s", unreadable ? unreadable : img ? "" : image_open_error());
    // A raw ProFile file of 532-byte blocks need not be a whole number of
    // 512-byte sectors: open it as one.
    bool profile_open = false;
    if (!img && !unreadable && file_size && file_size % (512 + 20) == 0) {
        img = image_open_kind(path, &(image_open_opts_t){.kind = IMAGE_KIND_PROFILE}, NULL, 0);
        profile_open = img != NULL;
    }
    // A UDIF is known by the trailer at its end, which a cut-off one lacks.
    const char *dot = strrchr(path, '.');
    if (!img && !arch && !error[0] && file_size && dot && strcasecmp(dot, ".dmg") == 0)
        snprintf(error, sizeof error, "an incomplete or damaged disk image: download or copy it again");
    image_facts_t f = {.opens = img && !profile_open};
    val_map_put(b, "opens", val_bool(img != NULL));
    val_map_put(b, "refusal", val_str(img ? "" : error)); // not "error": a map with one is a failure (result contract)
    val_map_put(b, "archive", val_str(arch ? arch : ""));
    val_map_put(b, "encoding", val_str(img && img->format ? img->format : ""));
    val_map_put(b, "file_size", val_uint(8, file_size));
    val_map_put(b, "notice", val_str(image_get_notice(img)));
    uint64_t size = img ? disk_size(img) : 0;
    f.size = size;
    val_map_put(b, "size", val_uint(8, size));
    val_map_put(b, "sectors", val_uint(8, size / 512));
    val_map_put(b, "tags", val_uint(4, img ? img->file_tag_bytes : 0));
    val_map_put(b, "floppy", val_str(f.opens ? identify_floppy_name(image_layout(img)) : ""));
    // The Mac ROMs' own test of a floppy to start from: boot blocks open with 'LK'.
    uint8_t boot[2] = {0};
    bool boots = f.opens && image_read_bytes(img, 0, boot, sizeof boot) == 0 && boot[0] == 'L' && boot[1] == 'K';
    val_map_put(b, "boot_blocks", val_bool(boots));
    bool apm = false, hybrid = false;
    if (f.opens) {
        // The classifier the VFS mounts with, so a disc reported as a hybrid
        // here is one the VFS shows both sides of.
        source_t *src = image_source(img);
        volume_sniff_t v = volume_sniff_source(src, 0, size);
        f.iso = iso_probe_source(src, 0, size); // the probe the VFS mounts with
        const format_t *contents = format_contents(src, NULL);
        source_release(src);
        f.disk_contents = contents && strcmp(contents->name, "disk") == 0;
        apm = v.kind == VOL_APM;
        hybrid = v.iso && (apm || volume_kind_is_hfs(v.kind));
    }
    // A known CPU ROM (the largest is 4 MB): never a disk, whatever its size.
    const rom_info_t *rom = identify_rom(img, f.opens ? size : 0);
    f.rom = rom != NULL;
    val_map_put(b, "rom", val_str(rom ? rom->family_name : ""));
    // A ProFile's 532-byte layout: opened as one, a DiskCopy that unwraps to
    // one, or a raw file of whole 532-byte blocks.
    f.profile_layout = profile_open || (img && img->format && strstr(img->format, "lisaem")) ||
                       (img && img->format && strcmp(img->format, "raw") == 0 && file_size % (512 + 20) == 0);
    val_map_put(b, "map", val_str(apm ? "apm" : ""));
    val_map_put(b, "hybrid", val_bool(hybrid));
    // Which kinds take it, and the one an upload of no stated kind is filed
    // as: a disc only when it holds ISO 9660 (a bare HFS or partitioned image
    // is a hard disk, though a CD-ROM drive takes it too).
    static const image_kind_t order[] = {IMAGE_KIND_FLOPPY, IMAGE_KIND_HD, IMAGE_KIND_CD, IMAGE_KIND_PROFILE};
    value_t fits[4];
    size_t nfits = 0;
    bool fit[IMAGE_KIND_COUNT] = {0};
    for (size_t i = 0; i < sizeof order / sizeof order[0]; i++)
        if ((fit[order[i]] = image_kind_fits(order[i], &f)))
            fits[nfits++] = val_str(image_kind_name(order[i]));
    value_t *fl = nfits ? calloc(nfits, sizeof *fl) : NULL;
    for (size_t i = 0; i < nfits; i++) {
        if (fl)
            fl[i] = fits[i];
        else
            value_free(&fits[i]); // out of memory: the names go unlisted, not leaked
    }
    val_map_put(b, "fits", val_list(fl, fl ? nfits : 0));
    image_kind_t kind = fit[IMAGE_KIND_CD] && f.iso ? IMAGE_KIND_CD
                        : fit[IMAGE_KIND_FLOPPY]    ? IMAGE_KIND_FLOPPY
                        : fit[IMAGE_KIND_HD]        ? IMAGE_KIND_HD
                        : fit[IMAGE_KIND_PROFILE]   ? IMAGE_KIND_PROFILE
                                                    : IMAGE_KIND_NONE;
    val_map_put(b, "kind", val_str(kind == IMAGE_KIND_NONE ? "" : image_kind_name(kind)));
    // Last: the volumes wrap the image.
    val_map_put(b, "volumes", f.opens ? identify_volumes(img) : val_list(NULL, 0));
    image_close(img);
    return val_map_finish(b);
}

// `files.path_exists(path)` — true if the path resolves in the shell VFS.
static DEF_METHOD(files_method_path_exists) {
    vfs_stat_t st;
    return val_bool(vfs_stat(argv[0].s, &st) == 0);
}

// `files.path_size(path)` — file size in bytes (0 on stat failure).
static DEF_METHOD(files_method_path_size) {
    const char *path = argv[0].s;
    vfs_stat_t st = {0};
    int rc = vfs_stat(path, &st);
    if (rc < 0) {
        out_printf("size: cannot stat '%s': %s\n", path, strerror(-rc));
        return val_uint(8, 0);
    }
    return val_uint(8, st.size);
}

// files.path_compare reads both files this many bytes at a time
#define PATH_COMPARE_CHUNK ((size_t)1024 * 1024)

// `files.path_compare(a, b)` — byte-for-byte comparison of two VFS files.
// Returns -1 when they are identical, otherwise the offset of the first
// difference (or of the end of the shorter file).  A fork-fidelity test that
// only asked "are they equal?" would report a bare false; the offset says
// where the round trip lost the bytes.
static DEF_METHOD(files_method_path_compare) {
    vfs_file_t *fa = NULL;
    vfs_file_t *fb = NULL;
    const vfs_backend_t *ba = NULL;
    const vfs_backend_t *bb = NULL;
    int rc = vfs_open(argv[0].s, &fa, &ba);
    if (rc < 0)
        return val_err("cannot open '%s': %s", argv[0].s, strerror(-rc));
    rc = vfs_open(argv[1].s, &fb, &bb);
    if (rc < 0) {
        ba->close(fa);
        return val_err("cannot open '%s': %s", argv[1].s, strerror(-rc));
    }

    // Large reads, so a stored image under OPFS costs a few round trips per
    // megabyte rather than one per 8 KB.  The whole compare is one
    // synchronous request: every chunk bumps the heartbeat so the page's
    // stall watch sees a busy core, not a dead one.
    const size_t chunk = PATH_COMPARE_CHUNK;
    uint8_t *buf_a = malloc(chunk);
    uint8_t *buf_b = malloc(chunk);
    if (!buf_a || !buf_b) {
        free(buf_a);
        free(buf_b);
        ba->close(fa);
        bb->close(fb);
        return val_err("files.path_compare: out of memory comparing '%s' and '%s'", argv[0].s, argv[1].s);
    }
    uint64_t offset = 0;
    int64_t diff = -1;
    for (;;) {
        size_t na = 0, nb = 0;
        checkpoint_busy_heartbeat();
        int ra = ba->read(fa, offset, buf_a, chunk, &na);
        int rb = bb->read(fb, offset, buf_b, chunk, &nb);
        if (ra < 0 || rb < 0) {
            diff = (int64_t)offset;
            break;
        }
        size_t common = na < nb ? na : nb;
        for (size_t i = 0; i < common; i++) {
            if (buf_a[i] != buf_b[i]) {
                diff = (int64_t)(offset + (uint64_t)i);
                break;
            }
        }
        if (diff >= 0)
            break;
        if (na != nb) { // one file ended before the other
            diff = (int64_t)(offset + (uint64_t)common);
            break;
        }
        if (na == 0)
            break; // both hit EOF with everything matched
        offset += (uint64_t)na;
    }
    free(buf_a);
    free(buf_b);
    ba->close(fa);
    bb->close(fb);
    return val_int(diff);
}

static const arg_decl_t files_compare_args[] = {
    {.name = "a", .kind = VK_STRING, .doc = "First path (host or VFS)" },
    {.name = "b", .kind = VK_STRING, .doc = "Second path (host or VFS)"},
};

static const value_t files_cp_not_recursive = {.kind = VK_BOOL, .b = false};
static const arg_decl_t files_cp_args[] = {
    ARG_PATH("src", "Source path (host or VFS)"),
    ARG_PATH("dst", "Destination path"),
    {.name = "recursive",
                                 .kind = VK_BOOL,
                                 .validation_flags = OBJ_ARG_OPTIONAL,
                                 .default_value = &files_cp_not_recursive,
                                 .doc = "Copy a directory and everything under it"},
};
// === The file-transfer window =================================================
//
// How the web page moves file bytes in and out without touching the file
// system from its own thread.  Under WasmFS a Module.FS call from the page runs
// ON the page's thread, which then busy-waits for the OPFS backend -- and in
// WebKit a worker's OPFS request is itself served through the page's thread, so
// Safari deadlocked on every upload.  Instead the page copies a chunk into
// this buffer (it is ordinary wasm memory: a plain store, no waiting) and asks
// for it to be written -- or asks for a chunk to be read into it -- through the
// request bridge, so every file access runs here, on the emulator thread, as
// all others do.  One chunk in flight at a time; the page serialises them.

// `files.persistent` — whether what is written under /opfs outlives the page
// (false when the browser's storage could not be opened).
static DEF_GETTER(files_attr_persistent) {
    return val_bool(platform_storage_persistent());
}

static DEF_GETTER(files_attr_xfer_buffer) {
    return val_uint(4, (uint32_t)(uintptr_t)files_xfer_window());
}

static DEF_GETTER(files_attr_xfer_size) {
    return val_uint(4, STORAGE_XFER_BYTES);
}

// The window's transfers are I/O jobs too (io_leaf.h): the file write or
// read runs on the I/O worker and the page's promise settles when it is
// done.  The page fills or empties the window only between requests (one
// chunk in flight), so the worker owns the window while a job runs.
typedef struct {
    uint64_t offset;
    uint64_t len;
    size_t got;
} xfer_job_t;

static void xfer_cleanup(io_leaf_t *j) {
    free(j->ud);
}

static int work_xfer_write(io_leaf_t *j) {
    xfer_job_t *x = (xfer_job_t *)j->ud;
    FILE *f = fopen(j->a, x->offset == 0 ? "wb" : "r+b");
    if (!f) {
        int e = errno ? errno : EIO;
        snprintf(j->err, sizeof j->err, "cannot open '%s': %s", j->a, strerror(e));
        return -e;
    }
    bool ok = fseeko(f, (off_t)x->offset, SEEK_SET) == 0 &&
              fwrite(files_xfer_window(), 1, (size_t)x->len, f) == (size_t)x->len;
    ok = (fclose(f) == 0) && ok;
    if (!ok) {
        snprintf(j->err, sizeof j->err, "write to '%s' at %llu failed", j->a, (unsigned long long)x->offset);
        return -EIO;
    }
    return 0;
}

static int work_xfer_read(io_leaf_t *j) {
    xfer_job_t *x = (xfer_job_t *)j->ud;
    vfs_file_t *f = NULL;
    const vfs_backend_t *be = NULL;
    // Through the VFS: the path may be a member of an archive or an image
    int rc = vfs_open(j->a, &f, &be);
    if (rc < 0) {
        snprintf(j->err, sizeof j->err, "cannot open '%s': %s", j->a, strerror(-rc));
        return rc;
    }
    x->got = 0;
    rc = be->read(f, x->offset, files_xfer_window(), (size_t)x->len, &x->got);
    be->close(f);
    if (rc < 0) {
        // A failed read is an error, not the end of the file: a download
        // must not end short and look whole.
        snprintf(j->err, sizeof j->err, "read of '%s' at %llu failed", j->a, (unsigned long long)x->offset);
        return -EIO;
    }
    return 0;
}

static value_t answer_xfer_read(io_leaf_t *j) {
    return val_uint(4, (uint32_t)((xfer_job_t *)j->ud)->got);
}

// A transfer-window job over `path`: `work` moves the bytes, `answer` (NULL:
// true) says how many.  A read resolves its path first (prime_read).
static value_t xfer_dispatch(const char *path, uint64_t offset, uint64_t len, int (*work)(io_leaf_t *),
                             value_t (*answer)(io_leaf_t *), const char *what) {
    if (work != work_xfer_write)
        prime_read(path);
    io_leaf_t *j = io_leaf_new(path, NULL);
    xfer_job_t *x = (xfer_job_t *)calloc(1, sizeof *x);
    if (!j || !x) {
        free(x);
        io_leaf_free(j);
        return val_err("%s: out of memory", what);
    }
    x->offset = offset;
    x->len = len;
    j->ud = x;
    j->cleanup = xfer_cleanup;
    j->work = work;
    j->answer = answer;
    return io_leaf_dispatch(j);
}

// `files.xfer_write(path, offset, len)` — write the window's first `len`
// bytes to `path` at `offset`; offset 0 creates (or truncates) the file.
static DEF_METHOD(files_method_xfer_write) {
    uint64_t offset = argv[1].u, len = argv[2].u;
    if (len > STORAGE_XFER_BYTES)
        return val_err("files.xfer_write: %llu bytes is more than the %u-byte window", (unsigned long long)len,
                       STORAGE_XFER_BYTES);
    if (destination_attached(argv[0].s))
        return val_err("files.xfer_write: '%s' is attached to a device (E_BUSY)", argv[0].s);
    read_disk_release(argv[0].s);
    return xfer_dispatch(argv[0].s, offset, len, work_xfer_write, NULL, "files.xfer_write");
}

// `files.xfer_read(path, offset, len)` — read up to `len` bytes of `path`
// from `offset` into the window; answers how many (0 at the end).
static DEF_METHOD(files_method_xfer_read) {
    uint64_t offset = argv[1].u, len = argv[2].u;
    if (len > STORAGE_XFER_BYTES)
        len = STORAGE_XFER_BYTES;
    return xfer_dispatch(argv[0].s, offset, len, work_xfer_read, answer_xfer_read, "files.xfer_read");
}

static const arg_decl_t files_xfer_args[] = {
    ARG_PATH("path", "File path"),
    {.name = "offset", .kind = VK_UINT, .doc = "Byte offset in the file"             },
    {.name = "len",    .kind = VK_UINT, .doc = "Byte count (at most files.xfer_size)"},
};

// `files.xfer_read_disk(path, offset, len)` -- read up to `len` bytes of the
// *decoded* disk an image holds (any format the emulator reads) from
// `offset` into the transfer window; answers how many (0 at the end).  How
// the page downloads a stored .dmg as a raw image without the raw image
// ever existing.  The decoded source stays open between calls for the same
// path (on the I/O worker, which serialises these jobs) until a read reaches
// the end, fails, asks for another path, or asks for 0 bytes (how the page
// ends a download it abandons) -- or files.rm, mv, cp or xfer_write touch
// the file, which OPFS would otherwise refuse while it is open.  The lock
// covers those, which run on the emulator thread.
static source_t *s_rd_src;
static image_t *s_rd_img;
static char *s_rd_path;
static pthread_mutex_t s_rd_mu = PTHREAD_MUTEX_INITIALIZER;

static void read_disk_close(void) {
    source_release(s_rd_src);
    image_close(s_rd_img);
    free(s_rd_path);
    s_rd_src = NULL;
    s_rd_img = NULL;
    s_rd_path = NULL;
}

// Close the cached download source when it is `path` or lies under it.
static void read_disk_release(const char *path) {
    if (!path || !*path)
        return;
    pthread_mutex_lock(&s_rd_mu);
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/')
        n--;
    if (s_rd_path && strncmp(s_rd_path, path, n) == 0 && (s_rd_path[n] == '\0' || s_rd_path[n] == '/'))
        read_disk_close();
    pthread_mutex_unlock(&s_rd_mu);
}

static int work_xfer_read_disk_locked(io_leaf_t *j) {
    xfer_job_t *x = (xfer_job_t *)j->ud;
    x->got = 0;
    if (x->len == 0) {
        read_disk_close(); // the page is done with it
        return 0;
    }
    if (!s_rd_path || strcmp(s_rd_path, j->a) != 0 || x->offset == 0) {
        read_disk_close();
        s_rd_src = image_open_decoded(j->a, &s_rd_img, j->err, sizeof j->err);
        if (!s_rd_src) {
            read_disk_close();
            return -EINVAL;
        }
        s_rd_path = gs_strdup(j->a);
    }
    uint64_t size = source_size(s_rd_src);
    if (x->offset >= size) {
        read_disk_close(); // done with it
        return 0;
    }
    size_t n = size - x->offset < x->len ? (size_t)(size - x->offset) : (size_t)x->len;
    if (source_read_exact(s_rd_src, x->offset, files_xfer_window(), n) != 0) {
        snprintf(j->err, sizeof j->err, "read of '%s' at %llu failed", j->a, (unsigned long long)x->offset);
        read_disk_close();
        return -EIO;
    }
    x->got = n;
    return 0;
}

static int work_xfer_read_disk(io_leaf_t *j) {
    pthread_mutex_lock(&s_rd_mu);
    int rc = work_xfer_read_disk_locked(j);
    pthread_mutex_unlock(&s_rd_mu);
    return rc;
}

static DEF_METHOD(files_method_xfer_read_disk) {
    uint64_t offset = argv[1].u, len = argv[2].u;
    if (len > STORAGE_XFER_BYTES)
        len = STORAGE_XFER_BYTES;
    return xfer_dispatch(argv[0].s, offset, len, work_xfer_read_disk, answer_xfer_read, "files.xfer_read_disk");
}

static const arg_decl_t files_export_raw_args[] = {
    ARG_PATH("src", "Source image path (host, or nested inside a mounted image)"),
    ARG_PATH("dst", "Destination host path for the decoded raw image"),
};
static const arg_decl_t files_find_media_args[] = {
    ARG_PATH("dir", "Directory to scan"),
    {.name = "dst",
                                  .kind = VK_STRING,
                                  .presentation_flags = VFLAG_PATH,
                                  .validation_flags = OBJ_ARG_OPTIONAL,
                                  .doc = "Optional path to copy match into"},
};
static const arg_decl_t files_rm_args[] = {
    ARG_PATH("path", "Path to remove (recursive)"),
};
static const arg_decl_t files_mv_args[] = {
    ARG_PATH("src", "Source path"),
    ARG_PATH("dst", "Destination path"),
};
static const arg_decl_t files_path_arg[] = {
    ARG_PATH("path", "Image path"),
};
static const arg_decl_t files_dir_arg[] = {
    ARG_PATH("path", "Directory, absolute or relative"),
};
static const arg_decl_t files_any_path_arg[] = {
    ARG_PATH("path", "File or directory path"),
};

static const arg_decl_t files_path_arg_optional[] = {
    {.name = "path",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Directory path",
     .default_doc = "the current directory"},
};

// `files.download(path)` — trigger a browser file download. Routes to the
// platform-specific platform_download (WASM streams via Blob+anchor); a platform
// with no browser says so.
static DEF_METHOD(files_method_download) {
    int rc = platform_download(argv[0].s);
    if (rc == PLATFORM_E_UNSUPPORTED)
        return val_err("download: not supported on this platform");
    return val_bool(rc == 0);
}

static const member_t files_members[] = {
    {.kind = MK_ATTR,
     .name = "persistent",
     .doc = "True when files under /opfs outlive the page; false when the browser's storage could not be opened",
     .attr = {.type = VK_BOOL, .get = files_attr_persistent, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "xfer_buffer",
     .flags = M_CAT_INTERNAL,
     .doc = "Address of the file-transfer window in wasm memory (the web page's upload path)",
     .attr = {.type = VK_UINT, .get = files_attr_xfer_buffer, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "xfer_size",
     .flags = M_CAT_INTERNAL,
     .doc = "Size of the file-transfer window in bytes",
     .attr = {.type = VK_UINT, .get = files_attr_xfer_size, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "xfer_write",
     .flags = M_CAT_INTERNAL,
     .doc = "Write the transfer window's first len bytes to path at offset (offset 0 creates the file)",
     .method =
         {.ui_flags = MM_IO, .args = files_xfer_args, .nargs = 3, .result = VK_BOOL, .fn = files_method_xfer_write}},
    {.kind = MK_METHOD,
     .name = "xfer_read",
     .flags = M_CAT_INTERNAL,
     .doc = "Read up to len bytes of path at offset into the transfer window; answers the count",
     .method =
         {.ui_flags = MM_IO, .args = files_xfer_args, .nargs = 3, .result = VK_UINT, .fn = files_method_xfer_read}},
    {.kind = MK_METHOD,
     .name = "xfer_read_disk",
     .flags = M_CAT_INTERNAL,
     .doc = "Read up to len bytes of an image's decoded disk at offset into the transfer window; answers the count "
            "(len 0 ends the read and closes the image)", .method = {.ui_flags = MM_IO,
                .args = files_xfer_args,
                .nargs = 3,
                .result = VK_UINT,
                .fn = files_method_xfer_read_disk}},
    {.kind = MK_METHOD,
     .name = "udif_open",
     .flags = M_CAT_INTERNAL,
     .doc = "Start writing a UDIF (.dmg) image from decoded bytes; answers a handle for udif_append",
     .method =
         {.ui_flags = MM_IO, .args = files_udif_open_args, .nargs = 6, .result = VK_INT, .fn = files_method_udif_open}},
    {.kind = MK_METHOD,
     .name = "udif_append",
     .flags = M_CAT_INTERNAL,
     .doc = "Append the transfer window's first len bytes to the image being written",
     .method = {.result_doc = "the image's stored (compressed) bytes so far",
                .ui_flags = MM_IO,
                .args = files_udif_append_args,
                .nargs = 2,
                .result = VK_UINT,
                .fn = files_method_udif_append}},
    {.kind = MK_METHOD,
     .name = "udif_finish",
     .flags = M_CAT_INTERNAL,
     .doc = "Complete the image being written (block map and trailer)",
     .method = {.result_doc = "{sectors, bytes_in, stored_bytes, zero_bytes, extents, crc}",
                .ui_flags = MM_IO,
                .args = files_udif_handle_args,
                .nargs = 1,
                .result = VK_MAP,
                .fn = files_method_udif_finish}},
    {.kind = MK_METHOD,
     .name = "udif_abort",
     .flags = M_CAT_INTERNAL,
     .doc = "Abandon the image being written and remove the partial file (handle -1: every one)",
     .method = {.ui_flags = MM_IO,
                .args = files_udif_handle_args,
                .nargs = 1,
                .result = VK_BOOL,
                .fn = files_method_udif_abort}},
    {.kind = MK_METHOD,
     .name = "convert",
     .examples = EXAMPLES("files.convert \"/opfs/images/hd/system.img\" \"/opfs/images/hd/system.dmg\"",
     "files.convert \"/opfs/images/hd/system.dmg\" \"/opfs/raw/system.img\" format=raw", "files.convert \"/opfs/raw/system.img\" \"/opfs/images/hd/system-small.dmg\" codec=xz"),
     .doc = "Write a disk image as a compact UDIF (.dmg), or as a flat raw image, and check it decodes the same",
     .method = {.result_doc = "{sectors, bytes_in, stored_bytes, zero_bytes, extents, crc}",
                .ui_flags = MM_IO,
                .args = files_convert_args,
                .nargs = 8,
                .result = VK_MAP,
                .fn = files_method_convert}},
    {.kind = MK_METHOD,
     .name = "verify",
     .examples = EXAMPLES("files.verify \"/opfs/images/hd/system.dmg\""),
     .doc = "Decode every chunk of a UDIF (.dmg) image and check its checksums",
     .method = {.result_doc = "{sectors, bytes_in, stored_bytes, zero_bytes, extents, crc}",
                .ui_flags = MM_IO,
                .args = files_path_arg,
                .nargs = 1,
                .result = VK_MAP,
                .fn = files_method_verify}},
    {.kind = MK_METHOD,
     .name = "udif_info",
     .examples = EXAMPLES("files.udif_info \"/opfs/images/hd/system.dmg\""),
     .doc = "What a UDIF (.dmg) image's block map says, without decoding it",
     .method = {.result_doc = "{sectors, bytes, stored_bytes, zero_bytes, extents, tables, crc, max_chunk_bytes, "
                              "gs_profile, in_place, source_name, origin}",
                .args = files_path_arg,
                .nargs = 1,
                .result = VK_MAP,
                .fn = files_method_udif_info}},
    {.kind = MK_ATTR,
     .name = "udif_max_chunk_kb",
     .flags = M_CAT_ADVANCED,
     .doc = "Largest decoded chunk, in KB, a UDIF from another tool is read in place with (larger: convert it)",
     .attr = {.type = VK_UINT, .get = files_attr_udif_max_chunk_kb, .set = files_attr_udif_max_chunk_kb_set}},
    {.kind = MK_METHOD,
     .name = "import",
     .examples = EXAMPLES("files.import \"/tmp/upload.img\" \"/opfs/images/hd/upload.img\""),
     .doc = "Copy a host file to a destination path",
     .method = {.result_doc = "the destination path",
                .ui_flags = MM_IO,
                .args = files_import_args,
                .nargs = 2,
                .result = VK_STRING,
                .fn = files_method_import}},
    {.kind = MK_METHOD,
     .name = "list_dir",
     .examples = EXAMPLES("files.list_dir \"/opfs/images\""),
     .doc = "List a directory's entry names",
     .method = {.result_doc = "the entry names, as strings",
                .args = files_list_dir_args,
                .nargs = 1,
                .result = VK_LIST,
                .fn = files_method_list_dir}},
    {.kind = MK_METHOD,
     .name = "cp",
     .examples = EXAMPLES("files.cp \"/opfs/images/fd/tools.dsk\" \"/opfs/backup/tools.dsk\"",
     "files.cp \"/opfs/images\" \"/opfs/backup\" recursive=true"),
     .doc = "Copy a host or VFS path to another VFS path",
     .method = {.ui_flags = MM_IO, .args = files_cp_args, .nargs = 3, .result = VK_BOOL, .fn = files_method_cp}},
    {.kind = MK_METHOD,
     .name = "export_raw",
     .examples = EXAMPLES("files.export_raw \"/opfs/images/fd/disk.image\" \"/opfs/raw/disk.raw\""),
     .doc = "Decode a disk image (incl. NDIF nested in a mounted image) to a flat raw image on the host",
     .method = {.ui_flags = MM_IO,
                .args = files_export_raw_args,
                .nargs = 2,
                .result = VK_BOOL,
                .fn = files_method_export_raw}},
    {.kind = MK_METHOD,
     .name = "find_media",
     .examples = EXAMPLES("files.find_media \"/opfs/unpacked\"",
     "files.find_media \"/opfs/unpacked\" \"/opfs/images/fd/found.dsk\""),
     .doc = "Find a recognised floppy/disk image in a directory",
     .method = {.ui_flags = MM_IO,
                .args = files_find_media_args,
                .nargs = 2,
                .result = VK_BOOL,
                .fn = files_method_find_media}},
    {.kind = MK_METHOD,
     .name = "create",
     .examples = EXAMPLES("files.create \"/opfs/images/hd/new.dmg\" \"hd\" \"40M\"",
     "files.create \"/opfs/images/fd/blank.dsk\" \"floppy\" \"800K\"", "files.create \"/opfs/images/hd/profile.image\" \"profile\" 4980736"),
     .doc = "Create a blank image file of a kind and size (inserts nothing)",
     .method =
         {.ui_flags = MM_IO, .args = files_create_args, .nargs = 3, .result = VK_BOOL, .fn = files_method_create}},
    {.kind = MK_METHOD,
     .name = "rm",
     .examples = EXAMPLES("files.rm \"/opfs/images/hd/old.img\""),
     .doc = "Recursively remove a file or directory (keeps the worker FS coherent)",
     .method = {.ui_flags = MM_IO | MM_DESTRUCTIVE | MM_MUTATE,
                .args = files_rm_args,
                .nargs = 1,
                .result = VK_NONE,
                .fn = files_method_rm}},
    {.kind = MK_METHOD,
     .name = "mv",
     .examples = EXAMPLES("files.mv \"/opfs/images/hd/new.img\" \"/opfs/images/hd/work.img\""),
     .doc = "Move/rename a file or directory (keeps the worker FS coherent)",
     .method = {.ui_flags = MM_IO, .args = files_mv_args, .nargs = 2, .result = VK_NONE, .fn = files_method_mv}},
    {.kind = MK_METHOD,
     .name = "partmap",
     .examples = EXAMPLES("files.partmap \"/opfs/images/hd/system.img\""),
     .doc = "Print the Apple Partition Map of an image",
     .method = {.ui_flags = MM_IO, .args = files_path_arg, .nargs = 1, .result = VK_BOOL, .fn = files_method_partmap}},
    {.kind = MK_METHOD,
     .name = "identify",
     .examples = EXAMPLES("files.identify \"/opfs/upload/disk.img\""),
     .doc = "What a file is: whether it opens as a disk image (and why not), its archive, wrapper layers, size, "
            "tags, floppy layout, partition map, Mac OS volumes, and which kinds of drive take it", .method = {.result_doc =
                    "{opens, refusal, archive, encoding, file_size, size, sectors, tags, floppy, boot_blocks, "
                    "map, hybrid, fits, kind, rom, volumes}",
                .args = files_path_arg,
                .nargs = 1,
                .result = VK_MAP,
                .fn = files_method_identify,
                .ui_flags = MM_IO}},
    {.kind = MK_METHOD,
     .name = "path_exists",
     .examples = EXAMPLES("files.path_exists \"/opfs/images/hd/system.img\""),
     .doc = "True if the path resolves in the shell VFS",
     .method = {.args = files_any_path_arg, .nargs = 1, .result = VK_BOOL, .fn = files_method_path_exists}},
    {.kind = MK_METHOD,
     .name = "path_size",
     .examples = EXAMPLES("files.path_size \"/opfs/images/hd/system.img\""),
     .doc = "File size in bytes (0 on stat failure)",
     .method = {.args = files_any_path_arg, .nargs = 1, .result = VK_UINT, .fn = files_method_path_size}},
    {.kind = MK_METHOD,
     .name = "path_compare",
     .flags = M_CAT_ADVANCED,
     .doc = "Byte-compare two files: -1 if identical, else the first differing offset",
     .method = {.ui_flags = MM_IO,
                .args = files_compare_args,
                .nargs = 2,
                .result = VK_INT,
                .fn = files_method_path_compare}},
    {.kind = MK_METHOD,
     .name = "ls",
     .examples = EXAMPLES("files.ls", "files.ls \"/opfs/images\""),
     .doc = "Print a directory listing",
     .method = {.args = files_path_arg_optional, .nargs = 1, .result = VK_NONE, .fn = files_method_ls}},
    {.kind = MK_METHOD,
     .name = "list",
     .examples = EXAMPLES("files.list", "files.list \"/opfs/images/hd/system.img/System Folder\""),
     .doc = "List a directory, descending into disk images and archives",
     .method = {.result_doc = "a list of {name, kind, size, rsrc_size, mtime, expandable} maps; expandable is "
                              "nil for a compressed archive member, which only a decode can tell "
                              "(files.expandable)",
                .args = files_path_arg_optional,
                .nargs = 1,
                .result = VK_LIST,
                .fn = files_method_list}},
    {.kind = MK_METHOD,
     .name = "expandable",
     .examples = EXAMPLES("files.expandable \"/opfs/dl/disks.zip/System.dsk\""),
     .doc = "Whether a file opens as a disk image or an archive (decoding a compressed member to find out)",
     .method =
         {.ui_flags = MM_IO, .args = files_path_arg, .nargs = 1, .result = VK_BOOL, .fn = files_method_expandable}},
    {.kind = MK_METHOD,
     .name = "mkdir",
     .examples = EXAMPLES("files.mkdir \"/opfs/images/cd\""),
     .doc = "Create a directory (one already there is success)",
     .method = {.args = files_any_path_arg, .nargs = 1, .result = VK_NONE, .fn = files_method_mkdir}},
    {.kind = MK_METHOD,
     .name = "cd",
     .examples = EXAMPLES("files.cd \"/opfs/images\"", "files.cd .."),
     .doc = "Make a directory the current one: where relative paths start, and what ls lists by default",
     .method = {.args = files_dir_arg, .nargs = 1, .result = VK_NONE, .fn = files_method_cd}},
    {.kind = MK_METHOD,
     .name = "pwd",
     .examples = EXAMPLES("files.pwd"),
     .doc = "The current directory",
     .method = {.args = NULL, .nargs = 0, .result = VK_STRING, .fn = files_method_pwd}},
    {.kind = MK_METHOD,
     .name = "cat",
     .examples = EXAMPLES("files.cat \"/opfs/notes.txt\""),
     .doc = "Print the raw bytes of a file (data fork, rsrc, finder_info)",
     .method = {.args = files_any_path_arg, .nargs = 1, .result = VK_NONE, .fn = files_method_cat}},
    {.kind = MK_METHOD,
     .name = "download",
     .examples = EXAMPLES("files.download \"/opfs/images/hd/system.img\""),
     .doc = "Trigger a browser file download (WASM-only)",
     .method =
         {.ui_flags = MM_IO, .args = files_any_path_arg, .nargs = 1, .result = VK_BOOL, .fn = files_method_download}},
};

static const class_desc_t files_class = {
    .name = "files",
    .members = files_members,
    .n_members = sizeof(files_members) / sizeof(files_members[0]),
    .doc = "Host files, disk images, image mounts and archives",
};

// === files.mounts =============================================================
//
// The image-VFS auto-mount cache as a collection, indexed by each mount's
// never-reused serial number (image_vfs.h).  image_vfs.c stays free of the
// object model (unit tests link it bare), so the entry objects live here:
// made on demand when a serial is first handed out and freed once its mount
// is gone -- both only ever on the object-model thread, in get()/next().  A
// freed entry fires its invalidators, so a held reference goes stale rather
// than dangling.

static struct object *s_files_object = NULL;

// The serial an entry object stands for.
static int mount_entry_serial(struct object *self) {
    return object_entry_index(self);
}

// Snapshot of the entry's mount; false when it has been unmounted since.
static bool mount_entry_info(struct object *self, image_vfs_mount_info_t *info) {
    return image_vfs_mount_info(mount_entry_serial(self), info);
}

// The fields of a mount entry, each attribute's user_data.
enum { MOUNT_PATH, MOUNT_FORMAT, MOUNT_PARTITIONS, MOUNT_REFCOUNT, MOUNT_BUSY, MOUNT_STALE };

// One getter for every mount attribute: the field its user_data names.
static DEF_GETTER(mount_attr_get) {
    image_vfs_mount_info_t info;
    if (!mount_entry_info(self, &info))
        return val_err("mount %d is gone", mount_entry_serial(self));
    switch ((int)(uintptr_t)m->attr.user_data) {
    case MOUNT_PATH:
        return val_str(info.path);
    case MOUNT_FORMAT:
        return val_str(info.format);
    case MOUNT_PARTITIONS:
        return val_uint(4, info.partitions);
    case MOUNT_REFCOUNT:
        return val_uint(4, info.refcount);
    case MOUNT_STALE:
        return val_bool(info.stale);
    default:
        return val_bool(info.busy);
    }
}

// `files.mounts[n].unmount()` — drop this cached image-VFS mount.  With
// handles still open the mount refuses new access and the last handle to
// close drops it.
static DEF_METHOD(mount_method_unmount) {
    image_vfs_mount_info_t info;
    if (!mount_entry_info(self, &info))
        return val_err("unmount: mount %d is gone", mount_entry_serial(self));
    int rc = image_vfs_unmount(info.path);
    if (rc == 0) {
        out_printf("unmounted %s\n", info.path);
        return val_bool(true);
    }
    if (rc == -EBUSY)
        out_printf("image unmount: %s has live handles; refusing new access until they close\n", info.path);
    else
        out_printf("image unmount: %s: %s\n", info.path, strerror(-rc));
    return val_bool(false);
}

static const member_t files_mount_members[] = {
    {.kind = MK_ATTR,
     .name = "path",
     .doc = "Canonical host path of the mounted image file",
     .attr = {.type = VK_STRING, .get = mount_attr_get, .user_data = (const void *)(uintptr_t)MOUNT_PATH}                                                                                                      },
    {.kind = MK_ATTR,
     .name = "format",
     .doc = "What the mount reads: a volume label (HFS, HFS+, MFS, UFS, ISO 9660, ...) or an archive format (sit, zip, "
            "...)",                                                                                      .attr = {.type = VK_STRING, .get = mount_attr_get, .user_data = (const void *)(uintptr_t)MOUNT_FORMAT}},
    {.kind = MK_ATTR,
     .name = "partitions",
     .doc = "Partitions the mount exposes",
     .attr =
         {.type = VK_UINT, .width = 4, .get = mount_attr_get, .user_data = (const void *)(uintptr_t)MOUNT_PARTITIONS}                                                                                          },
    {.kind = MK_ATTR,
     .name = "refcount",
     .doc = "Open handles into the mount",
     .attr =
         {.type = VK_UINT, .width = 4, .get = mount_attr_get, .user_data = (const void *)(uintptr_t)MOUNT_REFCOUNT}                                                                                            },
    {.kind = MK_ATTR,
     .name = "busy",
     .doc = "True while the mount refuses service (unmount pending, or the image is attached writable)",
     .attr = {.type = VK_BOOL, .get = mount_attr_get, .user_data = (const void *)(uintptr_t)MOUNT_BUSY}                                                                                                        },
    {.kind = MK_ATTR,
     .name = "stale",
     .doc = "True once the image file changed: a newer mount serves it, this one only its open handles",
     .attr = {.type = VK_BOOL, .get = mount_attr_get, .user_data = (const void *)(uintptr_t)MOUNT_STALE}                                                                                                       },
    {.kind = MK_METHOD,
     .name = "unmount",
     .doc = "Drop this cached image mount",
     .method = {.ui_flags = MM_MUTATE, .args = NULL, .nargs = 0, .result = VK_BOOL, .fn = mount_method_unmount}                                                                                                },
};

static const class_desc_t files_mount_class = {
    .name = "mount",
    .members = files_mount_members,
    .n_members = sizeof(files_mount_members) / sizeof(files_mount_members[0]),
    .doc = "One cached disk-image mount",
};

// The mount entry objects, by serial: made when a serial is first handed
// out and freed once its mount is gone.
static object_cache_t s_mounts = OBJECT_CACHE(&files_mount_class, NULL);

// Whether an entry's mount is still there.
static bool mount_entry_live(struct object *entry, void *ud) {
    (void)ud;
    return image_vfs_mount_info(mount_entry_serial(entry), NULL);
}

static struct object *files_mounts_get(struct object *self, int index) {
    (void)self;
    if (index < 0 || !image_vfs_mount_info(index, NULL))
        return NULL;
    struct object *o = object_cache_find(&s_mounts, index);
    if (o)
        return o;
    object_cache_sweep(&s_mounts, mount_entry_live, NULL);
    return object_cache_at(&s_mounts, index, NULL);
}

static int files_mounts_next(struct object *self, int prev_index) {
    (void)self;
    if (prev_index < 0)
        object_cache_sweep(&s_mounts, mount_entry_live, NULL);
    return image_vfs_next_serial(prev_index);
}

// `files.mounts.find(path)` — the index of the mount caching `path`
// (relative, canonical, or through the VFS's own path forms), or -1.
static DEF_METHOD(files_mounts_method_find) {
    const char *path = argv[0].s;
    char resolved[VFS_PATH_MAX];
    const vfs_backend_t *be = NULL;
    void *bctx = NULL;
    const char *tail = NULL;
    if (vfs_resolve(path, resolved, sizeof(resolved), &be, &bctx, &tail) == 0)
        path = resolved;
    return val_int(image_vfs_serial_for_path(path));
}

static const member_t files_mounts_verbs[] = {
    {.kind = MK_METHOD,
     .name = "find",
     .examples = EXAMPLES("files.mounts.find \"/opfs/images/hd/system.img\""),
     .doc = "Index of the mount caching an image path, or -1",
     .method = {.args = files_path_arg, .nargs = 1, .result = VK_INT, .fn = files_mounts_method_find}},
};

static const collection_desc_t files_mounts = {
    .entry = &files_mount_class,
    .by_index = {.get = files_mounts_get, .next = files_mounts_next},
    .name = "mounts",
    .doc = "Cached disk-image mounts, by mount serial",
    .entries_doc = "Cached image mounts, by mount serial",
    .verbs = files_mounts_verbs,
    .n_verbs = sizeof(files_mounts_verbs) / sizeof(files_mounts_verbs[0]),
};

// `files` is a process singleton created at shell init: the file methods,
// the mounts collection and the archive child live as long as the process.
// The images a machine holds are its bays' (find role=image).
void files_init(void) {
    if (s_files_object)
        return;
    s_files_object = object_new(&files_class, NULL, "files");
    if (!s_files_object)
        return;
    object_set_label(s_files_object, "Files");
    object_set_order(s_files_object, OBJ_ORDER_FILES);
    object_attach(object_root(), s_files_object);
    struct object *mounts = object_collection_new(&files_mounts, NULL, "mounts");
    if (mounts) {
        object_set_label(mounts, "Mounts");
        object_set_order(mounts, 20);
        object_attach(s_files_object, mounts);
        object_cache_set_parent(&s_mounts, mounts);
    }
    archive_init(s_files_object);
    files_cache_attach(s_files_object);
    vfs_init(); // namespace formats, and the VFS as the path opener
    object_set_path_resolver(vfs_path_from_moved_cwd); // relative path arguments follow files.cd
}
