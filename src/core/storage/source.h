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
// GS_CHUNK_DATA, GS_CHUNK_ZERO, or 0 when the source has none.
#define GS_CHUNK_DATA PEEL_CHUNK_DATA
#define GS_CHUNK_ZERO PEEL_CHUNK_ZERO
static inline int source_chunk(source_t *s, uint64_t off, uint64_t *start, uint64_t *len) {
    return peel_source_chunk(s, off, start, len);
}

// Exactly `len` bytes at `off`, waiting out GS_EAGAIN with source_poll:
// 0, or a negative errno (-EIO when short).
int source_read_exact(source_t *s, uint64_t off, void *buf, size_t len);

// The whole source into a malloc'd buffer of at most `max` bytes.  0 or a
// negative errno (-EFBIG over `max`).  An empty source gives *out NULL.
int source_read_all(source_t *s, size_t max, uint8_t **out, size_t *out_len);

// Read the whole data fork of `path` (through the path opener, so the path
// may run through an image or an archive) into a malloc'd buffer of at most
// `max` bytes.  0 or a negative errno.
int source_read_path(const char *path, size_t max, uint8_t **out, size_t *out_len);

// The tier's name ("random", "indexed", "earned", "stream", "whole").
const char *source_tier_name(source_tier_t t);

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

// === Decode-through and sinks ==============================================

struct chunk_cache;

// Chunk size decode-through caches in.
#define GS_DECODE_CHUNK (128u * 1024u)

// Wrap an expensive or forward-only source (tier STREAM / WHOLE / EARNED) in
// a cache-backed one: reads fill chunks of GS_DECODE_CHUNK bytes keyed by
// src's key; a read ahead of the decode cursor drives the source forward,
// storing every chunk it passes, so a backward read later is a cache hit
// (and, with spill, never a restart).  Its tier is EARNED.  Retains `src`.
// `cache` NULL means chunk_cache_default().
source_t *source_decode_through(source_t *src, struct chunk_cache *cache);

// === The image cache ========================================================
//
// A disk image's decoded bytes -- a raw file, a DiskCopy payload, a UDIF,
// NDIF or QCOW2 chunk map, an archive member -- read through one cache,
// whoever reads them: the storage engine for a guest, the VFS for a
// browser of the disk.  `source_cached` holds `src`'s bytes in the image
// chunk cache (chunk_cache_images()) in src's natural units (source_chunk:
// a compressed chunk whole, so it is decoded once) or else in pieces of
// SOURCE_CACHE_CHUNK, and serves an all-zero unit without holding it.  The
// result is thread-safe whatever `src` is: hits never wait for a reader,
// and the reads of `src` it makes are serialised.  A read of a megabyte or
// more goes straight to `src` (a bulk copy would only push out what is
// read often).  Wrapping a cached source returns it.  Retains `src`; the
// result has its key and tier.
//
// Read-ahead: a thread that declares itself speculative
// (source_cache_set_speculative, the disk thread) fills the cache without
// using it -- what it reads is held as speculative chunks (chunk_cache.h)
// until a reader uses them, and a chunk it finds held is not marked used.
#define SOURCE_CACHE_CHUNK (64u << 10)
source_t *source_cached(source_t *src);
bool source_is_cached(source_t *src);
void source_cache_set_speculative(bool on);
// Read [off, off + len) of a cached source ahead (speculatively, whatever
// the thread), adjacent units of plain bytes up to four at a time in one
// read.  The units read, or a negative errno; 0 for an uncached source.
int source_prefetch(source_t *src, uint64_t off, uint64_t len);

// Counters over every cached source since start (files.cache).
typedef struct {
    uint64_t reads; // units read by readers (not read-ahead)
    uint64_t fetches; // ...that the reader had to fetch itself
    uint64_t waits; // ...that it waited for, being read ahead
    uint64_t direct; // reads of a megabyte or more, past the cache
    uint64_t prefetch_reads; // reads of the wrapped sources made ahead of readers
} source_cache_stats_t;
void source_cache_stats(source_cache_stats_t *out);

// Serialise every read of `src` behind a lock of its own, so sources that are
// not thread-safe (a peeler decode, a chunk map) can be read by the emulator
// and the I/O worker at once.  Retains `src`; the result has its key and tier.
source_t *source_locked(source_t *src);

// The sink peeler's decode-through forks fill (peel_open's sink): memory for
// a small fork, an unlinked scratch file under image_scratch_dir() for a
// large one -- the spill area -- so a decoded disk image does not sit in RAM.
const peel_sink_ops_t *source_scratch_sink(void);

#endif // GS_SOURCE_H
