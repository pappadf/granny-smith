// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_chunkmap.c
// NDIF, UDIF and QCOW2 images as chunk-mapped sources.  See image_chunkmap.h.

#include "image_chunkmap.h"

#include "common.h"
#include "image_ndif.h"
#include "image_qcow2.h"
#include "image_udif.h"
#include "log.h"
#include "resource_fork.h"
#include "storage_util.h"
#include "vbuf.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(image);

#define CM_SECTOR 512u

// ============================================================================
// The generic chunk map
// ============================================================================

typedef enum { RUN_ZERO, RUN_RAW, RUN_NDIF, RUN_UDIF, RUN_QCOW2 } run_kind_t;

// One run of the decoded image.
typedef struct {
    uint64_t out_off, out_len; // bytes of the decoded image
    uint64_t in_off, in_len; // bytes of the data fork
    run_kind_t kind;
    uint32_t type; // the format's own chunk type (NDIF / UDIF); QCOW2: the cluster bits
} cm_run_t;

typedef struct {
    source_t *data; // the data fork (retained)
    cm_run_t *runs; // sorted by out_off, non-overlapping
    size_t n_runs, cap_runs;
    uint64_t size; // decoded image size
    char *key;
    const char *what; // "ndif" / "udif" / "qcow2", for messages
    const char *what_upper; // "NDIF" / "UDIF" / "QCOW2", for the open log
} cm_src_t;

static int cm_add(cm_src_t *m, cm_run_t r) {
    cm_run_t *nr = gs_grow(m->runs, &m->cap_runs, m->n_runs + 1, sizeof(*nr), 64);
    if (!nr)
        return -ENOMEM;
    m->runs = nr;
    m->runs[m->n_runs++] = r;
    return 0;
}

static int cm_cmp(const void *a, const void *b) {
    const cm_run_t *x = a, *y = b;
    return x->out_off < y->out_off ? -1 : x->out_off > y->out_off;
}

// Sort the runs and refuse overlaps.  0 or -EINVAL.
static int cm_finish(cm_src_t *m) {
    qsort(m->runs, m->n_runs, sizeof(*m->runs), cm_cmp);
    for (size_t i = 1; i < m->n_runs; i++)
        if (m->runs[i - 1].out_off + m->runs[i - 1].out_len > m->runs[i].out_off)
            return -EINVAL;
    return 0;
}

// The index of the run holding `off`, or the first run after it.
static size_t cm_find(const cm_src_t *m, uint64_t off) {
    size_t lo = 0, hi = m->n_runs;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (m->runs[mid].out_off + m->runs[mid].out_len <= off)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

// Decode one compressed run's stored bytes `in` into `buf` (`cap` bytes, at
// least the run's out_len): the one dispatch over the formats' decoders.
// Each keeps its own policy -- an NDIF ADC chunk that runs short is
// zero-padded, a UDIF chunk must decode to exactly its sectors, a QCOW2
// cluster to the whole cluster.  0 or a negative errno.
static int cm_decode_run(const cm_run_t *r, const uint8_t *in, uint8_t *buf, size_t cap) {
    switch (r->kind) {
    case RUN_NDIF: {
        ndif_chunk_t c = {.count = (uint32_t)(r->out_len / CM_SECTOR), .type = (uint8_t)r->type};
        return ndif_decode_chunk(&c, in, (size_t)r->in_len, buf, cap);
    }
    case RUN_UDIF: {
        udif_chunk_t c = {.type = r->type, .count = r->out_len / CM_SECTOR};
        return udif_decode_chunk(&c, in, (size_t)r->in_len, buf, cap);
    }
    case RUN_QCOW2:
        // The cluster bits ride in `type`; the last cluster may be cut short.
        return r->out_len <= cap ? qcow2_decode_cluster(in, (size_t)r->in_len, r->type, buf, (size_t)r->out_len)
                                 : -EINVAL;
    default:
        return -EINVAL; // zero and raw runs are not decoded
    }
}

// Decode compressed run `r` whole into `buf` (r->out_len bytes).  0 or a
// negative errno; a failure is logged, and the guest sees a disk error for
// every sector of the run.
static int cm_decode(cm_src_t *m, const cm_run_t *r, uint8_t *buf) {
    uint8_t *in = malloc(r->in_len ? (size_t)r->in_len : 1);
    if (!in) {
        LOG_ALERT("%s image: out of memory for a %llu-byte compressed chunk (%s)", m->what,
                  (unsigned long long)r->in_len, m->key);
        return -ENOMEM;
    }
    int rc = r->in_len ? source_read_exact(m->data, r->in_off, in, (size_t)r->in_len) : 0;
    if (rc == 0) {
        rc = cm_decode_run(r, in, buf, (size_t)r->out_len);
        if (rc != 0)
            LOG(1, "%s chunk at %llu (type %#x) failed to decode: %d", m->what, (unsigned long long)r->out_off, r->type,
                rc);
    }
    if (rc != 0)
        LOG_ALERT("%s image: chunk at byte %llu unreadable (compressed at %llu, %llu bytes): error %d (%s)", m->what,
                  (unsigned long long)r->out_off, (unsigned long long)r->in_off, (unsigned long long)r->in_len, rc,
                  m->key);
    free(in);
    return rc != 0 ? (rc < 0 ? rc : -EIO) : 0;
}

// Reads decode: a read of part of a compressed run decodes the whole run.
// The chunk map holds nothing; its reader caches it in its runs
// (source_cached, which asks cm_chunk), so each is decoded once.
static int64_t cm_read(source_t *s, uint64_t off, void *buf, size_t len) {
    cm_src_t *m = s->ctx;
    if (off >= m->size)
        return 0;
    if (len > m->size - off)
        len = (size_t)(m->size - off);
    uint8_t *out = buf;
    size_t done = 0;
    size_t i = cm_find(m, off);
    while (done < len) {
        uint64_t at = off + done;
        const cm_run_t *r = i < m->n_runs ? &m->runs[i] : NULL;
        if (!r || at < r->out_off) {
            // A gap no run covers reads as zeros, up to the next run.
            uint64_t gap_end = r ? r->out_off : m->size;
            size_t n = gap_end - at < len - done ? (size_t)(gap_end - at) : len - done;
            memset(out + done, 0, n);
            done += n;
            continue;
        }
        uint64_t in = at - r->out_off;
        size_t n = r->out_len - in < len - done ? (size_t)(r->out_len - in) : len - done;
        if (r->kind == RUN_ZERO) {
            memset(out + done, 0, n);
        } else if (r->kind == RUN_RAW) {
            int rc = source_read_exact(m->data, r->in_off + in, out + done, n);
            if (rc != 0)
                return done ? (int64_t)done : rc;
        } else if (in == 0 && n == r->out_len) {
            int rc = cm_decode(m, r, out + done); // the whole run: straight into the reader's buffer
            if (rc != 0)
                return done ? (int64_t)done : rc;
        } else {
            uint8_t *tmp = malloc((size_t)r->out_len);
            int rc = tmp ? cm_decode(m, r, tmp) : -ENOMEM;
            if (rc == 0)
                memcpy(out + done, tmp + in, n);
            free(tmp);
            if (rc != 0)
                return done ? (int64_t)done : rc;
        }
        done += n;
        i++;
    }
    return (int64_t)done;
}

// A cache's unit (source_cached): a compressed run whole, a raw run in
// SOURCE_CACHE_CHUNK pieces (aligned to the run), a zero run or a gap as
// zeros.
static int cm_chunk(source_t *s, uint64_t off, uint64_t *start, uint64_t *len) {
    cm_src_t *m = s->ctx;
    if (off >= m->size)
        return 0;
    size_t i = cm_find(m, off);
    const cm_run_t *r = i < m->n_runs ? &m->runs[i] : NULL;
    if (!r || off < r->out_off) {
        uint64_t prev_end = i ? m->runs[i - 1].out_off + m->runs[i - 1].out_len : 0;
        *start = prev_end;
        *len = (r ? r->out_off : m->size) - prev_end;
        return GS_CHUNK_ZERO;
    }
    if (r->kind == RUN_ZERO) {
        *start = r->out_off;
        *len = r->out_len;
        return GS_CHUNK_ZERO;
    }
    if (r->kind == RUN_RAW) {
        uint64_t in = off - r->out_off;
        *start = r->out_off + in - in % SOURCE_CACHE_CHUNK;
        uint64_t rest = r->out_off + r->out_len - *start;
        *len = rest < SOURCE_CACHE_CHUNK ? rest : SOURCE_CACHE_CHUNK;
        return GS_CHUNK_PLAIN;
    }
    *start = r->out_off;
    *len = r->out_len;
    return GS_CHUNK_DATA;
}

static uint64_t cm_size(source_t *s) {
    return ((cm_src_t *)s->ctx)->size;
}

static const char *cm_key(source_t *s) {
    return ((cm_src_t *)s->ctx)->key;
}

static source_tier_t cm_tier(source_t *s) {
    (void)s;
    return GS_TIER_INDEXED; // the chunk table is the index
}

static void cm_free(cm_src_t *m) {
    if (!m)
        return;
    source_release(m->data);
    free(m->runs);
    free(m->key);
    free(m);
}

static void cm_close(source_t *s) {
    cm_free(s->ctx);
}

static const source_ops_t cm_ops = {cm_read, cm_size, cm_key, cm_tier, cm_close, NULL, cm_chunk};

static cm_src_t *cm_new(source_t *data, const char *what, const char *what_upper) {
    cm_src_t *m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    m->data = source_retain(data);
    m->what = what;
    m->what_upper = what_upper;
    m->key = str_printf("%s#%s", source_key(data), what);
    if (!m->key) {
        cm_free(m);
        return NULL;
    }
    return m;
}

// The run's stored bytes lie inside the data fork of `dsize` bytes (a zero
// run stores none); checked without a wrapping add.  0 or -EINVAL.
static int cm_check_bounds(const cm_run_t *r, uint64_t dsize) {
    if (r->kind != RUN_ZERO && (r->in_off > dsize || r->in_len > dsize - r->in_off))
        return -EINVAL;
    return 0;
}

// The one open tail: sort and check the map built into `m` (when `rc` is
// still 0) and publish it as a source, or log the failure ("UDIF '<key>':
// unusable block map (rc)"), free `m` and set *err.  `m` may be NULL when
// building it ran out of memory.
static source_t *cm_publish(cm_src_t *m, int rc, const char *map_name, source_t *data, int *err) {
    if (rc == 0)
        rc = cm_finish(m);
    if (rc != 0) {
        if (m)
            LOG(1, "%s '%s': unusable %s (%d)", m->what_upper, source_key(data), map_name, rc);
        cm_free(m);
        *err = rc;
        return NULL;
    }
    // source_new closes `m` itself on failure.
    source_t *s = source_new(&cm_ops, m, NULL);
    *err = s ? 0 : -ENOMEM;
    return s;
}

// ============================================================================
// NDIF
// ============================================================================

bool ndif_source_detect(source_t *rsrc) {
    if (!rsrc)
        return false;
    uint8_t *buf = NULL;
    size_t len = 0;
    if (source_read_all(rsrc, RFORK_MAX_FORK_LEN, &buf, &len) != 0)
        return false;
    bool yes = ndif_detect(buf, len);
    free(buf);
    return yes;
}

source_t *ndif_source_open(source_t *data, source_t *rsrc, int *err) {
    int e = 0;
    if (!err)
        err = &e;
    *err = -EINVAL;
    if (!data || !rsrc)
        return NULL;
    uint8_t *rbuf = NULL;
    size_t rlen = 0;
    if (source_read_all(rsrc, RFORK_MAX_FORK_LEN, &rbuf, &rlen) != 0)
        return NULL;
    ndif_map_t *map = NULL;
    int rc = ndif_detect(rbuf, rlen) ? ndif_parse(rbuf, rlen, &map) : -EINVAL;
    free(rbuf);
    if (rc != 0) {
        *err = rc;
        return NULL;
    }
    cm_src_t *m = cm_new(data, "ndif", "NDIF");
    if (!m) {
        ndif_map_free(map);
        *err = -ENOMEM;
        return NULL;
    }
    m->size = (uint64_t)map->sectors * CM_SECTOR;
    uint64_t dsize = source_size(data);
    rc = 0;
    for (size_t i = 0; i < map->n_chunks && rc == 0; i++) {
        const ndif_chunk_t *c = &map->chunks[i];
        if (c->count == 0)
            continue;
        // Every chunk stays inside the image the header declares, and its
        // stored bytes inside the data fork; checked without a wrapping add.
        if (c->count > map->sectors || c->sector > map->sectors - c->count) {
            rc = -EINVAL;
            break;
        }
        cm_run_t r = {.out_off = (uint64_t)c->sector * CM_SECTOR,
                      .out_len = (uint64_t)c->count * CM_SECTOR,
                      .in_off = c->offset,
                      .in_len = c->length,
                      .type = c->type};
        if (c->type == NDIF_CHUNK_ZERO) {
            r.kind = RUN_ZERO;
        } else if (c->type == NDIF_CHUNK_COPY) {
            r.kind = RUN_RAW;
            if (c->length < r.out_len)
                rc = -EINVAL; // the map promises more sectors than the fork holds
        } else if (c->type == NDIF_CHUNK_ADC) {
            r.kind = RUN_NDIF;
            if (r.out_len > NDIF_MAX_CHUNK_BYTES || c->length > NDIF_MAX_CHUNK_BYTES)
                rc = -EFBIG;
        } else {
            rc = -ENOTSUP; // KenCode / RLE / LZH / StuffIt chunks
        }
        if (rc == 0)
            rc = cm_check_bounds(&r, dsize);
        if (rc == 0)
            rc = cm_add(m, r);
    }
    ndif_map_free(map);
    return cm_publish(m, rc, "block map", data, err);
}

// ============================================================================
// UDIF
// ============================================================================

bool udif_source_detect(const uint8_t *tail, size_t len) {
    return len >= UDIF_TRAILER_SIZE && udif_detect(tail + len - UDIF_TRAILER_SIZE, UDIF_TRAILER_SIZE);
}

// Largest decoded chunk a foreign UDIF is read in place with (each miss
// decodes a whole chunk into the image cache).
static size_t g_inplace_max = UDIF_INPLACE_MAX_CHUNK_DEFAULT;

size_t udif_inplace_max_chunk(void) {
    return g_inplace_max;
}

void udif_set_inplace_max_chunk(size_t bytes) {
    g_inplace_max = bytes < UDIF_SECTOR_SIZE       ? UDIF_SECTOR_SIZE
                    : bytes > NDIF_MAX_CHUNK_BYTES ? NDIF_MAX_CHUNK_BYTES
                                                   : bytes;
}

bool udif_xml_is_gs_profile(const char *xml, size_t len) {
    char v[16];
    return udif_plist_value(xml, len, "gs-profile", v, sizeof(v));
}

int udif_load(source_t *data, udif_trailer_t *tr, char **xml, size_t *xml_len, udif_map_t **map, const char **why) {
    const char *dummy;
    if (!why)
        why = &dummy;
    *why = NULL;
    *map = NULL;
    if (xml)
        *xml = NULL;
    if (!data)
        return -EINVAL;
    uint64_t dsize = source_size(data);
    uint8_t trailer[UDIF_TRAILER_SIZE];
    // No trailer at all: not UDIF, nothing to explain.
    if (dsize < UDIF_TRAILER_SIZE || source_read_exact(data, dsize - UDIF_TRAILER_SIZE, trailer, sizeof(trailer)) ||
        !udif_detect(trailer, sizeof(trailer)))
        return -EINVAL;
    int rc = udif_parse_trailer(trailer, sizeof(trailer), tr);
    if (rc != 0) {
        *why = UDIF_NO_TRAILER;
        return rc;
    }
    if (tr->xml_offset > dsize || tr->xml_length > dsize - tr->xml_offset) {
        *why = "the block map lies outside the file";
        return -EINVAL;
    }
    // udif_parse_trailer bounds xml_length (non-zero, at most 16 MB).
    size_t xl = (size_t)tr->xml_length;
    char *buf = malloc(xl + 1);
    if (!buf) {
        *why = "out of memory";
        return -ENOMEM;
    }
    rc = source_read_exact(data, tr->xml_offset, buf, xl);
    if (rc != 0) {
        *why = "cannot read the block map";
        free(buf);
        return -EIO;
    }
    buf[xl] = '\0';
    rc = udif_parse_blkx((const uint8_t *)buf, xl, map);
    if (rc != 0) {
        *why = "the block map does not parse";
        free(buf);
        return rc;
    }
    if (xml) {
        *xml = buf;
        if (xml_len)
            *xml_len = xl;
    } else {
        free(buf);
    }
    return 0;
}

source_t *udif_source_open(source_t *data, int *err) {
    return udif_source_open_bounded(data, 0, err);
}

source_t *udif_source_open_bounded(source_t *data, size_t max_chunk, int *err) {
    int e = 0;
    if (!err)
        err = &e;
    *err = -EINVAL;
    uint64_t dsize = source_size(data);
    udif_trailer_t tr;
    udif_map_t *map = NULL;
    char *xml = NULL;
    size_t xml_len = 0;
    const char *why = NULL;
    int rc = udif_load(data, &tr, &xml, &xml_len, &map, &why);
    if (rc != 0) {
        if (why)
            LOG(1, "UDIF '%s': %s (%d)", source_key(data), why, rc);
        *err = rc;
        return NULL;
    }
    // An image this emulator wrote has chunks of its own bounded size; any
    // other is held to the in-place bound.
    if (!max_chunk)
        max_chunk = udif_xml_is_gs_profile(xml, xml_len) ? NDIF_MAX_CHUNK_BYTES : g_inplace_max;
    free(xml);
    cm_src_t *m = cm_new(data, "udif", "UDIF");
    if (!m) {
        udif_map_free(map);
        *err = -ENOMEM;
        return NULL;
    }
    m->size = tr.sectors * CM_SECTOR;
    // Chunk offsets are measured from the data fork, which has to lie in
    // the file.
    rc = (tr.data_fork_offset > dsize || tr.data_fork_length > dsize - tr.data_fork_offset) ? -EINVAL : 0;
    for (size_t t = 0; t < map->n_tables && rc == 0; t++) {
        const udif_table_t *tb = &map->tables[t];
        for (size_t j = 0; j < tb->n_chunks && rc == 0; j++) {
            const udif_chunk_t *c = &tb->chunks[j];
            if (c->type == UDIF_CHUNK_COMMENT || c->count == 0)
                continue;
            uint64_t out_sector, in_off;
            rc = udif_chunk_place(&tr, tb, c, &out_sector, &in_off);
            if (rc != 0)
                break;
            cm_run_t r = {.out_off = out_sector * CM_SECTOR,
                          .out_len = c->count * CM_SECTOR,
                          .in_off = in_off,
                          .in_len = c->length,
                          .type = c->type};
            if (c->type == UDIF_CHUNK_ZERO || c->type == UDIF_CHUNK_IGNORE) {
                r.kind = RUN_ZERO;
            } else if (c->type == UDIF_CHUNK_RAW) {
                r.kind = RUN_RAW;
                if (c->length < r.out_len)
                    rc = -EINVAL;
            } else if (udif_chunk_codec(c->type) >= 0) {
                r.kind = RUN_UDIF;
                if (r.out_len > max_chunk || c->length > NDIF_MAX_CHUNK_BYTES) {
                    LOG(1, "UDIF '%s': a chunk decodes to %llu KB, more than the %zu KB read in place",
                        source_key(data), (unsigned long long)(r.out_len >> 10), max_chunk >> 10);
                    rc = -EFBIG;
                }
            } else {
                LOG(1, "UDIF '%s': chunk codec %#x not supported", source_key(data), c->type);
                rc = -ENOTSUP; // a type no UDIF writer is known to use
            }
            if (rc == 0)
                rc = cm_check_bounds(&r, dsize);
            if (rc == 0)
                rc = cm_add(m, r);
        }
    }
    udif_map_free(map);
    return cm_publish(m, rc, "block map", data, err);
}

// ============================================================================
// QCOW2
// ============================================================================

bool qcow2_source_detect(const uint8_t *head, size_t len) {
    return qcow2_detect(head, len);
}

// Largest L1 table read (QEMU's own limit), and the most runs a map may
// hold: one per run of contiguous host clusters, so only a badly
// fragmented, very large image comes near it.
#define QCOW2_MAX_L1   (32u * 1024u * 1024u)
#define QCOW2_MAX_RUNS (4u * 1024u * 1024u)

// Add a run, extending the previous one when it continues it: QEMU
// allocates host clusters in guest order as the guest writes, so most
// adjacent raw clusters are adjacent in the file too.
static int qcow2_add(cm_src_t *m, cm_run_t r) {
    if (r.kind == RUN_RAW && m->n_runs) {
        cm_run_t *p = &m->runs[m->n_runs - 1];
        if (p->kind == RUN_RAW && p->out_off + p->out_len == r.out_off && p->in_off + p->in_len == r.in_off) {
            p->out_len += r.out_len;
            p->in_len += r.in_len;
            return 0;
        }
    }
    if (m->n_runs >= QCOW2_MAX_RUNS)
        return -EFBIG;
    return cm_add(m, r);
}

// A raw run of `len` guest bytes at `out` from host offset `host`.  Bytes
// past the end of the file read as zeros (as QEMU reads them), so the run
// is cut there and the rest left to the gap.
static int qcow2_add_raw(cm_src_t *m, uint64_t out, uint64_t host, uint64_t len, uint64_t dsize) {
    if (host >= dsize)
        return 0;
    if (len > dsize - host)
        len = dsize - host;
    return qcow2_add(m, (cm_run_t){.out_off = out, .out_len = len, .in_off = host, .in_len = len, .kind = RUN_RAW});
}

// Map the guest clusters one L2 table describes.  `first` is the guest
// offset of its first entry.
static int qcow2_map_l2(cm_src_t *m, const qcow2_header_t *h, const uint8_t *l2, uint64_t first, uint64_t dsize) {
    uint64_t cluster = (uint64_t)1 << h->cluster_bits;
    bool ext = (h->incompat & QCOW2_INCOMPAT_EXTL2) != 0;
    uint64_t n = qcow2_l2_entries(h);
    for (uint64_t i = 0; i < n; i++) {
        uint64_t out = first + i * cluster;
        if (out >= h->size)
            break;
        uint64_t span = h->size - out < cluster ? h->size - out : cluster; // the last cluster may be cut
        uint64_t e = RD_BE64(l2 + i * (ext ? 16u : 8u));
        if (e & QCOW2_L2_COMPRESSED) {
            if (h->compression_type != QCOW2_COMPRESSION_DEFLATE) {
                LOG(1, "QCOW2 '%s': zstd-compressed clusters are not supported", source_key(m->data));
                return -ENOTSUP;
            }
            uint64_t off, len;
            qcow2_compressed_extent(e, h->cluster_bits, &off, &len);
            if (off >= dsize)
                return -EINVAL;
            if (len > dsize - off)
                len = dsize - off; // the last sector of the file may be short
            int rc = qcow2_add(m, (cm_run_t){.out_off = out,
                                             .out_len = span,
                                             .in_off = off,
                                             .in_len = len,
                                             .kind = RUN_QCOW2,
                                             .type = h->cluster_bits});
            if (rc)
                return rc;
            continue;
        }
        uint64_t host = e & QCOW2_OFFSET_MASK;
        if (host & (cluster - 1))
            return -EINVAL; // a standard cluster's host offset is cluster-aligned
        if (!ext) {
            // Zero flag (v3), or unallocated with no backing file: zeros, the gap.
            if ((h->version >= 3 && (e & QCOW2_L2_ZERO)) || host == 0)
                continue;
            int rc = qcow2_add_raw(m, out, host, span, dsize);
            if (rc)
                return rc;
            continue;
        }
        // Extended entry: 32 subclusters, each allocated, zero or neither.
        uint64_t bitmap = RD_BE64(l2 + i * 16u + 8u);
        uint64_t sub = cluster / QCOW2_SUBCLUSTERS;
        for (uint32_t s = 0; s < QCOW2_SUBCLUSTERS; s++) {
            uint64_t so = out + s * sub;
            if (so >= h->size)
                break;
            bool zero = (bitmap >> (32 + s)) & 1, alloc = (bitmap >> s) & 1;
            if (zero || !alloc)
                continue;
            if (host == 0)
                return -EINVAL; // an allocated subcluster needs a host cluster
            uint64_t slen = h->size - so < sub ? h->size - so : sub;
            int rc = qcow2_add_raw(m, so, host + s * sub, slen, dsize);
            if (rc)
                return rc;
        }
    }
    return 0;
}

source_t *qcow2_source_open(source_t *data, int *err) {
    int e = 0;
    if (!err)
        err = &e;
    *err = -EINVAL;
    uint64_t dsize = source_size(data);
    uint8_t hdr[QCOW2_HEADER_READ] = {0};
    size_t hlen = dsize < sizeof(hdr) ? (size_t)dsize : sizeof(hdr);
    if (source_read_exact(data, 0, hdr, hlen) != 0)
        return NULL;
    qcow2_header_t h;
    const char *why = NULL;
    int rc = qcow2_parse_header(hdr, hlen, &h, &why);
    if (rc != 0) {
        LOG(0, "QCOW2 '%s': %s", source_key(data), why ? why : "unreadable header");
        *err = rc;
        return NULL;
    }
    if (h.incompat & QCOW2_INCOMPAT_CORRUPT)
        LOG(1, "QCOW2 '%s' is marked corrupt; reading it anyway", source_key(data));
    uint64_t cluster = (uint64_t)1 << h.cluster_bits;
    uint64_t l1n = qcow2_l1_needed(&h);
    if (l1n * 8u > QCOW2_MAX_L1 || h.l1_offset > dsize || l1n * 8u > dsize - h.l1_offset) {
        LOG(0, "QCOW2 '%s': L1 table out of range", source_key(data));
        return NULL;
    }
    uint8_t *l1 = malloc(l1n ? (size_t)l1n * 8u : 1);
    uint8_t *l2 = malloc((size_t)cluster);
    cm_src_t *m = cm_new(data, "qcow2", "QCOW2");
    rc = (l1 && l2 && m) ? 0 : -ENOMEM;
    if (rc == 0)
        m->size = h.size;
    if (rc == 0 && l1n)
        rc = source_read_exact(data, h.l1_offset, l1, (size_t)l1n * 8u);
    uint64_t l2_span = qcow2_l2_entries(&h) << h.cluster_bits;
    for (uint64_t i = 0; i < l1n && rc == 0; i++) {
        uint64_t l2_off = RD_BE64(l1 + i * 8u) & QCOW2_OFFSET_MASK;
        if (l2_off == 0)
            continue; // the whole table's span is unallocated
        if ((l2_off & (cluster - 1)) || l2_off > dsize || cluster > dsize - l2_off) {
            rc = -EINVAL;
            break;
        }
        rc = source_read_exact(data, l2_off, l2, (size_t)cluster);
        if (rc == 0)
            rc = qcow2_map_l2(m, &h, l2, i * l2_span, dsize);
    }
    free(l1);
    free(l2);
    return cm_publish(m, rc, "cluster map", data, err);
}
