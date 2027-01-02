// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// archive.c
// Mac archive file handling: files.archive.extract and files.archive.import.
// Archives are namespaces of the VFS (namespace.h), so extract is a copy of
// its tree; archive_identify_file (used by files.identify) is a bounded
// probe of the file.  The in-tree peeler
// library does the format work; the user-facing concept is a Mac archive,
// so the object surface is `files.archive` and no message names peeler.

#include "archive.h"
#include "common.h"
#include "out.h"

#include "io/io_leaf.h"
#include "io/io_worker.h"

#include "host_file.h"
#include "image_ndif.h"
#include "log.h"
#include "macroman.h"
#include "namespace.h"
#include "object.h"
#include "peeler.h"
#include "shell.h"
#include "source.h"
#include "udif_writer.h"
#include "value.h"
#include "vfs.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

// ============================================================================
// Public API
// ============================================================================

const char *archive_identify_file(const char *path) {
    if (!path || !*path)
        return NULL;
    // Through the VFS, so an archive inside an image or another archive is
    // identified too; detection reads a bounded probe, never the whole file.
    int err = 0;
    source_t *src = vfs_open_source(path, GS_FORK_DATA, &err);
    if (!src)
        return NULL;
    peel_probe_t p;
    const char *format = NULL;
    if (peel_probe_init(&p, src) == 0) {
        const peel_format_desc_t *d = peel_identify(&p);
        format = d ? d->name : NULL;
        peel_probe_free(&p);
    }
    source_release(src);
    return format;
}

int archive_extract_file(const char *path, const char *out_dir, char *why, size_t cap) {
    char dummy[1];
    if (!why || !cap)
        why = dummy, cap = sizeof dummy;
    why[0] = '\0';
    if (!path)
        return -EINVAL;
    const char *dir = (out_dir && *out_dir) ? out_dir : ".";
    // A folder this call makes goes again when nothing could be extracted
    // into it: a failed unpack leaves nothing behind (an empty folder in
    // /opfs/images was listed as an image).
    struct stat before;
    bool made = stat(dir, &before) != 0;
    if (mkdir_p(dir) != 0) {
        snprintf(why, cap, "cannot create output directory '%s': %s", dir, strerror(errno));
        return -EIO;
    }
    // The archive is a namespace (namespace.h): extracting it is copying its
    // tree out, the same walk files.cp does out of a disk image -- each file's
    // data fork under its name, its resource fork and Finder info in an
    // AppleDouble "._" sidecar.  Wrappers peel on the way (a .sit.hqx
    // extracts the .sit's files).
    uint64_t files = 0, bytes = 0;
    char err[400];
    int rc = shell_cp_contents(path, dir, &files, &bytes, err, sizeof(err));
    if (rc != 0 || files == 0) {
        if (made)
            rm_tree(dir); // the partial or empty folder this call made
        if (rc == -ECANCELED)
            return rc;
        if (rc != 0)
            snprintf(why, cap, "extraction of '%s' failed: %s", path, err);
        else
            snprintf(why, cap, "no files extracted from '%s'", path);
        return -EINVAL;
    }
    out_printf("Successfully extracted '%s' (%llu file%s)\n", path, (unsigned long long)files, files == 1 ? "" : "s");
    return 0;
}

// The extraction as an I/O job (io_leaf.h): the archive is decoded and its
// files written on the I/O worker; the answer comes when it is done.
static int work_extract(io_leaf_t *j) {
    int rc = archive_extract_file(j->a, j->b, j->err, sizeof j->err);
    if (rc == -ECANCELED)
        snprintf(j->err, sizeof j->err, "cancelled");
    else if (rc != 0 && !j->err[0])
        snprintf(j->err, sizeof j->err, "extraction of '%s' failed", j->a);
    return rc == 0 ? 0 : (rc == -ECANCELED ? -ECANCELED : -EIO);
}

// ============================================================================
// Import: one member, decoded straight into a UDIF
// ============================================================================
//
// A disk image inside a StuffIt / Compact Pro / BinHex / MacBinary archive is
// imported without extracting it: peeler's decode-through source fills a
// sink as it decodes, and this sink's write() is the UDIF writer's append,
// so the decoded disk streams into the compact image a 64 KB piece at a time.
// The sink keeps only the last piece, which is all the decode-through ever
// reads back here (one byte at the end of the fork drives the whole decode).

#define IMPORT_TAIL (64u * 1024u)

typedef struct {
    udif_writer_t *w;
    uint64_t expected; // the fork's declared length (GS_SIZE_UNKNOWN if not)
    uint64_t written;
    uint8_t tail[IMPORT_TAIL]; // the last bytes written, at tail_off
    uint64_t tail_off;
    size_t tail_len;
    int err; // the writer's error, or -ECANCELED
} import_sink_t;

static int64_t isink_read(source_t *s, uint64_t off, void *buf, size_t len) {
    import_sink_t *k = s->ctx;
    if (off < k->tail_off || off >= k->tail_off + k->tail_len)
        return off >= k->written ? 0 : -EIO; // gone into the writer
    size_t at = (size_t)(off - k->tail_off);
    size_t n = k->tail_len - at < len ? k->tail_len - at : len;
    memcpy(buf, k->tail + at, n);
    return (int64_t)n;
}

static uint64_t isink_size(source_t *s) {
    import_sink_t *k = s->ctx;
    return k->expected == GS_SIZE_UNKNOWN ? k->written : k->expected;
}

static const char *isink_key(source_t *s) {
    (void)s;
    return "archive-import-sink";
}

static source_tier_t isink_tier(source_t *s) {
    (void)s;
    return GS_TIER_STREAM;
}

static void isink_close(source_t *s) {
    (void)s; // the context belongs to the import
}

static const source_ops_t isink_ops = {isink_read, isink_size, isink_key, isink_tier, isink_close, NULL};

static source_t *isink_create(void *ctx, const char *key, uint64_t expected_len) {
    (void)key;
    import_sink_t *k = ctx;
    k->expected = expected_len;
    return source_new(&isink_ops, k, NULL);
}

static int64_t isink_write(source_t *s, uint64_t off, const void *buf, size_t len) {
    import_sink_t *k = s->ctx;
    if (off != k->written || k->err)
        return -EINVAL;
    if (io_check_cancelled()) {
        k->err = -ECANCELED;
        return -EINVAL;
    }
    int rc = udif_writer_append(k->w, buf, len);
    if (rc) {
        k->err = rc;
        return -EINVAL;
    }
    // Keep the newest IMPORT_TAIL bytes.
    const uint8_t *p = buf;
    if (len >= IMPORT_TAIL) {
        memcpy(k->tail, p + len - IMPORT_TAIL, IMPORT_TAIL);
        k->tail_len = IMPORT_TAIL;
    } else {
        if (k->tail_len + len > IMPORT_TAIL) {
            size_t drop = k->tail_len + len - IMPORT_TAIL;
            memmove(k->tail, k->tail + drop, k->tail_len - drop);
            k->tail_len -= drop;
        }
        memcpy(k->tail + k->tail_len, p, len);
        k->tail_len += len;
    }
    k->written += len;
    k->tail_off = k->written - k->tail_len;
    io_report_progress(k->written, k->expected == GS_SIZE_UNKNOWN ? 0 : k->expected);
    return (int64_t)len;
}

static void isink_commit(source_t *s) {
    (void)s;
}

static const peel_sink_ops_t import_sink_ops = {isink_create, isink_write, isink_commit};

// True when `name` (an entry's VFS path, ns_archive_member_path) in an
// archive of `format` matches `member` exactly, case-blind, or by its last
// component.  Case-blind is the Finder's rule (mac_name_eq) for a Mac
// format's names, ASCII for the others.
static bool member_matches(const char *format, const char *name, const char *member) {
    while (*member == '/')
        member++;
    bool mac = ns_archive_names_are_macroman(format);
    if (strcmp(name, member) == 0 || (mac ? ns_archive_member_eq(format, name, member) : strcasecmp(name, member) == 0))
        return true;
    const char *nb = strrchr(name, '/');
    const char *mb = strrchr(member, '/');
    nb = nb ? nb + 1 : name;
    mb = mb ? mb + 1 : member;
    return mac ? mac_name_eq(nb, mb) : strcasecmp(nb, mb) == 0;
}

// Junk an archive carries besides its media.
static bool member_is_junk(const peel_entry_t *e) {
    const char *b = strrchr(e->path, '/');
    b = b ? b + 1 : e->path;
    return e->is_dir || b[0] == '.' || strncmp(e->path, "__MACOSX/", 9) == 0;
}

typedef struct {
    char member[1536]; // the member's VFS path (ns_archive_member_path)
    char *want; // the member asked for, or NULL
    char *origin; // recorded in the image as gs-origin, or NULL
    udif_writer_stats_t st;
} import_job_t;

// The archive to take a member from: through wrapper layers whose payload
// is itself an archive (a .sit.hqx, or a .sea.bin with the archive in its
// resource fork), each payload being the compressed -- small -- side.  A new
// reference, or NULL with a message.
static source_t *innermost_archive(source_t *src, char *err, size_t cap) {
    peel_err_t *pe = NULL;
    source_t *cur = peel_innermost_source(src, PEEL_UNWRAP_RSRC, &pe);
    if (!cur)
        snprintf(err, cap, "not an archive: %s", pe ? peel_err_msg(pe) : "unrecognised");
    peel_err_free(pe);
    return cur;
}

static int work_archive_import(io_leaf_t *j) {
    import_job_t *u = j->ud;
    int e = 0;
    vfs_stat_t vst;
    if (vfs_stat(j->b, &vst) == 0) {
        snprintf(j->err, sizeof j->err, "'%s' exists (refuses to overwrite)", j->b);
        return -EEXIST;
    }
    source_t *src = vfs_open_source(j->a, GS_FORK_DATA, &e);
    if (!src) {
        snprintf(j->err, sizeof j->err, "cannot open '%s'", j->a);
        return -ENOENT;
    }
    source_t *arc = innermost_archive(src, j->err, sizeof j->err);
    source_release(src);
    if (!arc)
        return -EINVAL;

    // Structure first (headers only), to choose the member.
    peel_err_t *pe = NULL;
    peel_archive_t *a = peel_open(arc, NULL, NULL, &pe);
    int pick = -1;
    uint64_t best = 0;
    for (int i = 0; a && i < peel_count(a); i++) {
        const peel_entry_t *en = peel_entry(a, i);
        if (u->want) {
            char vpath[sizeof u->member];
            ns_archive_member_path(peel_format(a), en->path, vpath, sizeof vpath);
            if (!en->is_dir && member_matches(peel_format(a), vpath, u->want)) {
                pick = i;
                break;
            }
        } else if (!member_is_junk(en) && en->data_len > best) {
            best = en->data_len; // the largest file: a disk image dwarfs the rest
            pick = i;
        }
    }
    bool ndif = false;
    if (a && pick >= 0) {
        // Named as the VFS names it (UTF-8 for a Mac format's names).
        ns_archive_member_path(peel_format(a), peel_entry(a, pick)->path, u->member, sizeof u->member);
        // An NDIF image's block map is its resource fork, which a UDIF's
        // payload cannot carry: that one is extracted (forks kept) instead.
        if (peel_entry(a, pick)->rsrc_len > 0) {
            source_t *rf = peel_open_fork(a, pick, PEEL_FORK_RSRC, &pe);
            ndif = rf && ndif_source_detect(rf);
            source_release(rf);
        }
    }
    // A corrupt archive is not one that "holds no file": keep its reason.
    char open_err[200] = "";
    if (!a)
        snprintf(open_err, sizeof open_err, "%s", pe ? peel_err_msg(pe) : "it does not open");
    if (a)
        peel_close(a);
    peel_err_free(pe);
    pe = NULL;
    if (open_err[0]) {
        snprintf(j->err, sizeof j->err, "cannot read the archive '%.100s': %.120s", j->a, open_err);
        source_release(arc);
        return -EINVAL;
    }
    if (ndif) {
        snprintf(j->err, sizeof j->err, "'%.200s' is a Disk Copy 6 (NDIF) image: extract it instead", u->member);
        source_release(arc);
        return -ENOTSUP;
    }
    if (pick < 0) {
        if (u->want)
            snprintf(j->err, sizeof j->err, "\"%s\" is not in the archive", u->want);
        else
            snprintf(j->err, sizeof j->err, "the archive holds no file");
        source_release(arc);
        return -ENOENT;
    }

    // Again with the sink that is the writer.
    import_sink_t *k = calloc(1, sizeof(*k));
    const char *base = strrchr(u->member, '/');
    udif_writer_opts_t o = {.level = 1, .source_name = base ? base + 1 : u->member, .origin = u->origin};
    mkdir_parents(j->b);
    if (k)
        k->w = udif_writer_open(j->b, &o, j->err, sizeof j->err);
    if (!k || !k->w) {
        free(k);
        source_release(arc);
        return -EIO;
    }
    a = peel_open(arc, &import_sink_ops, k, &pe);
    // Verified: a stored member is copied through its format's decoder, so
    // the archive's checksum of it is checked as for a compressed one
    // (only a format that stores none gives a view)
    source_t *fork = a ? peel_open_fork_verified(a, pick, PEEL_FORK_DATA, &pe) : NULL;
    int rc = fork ? 0 : -EIO;
    uint64_t len = fork ? source_size(fork) : 0;
    if (fork && source_tier(fork) == GS_TIER_RANDOM) {
        // Stored with no checksum: a view of the archive; copy it across.
        uint8_t *buf = malloc(1u << 20);
        rc = buf ? 0 : -ENOMEM;
        for (uint64_t at = 0; !rc && at < len;) {
            if (io_check_cancelled()) {
                rc = -ECANCELED;
                break;
            }
            size_t n = len - at < (1u << 20) ? (size_t)(len - at) : (1u << 20);
            if (source_read_exact(fork, at, buf, n) != 0)
                rc = -EIO;
            else
                rc = udif_writer_append(k->w, buf, n);
            at += n;
            io_report_progress(at, len);
        }
        free(buf);
    } else if (fork && len > 0) {
        // Compressed, or stored and checked: one byte at the end drives the
        // whole decode through the sink, a piece at a time.
        uint8_t last;
        if (source_read(fork, len - 1, &last, 1) != 1)
            rc = k->err ? k->err : -EIO;
    }
    if (rc == 0 && k->err)
        rc = k->err;
    if (rc != 0 && rc != -ECANCELED && !j->err[0] && pe)
        snprintf(j->err, sizeof j->err, "importing '%.100s' from '%.100s' failed: %s", u->member, j->a,
                 peel_err_msg(pe));
    else if (rc == 0 && len == 0)
        rc = -EINVAL, snprintf(j->err, sizeof j->err, "'%.200s' decodes to nothing: no image to import", u->member);
    source_release(fork);
    if (a)
        peel_close(a);
    peel_err_free(pe);
    source_release(arc);
    if (rc == 0)
        rc = udif_writer_finish(k->w, &u->st);
    else
        udif_writer_abort(k->w);
    free(k);
    if (rc == -ECANCELED)
        snprintf(j->err, sizeof j->err, "cancelled");
    else if (rc != 0 && !j->err[0])
        snprintf(j->err, sizeof j->err, "importing '%.100s' from '%.100s' failed: %s", u->member, j->a, strerror(-rc));
    return rc;
}

static value_t answer_archive_import(io_leaf_t *j) {
    import_job_t *u = j->ud;
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "member", val_str(u->member));
    val_map_put(b, "bytes_in", val_uint(8, u->st.bytes_in));
    val_map_put(b, "stored_bytes", val_uint(8, u->st.stored_bytes));
    val_map_put(b, "sectors", val_uint(8, u->st.sectors));
    return val_map_finish(b);
}

static void cleanup_archive_import(io_leaf_t *j) {
    import_job_t *u = j->ud;
    if (u) {
        free(u->want);
        free(u->origin);
    }
    free(u);
}

// ============================================================================
// Object-model class descriptor
// ============================================================================

// `files.archive.extract(path, [out_dir])` — extract a Mac archive into out_dir
// (defaults to the current working directory). Returns true on success.
static DEF_METHOD(archive_method_extract) {
    const char *path = argv[0].s;
    const char *out_dir = (argc >= 2 && argv[1].s && *argv[1].s) ? argv[1].s : NULL;
    io_leaf_t *j = io_leaf_new(path, out_dir);
    if (!j)
        return val_err("files.archive.extract: out of memory");
    j->work = work_extract;
    return io_leaf_dispatch(j);
}

// `files.archive.import(path, dst, [member])` — decode one member of a Mac
// archive (the named one, or the largest file) straight into a compact UDIF
// at `dst`, without extracting anything.  Answers {member, bytes_in,
// stored_bytes, sectors}.
static DEF_METHOD(archive_method_import) {
    io_leaf_t *j = io_leaf_new(argv[0].s, argv[1].s);
    import_job_t *u = calloc(1, sizeof *u);
    if (!j || !u) {
        free(u);
        io_leaf_free(j);
        return val_err("files.archive.import: out of memory");
    }
    u->want = io_leaf_opt_str(argc, argv, 2);
    u->origin = io_leaf_opt_str(argc, argv, 3);
    j->ud = u;
    j->work = work_archive_import;
    j->answer = answer_archive_import;
    j->cleanup = cleanup_archive_import;
    return io_leaf_dispatch(j);
}

static const arg_decl_t archive_import_args[] = {
    ARG_PATH("path", "Archive file path"),
    ARG_PATH("dst", "The UDIF (.dmg) to write (must not exist)"),
    {.name = "member",
                                                          .kind = VK_STRING,
                                                          .validation_flags = OBJ_ARG_OPTIONAL,
                                                          .doc = "The member to take (exact, case-blind, or by its last name component)",
                                                          .default_doc = "the largest file"},
    {.name = "origin",
                                                          .kind = VK_STRING,
                                                          .validation_flags = OBJ_ARG_OPTIONAL,
                                                          .doc = "Where the archive came from (e.g. a URL), recorded in the image as is",
                                                          .default_doc = "none"            },
};

static const arg_decl_t archive_extract_args[] = {
    ARG_PATH("path", "Archive file path"),
    {.name = "out_dir",
                                   .kind = VK_STRING,
                                   .presentation_flags = VFLAG_PATH,
                                   .validation_flags = OBJ_ARG_OPTIONAL,
                                   .doc = "Output directory",
                                   .default_doc = "the current directory"},
};

static const member_t archive_members[] = {
    {.kind = MK_METHOD,
     .name = "extract",
     .examples = EXAMPLES("files.archive.extract \"/opfs/downloads/app.sit\"",
     "files.archive.extract \"/opfs/downloads/app.sit\" \"/opfs/unpacked\""),
     .doc = "Extract a Mac archive into out_dir",
     .method = {.ui_flags = MM_IO,
                .args = archive_extract_args,
                .nargs = 2,
                .result = VK_BOOL,
                .fn = archive_method_extract}},
    {.kind = MK_METHOD,
     .name = "import",
     .examples =
         EXAMPLES("files.archive.import \"/opfs/upload/disk.sit\" \"/opfs/upload/disk.dmg.part\"",
     "files.archive.import \"/opfs/upload/cd.sit.hqx\" \"/opfs/upload/cd.dmg.part\" \"CD Image.toast\""),
     .doc = "Decode one member of an archive straight into a compact UDIF (.dmg), extracting nothing",
     .method = {.result_doc = "{member, bytes_in, stored_bytes, sectors}",
                .ui_flags = MM_IO,
                .args = archive_import_args,
                .nargs = 4,
                .result = VK_MAP,
                .fn = archive_method_import} },
};

static const class_desc_t archive_class = {
    .name = "archive",
    .members = archive_members,
    .n_members = GS_ARRAY_LEN(archive_members),
    .doc = "Archive formats (StuffIt, Compact Pro, Zip, tar, BinHex, MacBinary, gzip): extract and import",
};

// ============================================================================
// Lifecycle (process-singleton, idempotent)
// ============================================================================

static struct object *s_archive_object = NULL;

void archive_init(struct object *parent) {
    if (s_archive_object)
        return;
    s_archive_object = object_new(&archive_class, NULL, "archive");
    if (s_archive_object) {
        object_set_label(s_archive_object, "Archives");
        object_set_order(s_archive_object, 30);
        object_attach(parent ? parent : object_root(), s_archive_object);
    }
}
