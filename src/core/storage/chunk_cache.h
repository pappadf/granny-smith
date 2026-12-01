// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// chunk_cache.h
// A bounded in-memory LRU of decoded chunks keyed by (source key, chunk
// index), with request coalescing and optional spill to a directory.
//
// Whatever is expensive to produce -- an NDIF or UDIF chunk decoded from
// ADC or zlib, a stretch of a forward-only decode -- is kept here keyed by
// the identity of the source it came from, so a second read is a copy.
// Chunks are variable-sized (a UDIF chunk is what its table says); the
// budget is in bytes.
//
// Coalescing: when several threads ask for the same absent chunk at once
// (the emulator reading a disk while the I/O worker exports it), one of
// them fetches and the others wait for that fetch rather than repeating it.
//
// Speculation: a chunk fetched ahead of need (disk_io.h's read-ahead) is
// held as speculative until a read uses it.  Speculative chunks have a
// share of the memory budget of their own (a quarter) and only ever evict
// each other, so a prediction can never push out a chunk a read has used.
//
// Spill: with a spill directory, a chunk evicted from memory is appended to
// a per-key spill file instead of being dropped, so a forward-only decode
// never has to restart to get it back.  The spill budget bounds the files;
// past it, eviction drops.

#ifndef GS_CHUNK_CACHE_H
#define GS_CHUNK_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct chunk_cache chunk_cache_t;

// Fill `buf` (`cap` bytes) with chunk `idx` of the source the caller keys.
// Returns the chunk's length (<= cap), or a negative errno.
typedef int64_t (*chunk_fetch_fn)(void *ctx, uint64_t idx, uint8_t *buf, size_t cap);

// A cache holding at most `mem_budget` bytes in memory.  `spill_dir` may be
// NULL (no spill); `spill_budget` 0 means unbounded.
chunk_cache_t *chunk_cache_new(size_t mem_budget, const char *spill_dir, uint64_t spill_budget);
void chunk_cache_free(chunk_cache_t *c);

// The process-wide cache the storage adapters share.  Memory budget
// GS_CHUNK_CACHE_MB (default 64 MiB); spill under image_scratch_dir()/chunks
// with budget GS_CHUNK_SPILL_MB (default 512 MiB on WASM, unbounded
// natively).
chunk_cache_t *chunk_cache_default(void);

// The image cache's store (source_cached, source.h): every disk image's
// bytes -- raw, or decoded from UDIF, NDIF or QCOW2 -- in memory only, never
// spilled.  A compressed image is the persistent form, and spilling its
// decoded chunks would rebuild the expanded image on disk -- in the
// browser, in the origin's quota -- which is what storing it compressed
// avoids.  Budget GS_IMAGE_CACHE_MB (default 128 MiB), sized for 64 KiB
// chunks: it is raised to hold as many chunks of the largest size held (up
// to 256 MiB), since an image written with 1 MiB chunks would otherwise fit
// only that many of them and thrash (#377).
chunk_cache_t *chunk_cache_images(void);

// Set the image cache's budget and the chunk-count floor that goes with it.
void chunk_cache_images_set_budget(chunk_cache_t *c, size_t mem_budget);

// Raise the memory budget, while it is lower, to hold `min_chunks` chunks of
// the largest length the cache has held, but never past `floor_cap` bytes
// (0: no cap).  `min_chunks` 0 turns the floor off.
void chunk_cache_set_min_chunks(chunk_cache_t *c, unsigned min_chunks, size_t floor_cap);
unsigned chunk_cache_min_chunks(chunk_cache_t *c);

// The memory budget in force: the configured one or the min_chunks floor.
size_t chunk_cache_effective_budget(chunk_cache_t *c);

// Change the budgets (`spill_budget` 0: unbounded).  Memory over the new
// budget is evicted at once (to the spill area, as eviction always goes);
// a spill area over its new budget is emptied -- spilled chunks are only
// ever a faster way to refetch.
void chunk_cache_set_budgets(chunk_cache_t *c, size_t mem_budget, uint64_t spill_budget);
void chunk_cache_budgets(chunk_cache_t *c, size_t *mem_budget, uint64_t *spill_budget);

// Copy `n` bytes at `in_off` within chunk (key, idx) into `out`, fetching
// the chunk (into a buffer of `chunk_cap` bytes) through `fetch` if it is in
// neither memory nor spill.  Returns the bytes copied -- fewer than `n` only
// at the chunk's end, 0 past it -- or a negative errno (the fetch's).
// Thread-safe; concurrent requests for one chunk share a single fetch.
int64_t chunk_cache_get(chunk_cache_t *c, const char *key, uint64_t idx, size_t chunk_cap, uint64_t in_off, void *out,
                        size_t n, chunk_fetch_fn fetch, void *ctx);

// chunk_cache_get with flags, saying how the chunk was had: CC_HIT (held),
// CC_FETCHED (this call fetched it) or CC_WAITED (another thread was
// fetching it -- a read-ahead in flight -- and this call waited for that).
// CC_SPECULATIVE reads for a read-ahead: a held chunk is not marked used,
// and a fetched one is kept as speculative (or not at all when the
// speculative share is full).
enum { CC_HIT = 0, CC_FETCHED = 1, CC_WAITED = 2 };
#define CC_SPECULATIVE 1u
int64_t chunk_cache_get_ex(chunk_cache_t *c, const char *key, uint64_t idx, size_t chunk_cap, uint64_t in_off,
                           void *out, size_t n, chunk_fetch_fn fetch, void *ctx, unsigned flags, int *how);

// Read-ahead, in three steps so one host read can fill several chunks:
// reserve the chunks (each a placeholder a concurrent chunk_cache_get waits
// on rather than fetching again), read, then fill each one -- or cancel it
// when the read failed, which lets its waiters fetch for themselves.
// chunk_cache_reserve is false when the chunk is held or being fetched
// already (nothing to do).  A filled chunk is speculative (see above) until
// a read uses it; one that does not fit in the speculative share is
// dropped.  The buffer stays the caller's.
bool chunk_cache_reserve(chunk_cache_t *c, const char *key, uint64_t idx);
void chunk_cache_fill(chunk_cache_t *c, const char *key, uint64_t idx, const void *data, size_t len);
void chunk_cache_cancel(chunk_cache_t *c, const char *key, uint64_t idx);

// True when chunk (key, idx) is in memory or being fetched.
bool chunk_cache_contains(chunk_cache_t *c, const char *key, uint64_t idx);

// Store a chunk the caller produced anyway (a sequential decode passing
// over chunks on its way to the one asked for).  0 or a negative errno.
int chunk_cache_put(chunk_cache_t *c, const char *key, uint64_t idx, const void *data, size_t len);

// True (and the length in *len) when chunk (key, idx) is held, in memory or
// spilled; copies it into `out` when `out` is non-NULL.
bool chunk_cache_peek(chunk_cache_t *c, const char *key, uint64_t idx, void *out, size_t cap, size_t *len);

// Forget every chunk of `key` (memory and spill).
void chunk_cache_drop_key(chunk_cache_t *c, const char *key);

// Counters, for the unit suite and diagnostics.
typedef struct {
    uint64_t hits; // served from memory
    uint64_t spill_hits; // served from a spill file
    uint64_t misses; // needed a fetch
    uint64_t fetches; // fetches actually run (misses less coalesced waits)
    uint64_t coalesced; // requests that waited on another's fetch
    uint64_t evictions; // chunks pushed out of memory
    uint64_t prefetched; // speculative chunks filled (chunk_cache_fill)
    uint64_t promoted; // of those, used by a read
    uint64_t wasted; // of those, evicted or dropped before any read used them
    size_t spec_bytes; // bytes of speculative chunks held now
    uint64_t spilled; // of those, written to a spill file
    size_t mem_bytes; // bytes held in memory now
    uint64_t spill_bytes; // bytes in spill files now
} chunk_cache_stats_t;

void chunk_cache_stats(chunk_cache_t *c, chunk_cache_stats_t *out);

#endif // GS_CHUNK_CACHE_H
