// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// storage_class.c
// Object-model class descriptors for `files` -- host files, disk images,
// image mounts and archives. See `files_members[]` near the bottom of the
// file for the method list (the directory-level ones are implemented in
// vfs/vfs_class.c, the archive child in archive.c). Split out from
// storage.c so the storage block-I/O unit test can link only the core
// delta-storage API without pulling in image / vfs / shell dependencies.

#include "checkpoint.h"
#include "checkpoint_images.h"
#include "chunk_cache.h"
#include "drive_catalog.h"
#include "format_registry.h"
#include "image_class.h"
#include "io_leaf.h"
#include "out.h"
#include "storage.h"
#include "io/io_worker.h"
#include "mailbox/mailbox.h"

#include "archive.h"
#include "codec.h"
#include "image.h"
#include "image_apm.h"
#include "image_chunkmap.h"
#include "image_hfs.h"
#include "image_internal.h"
#include "image_iso9660.h"
#include "image_kind.h"
#include "image_ndif.h"
#include "image_part.h"
#include "image_udif.h"
#include "image_vfs.h"
#include "image_volume.h"
#include "image_wrap.h"
#include "object.h"
#include "object_order.h"
#include "platform_hooks.h"
#include "rom.h"
#include "root.h"
#include "shell.h"
#include "storage_util.h"
#include "system.h"
#include "system_internal.h"
#include "udif_writer.h"
#include "value.h"
#include "vfs.h"
#include "vfs_class.h"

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

// `files.import(host_path, dst_path)` — copy `host_path` to `dst_path`
// through the VFS, e.g. into "/opfs/images/hd/foo.img".  The destination is
// the caller's to choose: the core does not pick where media lives
// (it used to fall back to /opfs/images/<hash>.img).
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
    return io_leaf_destination_attached(dst);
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

// files.create's work: the blank file (image_create_file_kind).
static int work_create(io_leaf_t *j) {
    int rc = image_create_file_kind(j->a, (image_kind_t)j->kind, j->size, j->err, sizeof j->err);
    return rc == 0 ? 0 : -EIO;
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

// `files.create(path, kind, size)` — a new blank image file of `kind`
// (floppy, hd or profile) holding `size` data bytes: the size of the image
// node it becomes (512 per sector, tags not counted).  `size` is a byte
// count, or a string drive_catalog_parse_size reads: a drive model
// ("HD20SC"), a human size ("40mb", snapped to a catalogue drive) or an
// exact one ("800K", "20M", "21411840").  An I/O job; it never overwrites,
// and inserts nothing (the drive's insert does that).
static DEF_METHOD(files_method_create) {
    const char *path = argv[0].s;
    image_kind_t kind = image_kind_by_name(argv[1].s);
    if (kind == IMAGE_KIND_NONE)
        return val_err("files.create: kind '%s' is not floppy, hd or profile", argv[1].s ? argv[1].s : "");
    uint64_t size = 0;
    if (argv[2].kind == VK_STRING)
        size = argv[2].s ? drive_catalog_parse_size(argv[2].s) : 0;
    else if (argv[2].kind == VK_INT)
        size = argv[2].i > 0 ? (uint64_t)argv[2].i : 0;
    else if (argv[2].kind == VK_UINT)
        size = argv[2].u;
    else
        return val_err("files.create: size must be a string or a byte count");
    if (size == 0)
        return val_err("files.create: invalid size (a drive model such as HD20SC, a size such as 40mb or 800K, "
                       "or a byte count)");
    if (destination_attached(path))
        return val_err("files.create: '%s' is attached to a device (E_BUSY)", path);
    io_leaf_t *j = io_leaf_new(path, NULL);
    if (!j)
        return val_err("files.create: out of memory");
    j->kind = (int)kind;
    j->size = size;
    j->work = work_create;
    return io_leaf_dispatch(j);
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
    int rc = rm_tree(path);
    if (rc < 0)
        return val_err("files.rm: cannot remove '%s': %s", path, strerror(-rc));
    return val_none();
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
    if (rename(src, dst) == 0)
        return val_none();
    char err[256] = {0};
    if (shell_cp_to_host(src, dst, true, err, sizeof(err)) < 0)
        return val_err("files.mv: %s", err[0] ? err : "move failed");
    // The copy succeeded; if the source can't be fully removed the operation
    // is a copy, not a move — report that instead of pretending success.
    int rc = rm_tree(src);
    if (rc < 0)
        return val_err("files.mv: copied, but failed to remove source '%s': %s", src, strerror(-rc));
    return val_none();
}

// `files.partmap(path)` — print the Apple Partition Map of an image.
static DEF_METHOD(files_method_partmap) {
    const char *path = argv[0].s;
    image_t *img = image_open_readonly(path);
    if (!img)
        return val_err("files.partmap: cannot open image '%s'", path);
    const char *errmsg = NULL;
    apm_table_t *table = image_apm_parse(img, &errmsg);
    if (!table) {
        image_close(img);
        return val_err("files.partmap: not an APM image: %s", errmsg ? errmsg : "unknown error");
    }
    // disk_size is whole 512-byte blocks: image_apm_parse refuses any other geometry.
    out_printf("format: APM (%uB blocks, %llu total)\n", (unsigned)APM_BLOCK_SIZE,
               (unsigned long long)(disk_size(img) / APM_BLOCK_SIZE));
    // The index column is as wide as the largest index (at least 2), so a
    // map with 100+ entries keeps its columns.
    int iw = 2;
    for (uint32_t i = 0; i < table->n_partitions; i++) {
        int w = snprintf(NULL, 0, "%u", (unsigned)table->partitions[i].index);
        if (w > iw)
            iw = w;
    }
    out_printf("  %-*s Name                             Type                        Start        Size  FS\n", iw, "#");
    for (uint32_t i = 0; i < table->n_partitions; i++) {
        const apm_partition_t *p = &table->partitions[i];
        out_printf("  %-*u %-32s %-24s %10llu  %10llu  %s\n", iw, (unsigned)p->index,
                   p->name[0] ? p->name : "(unnamed)", p->type[0] ? p->type : "(unknown)",
                   (unsigned long long)p->start_block, (unsigned long long)p->size_blocks,
                   image_apm_fs_kind_label(p->fs_kind));
    }
    image_apm_free(table);
    image_close(img);
    return val_bool(true);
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
    if (image_wrap_volume(img) < 0)
        return val_list(NULL, 0);
    uint64_t size = disk_size(img);
    apm_table_t *table = image_apm_parse(img, NULL);
    source_t *src = table ? image_source(img) : NULL;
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
        // Boot code for a PowerPC in the partition's boot fields: the
        // XCOFF BootX Mac OS X installs on an Old World Mac.
        val_map_put(b, "powerpc_booter", val_bool(p->boot_size > 0 && strcasecmp(p->processor, "powerpc") == 0));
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
    image_t *img = image_open_readonly(path);
    char error[256];
    snprintf(error, sizeof error, "%s", img ? "" : image_open_error());
    // A raw ProFile file of 532-byte blocks need not be a whole number of
    // 512-byte sectors: open it as one.
    bool profile_open = false;
    if (!img && file_size && file_size % (512 + 20) == 0) {
        img = image_open_kind(path, &(image_open_opts_t){.kind = IMAGE_KIND_PROFILE}, NULL, 0);
        profile_open = img != NULL;
    }
    image_facts_t f = {.opens = img && !profile_open};
    val_map_put(b, "opens", val_bool(img != NULL));
    val_map_put(b, "refusal", val_str(img ? "" : error)); // not "error": a map with one is a failure (result contract)
    val_map_put(b, "archive", val_str(arch ? arch : ""));
    val_map_put(b, "encoding", val_str(img && img->format ? img->format : ""));
    val_map_put(b, "file_size", val_uint(8, file_size));
    uint64_t size = img ? disk_size(img) : 0;
    f.size = size;
    val_map_put(b, "size", val_uint(8, size));
    val_map_put(b, "sectors", val_uint(8, size / 512));
    val_map_put(b, "tags", val_uint(4, img ? img->file_tag_bytes : 0));
    val_map_put(b, "floppy", val_str(f.opens ? identify_floppy_name(image_layout(img)) : ""));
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
    // stall watch sees a busy core, not a dead one (E1-09).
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
#define STORAGE_XFER_BYTES (2u << 20)
static uint8_t g_xfer[STORAGE_XFER_BYTES];

// `files.persistent` — whether what is written under /opfs outlives the page
// (false when the browser's storage could not be opened).
static DEF_GETTER(files_attr_persistent) {
    return val_bool(platform_storage_persistent());
}

static DEF_GETTER(files_attr_xfer_buffer) {
    return val_uint(4, (uint32_t)(uintptr_t)g_xfer);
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
    bool ok = fseeko(f, (off_t)x->offset, SEEK_SET) == 0 && fwrite(g_xfer, 1, (size_t)x->len, f) == (size_t)x->len;
    ok = (fclose(f) == 0) && ok;
    if (!ok) {
        snprintf(j->err, sizeof j->err, "write to '%s' at %llu failed", j->a, (unsigned long long)x->offset);
        return -EIO;
    }
    return 0;
}

static int work_xfer_read(io_leaf_t *j) {
    xfer_job_t *x = (xfer_job_t *)j->ud;
    FILE *f = fopen(j->a, "rb");
    if (!f) {
        int e = errno ? errno : EIO;
        snprintf(j->err, sizeof j->err, "cannot open '%s': %s", j->a, strerror(e));
        return -e;
    }
    x->got = 0;
    bool ok = fseeko(f, (off_t)x->offset, SEEK_SET) == 0;
    if (ok) {
        x->got = fread(g_xfer, 1, (size_t)x->len, f);
        ok = !ferror(f);
    }
    fclose(f);
    if (!ok) {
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

// === UDIF: the writer, conversion and verification ==========================
//
// Disk images enter /opfs/images compressed: the page streams the decoded
// bytes of an upload or a URL body through the transfer window into a
// writer (udif_open / udif_append / udif_finish), so neither the expanded
// image nor any full-size copy of it ever exists.  `convert` does the same
// from a file the core can open; `verify` reads a UDIF through once.

#define FILES_UDIF_HANDLES 4
static udif_writer_t *g_udif[FILES_UDIF_HANDLES];
static char *g_udif_path[FILES_UDIF_HANDLES];

typedef struct {
    int handle;
    uint32_t chunk_kb;
    int level; // < 0: the codec's default
    udif_codec_t codec;
    char *source_name;
    char *origin;
    uint64_t len;
    udif_writer_stats_t st;
    bool raw; // convert: to a flat raw image instead
    bool moof; // convert: to a MOOF (a floppy's tracks; a capture's unchanged ones copied through)
} udif_job_t;

static void udif_job_cleanup(io_leaf_t *j) {
    udif_job_t *u = (udif_job_t *)j->ud;
    if (u) {
        free(u->source_name);
        free(u->origin);
    }
    free(u);
}

static value_t udif_stats_map(const udif_writer_stats_t *st) {
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "sectors", val_uint(8, st->sectors));
    val_map_put(b, "bytes_in", val_uint(8, st->bytes_in));
    val_map_put(b, "stored_bytes", val_uint(8, st->stored_bytes));
    val_map_put(b, "zero_bytes", val_uint(8, st->zero_bytes));
    val_map_put(b, "extents", val_uint(8, st->extents));
    val_map_put(b, "crc", val_uint(4, st->crc));
    return val_map_finish(b);
}

static value_t answer_udif_stats(io_leaf_t *j) {
    return udif_stats_map(&((udif_job_t *)j->ud)->st);
}

static value_t answer_udif_stored(io_leaf_t *j) {
    return val_uint(8, ((udif_job_t *)j->ud)->st.stored_bytes);
}

static value_t answer_udif_handle(io_leaf_t *j) {
    return val_int(((udif_job_t *)j->ud)->handle);
}

// A message for an errno a writer returned, quota first: in the browser a
// full origin is what ENOSPC means.
static void udif_errmsg(io_leaf_t *j, const char *what, int rc) {
    const char *path = j->a ? j->a : "the image"; // (a copy that ran out of memory)
    if (rc == -ENOSPC || rc == -EDQUOT)
        snprintf(j->err, sizeof j->err, "not enough storage to %s '%s'", what, path);
    else
        snprintf(j->err, sizeof j->err, "%s '%s' failed: %s", what, path, strerror(rc < 0 ? -rc : EIO));
}

static int work_udif_open(io_leaf_t *j) {
    udif_job_t *u = (udif_job_t *)j->ud;
    int h = -1;
    for (int i = 0; i < FILES_UDIF_HANDLES; i++)
        if (!g_udif[i]) {
            h = i;
            break;
        }
    if (h < 0) {
        snprintf(j->err, sizeof j->err, "too many images being written (at most %d)", FILES_UDIF_HANDLES);
        return -EBUSY;
    }
    mkdir_parents(j->a);
    udif_writer_opts_t o = {.chunk_sectors = u->chunk_kb * 2,
                            .codec = u->codec,
                            .level = u->level,
                            .source_name = u->source_name,
                            .origin = u->origin};
    g_udif[h] = udif_writer_open(j->a, &o, j->err, sizeof j->err);
    if (!g_udif[h])
        return -EIO;
    g_udif_path[h] = gs_strdup(j->a);
    u->handle = h;
    return 0;
}

static udif_writer_t *udif_handle(io_leaf_t *j, int h) {
    if (h < 0 || h >= FILES_UDIF_HANDLES || !g_udif[h]) {
        snprintf(j->err, sizeof j->err, "no image is being written under handle %d", h);
        return NULL;
    }
    return g_udif[h];
}

// The path handle `h` writes, for messages: never NULL, even when copying
// it ran out of memory at open.
static const char *udif_path(int h) {
    return g_udif_path[h] ? g_udif_path[h] : "the image being written";
}

static void udif_release(int h) {
    g_udif[h] = NULL;
    free(g_udif_path[h]);
    g_udif_path[h] = NULL;
}

static int work_udif_append(io_leaf_t *j) {
    udif_job_t *u = (udif_job_t *)j->ud;
    udif_writer_t *w = udif_handle(j, u->handle);
    if (!w)
        return -EBADF;
    int rc = udif_writer_append(w, g_xfer, (size_t)u->len);
    if (rc) {
        free(j->a);
        j->a = gs_strdup(udif_path(u->handle));
        udif_errmsg(j, "write", rc);
    }
    udif_writer_progress(w, &u->st);
    return rc;
}

static int work_udif_finish(io_leaf_t *j) {
    udif_job_t *u = (udif_job_t *)j->ud;
    udif_writer_t *w = udif_handle(j, u->handle);
    if (!w)
        return -EBADF;
    free(j->a);
    j->a = gs_strdup(udif_path(u->handle));
    udif_release(u->handle);
    int rc = udif_writer_finish(w, &u->st); // frees the writer either way
    if (rc)
        udif_errmsg(j, "finish", rc);
    return rc;
}

static int work_udif_abort(io_leaf_t *j) {
    udif_job_t *u = (udif_job_t *)j->ud;
    if (u->handle == -1) {
        // Every handle: the recovery for a caller that lost track of its
        // own (a page that went away mid-upload).
        for (int h = 0; h < FILES_UDIF_HANDLES; h++) {
            udif_writer_t *w = g_udif[h];
            if (w) {
                udif_release(h);
                udif_writer_abort(w);
            }
        }
        return 0;
    }
    udif_writer_t *w = udif_handle(j, u->handle);
    if (!w)
        return -EBADF;
    udif_release(u->handle);
    udif_writer_abort(w);
    return 0;
}

// Why `path` did not open as a disk image, into `err`: the image layer's
// reason ("'x' is a UDIF image that ..."), or a plain "cannot open".
static void open_error_into(char *err, size_t cap, const char *path) {
    const char *why = image_open_error();
    if (*why)
        snprintf(err, cap, "'%s' is %s", path, why);
    else
        snprintf(err, cap, "cannot open '%s' as a disk image", path);
}

// The decoded bytes of an image the core can open, for a conversion.  A
// UDIF -- bare or inside any wrapper (gzip, MacBinary, ...) -- is opened
// with chunks bounded only by NDIF_MAX_CHUNK_BYTES, not by the in-place
// read's bound: a conversion passes every chunk once, which is how an image
// with chunks too large to read in place gets re-chunked.  Anything else
// goes through the image layer.
static source_t *open_decoded(const char *path, image_t **img, char *err, size_t cap) {
    *img = NULL;
    int e = 0;
    source_t *data = source_open_path(path, GS_FORK_DATA, &e);
    if (!data) {
        snprintf(err, cap, "cannot open '%s': %s", path, strerror(e ? -e : ENOENT));
        return NULL;
    }
    format_unwrapped_t u;
    format_unwrap_opts(data, NULL, &(format_unwrap_opts_t){.udif_max_chunk = NDIF_MAX_CHUNK_BYTES}, &u);
    source_release(data);
    const char *last = strrchr(u.chain, '+');
    last = last ? last + 1 : u.chain;
    if (u.failed_format && strcmp(u.failed_format, "udif") == 0) {
        snprintf(err, cap, "'%s' is a UDIF image this emulator cannot decode (%s)", path,
                 u.failed_rc == -ENOTSUP ? "unsupported compression" : strerror(-u.failed_rc));
        format_unwrapped_free(&u);
        return NULL;
    }
    if (strcmp(last, "udif") == 0) {
        // Through the image cache, so a chunk larger than the writer's read
        // is decoded once, not once per read
        source_t *s = source_cached(u.data);
        format_unwrapped_free(&u);
        return s;
    }
    format_unwrapped_free(&u);
    *img = image_open_readonly(path);
    if (!*img) {
        open_error_into(err, cap, path);
        return NULL;
    }
    return image_source(*img);
}

#define CONVERT_STEP (1u << 20)

// files.convert to a MOOF: the image opened as a floppy (so its GCR tags
// come with it) and exported as one -- a MOOF source's tracks copied through
// bit for bit (image_export_run_moof), anything else laid down from its
// sectors.  This job's image is its own, so the export runs here whole.
static int work_convert_moof(io_leaf_t *j, udif_job_t *u) {
    image_t *img = image_open_readonly_with_geometry(j->a, (image_geometry_t){.gcr_tags = true});
    if (!img) {
        open_error_into(j->err, sizeof j->err, j->a);
        return -EINVAL;
    }
    mkdir_parents(j->b);
    image_export_t *e = image_export_begin(img, j->b, j->err, sizeof j->err);
    int rc = e ? image_export_run(e, j->err, sizeof j->err) : -EINVAL;
    image_export_end(e);
    u->st.bytes_in = disk_size(img);
    u->st.sectors = u->st.bytes_in / UDIF_SECTOR_SIZE;
    image_close(img);
    return rc;
}

static int work_convert(io_leaf_t *j) {
    udif_job_t *u = (udif_job_t *)j->ud;
    vfs_stat_t vst;
    if (vfs_stat(j->b, &vst) == 0) {
        snprintf(j->err, sizeof j->err, "'%s' exists (refuses to overwrite)", j->b);
        return -EEXIST;
    }
    if (u->moof)
        return work_convert_moof(j, u);
    image_t *img = NULL;
    source_t *src = open_decoded(j->a, &img, j->err, sizeof j->err);
    if (!src) {
        image_close(img);
        return -EINVAL;
    }
    uint64_t total = source_size(src);
    uint8_t *buf = malloc(CONVERT_STEP);
    udif_writer_t *w = NULL;
    FILE *raw = NULL;
    int rc = buf ? 0 : -ENOMEM;
    mkdir_parents(j->b);
    if (!rc && u->raw) {
        raw = fopen(j->b, "wbx"); // exclusive: never truncates a file that appeared since the check
        if (!raw) {
            rc = errno ? -errno : -EIO;
            snprintf(j->err, sizeof j->err, "cannot create '%s': %s", j->b, strerror(-rc));
        }
    } else if (!rc) {
        const char *base = strrchr(j->a, '/');
        udif_writer_opts_t o = {.chunk_sectors = u->chunk_kb * 2,
                                .codec = u->codec,
                                .level = u->level,
                                .source_name = u->source_name ? u->source_name
                                               : base         ? base + 1
                                                              : j->a,
                                .origin = u->origin};
        w = udif_writer_open(j->b, &o, j->err, sizeof j->err);
        if (!w)
            rc = -EIO;
    }
    uint32_t crc = 0;
    for (uint64_t at = 0; !rc && at < total;) {
        if (io_check_cancelled()) {
            rc = -ECANCELED;
            snprintf(j->err, sizeof j->err, "cancelled");
            break;
        }
        size_t n = total - at < CONVERT_STEP ? (size_t)(total - at) : CONVERT_STEP;
        rc = source_read_exact(src, at, buf, n);
        if (rc) {
            snprintf(j->err, sizeof j->err, "read of '%s' at %llu failed", j->a, (unsigned long long)at);
            break;
        }
        crc = codec_crc32(crc, buf, n);
        if (raw) {
            if (fwrite(buf, 1, n, raw) != n) {
                rc = errno ? -errno : -EIO;
                udif_errmsg(j, "write", rc);
            }
        } else if ((rc = udif_writer_append(w, buf, n)) != 0) {
            udif_errmsg(j, "write", rc);
        }
        at += n;
        io_report_progress(at, total);
    }
    free(buf);
    source_release(src);
    image_close(img);
    if (raw) {
        if (fclose(raw) != 0 && !rc)
            rc = -EIO;
        if (rc)
            remove(j->b);
        u->st.bytes_in = u->st.stored_bytes = total;
        u->st.sectors = total / UDIF_SECTOR_SIZE;
        u->st.crc = crc;
        return rc;
    }
    if (rc) {
        udif_writer_abort(w);
        return rc;
    }
    rc = udif_writer_finish(w, &u->st);
    if (rc) {
        udif_errmsg(j, "finish", rc);
        return rc;
    }
    // Read what was written back through the verifier: the decoded bytes
    // must be the ones read (whole sectors: a tail is zero-padded).
    source_t *out = source_host(j->b, NULL);
    udif_writer_stats_t vs;
    char msg[200] = {0};
    rc = out ? udif_verify(out, &vs, msg, sizeof msg) : -EIO;
    source_release(out);
    uint32_t want = codec_crc32_zeros(crc, u->st.sectors * UDIF_SECTOR_SIZE - total);
    if (rc == 0 && (vs.crc != u->st.crc || vs.crc != want))
        rc = -EILSEQ, snprintf(msg, sizeof msg, "decoded checksum %08x, the source's is %08x", vs.crc, want);
    if (rc) {
        snprintf(j->err, sizeof j->err, "'%s' did not verify: %s", j->b, msg);
        remove(j->b);
    }
    return rc;
}

static int work_verify(io_leaf_t *j) {
    udif_job_t *u = (udif_job_t *)j->ud;
    int e = 0;
    source_t *s = source_open_path(j->a, GS_FORK_DATA, &e);
    if (!s) {
        snprintf(j->err, sizeof j->err, "cannot open '%s': %s", j->a, strerror(e ? -e : ENOENT));
        return -ENOENT;
    }
    char msg[200] = {0};
    int rc = udif_verify(s, &u->st, msg, sizeof msg);
    source_release(s);
    if (rc)
        snprintf(j->err, sizeof j->err, "%s: %s", j->a, msg);
    return rc;
}

static value_t udif_dispatch(const char *a, const char *b, udif_job_t *u, int (*work)(io_leaf_t *),
                             value_t (*answer)(io_leaf_t *), const char *what) {
    io_leaf_t *j = io_leaf_new(a, b);
    if (!j || !u) {
        if (u)
            free(u->source_name), free(u->origin);
        free(u);
        io_leaf_free(j);
        return val_err("%s: out of memory", what);
    }
    j->ud = u;
    j->cleanup = udif_job_cleanup;
    j->work = work;
    j->answer = answer;
    return io_leaf_dispatch(j);
}

// An integer argument that may be absent (VK_NONE) or given as a string.
// A string that is not a whole integer ("abc", "5x") is INT64_MAX, which
// every caller's range check refuses.
static int64_t opt_int(const value_t *v, int64_t dflt) {
    if (v->kind == VK_INT)
        return v->i;
    if (v->kind == VK_UINT)
        return (int64_t)v->u;
    if (v->kind == VK_STRING && v->s && *v->s) {
        char *end = NULL;
        errno = 0;
        long long n = strtoll(v->s, &end, 10);
        return (errno || !end || *end) ? INT64_MAX : n;
    }
    return dflt;
}

static bool chunk_kb_ok(int64_t kb) {
    return kb >= 4 && kb <= 1024 && (kb & (kb - 1)) == 0;
}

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
static source_t *g_rd_src;
static image_t *g_rd_img;
static char *g_rd_path;
static pthread_mutex_t g_rd_mu = PTHREAD_MUTEX_INITIALIZER;

static void read_disk_close(void) {
    source_release(g_rd_src);
    image_close(g_rd_img);
    free(g_rd_path);
    g_rd_src = NULL;
    g_rd_img = NULL;
    g_rd_path = NULL;
}

// Close the cached download source when it is `path` or lies under it.
static void read_disk_release(const char *path) {
    if (!path || !*path)
        return;
    pthread_mutex_lock(&g_rd_mu);
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/')
        n--;
    if (g_rd_path && strncmp(g_rd_path, path, n) == 0 && (g_rd_path[n] == '\0' || g_rd_path[n] == '/'))
        read_disk_close();
    pthread_mutex_unlock(&g_rd_mu);
}

static int work_xfer_read_disk_locked(io_leaf_t *j) {
    xfer_job_t *x = (xfer_job_t *)j->ud;
    x->got = 0;
    if (x->len == 0) {
        read_disk_close(); // the page is done with it
        return 0;
    }
    if (!g_rd_path || strcmp(g_rd_path, j->a) != 0 || x->offset == 0) {
        read_disk_close();
        g_rd_src = open_decoded(j->a, &g_rd_img, j->err, sizeof j->err);
        if (!g_rd_src) {
            read_disk_close();
            return -EINVAL;
        }
        g_rd_path = gs_strdup(j->a);
    }
    uint64_t size = source_size(g_rd_src);
    if (x->offset >= size) {
        read_disk_close(); // done with it
        return 0;
    }
    size_t n = size - x->offset < x->len ? (size_t)(size - x->offset) : (size_t)x->len;
    if (source_read_exact(g_rd_src, x->offset, g_xfer, n) != 0) {
        snprintf(j->err, sizeof j->err, "read of '%s' at %llu failed", j->a, (unsigned long long)x->offset);
        read_disk_close();
        return -EIO;
    }
    x->got = n;
    return 0;
}

static int work_xfer_read_disk(io_leaf_t *j) {
    pthread_mutex_lock(&g_rd_mu);
    int rc = work_xfer_read_disk_locked(j);
    pthread_mutex_unlock(&g_rd_mu);
    return rc;
}

static DEF_METHOD(files_method_xfer_read_disk) {
    uint64_t offset = argv[1].u, len = argv[2].u;
    if (len > STORAGE_XFER_BYTES)
        len = STORAGE_XFER_BYTES;
    return xfer_dispatch(argv[0].s, offset, len, work_xfer_read_disk, answer_xfer_read, "files.xfer_read_disk");
}

// The optional `level` argument: 0..9, or (absent) the codec's default.
static bool opt_level(int argc, const value_t *argv, int at, int *level) {
    int64_t v = argc > at ? opt_int(&argv[at], INT64_MIN) : INT64_MIN;
    *level = v == INT64_MIN ? -1 : (int)v;
    return v == INT64_MIN || (v >= 0 && v <= 9);
}

// The optional `codec` argument: "zlib" (the default) or "xz".
static bool opt_codec(int argc, const value_t *argv, int at, udif_codec_t *codec) {
    const char *name = argc > at && argv[at].kind == VK_STRING ? argv[at].s : NULL;
    return udif_codec_parse(name, codec) == 0;
}

// `files.udif_open(path, [chunk_kb], [level], [source_name], [origin],
// [codec])` -- start writing a UDIF at `path` (which must not exist);
// answers a handle.  `origin` is recorded as is (gs-origin) and reported by
// files.udif_info.
static DEF_METHOD(files_method_udif_open) {
    int64_t kb = argc > 1 ? opt_int(&argv[1], 64) : 64;
    int level;
    udif_codec_t codec;
    if (!chunk_kb_ok(kb))
        return val_err("files.udif_open: chunk_kb %lld must be a power of two in 4..1024", (long long)kb);
    if (!opt_level(argc, argv, 2, &level))
        return val_err("files.udif_open: level out of range (0..9)");
    if (!opt_codec(argc, argv, 5, &codec))
        return val_err("files.udif_open: codec '%s' is neither zlib nor xz", argv[5].s);
    udif_job_t *u = calloc(1, sizeof *u);
    if (u) {
        u->handle = -1;
        u->chunk_kb = (uint32_t)kb;
        u->level = level;
        u->codec = codec;
        u->source_name = io_leaf_opt_str(argc, argv, 3);
        u->origin = io_leaf_opt_str(argc, argv, 4);
    }
    return udif_dispatch(argv[0].s, NULL, u, work_udif_open, answer_udif_handle, "files.udif_open");
}

// `files.udif_append(handle, len)` -- append the transfer window's first
// `len` bytes of the decoded image; answers the bytes stored so far.
static DEF_METHOD(files_method_udif_append) {
    uint64_t len = argv[1].u;
    if (len > STORAGE_XFER_BYTES)
        return val_err("files.udif_append: %llu bytes is more than the %u-byte window", (unsigned long long)len,
                       STORAGE_XFER_BYTES);
    udif_job_t *u = calloc(1, sizeof *u);
    if (u) {
        u->handle = (int)argv[0].i;
        u->len = len;
    }
    return udif_dispatch("", NULL, u, work_udif_append, answer_udif_stored, "files.udif_append");
}

// `files.udif_finish(handle)` -- complete the image; answers its stats.
static DEF_METHOD(files_method_udif_finish) {
    udif_job_t *u = calloc(1, sizeof *u);
    if (u)
        u->handle = (int)argv[0].i;
    return udif_dispatch("", NULL, u, work_udif_finish, answer_udif_stats, "files.udif_finish");
}

// `files.udif_abort(handle)` -- abandon the image and remove the partial file;
// handle -1 abandons every image being written.
static DEF_METHOD(files_method_udif_abort) {
    udif_job_t *u = calloc(1, sizeof *u);
    if (u)
        u->handle = (int)argv[0].i;
    return udif_dispatch("", NULL, u, work_udif_abort, NULL, "files.udif_abort");
}

// `files.convert(src, dst, [chunk_kb], [level], [format], [source_name],
// [origin], [codec])` -- write the decoded disk of any image the core reads
// as a UDIF (format "udif", the default) or a flat raw image ("raw"),
// checking the result decodes to the same bytes -- or a 400K/800K GCR
// floppy as a MOOF ("moof", the default for a .moof dst), whose tracks a
// MOOF source's capture gives where their sectors are unchanged.  A UDIF records
// `source_name` (default: src's own name) and `origin` (as files.udif_open
// does), and compresses with `codec`: zlib (UDZO, the default) or xz (ULMO).
static DEF_METHOD(files_method_convert) {
    int64_t kb = argc > 2 ? opt_int(&argv[2], 64) : 64;
    int level;
    udif_codec_t codec;
    bool fmt_given = argc > 4 && argv[4].kind == VK_STRING && argv[4].s && *argv[4].s;
    // A destination named .moof is a MOOF unless a format says otherwise.
    const char *fmt = fmt_given ? argv[4].s : path_has_ext(argv[1].s, ".moof") ? "moof" : "udif";
    if (!chunk_kb_ok(kb))
        return val_err("files.convert: chunk_kb %lld must be a power of two in 4..1024", (long long)kb);
    if (!opt_level(argc, argv, 3, &level))
        return val_err("files.convert: level out of range (0..9)");
    if (strcmp(fmt, "udif") != 0 && strcmp(fmt, "raw") != 0 && strcmp(fmt, "moof") != 0)
        return val_err("files.convert: format '%s' is not udif, raw or moof", fmt);
    if (strcmp(fmt, "moof") == 0 && !path_has_ext(argv[1].s, ".moof"))
        return val_err("files.convert: a MOOF destination is named .moof ('%s')", argv[1].s);
    if (!opt_codec(argc, argv, 7, &codec))
        return val_err("files.convert: codec '%s' is neither zlib nor xz", argv[7].s);
    if (destination_attached(argv[1].s))
        return val_err("files.convert: '%s' is attached to a device (E_BUSY)", argv[1].s);
    udif_job_t *u = calloc(1, sizeof *u);
    if (u) {
        u->chunk_kb = (uint32_t)kb;
        u->level = level;
        u->codec = codec;
        u->raw = strcmp(fmt, "raw") == 0;
        u->moof = strcmp(fmt, "moof") == 0;
        u->source_name = io_leaf_opt_str(argc, argv, 5);
        u->origin = io_leaf_opt_str(argc, argv, 6);
    }
    return udif_dispatch(argv[0].s, argv[1].s, u, work_convert, answer_udif_stats, "files.convert");
}

// `files.verify(path)` -- decode every chunk of a UDIF and check its
// checksums; answers what it saw.
static DEF_METHOD(files_method_verify) {
    udif_job_t *u = calloc(1, sizeof *u);
    return udif_dispatch(argv[0].s, NULL, u, work_verify, answer_udif_stats, "files.verify");
}

// `files.udif_info(path)` -- what a UDIF's trailer and block map say, read
// without decoding: cheap enough to answer at once.
static DEF_METHOD(files_method_udif_info) {
    int e = 0;
    source_t *s = source_open_path(argv[0].s, GS_FORK_DATA, &e);
    if (!s)
        return val_err("files.udif_info: cannot open '%s': %s", argv[0].s, strerror(e ? -e : ENOENT));
    udif_info_t in;
    int rc = udif_info(s, &in);
    uint64_t file_bytes = source_size(s);
    source_release(s);
    if (rc)
        return val_err("files.udif_info: '%s' is not a UDIF image this emulator reads", argv[0].s);
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "sectors", val_uint(8, in.sectors));
    val_map_put(b, "bytes", val_uint(8, in.byte_length));
    val_map_put(b, "stored_bytes", val_uint(8, file_bytes));
    val_map_put(b, "zero_bytes", val_uint(8, in.zero_bytes));
    val_map_put(b, "extents", val_uint(8, in.extents));
    val_map_put(b, "tables", val_uint(4, in.tables));
    val_map_put(b, "crc", val_uint(4, in.crc));
    val_map_put(b, "max_chunk_bytes", val_uint(8, in.max_chunk_bytes));
    val_map_put(b, "gs_profile", val_bool(in.is_gs_profile));
    val_map_put(b, "in_place", val_bool(in.is_gs_profile || in.max_chunk_bytes <= udif_inplace_max_chunk()));
    val_map_put(b, "source_name", val_str(in.source_name));
    val_map_put(b, "origin", val_str(in.origin));
    return val_map_finish(b);
}

static DEF_GETTER(files_attr_udif_max_chunk_kb) {
    return val_uint(8, udif_inplace_max_chunk() >> 10);
}

static DEF_SETTER(files_attr_udif_max_chunk_kb_set) {
    if (in.u < 64 || in.u > (NDIF_MAX_CHUNK_BYTES >> 10))
        return val_err("files.udif_max_chunk_kb: %llu out of range (64..%u)", (unsigned long long)in.u,
                       NDIF_MAX_CHUNK_BYTES >> 10);
    udif_set_inplace_max_chunk((size_t)in.u << 10);
    return val_none();
}

static const arg_decl_t files_udif_open_args[] = {
    ARG_PATH("path", "The image to create (must not exist)"),
    {.name = "chunk_kb",
                                                      .kind = VK_ANY,
                                                      .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_POLY,
                                                      .doc = "Chunk size in KB, a power of two in 4..1024",
                                                      .default_doc = "64"              },
    {.name = "level",
                                                      .kind = VK_ANY,
                                                      .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_POLY,
                                                      .doc = "Compression effort 1..9; 0 stores zero runs and raw chunks only",
                                                      .default_doc = "1 (zlib), 6 (xz)"},
    {.name = "source_name",
                                                      .kind = VK_STRING,
                                                      .validation_flags = OBJ_ARG_OPTIONAL,
                                                      .doc = "The original file name, recorded in the image",
                                                      .default_doc = "none"            },
    {.name = "origin",
                                                      .kind = VK_STRING,
                                                      .validation_flags = OBJ_ARG_OPTIONAL,
                                                      .doc = "Where the bytes came from (e.g. a URL), recorded in the image as is",
                                                      .default_doc = "none"            },
    {.name = "codec",
                                                      .kind = VK_STRING,
                                                      .validation_flags = OBJ_ARG_OPTIONAL,
                                                      .doc = "zlib (UDZO) or xz (ULMO: 14-16% smaller on system disks, decodes ~4x slower)",
                                                      .default_doc = "zlib"            },
};
static const arg_decl_t files_udif_append_args[] = {
    {.name = "handle", .kind = VK_INT,  .doc = "What udif_open answered"                                         },
    {.name = "len",    .kind = VK_UINT, .doc = "Bytes of the transfer window to append (at most files.xfer_size)"},
};
static const arg_decl_t files_udif_handle_args[] = {
    {.name = "handle", .kind = VK_INT, .doc = "What udif_open answered"},
};
static const arg_decl_t files_convert_args[] = {
    ARG_PATH("src", "Any disk image the emulator reads (raw, DiskCopy, NDIF, UDIF, ...)"),
    ARG_PATH("dst", "The image to write (must not exist)"),
    {.name = "chunk_kb",
                                                    .kind = VK_ANY,
                                                    .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_POLY,
                                                    .doc = "Chunk size in KB, a power of two in 4..1024",
                                                    .default_doc = "64"                                                                                                                    },
    {.name = "level",
                                                    .kind = VK_ANY,
                                                    .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_POLY,
                                                    .doc = "Compression effort 1..9; 0 stores zero runs and raw chunks only",
                                                    .default_doc = "1 (zlib), 6 (xz)"                                                                                                      },
    {.name = "format",
                                                    .kind = VK_STRING,
                                                    .validation_flags = OBJ_ARG_OPTIONAL,
                                                    .doc = "udif, raw for a flat image, or moof for a 400K/800K GCR floppy as a MOOF (a MOOF source's unchanged "
            "tracks copied bit for bit)",                                                                                                  .default_doc = "moof for a .moof dst, else udif"},
    {.name = "source_name",
                                                    .kind = VK_STRING,
                                                    .validation_flags = OBJ_ARG_OPTIONAL,
                                                    .doc = "The original file name, recorded in a UDIF",
                                                    .default_doc = "src's own name"                                                                                                        },
    {.name = "origin",
                                                    .kind = VK_STRING,
                                                    .validation_flags = OBJ_ARG_OPTIONAL,
                                                    .doc = "Where the image came from (e.g. a URL), recorded in a UDIF as is",
                                                    .default_doc = "none"                                                                                                                  },
    {.name = "codec",
                                                    .kind = VK_STRING,
                                                    .validation_flags = OBJ_ARG_OPTIONAL,
                                                    .doc = "zlib (UDZO) or xz (ULMO: 14-16% smaller on system disks, decodes ~4x slower)",
                                                    .default_doc = "zlib"                                                                                                                  },
};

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
static const arg_decl_t files_create_args[] = {
    ARG_PATH("path", "New image file (it must not exist; a hard disk named .dmg is stored as UDIF)"),
    {.name = "kind", .kind = VK_STRING, .doc = "floppy, hd or profile"},
    {.name = "size",
                                                                                              .kind = VK_ANY,
                                                                                              .validation_flags = OBJ_ARG_POLY,
                                                                                              .doc = "Data bytes (512 per sector): a count, a drive model (\"HD20SC\"), or a size (\"800K\", \"40mb\")"},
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
     .method = {.args = files_find_media_args, .nargs = 2, .result = VK_BOOL, .fn = files_method_find_media}},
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
     .method = {.ui_flags = MM_IO, .args = files_rm_args, .nargs = 1, .result = VK_NONE, .fn = files_method_rm}},
    {.kind = MK_METHOD,
     .name = "mv",
     .examples = EXAMPLES("files.mv \"/opfs/images/hd/new.img\" \"/opfs/images/hd/work.img\""),
     .doc = "Move/rename a file or directory (keeps the worker FS coherent)",
     .method = {.args = files_mv_args, .nargs = 2, .result = VK_NONE, .fn = files_method_mv}},
    {.kind = MK_METHOD,
     .name = "partmap",
     .examples = EXAMPLES("files.partmap \"/opfs/images/hd/system.img\""),
     .doc = "Print the Apple Partition Map of an image",
     .method = {.args = files_path_arg, .nargs = 1, .result = VK_BOOL, .fn = files_method_partmap}},
    {.kind = MK_METHOD,
     .name = "identify",
     .examples = EXAMPLES("files.identify \"/opfs/upload/disk.img\""),
     .doc = "What a file is: whether it opens as a disk image (and why not), its archive, wrapper layers, size, "
            "tags, floppy layout, partition map, Mac OS volumes, and which kinds of drive take it", .method = {.result_doc =
                    "{opens, refusal, archive, encoding, file_size, size, sectors, tags, floppy, map, hybrid, "
                    "fits, kind, rom, volumes}",
                .args = files_path_arg,
                .nargs = 1,
                .result = VK_MAP,
                .fn = files_method_identify}},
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
     .method = {.args = files_compare_args, .nargs = 2, .result = VK_INT, .fn = files_method_path_compare}},
    {.kind = MK_METHOD,
     .name = "ls",
     .examples = EXAMPLES("files.ls", "files.ls \"/opfs/images\""),
     .doc = "Print a directory listing",
     .method = {.args = files_path_arg_optional, .nargs = 1, .result = VK_NONE, .fn = files_method_ls}},
    {.kind = MK_METHOD,
     .name = "list",
     .examples = EXAMPLES("files.list", "files.list \"/opfs/images/hd/system.img/System Folder\""),
     .doc = "List a directory, descending into disk images and archives",
     .method = {.result_doc = "a list of {name, kind, size, rsrc_size, mtime, expandable} maps",
                .args = files_path_arg_optional,
                .nargs = 1,
                .result = VK_LIST,
                .fn = files_method_list}},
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

static struct object *g_files_object = NULL;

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
     .attr = {.type = VK_UINT,
              .width = 4,
              .get = mount_attr_get,
              .user_data = (const void *)(uintptr_t)MOUNT_REFCOUNT,
              .presentation_flags = VFLAG_VOLATILE}                                                                                                                                                            },
    {.kind = MK_ATTR,
     .name = "busy",
     .doc = "True while the mount refuses service (unmount pending, or the image is attached writable)",
     .attr = {.type = VK_BOOL,
              .get = mount_attr_get,
              .user_data = (const void *)(uintptr_t)MOUNT_BUSY,
              .presentation_flags = VFLAG_VOLATILE}                                                                                                                                                            },
    {.kind = MK_ATTR,
     .name = "stale",
     .doc = "True once the image file changed: a newer mount serves it, this one only its open handles",
     .attr = {.type = VK_BOOL,
              .get = mount_attr_get,
              .user_data = (const void *)(uintptr_t)MOUNT_STALE,
              .presentation_flags = VFLAG_VOLATILE}                                                                                                                                                            },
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
static object_cache_t g_mounts = OBJECT_CACHE(&files_mount_class, NULL);

// Whether an entry's mount is still there.
static bool mount_entry_live(struct object *entry, void *ud) {
    (void)ud;
    return image_vfs_mount_info(mount_entry_serial(entry), NULL);
}

static struct object *files_mounts_get(struct object *self, int index) {
    (void)self;
    if (index < 0 || !image_vfs_mount_info(index, NULL))
        return NULL;
    struct object *o = object_cache_find(&g_mounts, index);
    if (o)
        return o;
    object_cache_sweep(&g_mounts, mount_entry_live, NULL);
    return object_cache_at(&g_mounts, index, NULL);
}

static int files_mounts_next(struct object *self, int prev_index) {
    (void)self;
    if (prev_index < 0)
        object_cache_sweep(&g_mounts, mount_entry_live, NULL);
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
// === files.cache: the chunk cache's budgets and counters ======================
//
// Decoded chunks of compressed images and archive members (the chunk cache)
// live in memory up to one budget and spill to scratch files up to another
// (0: unbounded).  Lowering a budget frees what is over it at once; a
// spilled chunk is only ever a faster way to fetch it again.

static uint64_t cache_mib(uint64_t bytes) {
    return bytes >> 20;
}

static DEF_GETTER(cache_attr_memory_mb) {
    size_t mem = 0;
    chunk_cache_budgets(chunk_cache_default(), &mem, NULL);
    return val_uint(8, cache_mib(mem));
}

static DEF_SETTER(cache_attr_memory_mb_set) {
    if (in.u < 1 || in.u > 1u << 20)
        return val_err("files.cache.memory_mb: %llu out of range (1..1048576)", (unsigned long long)in.u);
    if (in.u > SIZE_MAX >> 20) // a 32-bit host (wasm32): the byte count must fit size_t
        return val_err("files.cache.memory_mb: %llu MB is more than this build can address", (unsigned long long)in.u);
    uint64_t spill = 0;
    chunk_cache_budgets(chunk_cache_default(), NULL, &spill);
    chunk_cache_set_budgets(chunk_cache_default(), (size_t)(in.u << 20), spill);
    return val_none();
}

static DEF_GETTER(cache_attr_spill_mb) {
    uint64_t spill = 0;
    chunk_cache_budgets(chunk_cache_default(), NULL, &spill);
    return val_uint(8, cache_mib(spill));
}

static DEF_SETTER(cache_attr_spill_mb_set) {
    if (in.u > 1u << 24)
        return val_err("files.cache.spill_mb: %llu out of range (0..16777216)", (unsigned long long)in.u);
    size_t mem = 0;
    chunk_cache_budgets(chunk_cache_default(), &mem, NULL);
    chunk_cache_set_budgets(chunk_cache_default(), mem, in.u << 20);
    return val_none();
}

static DEF_GETTER(cache_attr_image_mb) {
    size_t mem = 0;
    chunk_cache_budgets(chunk_cache_images(), &mem, NULL);
    return val_uint(8, cache_mib(mem));
}

static DEF_SETTER(cache_attr_image_mb_set) {
    if (in.u < 1 || in.u > 1u << 16)
        return val_err("files.cache.image_mb: %llu out of range (1..65536)", (unsigned long long)in.u);
    if (in.u > SIZE_MAX >> 20) // a 32-bit host (wasm32): the byte count must fit size_t
        return val_err("files.cache.image_mb: %llu MB is more than this build can address", (unsigned long long)in.u);
    chunk_cache_images_set_budget(chunk_cache_images(), (size_t)(in.u << 20));
    return val_none();
}

// The image budget in force: image_mb, raised for images with large chunks.
static DEF_GETTER(cache_attr_image_budget_mb) {
    return val_uint(8, cache_mib(chunk_cache_effective_budget(chunk_cache_images())));
}

// One counter of chunk_cache_stats, picked by the member's name.
static DEF_GETTER(cache_attr_stat) {
    chunk_cache_stats_t st;
    const char *n = m->name;
    bool image = strncmp(n, "image_", 6) == 0;
    chunk_cache_stats(image ? chunk_cache_images() : chunk_cache_default(), &st);
    if (image)
        n += 6;
    uint64_t v = strcmp(n, "memory_bytes") == 0  ? st.mem_bytes
                 : strcmp(n, "spill_bytes") == 0 ? st.spill_bytes
                 : strcmp(n, "hits") == 0        ? st.hits + st.spill_hits
                 : strcmp(n, "misses") == 0      ? st.misses
                                                 : st.evictions;
    return val_uint(8, v);
}

static DEF_GETTER(cache_attr_direct_bytes) {
    return val_uint(8, source_cache_direct_bytes());
}

#define CACHE_STAT(nm, what)                                                                                           \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = nm, .doc = what, .attr = {                                                            \
            .type = VK_UINT,                                                                                           \
            .get = cache_attr_stat,                                                                                    \
            .set = NULL,                                                                                               \
            .presentation_flags = VFLAG_VOLATILE                                                                       \
        }                                                                                                              \
    }

static const member_t files_cache_members[] = {
    {.kind = MK_ATTR,
     .name = "memory_mb",
     .doc = "Memory the chunk cache may hold, in MiB (decoded chunks of compressed images and archive members)",
     .attr = {.type = VK_UINT, .get = cache_attr_memory_mb, .set = cache_attr_memory_mb_set}                                                                                                                                    },
    {.kind = MK_ATTR,
     .name = "spill_mb",
     .doc = "Scratch space evicted chunks may spill to, in MiB; 0 is unbounded",
     .attr = {.type = VK_UINT, .get = cache_attr_spill_mb, .set = cache_attr_spill_mb_set}                                                                                                                                      },
    {.kind = MK_ATTR,
     .name = "image_mb",
     .doc = "Memory, in MiB, for the image cache: every disk image's bytes, raw or decoded from UDIF, NDIF or "
            "QCOW2 (a compressed chunk held whole); never spilled",                                              .attr = {.type = VK_UINT, .get = cache_attr_image_mb, .set = cache_attr_image_mb_set}                          },
    {.kind = MK_ATTR,
     .name = "image_budget_mb",
     .doc = "The image budget in force, in MiB: image_mb is sized for 64 KiB chunks and is raised to hold as many "
            "chunks of an image whose chunks are larger (up to 256 MiB)",                                        .attr = {.type = VK_UINT, .get = cache_attr_image_budget_mb, .set = NULL, .presentation_flags = VFLAG_VOLATILE}},
    CACHE_STAT("memory_bytes", "Bytes of chunks held in memory now"),
    CACHE_STAT("spill_bytes", "Bytes of chunks in spill files now"),
    CACHE_STAT("hits", "Reads served without decoding again (memory or spill)"),
    CACHE_STAT("misses", "Reads that needed a chunk fetched"),
    CACHE_STAT("evictions", "Chunks pushed out of memory"),
    CACHE_STAT("image_memory_bytes", "Bytes of disk-image units held now"),
    CACHE_STAT("image_hits", "Disk-image units read from the cache"),
    CACHE_STAT("image_misses", "Disk-image units read or decoded from the image"),
    CACHE_STAT("image_evictions", "Disk-image units dropped for room"),
    {.kind = MK_ATTR,
     .name = "image_direct_bytes",
     .doc = "Bytes of disk images read past the image cache: the plain bytes of reads of a megabyte or more",
     .attr = {.type = VK_UINT, .get = cache_attr_direct_bytes, .set = NULL, .presentation_flags = VFLAG_VOLATILE}                                                                                                               },
};

static const class_desc_t files_cache_class = {
    .name = "cache",
    .members = files_cache_members,
    .n_members = sizeof(files_cache_members) / sizeof(files_cache_members[0]),
    .doc = "The chunk cache that decoded image and archive data is served from: its budgets and counters",
};

void files_init(void) {
    if (g_files_object)
        return;
    g_files_object = object_new(&files_class, NULL, "files");
    if (!g_files_object)
        return;
    object_set_label(g_files_object, "Files");
    object_set_order(g_files_object, OBJ_ORDER_FILES);
    object_attach(object_root(), g_files_object);
    struct object *mounts = object_collection_new(&files_mounts, NULL, "mounts");
    if (mounts) {
        object_set_label(mounts, "Mounts");
        object_set_order(mounts, 20);
        object_attach(g_files_object, mounts);
        object_cache_set_parent(&g_mounts, mounts);
    }
    archive_init(g_files_object);
    struct object *cache = object_new(&files_cache_class, NULL, "cache");
    if (cache) {
        object_set_label(cache, "Cache");
        object_set_order(cache, 40);
        object_attach(g_files_object, cache);
    }
    vfs_init(); // namespace formats, and the VFS as the path opener
}
