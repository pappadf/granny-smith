// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// storage_class.c
// The storage layer's tools under the `files` node: blank images
// (files.create), the partition map (files.partmap), the streaming UDIF
// writer's handles (files.udif_open / append / finish / abort), conversion
// and verification (files.convert, files.verify, files.udif_info), and the
// files.cache child.  The node itself -- its member table, paths, copies,
// identify, the transfer window's methods, mounts -- is vfs/vfs_class.c,
// which lists these methods (storage_class.h).  Each job is a thin wrapper
// over image_open_decoded, udif_writer and the image layer.

#include "storage_class.h"

#include "codec.h"
#include "drive_catalog.h"
#include "host_file.h"
#include "image.h"
#include "image_apm.h"
#include "image_internal.h"
#include "image_kind.h"
#include "image_moof.h"
#include "image_ndif.h"
#include "image_udif.h"
#include "image_volume.h"
#include "out.h"
#include "source.h"
#include "udif_writer.h"
#include "vbuf.h"
#include "io/io_leaf.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

// A destination under a device is never written over (E_BUSY): the guest
// is using it.
static bool destination_attached(const char *dst) {
    return image_path_is_open_writable(dst);
}

// files.create's work: the blank file (image_create_file_kind).
static int work_create(io_leaf_t *j) {
    int rc = image_create_file_kind(j->a, (image_kind_t)j->kind, j->size, j->err, sizeof j->err);
    return rc == 0 ? 0 : -EIO;
}

// `files.create(path, kind, size)` — a new blank image file of `kind`
// (floppy, hd or profile) holding `size` data bytes: the size of the image
// node it becomes (512 per sector, tags not counted).  `size` is a byte
// count, or a string drive_catalog_parse_size reads: a drive model
// ("HD20SC"), a human size ("40mb", snapped to a catalogue drive) or an
// exact one ("800K", "20M", "21411840").  An I/O job; it never overwrites,
// and inserts nothing (the drive's insert does that).
DEF_METHOD(files_method_create) {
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

// `files.partmap(path)` — print the Apple Partition Map of an image.
DEF_METHOD(files_method_partmap) {
    const char *path = argv[0].s;
    image_t *img = image_open_readonly(path);
    if (!img)
        return val_err("files.partmap: cannot open image '%s'", path);
    const char *errmsg = NULL;
    source_t *isrc = image_source(img);
    apm_table_t *table = image_apm_parse_source(isrc, &errmsg);
    source_release(isrc);
    if (!table) {
        image_close(img);
        return val_err("files.partmap: not an APM image: %s", errmsg ? errmsg : "unknown error");
    }
    // disk_size is whole 512-byte blocks: image_read_bytes refuses any other geometry.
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

// The file-transfer window (files.xfer_buffer; vfs_class.c says how the page
// uses it): here, beside udif_append, which reads it.
static uint8_t g_xfer[STORAGE_XFER_BYTES];

uint8_t *files_xfer_window(void) {
    return g_xfer;
}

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

#define CONVERT_STEP (1u << 20)

// files.convert to a MOOF: the image opened as a floppy (so its GCR tags
// come with it) and exported as one -- a MOOF source's tracks copied through
// bit for bit (image_export_run_moof), anything else laid down from its
// sectors.  This job's image is its own, so the export runs here whole.
static int work_convert_moof(io_leaf_t *j, udif_job_t *u) {
    image_t *img = image_open_readonly_with_geometry(j->a, (image_geometry_t){.gcr_tags = true});
    if (!img) {
        image_open_error_text(j->err, sizeof j->err, j->a);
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

// files.convert to a flat raw image: the decoded bytes, copied.
static int convert_raw(io_leaf_t *j, udif_job_t *u, source_t *src) {
    uint64_t total = source_size(src);
    uint8_t *buf = malloc(CONVERT_STEP);
    if (!buf)
        return -ENOMEM;
    FILE *raw = fopen(j->b, "wbx"); // exclusive: never truncates a file that appeared since the check
    int rc = 0;
    if (!raw) {
        rc = errno ? -errno : -EIO;
        snprintf(j->err, sizeof j->err, "cannot create '%s': %s", j->b, strerror(-rc));
        free(buf);
        return rc;
    }
    uint32_t crc = 0;
    for (uint64_t at = 0; !rc && at < total;) {
        if (io_leaf_report_progress(NULL, at, total) != 0) {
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
        if (fwrite(buf, 1, n, raw) != n) {
            rc = errno ? -errno : -EIO;
            udif_errmsg(j, "write", rc);
        }
        at += n;
    }
    free(buf);
    if (fclose(raw) != 0 && !rc)
        rc = -EIO;
    if (rc) {
        remove(j->b);
        return rc;
    }
    io_leaf_report_progress(NULL, total, total);
    u->st.bytes_in = u->st.stored_bytes = total;
    u->st.sectors = total / UDIF_SECTOR_SIZE;
    u->st.crc = crc;
    return 0;
}

static int work_convert(io_leaf_t *j) {
    udif_job_t *u = (udif_job_t *)j->ud;
    struct stat st; // the destination is a host file (the writers fopen it)
    if (stat(j->b, &st) == 0) {
        snprintf(j->err, sizeof j->err, "'%s' exists (refuses to overwrite)", j->b);
        return -EEXIST;
    }
    if (u->moof)
        return work_convert_moof(j, u);
    image_t *img = NULL;
    source_t *src = image_open_decoded(j->a, &img, j->err, sizeof j->err);
    if (!src) {
        image_close(img);
        return -EINVAL;
    }
    mkdir_parents(j->b);
    int rc;
    if (u->raw) {
        rc = convert_raw(j, u, src);
    } else {
        // Written, then read back and verified (udif_writer.c)
        const char *base = strrchr(j->a, '/');
        udif_writer_opts_t o = {.chunk_sectors = u->chunk_kb * 2,
                                .codec = u->codec,
                                .level = u->level,
                                .source_name = u->source_name ? u->source_name
                                               : base         ? base + 1
                                                              : j->a,
                                .origin = u->origin};
        rc = udif_write_source(src, j->a, j->b, &o, io_leaf_report_progress, NULL, &u->st, j->err, sizeof j->err);
    }
    source_release(src);
    image_close(img);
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
DEF_METHOD(files_method_udif_open) {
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
DEF_METHOD(files_method_udif_append) {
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
DEF_METHOD(files_method_udif_finish) {
    udif_job_t *u = calloc(1, sizeof *u);
    if (u)
        u->handle = (int)argv[0].i;
    return udif_dispatch("", NULL, u, work_udif_finish, answer_udif_stats, "files.udif_finish");
}

// `files.udif_abort(handle)` -- abandon the image and remove the partial file;
// handle -1 abandons every image being written.
DEF_METHOD(files_method_udif_abort) {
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
DEF_METHOD(files_method_convert) {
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
DEF_METHOD(files_method_verify) {
    udif_job_t *u = calloc(1, sizeof *u);
    return udif_dispatch(argv[0].s, NULL, u, work_verify, answer_udif_stats, "files.verify");
}

// `files.udif_info(path)` -- what a UDIF's trailer and block map say, read
// without decoding: cheap enough to answer at once.
DEF_METHOD(files_method_udif_info) {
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

DEF_GETTER(files_attr_udif_max_chunk_kb) {
    return val_uint(8, udif_inplace_max_chunk() >> 10);
}

DEF_SETTER(files_attr_udif_max_chunk_kb_set) {
    if (in.u < 64 || in.u > (NDIF_MAX_CHUNK_BYTES >> 10))
        return val_err("files.udif_max_chunk_kb: %llu out of range (64..%u)", (unsigned long long)in.u,
                       NDIF_MAX_CHUNK_BYTES >> 10);
    udif_set_inplace_max_chunk((size_t)in.u << 10);
    return val_none();
}

const arg_decl_t files_udif_open_args[] = {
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
const arg_decl_t files_udif_append_args[] = {
    {.name = "handle", .kind = VK_INT,  .doc = "What udif_open answered"                                         },
    {.name = "len",    .kind = VK_UINT, .doc = "Bytes of the transfer window to append (at most files.xfer_size)"},
};
const arg_decl_t files_udif_handle_args[] = {
    {.name = "handle", .kind = VK_INT, .doc = "What udif_open answered"},
};
const arg_decl_t files_convert_args[] = {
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

const arg_decl_t files_create_args[] = {
    ARG_PATH("path", "New image file (it must not exist; a hard disk named .dmg is stored as UDIF)"),
    {.name = "kind", .kind = VK_STRING, .doc = "floppy, hd or profile"},
    {.name = "size",
                                                                                              .kind = VK_ANY,
                                                                                              .validation_flags = OBJ_ARG_POLY,
                                                                                              .doc = "Data bytes (512 per sector): a count, a drive model (\"HD20SC\"), or a size (\"800K\", \"40mb\")"},
};
// === files.cache: the image cache's budget and counters =====================
//
// Every disk image's bytes, raw or decoded, are read through the image cache
// (source_cached, source.h).  Lowering its budget frees what is over it at
// once.

static uint64_t cache_mib(uint64_t bytes) {
    return bytes >> 20;
}

static DEF_GETTER(cache_attr_image_mb) {
    return val_uint(8, cache_mib(chunk_cache_budget(chunk_cache_images())));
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

// One counter of the image cache's chunk_cache_stats, picked by the member's
// name (image_<counter>).
static DEF_GETTER(cache_attr_stat) {
    chunk_cache_stats_t st;
    chunk_cache_stats(chunk_cache_images(), &st);
    const char *n = m->name + 6;
    uint64_t v = strcmp(n, "memory_bytes") == 0 ? st.mem_bytes
                 : strcmp(n, "hits") == 0       ? st.hits
                 : strcmp(n, "misses") == 0     ? st.misses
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
     .name = "image_mb",
     .doc = "Memory, in MiB, for the image cache: every disk image's bytes, raw or decoded from UDIF, NDIF or "
            "QCOW2 (a compressed chunk held whole)",                                                          .attr = {.type = VK_UINT, .get = cache_attr_image_mb, .set = cache_attr_image_mb_set}                          },
    {.kind = MK_ATTR,
     .name = "image_budget_mb",
     .doc = "The image budget in force, in MiB: image_mb is sized for 64 KiB chunks and is raised to hold as many "
            "chunks of an image whose chunks are larger (up to 256 MiB)",                                     .attr = {.type = VK_UINT, .get = cache_attr_image_budget_mb, .set = NULL, .presentation_flags = VFLAG_VOLATILE}},
    CACHE_STAT("image_memory_bytes", "Bytes of disk-image units held now"),
    CACHE_STAT("image_hits", "Disk-image units read from the cache"),
    CACHE_STAT("image_misses", "Disk-image units read or decoded from the image"),
    CACHE_STAT("image_evictions", "Disk-image units dropped for room"),
    {.kind = MK_ATTR,
     .name = "image_direct_bytes",
     .doc = "Bytes of disk images read past the image cache: the plain bytes of reads of a megabyte or more",
     .attr = {.type = VK_UINT, .get = cache_attr_direct_bytes, .set = NULL, .presentation_flags = VFLAG_VOLATILE}                                                                                                            },
};

static const class_desc_t files_cache_class = {
    .name = "cache",
    .members = files_cache_members,
    .n_members = sizeof(files_cache_members) / sizeof(files_cache_members[0]),
    .doc = "The image cache every disk image's bytes are served from: its budget and counters",
};

void files_cache_attach(struct object *files) {
    struct object *cache = object_new(&files_cache_class, NULL, "cache");
    if (cache) {
        object_set_label(cache, "Cache");
        object_set_order(cache, 40);
        object_attach(files, cache);
    }
}
