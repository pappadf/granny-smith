// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// format_registry.c
// The format table: wrappers (built in) and namespace formats (registered).
// See format_registry.h.

#include "format_registry.h"

#include "common.h"
#include "image_chunkmap.h"
#include "image_moof.h"
#include "log.h"
#include "storage_util.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(image);

// How many wrapper layers are peeled before giving up (a file that detects
// as a wrapper of itself, forever): peeler's one cap.
#define MAX_UNWRAP PEEL_MAX_WRAP_DEPTH

// ============================================================================
// DiskCopy 4.2
// ============================================================================

bool dc42_parse_header(const uint8_t *hdr, size_t len, uint64_t file_size, uint32_t *data_size, uint32_t *tag_size) {
    if (len < DISKCOPY_HEADER_SIZE || file_size < DISKCOPY_HEADER_SIZE)
        return false;
    uint16_t magic = RD_BE16(hdr + 0x52);
    if (magic != 0x0100)
        return false;
    if (hdr[0] > DC42_NAME_MAX)
        return false; // the name's length byte
    uint32_t ds = RD_BE32(hdr + 0x40), ts = RD_BE32(hdr + 0x44);
    if (ds == 0 || (ds % 512) != 0)
        return false;
    // The data is one of the floppy sizes, or a ProFile image's (whole
    // 16-block units with 20-byte tags); the tags are none or one per block
    // -- 12 bytes on a floppy, 20 on a ProFile.  (diskFormat is not checked:
    // the ProFile variant carries arbitrary values there.)
    uint32_t blocks = ds / 512;
    bool floppy = ds == 409600 || ds == 819200 || ds == 737280 || ds == 1474560;
    bool profile = (ds % 8192) == 0 && ts == blocks * 20;
    if (!floppy && !profile)
        return false;
    if (ts != 0 && ts != blocks * 12 && !(profile && ts == blocks * 20))
        return false;
    if ((uint64_t)DISKCOPY_HEADER_SIZE + ds + ts > file_size)
        return false;
    if ((uint64_t)DISKCOPY_HEADER_SIZE + ds + ts != file_size)
        LOG(1, "DiskCopy 4.2: %llu bytes follow the image's data and tags; ignored",
            (unsigned long long)(file_size - DISKCOPY_HEADER_SIZE - ds - ts));
    if (data_size)
        *data_size = ds;
    if (tag_size)
        *tag_size = ts;
    return true;
}

uint8_t dc42_default_format_byte(uint8_t disk_format, bool media) {
    if (disk_format == 0)
        return media ? 0x02 : 0x12;
    return 0x22;
}

uint32_t dc42_checksum(uint32_t sum, const uint8_t *p, size_t n) {
    for (size_t i = 0; i + 1 < n; i += 2) {
        sum += RD_BE16(p + i); // add the big-endian word
        sum = (sum >> 1) | (sum << 31); // rotate right by one
    }
    return sum;
}

void dc42_name_field(uint8_t field[DC42_NAME_FIELD], const char *name) {
    memset(field, 0, DC42_NAME_FIELD);
    size_t n = name ? strlen(name) : 0;
    if (n > DC42_NAME_MAX)
        n = DC42_NAME_MAX;
    field[0] = (uint8_t)n; // Pascal length byte
    if (n)
        memcpy(field + 1, name, n);
}

void dc42_build_header(uint8_t hdr[DISKCOPY_HEADER_SIZE], const uint8_t name_field[DC42_NAME_FIELD], uint32_t data_size,
                       uint32_t tag_size, uint32_t data_sum, uint32_t tag_sum, uint8_t disk_format,
                       uint8_t format_byte) {
    memcpy(hdr, name_field, DC42_NAME_FIELD);
    WR_BE32(hdr + 0x40, data_size);
    WR_BE32(hdr + 0x44, tag_size);
    WR_BE32(hdr + DC42_OFF_DATA_SUM, data_sum);
    WR_BE32(hdr + DC42_OFF_TAG_SUM, tag_sum);
    hdr[DC42_OFF_DISK_FORMAT] = disk_format;
    hdr[DC42_OFF_FORMAT_BYTE] = format_byte;
    WR_BE16(hdr + 0x52, 0x0100); // the "private" word every DiskCopy 4.2 file carries
}

static bool dc42_detect(const format_probe_t *p) {
    return dc42_parse_header(p->p.head, p->p.head_len, p->p.size, NULL, NULL);
}

// The payload is the data section: a view past the header.
static int dc42_unwrap(const format_probe_t *p, source_t **data, source_t **rsrc) {
    uint32_t ds = 0;
    if (!dc42_parse_header(p->p.head, p->p.head_len, p->p.size, &ds, NULL))
        return -EINVAL;
    char *key = str_printf("%s#dc42", source_key(p->data));
    *data = source_view(p->data, DISKCOPY_HEADER_SIZE, ds, key);
    free(key);
    *rsrc = NULL;
    return *data ? 0 : -ENOMEM;
}

// ============================================================================
// LisaEm ProFile images (compatibility: DiskCopy 4.2, 20-byte tags,
// logical block order; see format_registry.h)
// ============================================================================

uint32_t lisaem_profile_blocks(const uint8_t *hdr, size_t len, uint64_t file_size) {
    uint32_t ds = 0, ts = 0;
    if (!dc42_parse_header(hdr, len, file_size, &ds, &ts))
        return 0;
    uint32_t blocks = ds / 512;
    if (blocks == 0 || (blocks % LISAEM_INTERLEAVE) != 0)
        return 0;
    if ((uint64_t)ts != (uint64_t)blocks * LISAEM_TAG_BYTES)
        return 0;
    return blocks;
}

static bool lisaem_detect(const format_probe_t *p) {
    return lisaem_profile_blocks(p->p.head, p->p.head_len, p->p.size) != 0;
}

#define LISAEM_BLOCK (512u + LISAEM_TAG_BYTES) // one ProFile block, tag first

typedef struct {
    source_t *file; // the DiskCopy file (borrowed: the source's parent)
    uint32_t blocks;
    char *key;
} lisaem_src_t;

// Read `len` bytes at `off` of the ProFile-order view: each 532-byte block is
// its 20 tag bytes, then its 512 data bytes, both taken from the logical
// block the interleave puts there.  The interleave only reorders blocks
// within a group of LISAEM_INTERLEAVE, so a group is read whole -- its data
// and its tags, two reads -- and assembled here: a host file is read in a
// few large pieces rather than twice per block.
static int64_t lisaem_read(source_t *s, uint64_t off, void *buf, size_t len) {
    lisaem_src_t *m = s->ctx;
    uint64_t size = (uint64_t)m->blocks * LISAEM_BLOCK;
    if (off >= size)
        return 0;
    if (len > size - off)
        len = (size_t)(size - off);
    uint64_t tags_at = DISKCOPY_HEADER_SIZE + (uint64_t)m->blocks * 512;
    uint8_t data[LISAEM_INTERLEAVE * 512];
    uint8_t tags[LISAEM_INTERLEAVE * LISAEM_TAG_BYTES];
    size_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint32_t group = (uint32_t)(pos / (LISAEM_BLOCK * LISAEM_INTERLEAVE)) * LISAEM_INTERLEAVE;
        int rc = source_read_exact(m->file, DISKCOPY_HEADER_SIZE + (uint64_t)group * 512, data, sizeof data);
        if (!rc)
            rc = source_read_exact(m->file, tags_at + (uint64_t)group * LISAEM_TAG_BYTES, tags, sizeof tags);
        if (rc)
            return done ? (int64_t)done : rc;
        // Copy what the request wants of this group, block by block.
        uint64_t group_end = (uint64_t)(group + LISAEM_INTERLEAVE) * LISAEM_BLOCK;
        while (done < len && off + done < group_end) {
            pos = off + done;
            uint32_t block = (uint32_t)(pos / LISAEM_BLOCK);
            uint32_t within = (uint32_t)(pos % LISAEM_BLOCK);
            uint32_t slot = lisaem_logical_block(block) - group;
            const uint8_t *from;
            size_t n;
            if (within < LISAEM_TAG_BYTES) {
                from = tags + slot * LISAEM_TAG_BYTES + within;
                n = LISAEM_TAG_BYTES - within;
            } else {
                from = data + slot * 512 + (within - LISAEM_TAG_BYTES);
                n = LISAEM_BLOCK - within;
            }
            if (n > len - done)
                n = len - done;
            memcpy((uint8_t *)buf + done, from, n);
            done += n;
        }
    }
    return (int64_t)done;
}

static uint64_t lisaem_size(source_t *s) {
    return (uint64_t)((lisaem_src_t *)s->ctx)->blocks * LISAEM_BLOCK;
}

static const char *lisaem_key(source_t *s) {
    return ((lisaem_src_t *)s->ctx)->key;
}

static source_tier_t lisaem_tier(source_t *s) {
    return source_tier(((lisaem_src_t *)s->ctx)->file); // pure arithmetic over the file
}

static void lisaem_close(source_t *s) {
    lisaem_src_t *m = s->ctx;
    if (m) {
        free(m->key);
        free(m);
    }
}

static const source_ops_t lisaem_ops = {lisaem_read, lisaem_size, lisaem_key, lisaem_tier, lisaem_close, NULL};

static int lisaem_unwrap(const format_probe_t *p, source_t **data, source_t **rsrc) {
    *data = *rsrc = NULL;
    uint32_t blocks = lisaem_profile_blocks(p->p.head, p->p.head_len, p->p.size);
    if (!blocks)
        return -EINVAL;
    lisaem_src_t *m = calloc(1, sizeof(*m));
    if (!m)
        return -ENOMEM;
    m->file = p->data;
    m->blocks = blocks;
    m->key = str_printf("%s#lisaem", source_key(p->data));
    if (!m->key) {
        free(m);
        return -ENOMEM;
    }
    // The file is the parent: retained for the view's life, and its poll
    // serves a remote file's "not yet".
    *data = source_new(&lisaem_ops, m, p->data);
    return *data ? 0 : -ENOMEM;
}

// ============================================================================
// UDIF, NDIF and QCOW2
// ============================================================================

static bool udif_detect_probe(const format_probe_t *p) {
    return udif_source_detect(p->p.tail, p->p.tail_len);
}

static int udif_unwrap(const format_probe_t *p, source_t **data, source_t **rsrc) {
    int err = 0;
    *data = udif_source_open_bounded(p->data, p->udif_max_chunk, &err);
    *rsrc = NULL;
    return *data ? 0 : (err ? err : -EINVAL);
}

static bool ndif_detect_probe(const format_probe_t *p) {
    return p->rsrc && ndif_source_detect(p->rsrc);
}

static int ndif_unwrap(const format_probe_t *p, source_t **data, source_t **rsrc) {
    int err = 0;
    *data = ndif_source_open(p->data, p->rsrc, &err);
    *rsrc = NULL; // the decoded disk has no forks of its own
    return *data ? 0 : (err ? err : -EINVAL);
}

static bool qcow2_detect_probe(const format_probe_t *p) {
    return qcow2_source_detect(p->p.head, p->p.head_len);
}

static int qcow2_unwrap(const format_probe_t *p, source_t **data, source_t **rsrc) {
    int err = 0;
    *data = qcow2_source_open(p->data, &err);
    *rsrc = NULL;
    return *data ? 0 : (err ? err : -EINVAL);
}

// ============================================================================
// Applesauce MOOF (decoded to a DiskCopy 4.2 image: image_moof.h)
// ============================================================================

static bool moof_detect_probe(const format_probe_t *p) {
    return moof_detect(p->p.head, p->p.head_len);
}

static int moof_unwrap(const format_probe_t *p, source_t **data, source_t **rsrc) {
    int err = 0;
    *data = moof_source_open(p->data, &err);
    *rsrc = NULL;
    return *data ? 0 : (err ? err : -EINVAL);
}

// ============================================================================
// Peeler's wrappers (BinHex, MacBinary, gzip)
// ============================================================================

// A peeler wrapper's detect, by name.
static bool peeler_detect(const format_probe_t *p, const char *name) {
    int n = 0;
    const peel_format_desc_t *d = peel_formats(&n);
    for (int i = 0; i < n; i++)
        if (strcmp(d[i].name, name) == 0)
            return d[i].detect(&p->p);
    return false;
}

static bool hqx_detect_probe(const format_probe_t *p) {
    return peeler_detect(p, "hqx");
}
static bool bin_detect_probe(const format_probe_t *p) {
    return peeler_detect(p, "bin");
}
static bool gz_detect_probe(const format_probe_t *p) {
    return peeler_detect(p, "gz");
}

// The one file's forks.  Decoding ones fill the scratch sink; each is
// wrapped in a lock, since peeler's sources are not thread-safe.
static int peeler_unwrap(const format_probe_t *p, const char *name, source_t **data, source_t **rsrc) {
    *data = *rsrc = NULL;
    peel_err_t *err = NULL;
    peel_archive_t *a = peel_open_as(name, p->data, source_scratch_sink(), NULL, &err);
    if (!a) {
        LOG(1, "%s wrapper '%s' did not open: %s", name, source_key(p->data), peel_err_msg(err));
        peel_err_free(err);
        return -EINVAL;
    }
    const peel_entry_t *e = peel_entry(a, 0);
    int rc = -EINVAL;
    if (e && !e->is_dir) {
        source_t *d = peel_open_fork(a, 0, PEEL_FORK_DATA, &err);
        source_t *r = (d && e->rsrc_len) ? peel_open_fork(a, 0, PEEL_FORK_RSRC, &err) : NULL;
        if (d) {
            *data = source_locked(d);
            *rsrc = r ? source_locked(r) : NULL;
            rc = *data ? 0 : -ENOMEM;
        }
        source_release(d);
        source_release(r);
    }
    peel_err_free(err);
    peel_close(a);
    return rc;
}

static int hqx_unwrap(const format_probe_t *p, source_t **d, source_t **r) {
    return peeler_unwrap(p, "hqx", d, r);
}
static int bin_unwrap(const format_probe_t *p, source_t **d, source_t **r) {
    return peeler_unwrap(p, "bin", d, r);
}
static int gz_unwrap(const format_probe_t *p, source_t **d, source_t **r) {
    return peeler_unwrap(p, "gz", d, r);
}

// ============================================================================
// The table
// ============================================================================

// Order: the trailer-identified container first (a UDIF's payload may
// begin with anything), then the fork-identified one, then header formats
// -- QCOW2 and MOOF by their magic, and the LisaEm ProFile image before the
// plain DiskCopy 4.2 it refines.  A MOOF unwraps to a DiskCopy 4.2 image,
// which the next round peels as dc42 ("moof+dc42").
static const format_t g_wrappers[] = {
    {"udif",   GS_FMT_WRAPPER, "UDIF (.dmg) disk image",        udif_detect_probe,  udif_unwrap,   NULL, GS_FMT_FAILURE_IS_FATAL   },
    {"ndif",   GS_FMT_WRAPPER, "Disk Copy 6 (NDIF) disk image", ndif_detect_probe,  ndif_unwrap,   NULL,
     GS_FMT_FAILURE_IS_FATAL                                                                                                       },
    {"qcow2",  GS_FMT_WRAPPER, "QEMU QCOW2 disk image",         qcow2_detect_probe, qcow2_unwrap,  NULL, GS_FMT_FAILURE_IS_FATAL   },
    {"moof",   GS_FMT_WRAPPER, "Applesauce MOOF floppy image",  moof_detect_probe,  moof_unwrap,   NULL,
     GS_FMT_IS_CAPTURE | GS_FMT_FAILURE_IS_FATAL                                                                                   },
    {"lisaem", GS_FMT_WRAPPER, "LisaEm ProFile disk image",     lisaem_detect,      lisaem_unwrap, NULL, 0                         },
    {"dc42",   GS_FMT_WRAPPER, "Disk Copy 4.2 disk image",      dc42_detect,        dc42_unwrap,   NULL, GS_FMT_KEEPS_DC42_IDENTITY},
    {"hqx",    GS_FMT_WRAPPER, "BinHex 4.0",                    hqx_detect_probe,   hqx_unwrap,    NULL, GS_FMT_PEELER             },
    {"bin",    GS_FMT_WRAPPER, "MacBinary",                     bin_detect_probe,   bin_unwrap,    NULL, GS_FMT_PEELER             },
    {"gz",     GS_FMT_WRAPPER, "gzip",                          gz_detect_probe,    gz_unwrap,     NULL, GS_FMT_PEELER             },
};
#define N_WRAPPERS (sizeof(g_wrappers) / sizeof(g_wrappers[0]))

#define MAX_FORMATS 32
static const format_t *g_all[MAX_FORMATS];
static int g_n_all;

static void table_fill(void) {
    for (size_t i = 0; i < N_WRAPPERS; i++)
        g_all[g_n_all++] = &g_wrappers[i];
}

// The wrappers, once: the emulator thread and an I/O worker may both be the
// first to detect.
static void table_init(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, table_fill);
}

// Namespace formats register at start-up, before any detection runs.
void format_register(const format_t *f) {
    table_init();
    for (int i = 0; i < g_n_all; i++)
        if (strcmp(g_all[i]->name, f->name) == 0)
            return;
    if (g_n_all < MAX_FORMATS)
        g_all[g_n_all++] = f;
}

static struct ns *(*g_wrapper_ns)(source_t *src, const char *format);

void format_set_wrapper_namespace(struct ns *(*open)(source_t *src, const char *format)) {
    g_wrapper_ns = open;
}

// ============================================================================
// Detection and unwrapping
// ============================================================================

int format_probe_init(format_probe_t *p, source_t *data, source_t *rsrc) {
    memset(p, 0, sizeof(*p));
    int rc = peel_probe_init(&p->p, data);
    if (rc != 0)
        return rc; // a negative errno (peeler.h)
    p->data = data;
    p->rsrc = rsrc;
    return 0;
}

void format_probe_free(format_probe_t *p) {
    peel_probe_free(&p->p);
}

const format_t *format_detect(const format_probe_t *p, format_kind_t kind) {
    table_init();
    for (int i = 0; i < g_n_all; i++)
        if (g_all[i]->kind == kind && g_all[i]->detect(p))
            return g_all[i];
    return NULL;
}

// Append `name` to the chain.
static void chain_add(char *chain, size_t cap, const char *name) {
    size_t n = strlen(chain);
    snprintf(chain + n, cap - n, "%s%s", n ? "+" : "", name);
}

static bool is_peeler_wrapper(const format_t *f) {
    return (f->flags & GS_FMT_PEELER) != 0;
}

int format_unwrap(source_t *data, source_t *rsrc, format_unwrapped_t *out) {
    return format_unwrap_opts(data, rsrc, NULL, out);
}

int format_unwrap_opts(source_t *data, source_t *rsrc, const format_unwrap_opts_t *opts, format_unwrapped_t *out) {
    memset(out, 0, sizeof(*out));
    out->data = source_retain(data);
    out->rsrc = source_retain(rsrc);
    for (int depth = 0; depth < MAX_UNWRAP; depth++) {
        format_probe_t p;
        if (format_probe_init(&p, out->data, out->rsrc) != 0)
            break;
        p.udif_max_chunk = opts ? opts->udif_max_chunk : 0;
        const format_t *f = format_detect(&p, GS_FMT_WRAPPER);
        source_t *nd = NULL, *nr = NULL;
        int rc = f ? f->unwrap(&p, &nd, &nr) : -ENOENT;
        format_probe_free(&p);
        if (rc != 0) {
            if (f) {
                out->failed_format = f->name;
                out->failed_flags = f->flags;
                out->failed_rc = rc;
            }
            break;
        }
        chain_add(out->chain, sizeof(out->chain), f->name);
        if (f->flags & GS_FMT_KEEPS_DC42_IDENTITY) {
            source_release(out->dc42);
            out->dc42 = source_retain(out->data);
        }
        if (f->flags & GS_FMT_IS_CAPTURE) {
            source_release(out->capture);
            out->capture = source_retain(out->data);
        }
        if (is_peeler_wrapper(f)) {
            source_release(out->peeler_outer);
            out->peeler_outer = source_retain(out->data);
            out->peeler_format = f->name;
        }
        source_release(out->data);
        source_release(out->rsrc);
        out->data = nd;
        out->rsrc = nr;
    }
    return 0;
}

void format_unwrapped_free(format_unwrapped_t *u) {
    if (!u)
        return;
    source_release(u->data);
    source_release(u->rsrc);
    source_release(u->dc42);
    source_release(u->capture);
    source_release(u->peeler_outer);
    memset(u, 0, sizeof(*u));
}

struct ns *format_open_namespace(source_t *data, source_t *rsrc, const char **format, int *err) {
    int e = 0;
    if (!err)
        err = &e;
    *err = -ENOTDIR;
    if (format)
        *format = NULL;
    format_unwrapped_t u;
    format_unwrap(data, rsrc, &u);
    struct ns *ns = NULL;
    format_probe_t p;
    if (format_probe_init(&p, u.data, u.rsrc) == 0) {
        const format_t *f = format_detect(&p, GS_FMT_NAMESPACE);
        format_probe_free(&p);
        if (f) {
            ns = f->open_namespace(u.data, u.rsrc);
            if (ns && format)
                *format = f->name;
        }
    }
    // A wrapper around a file that is no tree: the wrapper is the tree, its
    // one file inside (an application in a .bin, a document in a .hqx).
    if (!ns && u.peeler_outer && g_wrapper_ns) {
        ns = g_wrapper_ns(u.peeler_outer, u.peeler_format);
        if (ns && format)
            *format = u.peeler_format;
    }
    format_unwrapped_free(&u);
    if (ns)
        *err = 0;
    return ns;
}

bool format_is_namespace(source_t *data, source_t *rsrc) {
    format_probe_t p;
    if (format_probe_init(&p, data, rsrc) != 0)
        return false;
    // A peeler wrapper always opens as at least its one file; a disk
    // wrapper (dc42, udif, ndif, qcow2) is a tree when its disk is.  Checking the
    // outermost layer keeps this cheap: no wrapper is decoded to answer.
    const format_t *w = format_detect(&p, GS_FMT_WRAPPER);
    bool yes = false;
    if (w)
        yes = is_peeler_wrapper(w) ? g_wrapper_ns != NULL : true;
    else
        yes = format_detect(&p, GS_FMT_NAMESPACE) != NULL;
    format_probe_free(&p);
    return yes;
}

const format_t *format_contents(source_t *data, source_t *rsrc) {
    format_probe_t p;
    if (!data || format_probe_init(&p, data, rsrc) != 0)
        return NULL;
    const format_t *f = format_detect(&p, GS_FMT_NAMESPACE);
    format_probe_free(&p);
    return f;
}
