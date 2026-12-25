// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The byte-source layer: views, decode-through, the chunk cache, the format
// registry.  See Makefile.

#include "chunk_cache.h"
#include "common.h"
#include "format_registry.h"
#include "source.h"
#include "test_assert.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// ---- A counting source -------------------------------------------------------
//
// Byte i is (i * 7 + 3) & 0xFF.  It counts its reads and the bytes they
// covered, remembers the highest offset read from the head and the lowest
// from the tail, and can claim any tier and be slow.

typedef struct {
    uint64_t size;
    source_tier_t tier;
    int reads;
    uint64_t bytes;
    uint64_t max_end; // highest offset + len read
    uint64_t min_off; // lowest offset read at or past size/2
    unsigned delay_us;
    char key[64];
    pthread_mutex_t mu;
} count_t;

static uint8_t pattern(uint64_t i) {
    return (uint8_t)((i * 7 + 3) & 0xFF);
}

static int64_t count_read(source_t *s, uint64_t off, void *buf, size_t len) {
    count_t *c = s->ctx;
    if (c->delay_us)
        usleep(c->delay_us);
    pthread_mutex_lock(&c->mu);
    if (off >= c->size) {
        pthread_mutex_unlock(&c->mu);
        return 0;
    }
    if (len > c->size - off)
        len = (size_t)(c->size - off);
    c->reads++;
    c->bytes += len;
    if (off + len > c->max_end && off < c->size / 2)
        c->max_end = off + len;
    if (off >= c->size / 2 && off < c->min_off)
        c->min_off = off;
    pthread_mutex_unlock(&c->mu);
    for (size_t i = 0; i < len; i++)
        ((uint8_t *)buf)[i] = pattern(off + i);
    return (int64_t)len;
}
static uint64_t count_size(source_t *s) {
    return ((count_t *)s->ctx)->size;
}
static const char *count_key(source_t *s) {
    return ((count_t *)s->ctx)->key;
}
static source_tier_t count_tier(source_t *s) {
    return ((count_t *)s->ctx)->tier;
}
static void count_close(source_t *s) {
    (void)s; // the test owns the count_t
}
static const source_ops_t count_ops = {count_read, count_size, count_key, count_tier, count_close};

static source_t *counting(count_t *c, uint64_t size, source_tier_t tier, const char *key) {
    memset(c, 0, sizeof(*c));
    c->size = size;
    c->tier = tier;
    c->min_off = UINT64_MAX;
    snprintf(c->key, sizeof(c->key), "%s", key);
    pthread_mutex_init(&c->mu, NULL);
    return peel_source_new(&count_ops, c, NULL);
}

// ---- Views -------------------------------------------------------------------

// A view is arithmetic: offsets shift, the length clamps to the parent, a
// read past its end is short, and a view of a view composes.
TEST(test_view_arithmetic_at_boundaries) {
    count_t c;
    source_t *s = counting(&c, 1000, GS_TIER_RANDOM, "count");
    source_t *v = source_view(s, 100, 5000, NULL); // clamped to 900
    ASSERT_EQ_INT(900, (int)source_size(v));
    ASSERT_EQ_INT(GS_TIER_RANDOM, source_tier(v));
    uint8_t b[16];
    ASSERT_EQ_INT(0, source_read_exact(v, 0, b, 4));
    ASSERT_EQ_INT(pattern(100), b[0]);
    ASSERT_EQ_INT(4, (int)source_read(v, 896, b, 16)); // short at the end
    ASSERT_EQ_INT(pattern(996), b[0]);
    ASSERT_EQ_INT(0, (int)source_read(v, 900, b, 1)); // past it
    ASSERT_EQ_INT(-EIO, source_read_exact(v, 898, b, 4));
    source_t *vv = source_view(v, 10, 10, "inner");
    ASSERT_EQ_INT(0, source_read_exact(vv, 9, b, 1));
    ASSERT_EQ_INT(pattern(119), b[0]);
    ASSERT_TRUE(strcmp(source_key(vv), "inner") == 0);
    // Views retain their parents: releasing the first reference keeps them.
    source_release(s);
    source_release(v);
    ASSERT_EQ_INT(0, source_read_exact(vv, 0, b, 1));
    ASSERT_EQ_INT(pattern(110), b[0]);
    source_release(vv);
}

// A padded source: the parent's bytes, then zeros up to the new size with
// the one patch in place; misplaced patches and non-growth are refused.
TEST(test_pad_lengthens_with_a_patch) {
    count_t c;
    source_t *s = counting(&c, 1000, GS_TIER_RANDOM, "count");
    const uint8_t patch[4] = {0xB, 0xD, 0x1, 0x2};
    source_t *p = source_pad(s, 2000, 1500, patch, sizeof(patch));
    ASSERT_TRUE(p != NULL);
    ASSERT_EQ_INT(2000, (int)source_size(p));
    ASSERT_EQ_INT(GS_TIER_RANDOM, source_tier(p));
    ASSERT_TRUE(strcmp(source_key(p), "count#pad2000") == 0);
    uint8_t b[32];
    ASSERT_EQ_INT(0, source_read_exact(p, 990, b, 20)); // across the parent's end
    ASSERT_EQ_INT(pattern(999), b[9]);
    ASSERT_EQ_INT(0, b[10]);
    ASSERT_EQ_INT(0, source_read_exact(p, 1498, b, 8)); // across the patch
    ASSERT_EQ_INT(0, b[1]);
    ASSERT_EQ_INT(0xB, b[2]);
    ASSERT_EQ_INT(0x2, b[5]);
    ASSERT_EQ_INT(0, b[6]);
    ASSERT_EQ_INT(0, (int)source_read(p, 2000, b, 1)); // past the end
    ASSERT_TRUE(source_pad(s, 1000, 0, NULL, 0) == NULL); // no growth
    ASSERT_TRUE(source_pad(s, 2000, 999, patch, sizeof(patch)) == NULL); // over the parent
    ASSERT_TRUE(source_pad(s, 2000, 1998, patch, sizeof(patch)) == NULL); // past the end
    source_release(s);
    ASSERT_EQ_INT(0, source_read_exact(p, 0, b, 1)); // retains its parent
    ASSERT_EQ_INT(pattern(0), b[0]);
    source_release(p);
}

// Keys name what is inside what.
TEST(test_key_containment) {
    ASSERT_TRUE(source_key_within("/a/disk.img@1:2", "/a/disk.img@1:2"));
    ASSERT_TRUE(source_key_within("/a/disk.img@1:2/partition1/x", "/a/disk.img@1:2"));
    ASSERT_TRUE(source_key_within("/a/disk.img@1:2#dc42", "/a/disk.img@1:2"));
    ASSERT_TRUE(!source_key_within("/a/disk.img@1:23", "/a/disk.img@1:2"));
    ASSERT_TRUE(!source_key_within("/a/disk.img", "/a/disk.img@1:2"));
    ASSERT_TRUE(!source_key_within("x", ""));
}

// ---- Decode-through --------------------------------------------------------

// A forward-only source behind decode-through: reading forward drives it
// once; reading backward afterwards touches it not at all; and the bytes are
// the source's.
TEST(test_decode_through_backward_reads_never_redecode) {
    count_t c;
    source_t *s = counting(&c, 5 * GS_DECODE_CHUNK + 123, GS_TIER_STREAM, "stream-src");
    chunk_cache_t *cache = chunk_cache_new(64u << 20, NULL, 0);
    source_t *dt = source_decode_through(s, cache);
    ASSERT_EQ_INT((int)(5 * GS_DECODE_CHUNK + 123), (int)source_size(dt));

    // Straight to the last chunk: every chunk on the way is stored.
    uint8_t b[64];
    ASSERT_EQ_INT(0, source_read_exact(dt, 5 * GS_DECODE_CHUNK + 100, b, 20));
    ASSERT_EQ_INT(pattern(5 * GS_DECODE_CHUNK + 100), b[0]);
    uint64_t bytes_after_forward = c.bytes;
    ASSERT_TRUE(bytes_after_forward >= 5 * GS_DECODE_CHUNK); // one pass

    // Backward, across chunk boundaries: all hits.
    for (uint64_t off = 0; off < 5 * GS_DECODE_CHUNK; off += GS_DECODE_CHUNK / 3) {
        ASSERT_EQ_INT(0, source_read_exact(dt, off, b, sizeof(b)));
        for (size_t i = 0; i < sizeof(b); i++)
            ASSERT_EQ_INT(pattern(off + i), b[i]);
    }
    ASSERT_EQ_INT((int)bytes_after_forward, (int)c.bytes);
    source_release(dt);
    source_release(s);
    chunk_cache_free(cache);
}

// ---- The chunk cache -------------------------------------------------------

typedef struct {
    chunk_cache_t *cache;
    int fetches; // incremented by the fetch
    pthread_mutex_t mu;
    uint8_t got[16];
    int64_t rc;
} race_t;

static int64_t slow_fetch(void *ctx, uint64_t idx, uint8_t *buf, size_t cap) {
    race_t *r = ctx;
    pthread_mutex_lock(&r->mu);
    r->fetches++;
    pthread_mutex_unlock(&r->mu);
    usleep(50 * 1000); // long enough for every reader to arrive
    size_t n = cap < 1024 ? cap : 1024;
    memset(buf, (int)(0x40 + idx), n);
    return (int64_t)n;
}

typedef struct {
    race_t *r;
    uint8_t out[16];
    int64_t rc;
} reader_t;

static void *reader(void *arg) {
    reader_t *rd = arg;
    rd->rc = chunk_cache_get(rd->r->cache, "k", 3, 1024, 8, rd->out, sizeof(rd->out), slow_fetch, rd->r);
    return NULL;
}

// Eight readers of one absent chunk share one fetch; each gets the bytes.
TEST(test_chunk_cache_coalesces_concurrent_readers) {
    race_t r = {.cache = chunk_cache_new(1u << 20, NULL, 0)};
    pthread_mutex_init(&r.mu, NULL);
    pthread_t t[8];
    reader_t rd[8];
    for (int i = 0; i < 8; i++) {
        rd[i] = (reader_t){.r = &r};
        ASSERT_EQ_INT(0, pthread_create(&t[i], NULL, reader, &rd[i]));
    }
    for (int i = 0; i < 8; i++)
        pthread_join(t[i], NULL);
    ASSERT_EQ_INT(1, r.fetches);
    for (int i = 0; i < 8; i++) {
        ASSERT_EQ_INT(16, (int)rd[i].rc);
        ASSERT_EQ_INT(0x43, rd[i].out[0]);
    }
    chunk_cache_stats_t st;
    chunk_cache_stats(r.cache, &st);
    ASSERT_EQ_INT(1, (int)st.fetches);
    ASSERT_EQ_INT(7, (int)(st.coalesced + st.hits));
    chunk_cache_free(r.cache);
}

// A key dropped while one of its chunks is being fetched does not get that
// fetch's (possibly stale) bytes cached: the fetcher still gets them, the
// next read fetches again.
TEST(test_chunk_cache_drop_key_dooms_an_inflight_fetch) {
    race_t r = {.cache = chunk_cache_new(1u << 20, NULL, 0)};
    pthread_mutex_init(&r.mu, NULL);
    pthread_t t;
    reader_t rd = {.r = &r};
    ASSERT_EQ_INT(0, pthread_create(&t, NULL, reader, &rd));
    for (int i = 0; i < 1000; i++) { // until the fetch has started
        pthread_mutex_lock(&r.mu);
        int f = r.fetches;
        pthread_mutex_unlock(&r.mu);
        if (f)
            break;
        usleep(1000);
    }
    chunk_cache_drop_key(r.cache, "k");
    pthread_join(t, NULL);
    ASSERT_EQ_INT(16, (int)rd.rc);
    ASSERT_EQ_INT(0x43, rd.out[0]);
    uint8_t out[16];
    ASSERT_EQ_INT(16, (int)chunk_cache_get(r.cache, "k", 3, 1024, 8, out, sizeof(out), slow_fetch, &r));
    ASSERT_EQ_INT(2, r.fetches);
    chunk_cache_free(r.cache);
}

static int64_t fill_fetch(void *ctx, uint64_t idx, uint8_t *buf, size_t cap) {
    int *calls = ctx;
    (*calls)++;
    memset(buf, (int)idx, cap);
    return (int64_t)cap;
}

// Past its budget the cache evicts; with a spill directory an evicted chunk
// comes back from the spill file, without fetching again.
TEST(test_chunk_cache_spills_evicted_chunks) {
    char dir[] = "/tmp/gs_chunk_spill_XXXXXX";
    ASSERT_TRUE(mkdtemp(dir) != NULL);
    chunk_cache_t *c = chunk_cache_new(4096, dir, 0); // room for two 2 KiB chunks
    int calls = 0;
    uint8_t b[4];
    for (uint64_t i = 0; i < 6; i++)
        ASSERT_EQ_INT(4, (int)chunk_cache_get(c, "spilly", i, 2048, 0, b, 4, fill_fetch, &calls));
    ASSERT_EQ_INT(6, calls);
    chunk_cache_stats_t st;
    chunk_cache_stats(c, &st);
    ASSERT_TRUE(st.evictions >= 4);
    ASSERT_TRUE(st.mem_bytes <= 4096);
    // Chunk 0 was evicted; it is read back from spill, not fetched.
    ASSERT_EQ_INT(4, (int)chunk_cache_get(c, "spilly", 0, 2048, 100, b, 4, fill_fetch, &calls));
    ASSERT_EQ_INT(0, b[0]);
    ASSERT_EQ_INT(6, calls);
    chunk_cache_stats(c, &st);
    ASSERT_TRUE(st.spill_hits >= 1);
    // Without spill, an evicted chunk is fetched again.
    chunk_cache_t *ns = chunk_cache_new(4096, NULL, 0);
    calls = 0;
    for (uint64_t i = 0; i < 6; i++)
        chunk_cache_get(ns, "k", i, 2048, 0, b, 4, fill_fetch, &calls);
    chunk_cache_get(ns, "k", 0, 2048, 0, b, 4, fill_fetch, &calls);
    ASSERT_EQ_INT(7, calls);
    chunk_cache_free(ns);
    chunk_cache_drop_key(c, "spilly");
    chunk_cache_free(c);
    rmdir(dir);
}

// ---- The format registry ------------------------------------------------------

// Detection reads a bounded probe: no more than the budget from the head
// and from the tail, however large the source.
TEST(test_detection_reads_within_the_budget) {
    count_t c;
    source_t *s = counting(&c, 50u << 20, GS_TIER_RANDOM, "big");
    format_probe_t p;
    ASSERT_EQ_INT(0, format_probe_init(&p, s, NULL));
    ASSERT_TRUE(format_detect(&p, GS_FMT_WRAPPER) == NULL);
    format_probe_free(&p);
    ASSERT_TRUE(c.max_end <= PEEL_DETECT_BUDGET);
    ASSERT_TRUE(c.min_off >= (50u << 20) - PEEL_DETECT_BUDGET);
    ASSERT_TRUE(c.bytes <= 2 * PEEL_DETECT_BUDGET);
    format_unwrapped_t u;
    ASSERT_EQ_INT(0, format_unwrap(s, NULL, &u));
    ASSERT_TRUE(u.chain[0] == '\0');
    ASSERT_TRUE(u.data == s);
    format_unwrapped_free(&u);
    source_release(s);
}

// A DiskCopy 4.2 file unwraps to a view of its data section; a gzip around
// it unwraps first.
TEST(test_unwrap_diskcopy_inside_gzip) {
    // An 84-byte DiskCopy 4.2 header + a 400K disk's data + no tags.
    enum { DATA = 409600 };
    static uint8_t dc[0x54 + DATA];
    memset(dc, 0, sizeof(dc));
    dc[0] = 4;
    memcpy(dc + 1, "Test", 4);
    dc[0x40] = 0;
    dc[0x41] = 0;
    WR_BE32(dc + 0x40, DATA);
    dc[0x52] = 0x01;
    dc[0x53] = 0x00; // magic 0x0100
    for (int i = 0; i < DATA; i++)
        dc[0x54 + i] = (uint8_t)i;
    source_t *s = source_memory(dc, sizeof(dc), false, "dc42");
    format_unwrapped_t u;
    ASSERT_EQ_INT(0, format_unwrap(s, NULL, &u));
    ASSERT_TRUE(strcmp(u.chain, "dc42") == 0);
    ASSERT_EQ_INT(DATA, (int)source_size(u.data));
    ASSERT_TRUE(u.dc42 != NULL);
    uint8_t b[4];
    ASSERT_EQ_INT(0, source_read_exact(u.data, 1020, b, 4));
    ASSERT_EQ_INT(1020 & 0xFF, b[0]);
    format_unwrapped_free(&u);

    // The same bytes gzipped (stored deflate blocks, so the test needs no
    // compressor): 10-byte header, then stored blocks of at most 65,535
    // bytes, the last BFINAL, then CRC/size.
    size_t n = sizeof(dc);
    size_t nblk = (n + 65534) / 65535;
    uint8_t *gz = malloc(10 + 5 * nblk + n + 8);
    const uint8_t hdr[10] = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 3};
    memcpy(gz, hdr, 10);
    size_t at = 10;
    for (size_t off = 0; off < n; off += 65535) {
        size_t k = n - off < 65535 ? n - off : 65535;
        gz[at] = off + k == n ? 1 : 0; // BFINAL on the last, stored
        gz[at + 1] = (uint8_t)k;
        gz[at + 2] = (uint8_t)(k >> 8);
        gz[at + 3] = (uint8_t)~k;
        gz[at + 4] = (uint8_t)(~k >> 8);
        memcpy(gz + at + 5, dc + off, k);
        at += 5 + k;
    }
    // CRC-32 of dc.
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= dc[i];
        for (int k = 0; k < 8; k++)
            crc = (crc & 1) ? 0xEDB88320u ^ (crc >> 1) : crc >> 1;
    }
    crc = ~crc;
    uint8_t *t = gz + at;
    for (int k = 0; k < 4; k++) {
        t[k] = (uint8_t)(crc >> (8 * k));
        t[4 + k] = (uint8_t)(n >> (8 * k));
    }
    source_t *g = source_memory(gz, at + 8, true, "/x/disk.dc42.gz");
    ASSERT_EQ_INT(0, format_unwrap(g, NULL, &u));
    ASSERT_TRUE(strcmp(u.chain, "gz+dc42") == 0);
    ASSERT_EQ_INT(DATA, (int)source_size(u.data));
    ASSERT_EQ_INT(0, source_read_exact(u.data, 0, b, 4));
    ASSERT_EQ_INT(0, b[0]);
    ASSERT_EQ_INT(3, b[3]);
    format_unwrapped_free(&u);
    source_release(g);
    source_release(s);
}

// The budgets can change at run time (files.cache): a smaller memory budget
// evicts at once, and a spill area over its new budget is emptied -- the
// chunks are fetched again, correctly, when next read.
// A DiskCopy 4.2 file of `blocks` 512-byte blocks and `tag_bytes` of tag
// per block (`tag_extra` more in the tag section), each data block filled
// with its index and each tag with 0x80 | its index.  Caller frees.
static uint8_t *make_dc42(uint32_t blocks, uint32_t tag_bytes, uint32_t tag_extra, size_t *len) {
    uint32_t ds = blocks * 512, ts = blocks * tag_bytes + tag_extra;
    *len = 0x54 + (size_t)ds + ts;
    uint8_t *f = calloc(1, *len);
    f[0] = 4;
    memcpy(f + 1, "Test", 4);
    for (int i = 0; i < 4; i++) {
        f[0x40 + i] = (uint8_t)(ds >> (24 - 8 * i));
        f[0x44 + i] = (uint8_t)(ts >> (24 - 8 * i));
    }
    f[0x52] = 0x01; // magic 0x0100
    for (uint32_t b = 0; b < blocks; b++) {
        memset(f + 0x54 + (size_t)b * 512, (int)(b & 0x7F), 512);
        if (tag_bytes)
            memset(f + 0x54 + ds + (size_t)b * tag_bytes, (int)(0x80 | (b & 0x7F)), tag_bytes);
    }
    return f;
}

// The wrapper's chain name for a DiskCopy 4.2 file built by make_dc42.
static void unwrap_chain(uint32_t blocks, uint32_t tag_bytes, uint32_t tag_extra, char *chain, size_t cap) {
    size_t len = 0;
    uint8_t *f = make_dc42(blocks, tag_bytes, tag_extra, &len);
    source_t *s = source_memory(f, len, true, "/x/disk.dc42");
    format_unwrapped_t u;
    ASSERT_EQ_INT(0, format_unwrap(s, NULL, &u));
    snprintf(chain, cap, "%s", u.chain);
    format_unwrapped_free(&u);
    source_release(s);
}

// ProFile block -> logical (file) block: the inverse of the Lisa OS
// driver's 5:1 interleave, within each group of 16.
TEST(test_lisaem_profile_interleave) {
    static const uint32_t want[16] = {0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3};
    for (uint32_t k = 0; k < 16; k++) {
        ASSERT_EQ_INT((int)want[k], (int)lisaem_logical_block(k));
        ASSERT_EQ_INT((int)(16 * 3 + want[k]), (int)lisaem_logical_block(16 * 3 + k));
        // The OS puts logical block n at ProFile block 5n (mod 16).
        ASSERT_EQ_INT((int)k, (int)lisaem_logical_block((5 * k) % 16));
    }
}

// A LisaEm ProFile image (DiskCopy 4.2 with 20-byte tags) unwraps to 532-byte
// blocks, tag first, in ProFile order -- read across block boundaries too.
TEST(test_lisaem_profile_unwraps_to_profile_blocks) {
    const uint32_t blocks = 32;
    size_t len = 0;
    uint8_t *f = make_dc42(blocks, 20, 0, &len);
    source_t *s = source_memory(f, len, true, "/x/lisaem-profile.dc42");
    format_unwrapped_t u;
    ASSERT_EQ_INT(0, format_unwrap(s, NULL, &u));
    ASSERT_TRUE(strcmp(u.chain, "lisaem") == 0);
    ASSERT_TRUE(u.dc42 == NULL); // the tags are in the blocks, not a side table
    ASSERT_EQ_INT((int)(blocks * 532), (int)source_size(u.data));
    ASSERT_TRUE(strstr(source_key(u.data), "#lisaem") != NULL);
    uint8_t blk[532];
    for (uint32_t k = 0; k < blocks; k++) {
        ASSERT_EQ_INT(0, source_read_exact(u.data, (uint64_t)k * 532, blk, sizeof(blk)));
        uint32_t logical = lisaem_logical_block(k);
        for (int i = 0; i < 20; i++)
            ASSERT_EQ_INT((int)(0x80 | logical), blk[i]);
        for (int i = 20; i < 532; i++)
            ASSERT_EQ_INT((int)logical, blk[i]);
    }
    // A read straddling blocks 1 and 2: the end of block 1's data, then
    // block 2's tag and the start of its data.
    uint8_t x[40];
    ASSERT_EQ_INT(0, source_read_exact(u.data, 2 * 532 - 10, x, sizeof(x)));
    for (int i = 0; i < 10; i++)
        ASSERT_EQ_INT((int)lisaem_logical_block(1), x[i]);
    for (int i = 10; i < 30; i++)
        ASSERT_EQ_INT((int)(0x80 | lisaem_logical_block(2)), x[i]);
    for (int i = 30; i < 40; i++)
        ASSERT_EQ_INT((int)lisaem_logical_block(2), x[i]);
    uint8_t past[4];
    ASSERT_EQ_INT(0, (int)source_read(u.data, (uint64_t)blocks * 532, past, sizeof(past)));
    format_unwrapped_free(&u);
    source_release(s);
}

// A source that passes reads through to its parent and counts them.
static int g_passthru_reads;
static int64_t passthru_read(source_t *s, uint64_t off, void *buf, size_t len) {
    g_passthru_reads++;
    return source_read(s->ctx, off, buf, len);
}
static uint64_t passthru_size(source_t *s) {
    return source_size(s->ctx);
}
static const char *passthru_key(source_t *s) {
    return source_key(s->ctx);
}
static source_tier_t passthru_tier(source_t *s) {
    return source_tier(s->ctx);
}
static void passthru_close(source_t *s) {
    (void)s; // the parent reference is the source's own
}
static const source_ops_t passthru_ops = {passthru_read, passthru_size, passthru_key, passthru_tier, passthru_close};

// A large read of a LisaEm ProFile image returns what block-by-block reads
// return, at any offset, and reads the file a group at a time -- two reads
// per 16 blocks, not two per block.
TEST(test_lisaem_profile_large_reads) {
    const uint32_t blocks = 64;
    size_t len = 0;
    uint8_t *f = make_dc42(blocks, 20, 0, &len);
    source_t *mem = source_memory(f, len, true, "/x/lisaem-profile.dc42");
    source_t *file = peel_source_new(&passthru_ops, mem, mem);
    format_unwrapped_t u;
    ASSERT_EQ_INT(0, format_unwrap(file, NULL, &u));
    ASSERT_TRUE(strcmp(u.chain, "lisaem") == 0);
    size_t size = (size_t)blocks * 532;
    uint8_t *want = malloc(size), *got = malloc(size);
    for (uint32_t k = 0; k < blocks; k++)
        ASSERT_EQ_INT(0, source_read_exact(u.data, (uint64_t)k * 532, want + (size_t)k * 532, 532));
    g_passthru_reads = 0;
    ASSERT_EQ_INT(0, source_read_exact(u.data, 0, got, size));
    ASSERT_TRUE(memcmp(want, got, size) == 0);
    ASSERT_TRUE(g_passthru_reads <= (int)(2 * blocks / 16));
    // Unaligned windows that start and end inside groups and blocks.
    static const size_t offs[] = {1, 19, 20, 531, 532 * 15 + 7, 532 * 16 - 1, 532 * 33 + 100};
    for (size_t i = 0; i < sizeof(offs) / sizeof(offs[0]); i++) {
        size_t n = size - offs[i] < 532 * 20 ? size - offs[i] : 532 * 20;
        memset(got, 0, size);
        ASSERT_EQ_INT(0, source_read_exact(u.data, offs[i], got, n));
        ASSERT_TRUE(memcmp(want + offs[i], got, n) == 0);
    }
    free(want);
    free(got);
    format_unwrapped_free(&u);
    source_release(file);
    source_release(mem);
}

// Only exactly 20 tag bytes per block, in whole interleave groups, is a
// LisaEm ProFile image; no near miss is.  (A near miss is not a DiskCopy 4.2
// image either: its geometry is neither a floppy's nor a ProFile's.)
TEST(test_lisaem_profile_detection_is_exact) {
    char chain[96];
    unwrap_chain(32, 20, 0, chain, sizeof(chain));
    ASSERT_TRUE(strcmp(chain, "lisaem") == 0);
    unwrap_chain(16, 12, 0, chain, sizeof(chain)); // Lisa/Mac floppy tags
    ASSERT_TRUE(strcmp(chain, "lisaem") != 0);
    unwrap_chain(32, 0, 0, chain, sizeof(chain)); // no tags
    ASSERT_TRUE(strcmp(chain, "lisaem") != 0);
    unwrap_chain(24, 20, 0, chain, sizeof(chain)); // not whole groups of 16
    ASSERT_TRUE(strcmp(chain, "lisaem") != 0);
    unwrap_chain(32, 20, 1, chain, sizeof(chain)); // tag section not 20/block
    ASSERT_TRUE(strcmp(chain, "lisaem") != 0);
    unwrap_chain(32, 24, 0, chain, sizeof(chain));
    ASSERT_TRUE(strcmp(chain, "lisaem") != 0);
}

TEST(test_chunk_cache_budgets_change_at_run_time) {
    char dir[] = "/tmp/gs_chunk_budget_XXXXXX";
    ASSERT_TRUE(mkdtemp(dir) != NULL);
    chunk_cache_t *c = chunk_cache_new(16384, dir, 0);
    int calls = 0;
    uint8_t b[4];
    for (uint64_t i = 0; i < 8; i++)
        ASSERT_EQ_INT(4, (int)chunk_cache_get(c, "bud", i, 2048, 0, b, 4, fill_fetch, &calls));
    chunk_cache_stats_t st;
    chunk_cache_stats(c, &st);
    ASSERT_TRUE(st.mem_bytes == 8 * 2048 && st.spill_bytes == 0);
    size_t mem;
    uint64_t spill;
    chunk_cache_set_budgets(c, 4096, 0);
    chunk_cache_budgets(c, &mem, &spill);
    ASSERT_TRUE(mem == 4096 && spill == 0);
    chunk_cache_stats(c, &st);
    ASSERT_TRUE(st.mem_bytes <= 4096);
    ASSERT_TRUE(st.spill_bytes >= 4 * 2048); // evicted to spill
    chunk_cache_set_budgets(c, 4096, 2048); // the spill area is over: emptied
    chunk_cache_stats(c, &st);
    ASSERT_EQ_INT(0, (int)st.spill_bytes);
    int before = calls;
    ASSERT_EQ_INT(4, (int)chunk_cache_get(c, "bud", 0, 2048, 8, b, 4, fill_fetch, &calls));
    ASSERT_EQ_INT(before + 1, calls); // fetched again
    ASSERT_EQ_INT(0, b[0]);
    chunk_cache_free(c);
    rmdir(dir);
}

// With a chunk-count floor, a budget that would hold only a few large chunks
// is raised to hold min_chunks of them (up to the cap), so a working set of
// large chunks is not re-fetched (#377); small chunks keep the plain budget.
TEST(test_chunk_cache_min_chunks_floor) {
    chunk_cache_t *c = chunk_cache_new(4096, NULL, 0); // two 2 KiB chunks by budget alone
    chunk_cache_set_min_chunks(c, 4, 0);
    ASSERT_EQ_INT(4, (int)chunk_cache_min_chunks(c));
    int calls = 0;
    uint8_t b[4];
    for (uint64_t i = 0; i < 4; i++)
        ASSERT_EQ_INT(4, (int)chunk_cache_get(c, "big", i, 2048, 0, b, 4, fill_fetch, &calls));
    ASSERT_TRUE(chunk_cache_effective_budget(c) == 4 * 2048);
    for (uint64_t i = 0; i < 4; i++)
        chunk_cache_get(c, "big", i, 2048, 0, b, 4, fill_fetch, &calls);
    ASSERT_EQ_INT(4, calls); // all four held: none fetched again
    chunk_cache_stats_t st;
    chunk_cache_stats(c, &st);
    ASSERT_EQ_INT(0, (int)st.evictions);
    // A cap bounds the floor: back to three chunks' room, so one is evicted.
    chunk_cache_set_min_chunks(c, 4, 3 * 2048);
    ASSERT_TRUE(chunk_cache_effective_budget(c) == 3 * 2048);
    chunk_cache_stats(c, &st);
    ASSERT_TRUE(st.mem_bytes <= 3 * 2048);
    // Floor off: the plain budget again.
    chunk_cache_set_min_chunks(c, 0, 0);
    ASSERT_TRUE(chunk_cache_effective_budget(c) == 4096);
    chunk_cache_stats(c, &st);
    ASSERT_TRUE(st.mem_bytes <= 4096);
    chunk_cache_free(c);
}

// Keys made at different times name the same bytes when they are equal --
// or, ignoring host time stamps (the browser's OPFS gives files their load
// time), when only those differ.  A path or a size that differs never
// matches, nor does a member of another archive.
TEST(test_key_same_ignores_only_host_times) {
    const char *a = "/opfs/fd/sys.dsk@819200:1790881846";
    const char *b = "/opfs/fd/sys.dsk@819200:1790881849";
    ASSERT_TRUE(source_key_same(a, a, false));
    ASSERT_TRUE(!source_key_same(a, b, false));
    ASSERT_TRUE(source_key_same(a, b, true));
    ASSERT_TRUE(!source_key_same(a, "/opfs/fd/sys.dsk@819201:1790881846", true)); // size
    ASSERT_TRUE(!source_key_same(a, "/opfs/fd/sys2.dsk@819200:1790881846", true)); // path
    // Nested: the host segment inside a member key, and a wrapper layer.
    ASSERT_TRUE(source_key_same("/x/a.zip@100:5/disk.img#dc42", "/x/a.zip@100:9/disk.img#dc42", true));
    ASSERT_TRUE(!source_key_same("/x/a.zip@100:5/disk.img#dc42", "/x/a.zip@100:9/disk.img#dc42", false));
    ASSERT_TRUE(!source_key_same("/x/a.zip@100:5/disk.img", "/x/a.zip@100:5/other.img", true));
    // A ':' that is no time stamp is compared as it stands.
    ASSERT_TRUE(!source_key_same("/x/a:1/b@1:2", "/x/a:9/b@1:2", true));
    ASSERT_TRUE(!source_key_same(NULL, a, true));
}

// ---- "Not yet" -------------------------------------------------------------

// A source whose bytes arrive later, as a remote one's do: a read says
// GS_EAGAIN while `not_yet` is positive, and each poll brings it one closer.
typedef struct {
    int not_yet; // reads still to refuse
    int polls;
    int reads;
} late_t;

static int64_t late_read(source_t *s, uint64_t off, void *buf, size_t len) {
    late_t *l = s->ctx;
    l->reads++;
    if (l->not_yet > 0)
        return GS_EAGAIN;
    if (off >= 4096)
        return 0;
    if (len > 4096 - off)
        len = (size_t)(4096 - off);
    for (size_t i = 0; i < len; i++)
        ((uint8_t *)buf)[i] = pattern(off + i);
    return (int64_t)len;
}
static uint64_t late_size(source_t *s) {
    (void)s;
    return 4096;
}
static const char *late_key(source_t *s) {
    (void)s;
    return "late";
}
static source_tier_t late_tier(source_t *s) {
    (void)s;
    return GS_TIER_RANDOM;
}
static void late_close(source_t *s) {
    (void)s;
}
static int late_poll(source_t *s, int timeout_ms) {
    late_t *l = s->ctx;
    (void)timeout_ms;
    l->polls++;
    l->not_yet--;
    return 0;
}
static const source_ops_t late_ops = {late_read, late_size, late_key, late_tier, late_close, late_poll};

// GS_EAGAIN is waited out: a raw read reports it; read_exact polls and reads
// again until the bytes are there; a view (and a locked wrapper) polls the
// source it reads.
TEST(test_not_yet_is_waited_out_with_poll) {
    late_t l = {.not_yet = 3};
    source_t *s = peel_source_new(&late_ops, &l, NULL);
    uint8_t b[16];
    ASSERT_EQ_INT(GS_EAGAIN, (int)source_read(s, 0, b, sizeof(b)));
    ASSERT_EQ_INT(0, source_poll(s, 0)); // one step: two refusals left
    ASSERT_EQ_INT(1, l.polls);

    source_t *v = source_view(s, 100, 1000, NULL);
    source_t *lk = source_locked(v);
    ASSERT_EQ_INT(0, source_read_exact(lk, 10, b, sizeof(b)));
    for (int i = 0; i < 16; i++)
        ASSERT_EQ_INT(pattern(110 + (uint64_t)i), b[i]);
    ASSERT_EQ_INT(3, l.polls); // two more polls, through the lock and the view
    ASSERT_EQ_INT(0, l.not_yet);

    // A source that never makes progress is given up on, not spun on forever.
    l.not_yet = 1 << 30;
    ASSERT_EQ_INT(GS_EAGAIN, source_read_exact(lk, 0, b, sizeof(b)));
    source_release(lk);
    source_release(v);
    source_release(s);
}

// ---- Host files --------------------------------------------------------------

// A path that is not a regular file is refused without blocking: a FIFO
// with no writer would hang a plain open() before the type check could see
// it.  The alarm turns a hang into a failed run instead of a stuck suite.
TEST(test_host_path_refuses_a_fifo_without_blocking) {
    char dir[] = "/tmp/gs_host_fifo_XXXXXX";
    ASSERT_TRUE(mkdtemp(dir) != NULL);
    char path[64];
    snprintf(path, sizeof(path), "%s/f", dir);
    if (mkfifo(path, 0600) != 0) {
        printf("  (skipped: no FIFO can be made here)\n");
        rmdir(dir);
        return;
    }
    alarm(5); // SIGALRM's default action ends the run if open() blocks
    int err = 0;
    source_t *s = source_open_host_path(path, GS_FORK_DATA, &err);
    alarm(0);
    ASSERT_TRUE(s == NULL);
    ASSERT_EQ_INT(-EINVAL, err);
    // A directory is refused as one.
    s = source_open_host_path(dir, GS_FORK_DATA, &err);
    ASSERT_TRUE(s == NULL);
    ASSERT_EQ_INT(-EISDIR, err);
    unlink(path);
    rmdir(dir);
}

// DiskCopy 4.2 identification: the magic, a name length that fits, a
// floppy or ProFile geometry, a tag size of none or one per block.
TEST(test_dc42_header_rules) {
    uint8_t h[84] = {0};
    uint32_t ds = 0, ts = 0;
#define DC42(dsz, tsz, nl)                                                                                             \
    do {                                                                                                               \
        memset(h, 0, sizeof h);                                                                                        \
        h[0] = (nl);                                                                                                   \
        WR_BE32(h + 0x40, (dsz));                                                                                      \
        WR_BE32(h + 0x44, (tsz));                                                                                      \
        h[0x52] = 0x01;                                                                                                \
    } while (0)
    DC42(819200, 1600 * 12, 10);
    ASSERT_TRUE(dc42_parse_header(h, sizeof h, 84 + 819200 + 1600 * 12, &ds, &ts));
    ASSERT_TRUE(ds == 819200 && ts == 19200);
    ASSERT_TRUE(dc42_parse_header(h, sizeof h, 84 + 819200 + 1600 * 12 + 100, &ds, &ts)); // padded: accepted
    ASSERT_TRUE(!dc42_parse_header(h, sizeof h, 84 + 819200, &ds, &ts)); // short
    DC42(819200, 0, 64);
    ASSERT_TRUE(!dc42_parse_header(h, sizeof h, 84 + 819200, &ds, &ts)); // name too long
    DC42(512 * 100, 0, 1);
    ASSERT_TRUE(!dc42_parse_header(h, sizeof h, 84 + 51200, &ds, &ts)); // no floppy size
    DC42(1474560, 7, 1);
    ASSERT_TRUE(!dc42_parse_header(h, sizeof h, 84 + 1474560 + 7, &ds, &ts)); // odd tag size
    DC42(9728 * 512, 9728 * 20, 1); // a ProFile image: 9,728 blocks, 20-byte tags
    ASSERT_TRUE(dc42_parse_header(h, sizeof h, 84 + 9728 * 532, &ds, &ts));
    DC42(9728 * 512, 0, 1);
    ASSERT_TRUE(!dc42_parse_header(h, sizeof h, 84 + 9728 * 512, &ds, &ts)); // ProFile size, no tags
#undef DC42
}

int main(void) {
    RUN(test_view_arithmetic_at_boundaries);
    RUN(test_pad_lengthens_with_a_patch);
    RUN(test_key_containment);
    RUN(test_decode_through_backward_reads_never_redecode);
    RUN(test_dc42_header_rules);
    RUN(test_chunk_cache_coalesces_concurrent_readers);
    RUN(test_chunk_cache_drop_key_dooms_an_inflight_fetch);
    RUN(test_chunk_cache_spills_evicted_chunks);
    RUN(test_detection_reads_within_the_budget);
    RUN(test_unwrap_diskcopy_inside_gzip);
    RUN(test_lisaem_profile_interleave);
    RUN(test_lisaem_profile_unwraps_to_profile_blocks);
    RUN(test_lisaem_profile_large_reads);
    RUN(test_lisaem_profile_detection_is_exact);
    RUN(test_not_yet_is_waited_out_with_poll);
    RUN(test_chunk_cache_budgets_change_at_run_time);
    RUN(test_chunk_cache_min_chunks_floor);
    RUN(test_key_same_ignores_only_host_times);
    RUN(test_host_path_refuses_a_fifo_without_blocking);
    fprintf(stderr, "All source tests passed\n");
    return 0;
}
