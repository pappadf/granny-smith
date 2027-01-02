// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_chunkmap.c
// The chunk-map engine NDIF, UDIF and QCOW2 images open as.  See
// image_chunkmap.h.

#include "image_chunkmap.h"

#include "common.h"
#include "log.h"
#include "vbuf.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(image);

int cm_add(cm_src_t *m, cm_run_t r) {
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
        rc = m->decode(r, in, buf, (size_t)r->out_len);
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
        if (r->kind == CM_RUN_ZERO) {
            memset(out + done, 0, n);
        } else if (r->kind == CM_RUN_RAW) {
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
    if (r->kind == CM_RUN_ZERO) {
        *start = r->out_off;
        *len = r->out_len;
        return GS_CHUNK_ZERO;
    }
    if (r->kind == CM_RUN_RAW) {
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

void cm_free(cm_src_t *m) {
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

cm_src_t *cm_new(source_t *data, const char *what, const char *what_upper, cm_decode_fn decode) {
    cm_src_t *m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    m->data = source_retain(data);
    m->what = what;
    m->what_upper = what_upper;
    m->decode = decode;
    m->key = str_printf("%s#%s", source_key(data), what);
    if (!m->key) {
        cm_free(m);
        return NULL;
    }
    return m;
}

// The run's stored bytes lie inside the data fork of `dsize` bytes (a zero
// run stores none); checked without a wrapping add.  0 or -EINVAL.
int cm_check_bounds(const cm_run_t *r, uint64_t dsize) {
    if (r->kind != CM_RUN_ZERO && (r->in_off > dsize || r->in_len > dsize - r->in_off))
        return -EINVAL;
    return 0;
}

// The one open tail: sort and check the map built into `m` (when `rc` is
// still 0) and publish it as a source, or log the failure ("UDIF '<key>':
// unusable block map (rc)"), free `m` and set *err.  `m` may be NULL when
// building it ran out of memory.
source_t *cm_publish(cm_src_t *m, int rc, const char *map_name, source_t *data, int *err) {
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

const char *cm_why(int rc) {
    return rc == -EFBIG     ? "a chunk is too large to decode on demand; import it to re-chunk it"
           : rc == -ENOTSUP ? "it uses a compression this emulator does not decode"
                            : NULL;
}
