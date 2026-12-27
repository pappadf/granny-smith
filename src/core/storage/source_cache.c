// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// source_cache.c
// The chunk cache and the sources built on it: the bounded LRU of decoded
// units, the image cache every disk image is read through, the locked
// wrapper, the scratch root, and the scratch sink peeler's compressed forks
// decode into.  See source.h.

#include "source.h"

#include "common.h"
#include "host_file.h"
#include "vbuf.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// ============================================================================
// The chunk cache
// ============================================================================

#define CC_BUCKETS 1024

typedef enum { CE_FETCHING, CE_READY } ce_state_t;

// One chunk held in memory (or being fetched).
typedef struct cc_entry {
    uint64_t hash; // of (key, idx)
    char *key;
    uint64_t idx;
    uint8_t *data;
    size_t len;
    ce_state_t state;
    // A FETCHING placeholder whose key was dropped while it fetched: what
    // it fetched may be stale, so it is removed, not made READY, when the
    // fetch completes (its own caller still gets the bytes).
    bool doomed;
    struct cc_entry *next_hash;
    struct cc_entry *lru_prev, *lru_next; // READY entries only
} cc_entry_t;

struct chunk_cache {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    size_t mem_budget;
    unsigned min_chunks; // 0: none; else the budget holds at least this many of the largest chunk
    size_t floor_cap; // upper bound on the min_chunks floor, in bytes
    size_t max_len; // largest chunk held so far (monotonic)
    cc_entry_t *buckets[CC_BUCKETS];
    cc_entry_t *lru_head, *lru_tail; // most recent at head
    chunk_cache_stats_t st;
};

// ============================================================================
// Hashing
// ============================================================================

// FNV-1a over the key, then the index.
static uint64_t cc_hash(const char *key, uint64_t idx) {
    uint8_t le[8]; // the index little-endian, whatever the host
    for (int i = 0; i < 8; i++)
        le[i] = (uint8_t)(idx >> (8 * i));
    return fnv1a64(fnv1a64_str(FNV1A64_INIT, key), le, sizeof le);
}

static cc_entry_t *find_entry(chunk_cache_t *c, uint64_t h, const char *key, uint64_t idx) {
    for (cc_entry_t *e = c->buckets[h % CC_BUCKETS]; e; e = e->next_hash)
        if (e->hash == h && e->idx == idx && strcmp(e->key, key) == 0)
            return e;
    return NULL;
}

// ============================================================================
// LRU
// ============================================================================

static void lru_unlink(chunk_cache_t *c, cc_entry_t *e) {
    if (e->lru_prev)
        e->lru_prev->lru_next = e->lru_next;
    else if (c->lru_head == e)
        c->lru_head = e->lru_next;
    if (e->lru_next)
        e->lru_next->lru_prev = e->lru_prev;
    else if (c->lru_tail == e)
        c->lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = NULL;
}

static void lru_push_head(chunk_cache_t *c, cc_entry_t *e) {
    e->lru_prev = NULL;
    e->lru_next = c->lru_head;
    if (c->lru_head)
        c->lru_head->lru_prev = e;
    c->lru_head = e;
    if (!c->lru_tail)
        c->lru_tail = e;
}

// Remove `e` from the hash table (not the LRU) and free it.
static void entry_remove(chunk_cache_t *c, cc_entry_t *e) {
    for (cc_entry_t **pp = &c->buckets[e->hash % CC_BUCKETS]; *pp; pp = &(*pp)->next_hash) {
        if (*pp == e) {
            *pp = e->next_hash;
            break;
        }
    }
    if (e->state == CE_READY)
        c->st.mem_bytes -= e->len;
    free(e->data);
    free(e->key);
    free(e);
}

// The memory budget in force: the configured one, raised to hold `min_chunks`
// of the largest chunk seen (bounded by `floor_cap`).  Caller holds the lock.
static size_t effective_budget(const chunk_cache_t *c) {
    if (!c->min_chunks || !c->max_len)
        return c->mem_budget;
    uint64_t floor = (uint64_t)c->min_chunks * c->max_len;
    if (c->floor_cap && floor > c->floor_cap)
        floor = c->floor_cap; // never grow past the cap on account of chunk size
    return floor > c->mem_budget ? (size_t)floor : c->mem_budget;
}

// Note a chunk of `len` bytes for the min_chunks floor.  Caller holds the lock.
static void note_len(chunk_cache_t *c, size_t len) {
    if (len > c->max_len)
        c->max_len = len;
}

// Evict from the LRU tail until the budget holds.  `keep` is never evicted.
static void evict(chunk_cache_t *c, const cc_entry_t *keep) {
    cc_entry_t *e = c->lru_tail;
    size_t budget = effective_budget(c);
    while (c->st.mem_bytes > budget && e) {
        cc_entry_t *prev = e->lru_prev;
        if (e != keep) {
            lru_unlink(c, e);
            entry_remove(c, e);
            c->st.evictions++;
        }
        e = prev;
    }
}

// ============================================================================
// Lifecycle
// ============================================================================

chunk_cache_t *chunk_cache_new(size_t mem_budget) {
    chunk_cache_t *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    pthread_mutex_init(&c->mu, NULL);
    pthread_cond_init(&c->cv, NULL);
    c->mem_budget = mem_budget;
    return c;
}

void chunk_cache_free(chunk_cache_t *c) {
    if (!c)
        return;
    for (int b = 0; b < CC_BUCKETS; b++) {
        cc_entry_t *e = c->buckets[b];
        while (e) {
            cc_entry_t *n = e->next_hash;
            free(e->data);
            free(e->key);
            free(e);
            e = n;
        }
    }
    pthread_mutex_destroy(&c->mu);
    pthread_cond_destroy(&c->cv);
    free(c);
}

void chunk_cache_set_budget(chunk_cache_t *c, size_t mem_budget) {
    if (!c)
        return;
    pthread_mutex_lock(&c->mu);
    c->mem_budget = mem_budget;
    evict(c, NULL); // what is over a lowered budget goes at once
    pthread_mutex_unlock(&c->mu);
}

void chunk_cache_set_min_chunks(chunk_cache_t *c, unsigned min_chunks, size_t floor_cap) {
    if (!c)
        return;
    pthread_mutex_lock(&c->mu);
    c->min_chunks = min_chunks;
    c->floor_cap = floor_cap;
    evict(c, NULL); // a lowered floor frees what is over it at once
    pthread_mutex_unlock(&c->mu);
}

unsigned chunk_cache_min_chunks(chunk_cache_t *c) {
    if (!c)
        return 0;
    pthread_mutex_lock(&c->mu);
    unsigned n = c->min_chunks;
    pthread_mutex_unlock(&c->mu);
    return n;
}

size_t chunk_cache_effective_budget(chunk_cache_t *c) {
    if (!c)
        return 0;
    pthread_mutex_lock(&c->mu);
    size_t b = effective_budget(c);
    pthread_mutex_unlock(&c->mu);
    return b;
}

size_t chunk_cache_budget(chunk_cache_t *c) {
    if (!c)
        return 0;
    pthread_mutex_lock(&c->mu);
    size_t b = c->mem_budget;
    pthread_mutex_unlock(&c->mu);
    return b;
}

// A size in MiB from the environment, or `dflt`.
static uint64_t env_mib(const char *name, uint64_t dflt) {
    const char *v = getenv(name);
    if (!v || !*v)
        return dflt;
    char *end = NULL;
    unsigned long long n = strtoull(v, &end, 10);
    return (end && *end == '\0') ? (uint64_t)n << 20 : dflt;
}

static chunk_cache_t *g_images;
#define IMAGE_DEFAULT_MB 128 // the default budget: a boot's working set, raw images included
#define IMAGE_REF_CHUNK  (64u << 10) // the chunk size the image budget is sized for
#define IMAGE_FLOOR_CAP  (256ull << 20) // the most the chunk-count floor raises it to
static pthread_once_t g_images_once = PTHREAD_ONCE_INIT;

static void images_init(void) {
    g_images = chunk_cache_new(0);
    chunk_cache_images_set_budget(g_images, (size_t)env_mib("GS_IMAGE_CACHE_MB", (uint64_t)IMAGE_DEFAULT_MB << 20));
}

void chunk_cache_images_set_budget(chunk_cache_t *c, size_t mem_budget) {
    // The budget is sized for 64 KiB chunks: it holds mem_budget / 64 KiB of
    // them.  An image with larger chunks (hdiutil writes 1 MiB) keeps that
    // many chunks too, up to 256 MiB, so a boot's working set is not
    // re-inflated over and over (#377)
    size_t n = mem_budget / IMAGE_REF_CHUNK;
    chunk_cache_set_budget(c, mem_budget);
    chunk_cache_set_min_chunks(c, (unsigned)(n ? n : 1), IMAGE_FLOOR_CAP);
}

chunk_cache_t *chunk_cache_images(void) {
    pthread_once(&g_images_once, images_init);
    return g_images;
}

// ============================================================================
// Access
// ============================================================================

// Copy out [in_off, in_off + n) of a chunk of `len` bytes: the count copied.
static int64_t copy_range(const uint8_t *data, size_t len, uint64_t in_off, void *out, size_t n) {
    if (in_off >= len)
        return 0;
    size_t k = len - (size_t)in_off < n ? len - (size_t)in_off : n;
    memcpy(out, data + in_off, k);
    return (int64_t)k;
}

int64_t chunk_cache_get(chunk_cache_t *c, const char *key, uint64_t idx, size_t chunk_cap, uint64_t in_off, void *out,
                        size_t n, chunk_fetch_fn fetch, void *ctx) {
    size_t cap = chunk_cap;
    uint64_t h = cc_hash(key, idx);
    pthread_mutex_lock(&c->mu);
    bool waited = false;
    for (;;) {
        cc_entry_t *e = find_entry(c, h, key, idx);
        if (e && e->state == CE_READY) {
            if (!waited)
                c->st.hits++;
            lru_unlink(c, e);
            lru_push_head(c, e);
            int64_t k = copy_range(e->data, e->len, in_off, out, n);
            pthread_mutex_unlock(&c->mu);
            return k;
        }
        if (e) {
            // Someone is fetching it: wait for that, do not fetch again.
            if (!waited)
                c->st.coalesced++;
            waited = true;
            pthread_cond_wait(&c->cv, &c->mu);
            continue;
        }
        break;
    }
    // Absent: fetch it, with a placeholder so others wait on us.
    c->st.misses++;
    c->st.fetches++;
    cc_entry_t *ph = calloc(1, sizeof(*ph));
    char *k = gs_strdup(key);
    if (!ph || !k) {
        free(ph);
        free(k);
        pthread_mutex_unlock(&c->mu);
        return -ENOMEM;
    }
    ph->hash = h;
    ph->key = k;
    ph->idx = idx;
    ph->state = CE_FETCHING;
    ph->next_hash = c->buckets[h % CC_BUCKETS];
    c->buckets[h % CC_BUCKETS] = ph;
    pthread_mutex_unlock(&c->mu);

    uint8_t *buf = malloc(cap ? cap : 1);
    int64_t got = buf ? fetch(ctx, idx, buf, cap) : -ENOMEM;
    int64_t result = got;

    pthread_mutex_lock(&c->mu);
    if (got >= 0 && ph->doomed) {
        result = copy_range(buf, (size_t)got, in_off, out, n);
        entry_remove(c, ph); // waiters retry, and fetch afresh
        free(buf);
    } else if (got < 0) {
        entry_remove(c, ph); // waiters retry (and fetch themselves)
        free(buf);
    } else {
        result = copy_range(buf, (size_t)got, in_off, out, n);
        uint8_t *shrunk = realloc(buf, got ? (size_t)got : 1);
        ph->data = shrunk ? shrunk : buf;
        ph->len = (size_t)got;
        ph->state = CE_READY;
        lru_push_head(c, ph);
        c->st.mem_bytes += ph->len;
        note_len(c, ph->len);
        evict(c, ph);
    }
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    return result;
}

void chunk_cache_drop_key(chunk_cache_t *c, const char *key) {
    pthread_mutex_lock(&c->mu);
    for (int b = 0; b < CC_BUCKETS; b++) {
        for (cc_entry_t *e = c->buckets[b]; e;) {
            cc_entry_t *n = e->next_hash;
            if (strcmp(e->key, key) == 0) {
                if (e->state == CE_READY) {
                    lru_unlink(c, e);
                    entry_remove(c, e);
                } else {
                    e->doomed = true; // in flight: dropped when it lands
                }
            }
            e = n;
        }
    }
    pthread_mutex_unlock(&c->mu);
}

void chunk_cache_stats(chunk_cache_t *c, chunk_cache_stats_t *out) {
    pthread_mutex_lock(&c->mu);
    *out = c->st;
    pthread_mutex_unlock(&c->mu);
}

// ============================================================================
// The scratch root
// ============================================================================

#define SCRATCH_DEFAULT_DIR "/tmp/gs-image-scratch"

// GS_STORAGE_CACHE when set, else the default under /tmp.
const char *image_scratch_dir(void) {
    const char *cache = getenv("GS_STORAGE_CACHE");
    return (cache && *cache) ? cache : SCRATCH_DEFAULT_DIR;
}

// ============================================================================
// The image cache
// ============================================================================

// A read this long takes its plain bytes straight from the source.
#define CACHED_DIRECT (1u << 20)
// A decoded unit longer than this is not held (the chunk maps bound theirs
// well below it; this only guards the cache's memory).
#define CACHED_UNIT_MAX (64u << 20)

typedef struct {
    source_t *src; // retained: the bytes
    char *key; // the cache key: the source's key + "#c"
    uint64_t size;
    pthread_mutex_t mu; // serialises reads of src
} cached_src_t;

static uint64_t g_direct_bytes; // source_cache_direct_bytes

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

// The unit holding `off`: the source's own, else a SOURCE_CACHE_CHUNK-aligned
// piece of plain bytes.  Its kind (GS_CHUNK_DATA / PLAIN / ZERO).
static int cached_unit(cached_src_t *c, uint64_t off, uint64_t *start, uint64_t *len) {
    int kind = source_chunk(c->src, off, start, len);
    bool own =
        kind && *len && off >= *start && off < *start + *len && (kind != GS_CHUNK_DATA || *len <= CACHED_UNIT_MAX);
    if (!own) {
        *start = off - off % SOURCE_CACHE_CHUNK;
        *len = SOURCE_CACHE_CHUNK;
        kind = GS_CHUNK_PLAIN;
    } else if (kind == GS_CHUNK_PLAIN && *len > SOURCE_CACHE_CHUNK) {
        // (plain bytes are held in pieces, however long the source's stretch)
        uint64_t end = *start + *len;
        *start += (off - *start) / SOURCE_CACHE_CHUNK * SOURCE_CACHE_CHUNK;
        *len = end - *start < SOURCE_CACHE_CHUNK ? end - *start : SOURCE_CACHE_CHUNK;
    }
    if (*start + *len > c->size)
        *len = c->size - *start;
    return kind;
}

// [off, off + n) straight from the source.  0 or a negative errno.
static int cached_read_direct(cached_src_t *c, uint64_t off, void *buf, size_t n) {
    pthread_mutex_lock(&c->mu);
    int rc = source_read_exact(c->src, off, buf, n);
    pthread_mutex_unlock(&c->mu);
    return rc;
}

// chunk_fetch_fn: unit `start` (its length is the cap) of the source.
static int64_t cached_fetch(void *ctx, uint64_t start, uint8_t *buf, size_t cap) {
    cached_src_t *c = ctx;
    int rc = cached_read_direct(c, start, buf, cap);
    return rc != 0 ? rc : (int64_t)cap;
}

static int64_t cached_read(source_t *s, uint64_t off, void *buf, size_t len) {
    cached_src_t *c = s->ctx;
    if (off >= c->size)
        return 0;
    if (len > c->size - off)
        len = (size_t)(c->size - off);
    bool bulk = len >= CACHED_DIRECT;
    uint8_t *out = buf;
    size_t done = 0;
    while (done < len) {
        uint64_t at = off + done, start = 0, ulen = 0;
        int kind = cached_unit(c, at, &start, &ulen);
        size_t n = start + ulen - at < len - done ? (size_t)(start + ulen - at) : len - done;
        if (kind == GS_CHUNK_ZERO) {
            memset(out + done, 0, n);
        } else if (kind == GS_CHUNK_PLAIN && bulk) {
            // A bulk read takes plain bytes straight from the source: the run
            // of plain units from here in one read
            size_t run = n;
            while (done + run < len) {
                uint64_t s2 = 0, l2 = 0;
                if (cached_unit(c, at + run, &s2, &l2) != GS_CHUNK_PLAIN)
                    break;
                run += s2 + l2 - (at + run) < len - done - run ? (size_t)(s2 + l2 - (at + run)) : len - done - run;
            }
            int rc = cached_read_direct(c, at, out + done, run);
            if (rc != 0)
                return done ? (int64_t)done : rc;
            __atomic_fetch_add(&g_direct_bytes, run, __ATOMIC_RELAXED);
            n = run;
        } else {
            int64_t got = chunk_cache_get(chunk_cache_images(), c->key, start, (size_t)ulen, at - start, out + done, n,
                                          cached_fetch, c);
            if (got < 0 || (size_t)got != n) {
                // The unit would not read whole (a bad sector in it, a file
                // cut short): this piece alone, straight from the source,
                // so only what is unreadable fails
                int rc = cached_read_direct(c, at, out + done, n);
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
    return off < c->size ? cached_unit(c, off, start, len) : 0;
}

// A "not yet" from the source passes through a read; so does the wait.
static int cached_poll(source_t *s, int timeout_ms) {
    return source_poll(((cached_src_t *)s->ctx)->src, timeout_ms);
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

uint64_t source_cache_direct_bytes(void) {
    return __atomic_load_n(&g_direct_bytes, __ATOMIC_RELAXED);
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
    ssize_t n;
    do
        n = pread(f->fd, buf, len, (off_t)off);
    while (n < 0 && errno == EINTR);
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
    // The emulator thread and an I/O worker both create sinks, so the
    // counter is atomic and the file is created exclusively (a name some
    // other process left behind is skipped, never shared).
    static atomic_uint counter;
    for (int tries = 0; f->key && f->fd < 0 && tries < 16; tries++) {
        free(f->path);
        f->path =
            str_printf("%s/sink-%ld-%u.bin", image_scratch_dir(), (long)getpid(), atomic_fetch_add(&counter, 1) + 1);
        if (!f->path)
            break;
        f->fd = open(f->path, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (f->fd < 0 && errno != EEXIST)
            break;
    }
    if (f->fd < 0) {
        free(f->path); // not ours: never unlinked
        f->path = NULL;
    }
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
