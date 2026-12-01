// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// source_cache.c
// Sources that add a cache or a lock around another: decode-through (one
// primitive for everything expensive to re-read), the image cache, the
// locked wrapper, and the scratch sink peeler's compressed forks decode
// into.  See source.h.

#include "source.h"

#include "chunk_cache.h"
#include "image_scratch.h"
#include "storage_util.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// ============================================================================
// Decode-through
// ============================================================================

typedef struct {
    source_t *src; // retained
    chunk_cache_t *cache;
    char *key; // the cache key: the source's key
    uint64_t size;
    pthread_mutex_t mu; // serialises reads of src and the cursor
    uint64_t cursor; // where a sequential read of src would continue
    uint8_t *scratch; // one chunk, for the chunks a forward pass passes over
} dt_src_t;

// Read chunk `idx` of the underlying source into `buf`.  Caller holds d->mu.
static int64_t dt_read_chunk(dt_src_t *d, uint64_t idx, uint8_t *buf, size_t cap) {
    uint64_t off = idx * GS_DECODE_CHUNK;
    if (off >= d->size)
        return 0;
    size_t n = d->size - off < cap ? (size_t)(d->size - off) : cap;
    int rc = source_read_exact(d->src, off, buf, n);
    if (rc != 0)
        return rc;
    d->cursor = off + n;
    return (int64_t)n;
}

// Chunk fetch for the cache.  A forward-only source reads everything
// between its cursor and the chunk asked for anyway, so each chunk passed
// on the way is stored too: a later backward read is then a hit.
static int64_t dt_fetch(void *ctx, uint64_t idx, uint8_t *buf, size_t cap) {
    dt_src_t *d = ctx;
    pthread_mutex_lock(&d->mu);
    uint64_t want = idx * GS_DECODE_CHUNK;
    if (source_tier(d->src) >= GS_TIER_STREAM && d->cursor < want && d->cursor % GS_DECODE_CHUNK == 0) {
        for (uint64_t k = d->cursor / GS_DECODE_CHUNK; k < idx; k++) {
            int64_t n = dt_read_chunk(d, k, d->scratch, GS_DECODE_CHUNK);
            if (n < 0) {
                pthread_mutex_unlock(&d->mu);
                return n;
            }
            chunk_cache_put(d->cache, d->key, k, d->scratch, (size_t)n);
        }
    }
    int64_t n = dt_read_chunk(d, idx, buf, cap);
    pthread_mutex_unlock(&d->mu);
    return n;
}

static int64_t dt_read(source_t *s, uint64_t off, void *buf, size_t len) {
    dt_src_t *d = s->ctx;
    if (off >= d->size)
        return 0;
    if (len > d->size - off)
        len = (size_t)(d->size - off);
    size_t done = 0;
    while (done < len) {
        uint64_t at = off + done;
        uint64_t idx = at / GS_DECODE_CHUNK;
        uint64_t in = at - idx * GS_DECODE_CHUNK;
        size_t want = GS_DECODE_CHUNK - (size_t)in < len - done ? GS_DECODE_CHUNK - (size_t)in : len - done;
        int64_t n =
            chunk_cache_get(d->cache, d->key, idx, GS_DECODE_CHUNK, in, (uint8_t *)buf + done, want, dt_fetch, d);
        if (n < 0)
            return done ? (int64_t)done : n;
        if (n == 0)
            break; // short source
        done += (size_t)n;
    }
    return (int64_t)done;
}

static uint64_t dt_size(source_t *s) {
    return ((dt_src_t *)s->ctx)->size;
}

static const char *dt_key(source_t *s) {
    return ((dt_src_t *)s->ctx)->key;
}

static source_tier_t dt_tier(source_t *s) {
    (void)s;
    return GS_TIER_EARNED; // O(1) for every chunk one pass has produced
}

static void dt_close(source_t *s) {
    dt_src_t *d = s->ctx;
    if (!d)
        return;
    source_release(d->src);
    pthread_mutex_destroy(&d->mu);
    free(d->scratch);
    free(d->key);
    free(d);
}

static const source_ops_t dt_ops = {dt_read, dt_size, dt_key, dt_tier, dt_close};

source_t *source_decode_through(source_t *src, chunk_cache_t *cache) {
    if (!src)
        return NULL;
    dt_src_t *d = calloc(1, sizeof(*d));
    if (!d)
        return NULL;
    d->src = source_retain(src);
    d->cache = cache ? cache : chunk_cache_default();
    d->key = gs_strdup(source_key(src));
    d->size = source_size(src);
    d->scratch = malloc(GS_DECODE_CHUNK);
    pthread_mutex_init(&d->mu, NULL);
    if (!d->cache || !d->key || !d->scratch) {
        source_t tmp = {.ctx = d};
        dt_close(&tmp);
        return NULL;
    }
    return source_new(&dt_ops, d, NULL);
}

// ============================================================================
// The image cache
// ============================================================================

// A read this long goes past the cache.
#define CACHED_DIRECT (1u << 20)
// A unit longer than this is not held whole (a source's own units are
// bounded well below it; this only guards the cache's memory).
#define CACHED_UNIT_MAX (16u << 20)
// Adjacent plain units one read-ahead read fills at most: a reader that
// misses waits for one such read at most.
#define CACHED_BATCH 4

typedef struct {
    source_t *src; // retained: the bytes
    char *key; // the cache key: the source's key + "#c"
    uint64_t size;
    pthread_mutex_t mu; // serialises reads of src
} cached_src_t;

static _Thread_local bool t_speculative;
static source_cache_stats_t g_cstats;
#define CSTAT(field) __atomic_fetch_add(&g_cstats.field, 1, __ATOMIC_RELAXED)

// Keys some cached source holds now, so a new one over a key nobody holds
// starts cold: a host file's key (path, size, mtime to the second) cannot
// tell a file rewritten in the same second at the same size from the old.
typedef struct live_key {
    char *key;
    int n;
    struct live_key *next;
} live_key_t;
static live_key_t *g_live_keys;
static pthread_mutex_t g_live_mu = PTHREAD_MUTEX_INITIALIZER;

// Count a holder of `key`; true when it is the first.
static bool live_key_add(const char *key) {
    pthread_mutex_lock(&g_live_mu);
    live_key_t *k = g_live_keys;
    while (k && strcmp(k->key, key) != 0)
        k = k->next;
    bool first = !k;
    if (!k && (k = calloc(1, sizeof(*k))) != NULL) {
        k->key = gs_strdup(key);
        if (k->key) {
            k->next = g_live_keys;
            g_live_keys = k;
        } else {
            free(k);
            k = NULL; // (uncounted: the next one starts cold too, which is only slower)
        }
    }
    if (k)
        k->n++;
    pthread_mutex_unlock(&g_live_mu);
    return first;
}

static void live_key_drop(const char *key) {
    pthread_mutex_lock(&g_live_mu);
    for (live_key_t **pp = &g_live_keys; *pp; pp = &(*pp)->next) {
        if (strcmp((*pp)->key, key) == 0) {
            live_key_t *k = *pp;
            if (--k->n == 0) {
                *pp = k->next;
                free(k->key);
                free(k);
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_live_mu);
}

// The unit holding `off`: the source's own (*own set; may be NULL), else a
// SOURCE_CACHE_CHUNK-aligned piece of plain bytes.
static int cached_unit(cached_src_t *c, uint64_t off, uint64_t *start, uint64_t *len, bool *own) {
    int kind = source_chunk(c->src, off, start, len);
    // (a zero unit of any length costs nothing: only a data unit has a bound)
    bool natural =
        kind && *len && (kind == GS_CHUNK_ZERO || *len <= CACHED_UNIT_MAX) && off >= *start && off < *start + *len;
    if (!natural) {
        *start = off - off % SOURCE_CACHE_CHUNK;
        *len = SOURCE_CACHE_CHUNK;
        kind = GS_CHUNK_DATA;
    }
    if (own)
        *own = natural;
    if (*start + *len > c->size)
        *len = c->size - *start;
    return kind;
}

// chunk_fetch_fn: unit `start` (its length is the cap) of the source.
static int64_t cached_fetch(void *ctx, uint64_t start, uint8_t *buf, size_t cap) {
    cached_src_t *c = ctx;
    pthread_mutex_lock(&c->mu);
    int rc = source_read_exact(c->src, start, buf, cap);
    pthread_mutex_unlock(&c->mu);
    return rc != 0 ? rc : (int64_t)cap;
}

static int64_t cached_read(source_t *s, uint64_t off, void *buf, size_t len) {
    cached_src_t *c = s->ctx;
    if (off >= c->size)
        return 0;
    if (len > c->size - off)
        len = (size_t)(c->size - off);
    if (len >= CACHED_DIRECT && !t_speculative) {
        CSTAT(direct);
        pthread_mutex_lock(&c->mu);
        int64_t n = source_read(c->src, off, buf, len);
        pthread_mutex_unlock(&c->mu);
        return n;
    }
    uint8_t *out = buf;
    size_t done = 0;
    while (done < len) {
        uint64_t at = off + done, start = 0, ulen = 0;
        int kind = cached_unit(c, at, &start, &ulen, NULL);
        size_t n = start + ulen - at < len - done ? (size_t)(start + ulen - at) : len - done;
        if (kind == GS_CHUNK_ZERO) {
            memset(out + done, 0, n);
        } else {
            int how = CC_HIT;
            int64_t got = chunk_cache_get_ex(chunk_cache_images(), c->key, start, (size_t)ulen, at - start, out + done,
                                             n, cached_fetch, c, t_speculative ? CC_SPECULATIVE : 0, &how);
            if (t_speculative) {
                if (how == CC_FETCHED)
                    CSTAT(prefetch_reads);
            } else {
                CSTAT(reads);
                if (how == CC_FETCHED)
                    CSTAT(fetches);
                else if (how == CC_WAITED)
                    CSTAT(waits);
            }
            if (got < 0 || (size_t)got != n) {
                // The unit would not read whole (a bad sector in it, a file
                // cut short): this piece alone, straight from the source,
                // so only what is unreadable fails
                pthread_mutex_lock(&c->mu);
                int rc = source_read_exact(c->src, at, out + done, n);
                pthread_mutex_unlock(&c->mu);
                if (rc != 0)
                    return done ? (int64_t)done : rc;
            }
        }
        done += n;
    }
    return (int64_t)done;
}

static uint64_t cached_size(source_t *s) {
    return ((cached_src_t *)s->ctx)->size;
}

static const char *cached_key(source_t *s) {
    return source_key(((cached_src_t *)s->ctx)->src);
}

static source_tier_t cached_tier(source_t *s) {
    return source_tier(((cached_src_t *)s->ctx)->src);
}

static int cached_chunk(source_t *s, uint64_t off, uint64_t *start, uint64_t *len) {
    cached_src_t *c = s->ctx;
    return off < c->size ? cached_unit(c, off, start, len, NULL) : 0;
}

static void cached_close(source_t *s) {
    cached_src_t *c = s->ctx;
    if (!c)
        return;
    if (c->key)
        live_key_drop(c->key);
    source_release(c->src);
    pthread_mutex_destroy(&c->mu);
    free(c->key);
    free(c);
}

// A "not yet" from the source passes through a read; so does the wait.
static int cached_poll(source_t *s, int timeout_ms) {
    return source_poll(((cached_src_t *)s->ctx)->src, timeout_ms);
}

static const source_ops_t cached_ops = {cached_read,  cached_size, cached_key,  cached_tier,
                                        cached_close, cached_poll, cached_chunk};

bool source_is_cached(source_t *src) {
    return src && src->ops == &cached_ops;
}

source_t *source_cached(source_t *src) {
    if (!src)
        return NULL;
    if (source_is_cached(src))
        return source_retain(src);
    cached_src_t *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    pthread_mutex_init(&c->mu, NULL);
    c->src = source_retain(src);
    c->size = source_size(src);
    const char *k = source_key(src);
    c->key = str_printf("%s#c", k ? k : "");
    if (!c->key) {
        source_t tmp = {.ctx = c};
        cached_close(&tmp);
        return NULL;
    }
    if (live_key_add(c->key))
        chunk_cache_drop_key(chunk_cache_images(), c->key);
    return source_new(&cached_ops, c, NULL);
}

void source_cache_set_speculative(bool on) {
    t_speculative = on;
}

int source_prefetch(source_t *src, uint64_t off, uint64_t len) {
    if (!source_is_cached(src) || len == 0)
        return 0;
    cached_src_t *c = src->ctx;
    chunk_cache_t *cc = chunk_cache_images();
    if (off >= c->size)
        return 0;
    if (len > c->size - off)
        len = c->size - off;
    int units = 0;
    uint64_t at = off, end = off + len;
    while (at < end) {
        uint64_t start = 0, ulen = 0;
        bool own = false;
        int kind = cached_unit(c, at, &start, &ulen, &own);
        bool plain = !own; // fixed-size pieces of plain bytes: adjacent ones read in one go
        if (kind == GS_CHUNK_ZERO || !chunk_cache_reserve(cc, c->key, start)) {
            at = start + ulen; // nothing to read, or held (or in flight) already
            continue;
        }
        // A run of reserved units read in one go: plain pieces, up to the batch
        uint64_t starts[CACHED_BATCH], lens[CACHED_BATCH];
        int k = 0;
        starts[k] = start;
        lens[k++] = ulen;
        uint64_t next = start + ulen;
        while (plain && k < CACHED_BATCH && next < end && next < c->size) {
            uint64_t s2 = 0, l2 = 0;
            if (cached_unit(c, next, &s2, &l2, NULL) != GS_CHUNK_DATA || s2 != next ||
                !chunk_cache_reserve(cc, c->key, s2))
                break;
            starts[k] = s2;
            lens[k++] = l2;
            next = s2 + l2;
        }
        size_t total = (size_t)(next - start);
        uint8_t *buf = malloc(total);
        int rc = -ENOMEM;
        if (buf) {
            pthread_mutex_lock(&c->mu);
            rc = source_read_exact(c->src, start, buf, total);
            pthread_mutex_unlock(&c->mu);
            CSTAT(prefetch_reads);
        }
        for (int i = 0; i < k; i++) {
            if (rc == 0)
                chunk_cache_fill(cc, c->key, starts[i], buf + (starts[i] - start), (size_t)lens[i]);
            else
                chunk_cache_cancel(cc, c->key, starts[i]);
        }
        free(buf);
        if (rc != 0)
            return units ? units : rc;
        units += k;
        at = next;
    }
    return units;
}

void source_cache_stats(source_cache_stats_t *out) {
    out->reads = __atomic_load_n(&g_cstats.reads, __ATOMIC_RELAXED);
    out->fetches = __atomic_load_n(&g_cstats.fetches, __ATOMIC_RELAXED);
    out->waits = __atomic_load_n(&g_cstats.waits, __ATOMIC_RELAXED);
    out->direct = __atomic_load_n(&g_cstats.direct, __ATOMIC_RELAXED);
    out->prefetch_reads = __atomic_load_n(&g_cstats.prefetch_reads, __ATOMIC_RELAXED);
}

// ============================================================================
// Locked wrapper
// ============================================================================

typedef struct {
    source_t *src;
    pthread_mutex_t mu;
} lock_src_t;

static int64_t lock_read(source_t *s, uint64_t off, void *buf, size_t len) {
    lock_src_t *l = s->ctx;
    pthread_mutex_lock(&l->mu);
    int64_t n = source_read(l->src, off, buf, len);
    pthread_mutex_unlock(&l->mu);
    return n;
}

static uint64_t lock_size(source_t *s) {
    return source_size(((lock_src_t *)s->ctx)->src);
}

static const char *lock_key(source_t *s) {
    return source_key(((lock_src_t *)s->ctx)->src);
}

static source_tier_t lock_tier(source_t *s) {
    lock_src_t *l = s->ctx;
    pthread_mutex_lock(&l->mu);
    source_tier_t t = source_tier(l->src);
    pthread_mutex_unlock(&l->mu);
    return t;
}

// A "not yet" from the wrapped source passes through the read; so does the
// wait for it (outside the lock: the wait must not hold other readers up).
static int lock_poll(source_t *s, int timeout_ms) {
    return source_poll(((lock_src_t *)s->ctx)->src, timeout_ms);
}

static void lock_close(source_t *s) {
    lock_src_t *l = s->ctx;
    if (!l)
        return;
    source_release(l->src);
    pthread_mutex_destroy(&l->mu);
    free(l);
}

// (A unit is fixed by the source's layout: no lock needed to ask.)
static int lock_chunk(source_t *s, uint64_t off, uint64_t *start, uint64_t *len) {
    return source_chunk(((lock_src_t *)s->ctx)->src, off, start, len);
}

static const source_ops_t lock_ops = {lock_read, lock_size, lock_key, lock_tier, lock_close, lock_poll, lock_chunk};

source_t *source_locked(source_t *src) {
    if (!src)
        return NULL;
    lock_src_t *l = calloc(1, sizeof(*l));
    if (!l)
        return NULL;
    l->src = source_retain(src);
    pthread_mutex_init(&l->mu, NULL);
    return source_new(&lock_ops, l, NULL);
}

// ============================================================================
// Scratch sink
// ============================================================================

// Forks up to this size decode into memory; larger ones into a scratch file.
#define SINK_MEMORY_MAX (8u * 1024u * 1024u)

typedef struct {
    int fd;
    char *path; // removed at close
    char *key;
    uint64_t expected, written;
} file_sink_t;

static int64_t fsink_read(source_t *s, uint64_t off, void *buf, size_t len) {
    file_sink_t *f = s->ctx;
    if (off >= f->written)
        return 0;
    if (len > f->written - off)
        len = (size_t)(f->written - off);
    ssize_t n = pread(f->fd, buf, len, (off_t)off);
    return n < 0 ? -errno : (int64_t)n;
}

static uint64_t fsink_size(source_t *s) {
    file_sink_t *f = s->ctx;
    if (f->expected == GS_SIZE_UNKNOWN)
        return f->written;
    return f->expected > f->written ? f->expected : f->written;
}

static const char *fsink_key(source_t *s) {
    return ((file_sink_t *)s->ctx)->key;
}

static source_tier_t fsink_tier(source_t *s) {
    (void)s;
    return GS_TIER_RANDOM;
}

static void fsink_close(source_t *s) {
    file_sink_t *f = s->ctx;
    if (!f)
        return;
    if (f->fd >= 0)
        close(f->fd);
    if (f->path)
        unlink(f->path);
    free(f->path);
    free(f->key);
    free(f);
}

static const source_ops_t fsink_ops = {fsink_read, fsink_size, fsink_key, fsink_tier, fsink_close};

static source_t *sink_create(void *ctx, const char *key, uint64_t expected_len) {
    (void)ctx;
    if (expected_len <= SINK_MEMORY_MAX)
        return peel_heap_sink()->create(NULL, key, expected_len);
    file_sink_t *f = calloc(1, sizeof(*f));
    if (!f)
        return NULL;
    f->fd = -1;
    f->key = gs_strdup(key);
    mkdir_p(image_scratch_dir());
    // A fresh name each time: two opens of one fork decode independently.
    static unsigned counter;
    f->path = str_printf("%s/sink-%ld-%u.bin", image_scratch_dir(), (long)getpid(), ++counter);
    if (f->key && f->path)
        f->fd = open(f->path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (f->fd < 0) {
        source_t tmp = {.ctx = f};
        fsink_close(&tmp);
        return NULL;
    }
    f->expected = expected_len;
    return source_new(&fsink_ops, f, NULL);
}

static int64_t sink_write(source_t *sink, uint64_t off, const void *buf, size_t len) {
    if (sink->ops != &fsink_ops)
        return peel_heap_sink()->write(sink, off, buf, len);
    file_sink_t *f = sink->ctx;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(f->fd, (const uint8_t *)buf + done, len - done, (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        done += (size_t)n;
    }
    if (off + len > f->written)
        f->written = off + len;
    return (int64_t)len;
}

static void sink_commit(source_t *sink) {
    if (sink->ops != &fsink_ops)
        peel_heap_sink()->commit(sink);
}

static const peel_sink_ops_t g_scratch_sink = {sink_create, sink_write, sink_commit};

const peel_sink_ops_t *source_scratch_sink(void) {
    return &g_scratch_sink;
}
