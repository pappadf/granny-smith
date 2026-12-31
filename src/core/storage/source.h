// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// source.h
// The byte source: read(offset, len) plus a size, a stable identity (key)
// and a cost tier.  Every image encoding, partition, filesystem file and
// archive member the emulator reads is one, and adapters stack them: a
// DiskCopy payload is a view of a host file, an NDIF image a chunk-mapped
// source over an HFS fork, a zip member a decode-through source over the
// zip.  storage_t reads its base through one, so any read-only source is a
// writable disk (the delta takes the writes).
//
// Peeler, the lowest layer, defines the type (peel_source_t) and the core
// adopts it unchanged: source_t *is* peel_source_t, so an archive
// member peeler opens is a source the storage engine can mount directly.
// See docs/internals/core/storage/source.md.
//
// Reference counted: every constructor returns one reference;
// source_retain / source_release manage the rest.  A host-file source
// may be read from any thread; other sources are serialised by their user
// (storage_t guards its base with a lock).

#ifndef GS_SOURCE_H
#define GS_SOURCE_H

#include "peeler.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef peel_source_t source_t;
typedef peel_source_ops_t source_ops_t;
typedef peel_tier_t source_tier_t;

#define GS_TIER_RANDOM  PEEL_TIER_RANDOM
#define GS_TIER_INDEXED PEEL_TIER_INDEXED
#define GS_TIER_EARNED  PEEL_TIER_EARNED
#define GS_TIER_STREAM  PEEL_TIER_STREAM
#define GS_TIER_WHOLE   PEEL_TIER_WHOLE
#define GS_EAGAIN       PEEL_EAGAIN
#define GS_SIZE_UNKNOWN PEEL_SIZE_UNKNOWN // a stream's length, before it is decoded

// The forks a path can name: a file's data, its resource fork, and its
// 32-byte Finder info (FInfo + FXInfo).
typedef enum { GS_FORK_DATA, GS_FORK_RSRC, GS_FORK_FINFO } source_fork_t;

// The path components that name a file's resource fork and Finder info, and
// the raw-fork escape under "rsrc", where the VFS synthesises them
// (image_vfs.h) and in the keys of the sources that hold them.
#define VFS_FORK_RSRC  "rsrc"
#define VFS_FORK_FINF  "finf"
#define VFS_RAW_ESCAPE "_raw"

// Size of the Finder info a GS_FORK_FINFO source holds.
#define GS_FINDER_INFO_SIZE 32u

// True when `key` is `parent` or names something inside it: a member
// ("<parent>/partition1/...") or a wrapper layer ("<parent>#dc42").
bool source_key_within(const char *key, const char *parent);

// True when keys `a` and `b`, made at different times (a checkpoint's and
// now), name the same bytes.  With `ignore_host_times`, the time stamp in
// each host file's "@<size>:<mtime>" is not compared -- only its canonical
// path and size are.
bool source_key_same(const char *a, const char *b, bool ignore_host_times);

// source_key_same as this platform needs it.  WasmFS gives a file in OPFS the
// time it was loaded as its mtime, so in the browser the time stamp is no
// identity across a reload and is ignored; natively it is compared.
bool source_key_same_source(const char *saved, const char *now);

// === Constructors ===========================================================

// A host file, read with pread (so any thread may read it).  Its key is the
// canonical path with the file's size and mtime, so a changed file is a
// different source to every cache.  NULL with *err (negative errno) set when
// it cannot be opened; `err` may be NULL.
source_t *source_host(const char *path, int *err);

// A window of `parent` (pure arithmetic; the parent's tier).  `key` may be
// NULL (the parent's key with the range appended).
source_t *source_view(source_t *parent, uint64_t off, uint64_t len, const char *key);

// Bytes in memory.  With `own`, freed with the source.  `key` may be NULL.
source_t *source_memory(const void *buf, size_t len, bool own, const char *key);

// `parent` lengthened to `size` bytes: past the parent's end it reads as
// zeros, except `patch_len` bytes of `patch` (copied) at `patch_off`, which
// must lie wholly past the parent's end.  The key is the parent's with
// "#pad<size>" appended; the tier the parent's.  Retains `parent`.  NULL when
// `size` is not past the parent's end, the patch is misplaced, or on
// allocation failure.
source_t *source_pad(source_t *parent, uint64_t size, uint64_t patch_off, const void *patch, size_t patch_len);

// `parent` with the `len` bytes at `off` replaced by `data` (copied), for a
// disk presented with a repaired structure.  The size is the parent's.
// NULL when the range is not inside the parent, or out of memory.
source_t *source_patch(source_t *parent, uint64_t off, const void *data, size_t len);

// === Operations =============================================================

// A new source over `ops` and `ctx`, with one reference.  Takes a reference
// on `parent` (may be NULL).  NULL on allocation failure (ops->close is then
// called).  The constructor a source kind's opener ends with.
static inline source_t *source_new(const source_ops_t *ops, void *ctx, source_t *parent) {
    return peel_source_new(ops, ctx, parent);
}
static inline source_t *source_retain(source_t *s) {
    return peel_source_retain(s);
}
static inline void source_release(source_t *s) {
    peel_source_release(s);
}
static inline int64_t source_read(source_t *s, uint64_t off, void *buf, size_t len) {
    return peel_source_read(s, off, buf, len);
}
// Wait until a read that returned GS_EAGAIN may make progress (see
// peel_source_poll): `timeout_ms` -1 waits without limit.  0, GS_EAGAIN on
// timeout, or a negative errno.
static inline int source_poll(source_t *s, int timeout_ms) {
    return peel_source_poll(s, timeout_ms);
}
static inline uint64_t source_size(source_t *s) {
    return peel_source_size(s);
}
static inline const char *source_key(source_t *s) {
    return peel_source_key(s);
}
static inline source_tier_t source_tier(source_t *s) {
    return peel_source_tier(s);
}
// The natural unit of the byte at `off` (peel_source_ops_t.chunk):
// GS_CHUNK_DATA (costs a decode), GS_CHUNK_PLAIN (stored bytes),
// GS_CHUNK_ZERO, or 0 when the source has none.
#define GS_CHUNK_DATA  PEEL_CHUNK_DATA
#define GS_CHUNK_ZERO  PEEL_CHUNK_ZERO
#define GS_CHUNK_PLAIN PEEL_CHUNK_PLAIN
static inline int source_chunk(source_t *s, uint64_t off, uint64_t *start, uint64_t *len) {
    return peel_source_chunk(s, off, start, len);
}

// Exactly `len` bytes at `off`, waiting out GS_EAGAIN with source_poll:
// 0, or a negative errno (-EIO when short).
int source_read_exact(source_t *s, uint64_t off, void *buf, size_t len);

// True when [off, off + n) lies within [0, size).  Written so a hostile
// off + n cannot wrap past the check.
static inline bool source_range_fits(uint64_t off, uint64_t n, uint64_t size) {
    return n <= size && off <= size - n;
}

// Read n bytes at `off` within the partition of `part_size` bytes at
// `part_off` of `src`.  -EIO if the range leaves the partition or the read
// fails.
int source_read_partition(source_t *src, uint64_t part_off, uint64_t part_size, uint64_t off, void *buf, size_t n);

// The whole source into a malloc'd buffer of at most `max` bytes.  0 or a
// negative errno (-EFBIG over `max`).  An empty source gives *out NULL.
int source_read_all(source_t *s, size_t max, uint8_t **out, size_t *out_len);

// Read the whole data fork of `path` (through the path opener, so the path
// may run through an image or an archive) into a malloc'd buffer of at most
// `max` bytes.  0 or a negative errno.
int source_read_path(const char *path, size_t max, uint8_t **out, size_t *out_len);

// === Opening a path =========================================================
//
// The storage engine and the ROM loader open what the user named.  With the
// VFS linked in, a path may continue through an image or an archive
// (roms.zip/Plus.rom, outer.img/partition1/inner.img) and the VFS resolves
// it; without it (a unit test), a path is a host file.  The VFS installs
// itself as the opener; this layer does not depend on it.

typedef source_t *(*source_path_opener_t)(const char *path, source_fork_t fork, int *err);

// Install the opener (NULL restores the host-file default).
void source_set_path_opener(source_path_opener_t opener);

// Open fork `fork` of `path` through the installed opener.  NULL with *err
// (negative errno; may be NULL) when there is no such file or fork.
source_t *source_open_path(const char *path, source_fork_t fork, int *err);

// The host-file default: the data fork is the file; the resource fork and
// Finder info come from a companion AppleDouble "._NAME" (or legacy
// "%NAME"), or a raw "NAME.rsrc" for the resource fork.
source_t *source_open_host_path(const char *path, source_fork_t fork, int *err);

// The size of the resource fork in host file `path`'s "._NAME" companion,
// from its header alone; 0 when there is none.
uint64_t source_host_sidecar_rsrc_size(const char *path);

// === The chunk cache =========================================================
//
// A bounded in-memory LRU of decoded units keyed by (source key, index), with
// request coalescing.  Whatever is expensive to produce -- an NDIF or UDIF
// chunk decoded from ADC or zlib -- is kept here keyed by the identity of the
// source it came from, so a second read is a copy.  Units are variable-sized
// (a UDIF chunk is what its table says); the budget is in bytes.  When
// several threads ask for the same absent unit at once (the emulator reading
// a disk while the I/O worker exports it), one of them fetches and the others
// wait for that fetch rather than repeating it.  Memory only: nothing is ever
// written to disk.

typedef struct chunk_cache chunk_cache_t;

// Fill `buf` (`cap` bytes) with chunk `idx` of the source the caller keys.
// Returns the chunk's length (<= cap), or a negative errno.
typedef int64_t (*chunk_fetch_fn)(void *ctx, uint64_t idx, uint8_t *buf, size_t cap);

// A cache holding at most `mem_budget` bytes.
chunk_cache_t *chunk_cache_new(size_t mem_budget);

// Free a cache and every chunk it holds.
void chunk_cache_free(chunk_cache_t *c);

// The image cache's store (source_cached, below): every disk image's bytes
// -- raw, or decoded from UDIF, NDIF or QCOW2.  Budget GS_IMAGE_CACHE_MB
// (default 128 MiB), sized for 64 KiB chunks: it is raised to hold as many
// chunks of the largest size held (up to 256 MiB), since an image written
// with 1 MiB chunks would otherwise fit only that many of them and thrash.
chunk_cache_t *chunk_cache_images(void);

// Set the image cache's budget and the chunk-count floor that goes with it.
void chunk_cache_images_set_budget(chunk_cache_t *c, size_t mem_budget);

// Raise the memory budget, while it is lower, to hold `min_chunks` chunks of
// the largest length the cache has held, but never past `floor_cap` bytes
// (0: no cap).  `min_chunks` 0 turns the floor off.
void chunk_cache_set_min_chunks(chunk_cache_t *c, unsigned min_chunks, size_t floor_cap);

// The chunk-count floor set by chunk_cache_set_min_chunks.
unsigned chunk_cache_min_chunks(chunk_cache_t *c);

// The memory budget in force: the configured one or the min_chunks floor.
size_t chunk_cache_effective_budget(chunk_cache_t *c);

// Change the configured budget; memory over it is freed at once.
void chunk_cache_set_budget(chunk_cache_t *c, size_t mem_budget);

// The configured budget.
size_t chunk_cache_budget(chunk_cache_t *c);

// Copy `n` bytes at `in_off` within chunk (key, idx) into `out`, fetching
// the chunk (into a buffer of `chunk_cap` bytes) through `fetch` if it is
// not held.  Returns the bytes copied -- fewer than `n` only at the chunk's
// end, 0 past it -- or a negative errno (the fetch's).  Thread-safe;
// concurrent requests for one chunk share a single fetch.
int64_t chunk_cache_get(chunk_cache_t *c, const char *key, uint64_t idx, size_t chunk_cap, uint64_t in_off, void *out,
                        size_t n, chunk_fetch_fn fetch, void *ctx);

// Forget every chunk of `key`; one being fetched is dropped when it lands.
void chunk_cache_drop_key(chunk_cache_t *c, const char *key);

// Counters, for the unit suite and diagnostics.
typedef struct {
    uint64_t hits; // served from memory
    uint64_t misses; // needed a fetch
    uint64_t fetches; // fetches actually run (misses less coalesced waits)
    uint64_t coalesced; // requests that waited on another's fetch
    uint64_t evictions; // chunks pushed out of memory
    size_t mem_bytes; // bytes held in memory now
} chunk_cache_stats_t;

// A snapshot of the cache's counters.
void chunk_cache_stats(chunk_cache_t *c, chunk_cache_stats_t *out);

// === The scratch root ========================================================
//
// Where the emulator keeps files nobody asked for by name: the ghost delta
// and journal of a read-only mount or a blank disk, and the decode sinks of
// large archive members.  Decoded images are never written here: an NDIF,
// UDIF or archived image is read through its source.

// Root of every scratch file: GS_STORAGE_CACHE when set (the integration
// runner points it at a per-test directory so no test writes beside shared
// media and tests can run in parallel), else /tmp/gs-image-scratch.
const char *image_scratch_dir(void);

// === The image cache ========================================================
//
// A disk image's decoded bytes -- a raw file, a DiskCopy payload, a UDIF,
// NDIF or QCOW2 chunk map, an archive member -- read through one cache,
// whoever reads them: the storage engine for a guest, the VFS for a
// browser of the disk, a conversion.  `source_cached` holds `src`'s bytes
// in the image chunk cache (chunk_cache_images()) in src's natural units
// (source_chunk): a unit that costs a decode is held whole, so it is
// decoded once however it is read; plain bytes (stored as they are, or a
// source with no units) in pieces of SOURCE_CACHE_CHUNK; an all-zero unit
// is served without being held.  A read of a megabyte or more takes its
// plain bytes straight from `src` (a bulk copy would only push out what is
// read often), but its decoded units still through the cache.  The result
// is thread-safe whatever `src` is: hits never wait for a reader, and the
// reads of `src` it makes are serialised.  Wrapping a cached source
// returns it.  Retains `src`; the result has its key and tier.
#define SOURCE_CACHE_CHUNK (64u << 10)
source_t *source_cached(source_t *src);
bool source_is_cached(source_t *src);

// Bytes of plain data cached sources have read past the cache, in reads of a
// megabyte or more, since start (files.cache.image_direct_bytes; the cache's
// own counters are chunk_cache_stats of chunk_cache_images()).
uint64_t source_cache_direct_bytes(void);

// Serialise every read of `src` behind a lock of its own, so sources that are
// not thread-safe (a peeler decode, a chunk map) can be read by the emulator
// and the I/O worker at once.  Retains `src`; the result has its key and tier.
source_t *source_locked(source_t *src);

// The sink peeler's decode-through forks fill (peel_open's sink): memory for
// a small fork, an unlinked scratch file under image_scratch_dir() for a
// large one, so a decoded disk image does not sit in RAM.
const peel_sink_ops_t *source_scratch_sink(void);

#endif // GS_SOURCE_H
