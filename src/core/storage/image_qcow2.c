// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_qcow2.c
// QCOW2 header parser and cluster decoder -- see image_qcow2.h.

#include "image_qcow2.h"
#include "common.h"
#include "format_registry.h"
#include "image_chunkmap.h"
#include "log.h"

#include "codec.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(image);

#define QCOW2_V2_HEADER 72u // version 2's whole header; version 3's prefix
#define QCOW2_V3_HEADER 104u // version 3's minimum header_length

// Header field offsets (big-endian).
#define QH_VERSION          4
#define QH_BACKING_OFFSET   8
#define QH_CLUSTER_BITS     20
#define QH_SIZE             24
#define QH_CRYPT_METHOD     32
#define QH_L1_SIZE          36
#define QH_L1_OFFSET        40
#define QH_INCOMPAT         72
#define QH_HEADER_LENGTH    100
#define QH_COMPRESSION_TYPE 104

bool qcow2_detect(const uint8_t *buf, size_t len) {
    if (len < QCOW2_V2_HEADER || RD_BE32(buf) != QCOW2_MAGIC)
        return false;
    uint32_t v = RD_BE32(buf + QH_VERSION);
    return v == 2 || v == 3;
}

// What this reader lacks for the image that last failed with -ENOTSUP, for
// qcow2_why.
static _Thread_local const char *t_unsupported;

int qcow2_parse_header(const uint8_t *buf, size_t len, qcow2_header_t *h, const char **why) {
    const char *dummy;
    if (!why)
        why = &dummy;
    *why = NULL;
    memset(h, 0, sizeof(*h));
    if (!qcow2_detect(buf, len)) {
        *why = "not a QCOW2 header";
        return -EINVAL;
    }
    h->version = RD_BE32(buf + QH_VERSION);
    h->backing_offset = RD_BE64(buf + QH_BACKING_OFFSET);
    h->cluster_bits = RD_BE32(buf + QH_CLUSTER_BITS);
    h->size = RD_BE64(buf + QH_SIZE);
    h->crypt_method = RD_BE32(buf + QH_CRYPT_METHOD);
    h->l1_size = RD_BE32(buf + QH_L1_SIZE);
    h->l1_offset = RD_BE64(buf + QH_L1_OFFSET);
    h->header_length = QCOW2_V2_HEADER;
    if (h->version >= 3) {
        if (len < QCOW2_V3_HEADER) {
            *why = "truncated header";
            return -EINVAL;
        }
        h->incompat = RD_BE64(buf + QH_INCOMPAT);
        h->header_length = RD_BE32(buf + QH_HEADER_LENGTH);
        if (h->header_length < QCOW2_V3_HEADER || (h->header_length % 8) != 0) {
            *why = "bad header length";
            return -EINVAL;
        }
        // An additional field is present only when the header reaches it.
        if (h->header_length > QH_COMPRESSION_TYPE) {
            if (len <= QH_COMPRESSION_TYPE) {
                *why = "truncated header";
                return -EINVAL;
            }
            h->compression_type = buf[QH_COMPRESSION_TYPE];
        }
    }
    if (h->cluster_bits < QCOW2_MIN_CLUSTER_BITS || h->cluster_bits > QCOW2_MAX_CLUSTER_BITS) {
        *why = "cluster size out of range";
        return -EINVAL;
    }
    if (h->size > QCOW2_MAX_SIZE) {
        *why = "virtual size out of range";
        return -EINVAL;
    }
    if ((h->incompat & QCOW2_INCOMPAT_EXTL2) && h->cluster_bits < 14) {
        *why = "extended L2 entries with clusters under 16 KB";
        return -EINVAL;
    }
    if (h->l1_offset & (((uint64_t)1 << h->cluster_bits) - 1)) {
        *why = "L1 table not cluster-aligned";
        return -EINVAL;
    }
    if ((uint64_t)h->l1_size < qcow2_l1_needed(h)) {
        *why = "L1 table too small for the virtual size";
        return -EINVAL;
    }
    if (((h->incompat & QCOW2_INCOMPAT_COMPRESSION) != 0) != (h->compression_type != 0)) {
        *why = "compression type and its feature bit disagree";
        return -EINVAL;
    }
    // Features that change what the guest sees, which this reader lacks.
    if (h->backing_offset) {
        *why = "it is an overlay on a backing file (merge it first: qemu-img convert)";
        return -ENOTSUP;
    }
    if (h->crypt_method) {
        *why = "it is encrypted (decrypt it first: qemu-img convert)";
        return -ENOTSUP;
    }
    if (h->incompat & QCOW2_INCOMPAT_DATA_FILE) {
        *why = "its data is in an external file (join them first: qemu-img convert)";
        return -ENOTSUP;
    }
    if (h->incompat & ~QCOW2_INCOMPAT_KNOWN) {
        *why = "it uses an incompatible feature this reader does not know";
        return -ENOTSUP;
    }
    if (h->compression_type > QCOW2_COMPRESSION_ZSTD) {
        *why = "unknown compression type";
        return -ENOTSUP;
    }
    return 0;
}

void qcow2_compressed_extent(uint64_t entry, uint32_t cluster_bits, uint64_t *off, uint64_t *len) {
    // x = 62 - (cluster_bits - 8): the offset below, the extra sectors above.
    uint32_t x = 62u - (cluster_bits - 8u);
    uint64_t o = entry & (((uint64_t)1 << x) - 1);
    uint64_t extra = (entry >> x) & (((uint64_t)1 << (62u - x)) - 1);
    *off = o;
    *len = (extra + 1) * 512u - (o & 511u);
}

int qcow2_decode_cluster(const uint8_t *src, size_t src_len, uint32_t cluster_bits, uint8_t *dst, size_t dst_len) {
    size_t cluster = (size_t)1 << cluster_bits;
    if (dst_len > cluster)
        return -EINVAL;
    // A final cluster cut short by the virtual size still decodes whole.
    uint8_t *out = dst_len == cluster ? dst : malloc(cluster);
    if (!out)
        return -ENOMEM;
    int64_t n = codec_decode(CODEC_DEFLATE, src, src_len, out, cluster);
    int rc = n < 0 ? codec_errno(n) : n == (int64_t)cluster ? 0 : -EIO;
    if (out != dst) {
        if (rc == 0)
            memcpy(dst, out, dst_len);
        free(out);
    }
    return rc;
}

// ============================================================================
// The guest disk as a chunk-mapped source
// ============================================================================

// A QCOW2 cluster: it must decode to the whole cluster; the cluster bits
// ride in `type`, and the last cluster may be cut short.
static int qcow2_decode_run(const cm_run_t *r, const uint8_t *in, uint8_t *buf, size_t cap) {
    return r->out_len <= cap ? qcow2_decode_cluster(in, (size_t)r->in_len, r->type, buf, (size_t)r->out_len) : -EINVAL;
}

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
    if (r.kind == CM_RUN_RAW && m->n_runs) {
        cm_run_t *p = &m->runs[m->n_runs - 1];
        if (p->kind == CM_RUN_RAW && p->out_off + p->out_len == r.out_off && p->in_off + p->in_len == r.in_off) {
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
    return qcow2_add(m, (cm_run_t){.out_off = out, .out_len = len, .in_off = host, .in_len = len, .kind = CM_RUN_RAW});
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
                t_unsupported = "it is compressed with zstd (store it again first: qemu-img convert -O qcow2)";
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
                                             .kind = CM_RUN_CODED,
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
    t_unsupported = NULL;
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
        t_unsupported = why;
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
    cm_src_t *m = cm_new(data, "qcow2", "QCOW2", qcow2_decode_run);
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

// ---- The format registry's row ----

static bool qcow2_detect_probe(const format_probe_t *p) {
    return qcow2_source_detect(p->p.head, p->p.head_len);
}

static int qcow2_unwrap(const format_probe_t *p, source_t **data, source_t **rsrc) {
    int err = 0;
    *data = qcow2_source_open(p->data, &err);
    *rsrc = NULL;
    return *data ? 0 : (err ? err : -EINVAL);
}

// Why a QCOW2 image would not open in place.
static const char *qcow2_why(int rc) {
    return rc == -ENOTSUP && t_unsupported ? t_unsupported : rc == -EFBIG ? "its cluster map is too fragmented" : NULL;
}

const format_t qcow2_format = {"qcow2",      GS_FMT_WRAPPER, "QEMU QCOW2 disk image", qcow2_detect_probe,
                               qcow2_unwrap, NULL,           GS_FMT_FAILURE_IS_FATAL, "QCOW2",
                               qcow2_why};
