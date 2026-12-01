// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// storage.c
// Delta-file storage engine implementation.
//
// Layout of a delta file (version 2, what every new delta is):
//   [0..63]                      Header (magic, version, block_count, block_size,
//                                cluster_blocks, cluster_count, slots_committed)
//   [64 .. +bm]                  Current bitmap (1 bit per block)
//   [.. +bm]                     Committed bitmap
//   [.. +4*C]                    Current cluster table (u32 per cluster: 0 = no slot, k = slot k-1)
//   [.. +4*C]                    Committed cluster table
//   [data_offset ..]             Slots of cluster_blocks blocks each, in allocation order
//
// A block's data lives in the slot its cluster was given the first time any
// block of that cluster was written, so the file grows with what the guest
// wrote, not with the highest block it wrote: the browser charges a file's
// logical length against the origin's quota, holes and all.  Rollback
// truncates away the slots allocated since the last commit.
//
// Version 1 (still opened, never created) placed block N at
// data_offset + N * block_size after a 24-byte header and the two bitmaps.
//
// Journal format (append-only):
//   Each entry: [uint32_t LBA, LE][block_size bytes data] = 4 + block_size bytes per
//   entry.  The header records block_size, so reopen self-describes the entry
//   stride — no fixed entry size.

#include "storage.h"
#include "storage_dio.h"

#include "checkpoint.h"
#include "chunk_cache.h"
#include "common.h"
#include "disk_io.h"
#include "source.h"
#include "status.h"
#include "storage_util.h"
#include "io/io_worker.h"

#include "log.h"
#include "system.h"

LOG_USE_CATEGORY_NAME("storage");

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__GLIBC__) || defined(__EMSCRIPTEN__)
#include <stdio_ext.h> // __fpurge
#endif

// ============================================================================
// Constants
// ============================================================================

#define STORAGE_DELTA_MAGIC      "GSDL"
#define STORAGE_DELTA_MAGIC_SIZE 4
#define STORAGE_DELTA_VERSION_V1 1 // LBA-positioned; opened, never created
#define STORAGE_DELTA_VERSION    2 // cluster-indexed
#define STORAGE_DELTA_HEADER_V1  24 // magic(4) + version(4) + block_count(8) + block_size(4) + reserved(4)
#define STORAGE_DELTA_HEADER_SIZE                                                                                      \
    64 // v1's fields + cluster_blocks(4) + cluster_count(8) + slots_committed(8) + reserved

// Blocks per cluster in a new delta: 64 x 512 B = 32 KB.  The header records
// it, so the choice is not frozen.
#define STORAGE_DELTA_CLUSTER_BLOCKS 64

// One journal entry = LBA(4) + one block of data.  Block size is per-instance
// (storage->block_size), so the stride is computed at runtime, not fixed.
#define STORAGE_JOURNAL_ENTRY_SIZE(s) (4 + (size_t)(s)->block_size)

// A base run this long is read straight from the base, not through the base
// cache: a bulk read (a VM pager's, a copy) would only push out what the
// guest reads often.
#define STORAGE_BASE_DIRECT (1u << 20)

// Write-behind: guest writes waiting for the disk thread may hold this many
// bytes per disk; past it a write waits (as every write did before).
#define STORAGE_WB_MAX     (8u << 20)
#define STORAGE_WB_BUCKETS 1024

#define STORAGE_SNAPSHOT_VERSION 3 // 3: a quick payload carries the cluster table

// Staging-buffer size for storage_save_state.  Streaming a disk one block at a
// time costs a seek plus a read per 512-byte block — over 130 000 filesystem
// round trips per 64 MB.  Under WASMFS/OPFS each of those is a synchronous
// access-handle call, which is what made exporting a real hard disk take
// minutes.  Batching contiguous same-source runs through a buffer this size
// cuts the round trips by three orders of magnitude.
#define STORAGE_STREAM_CHUNK_BYTES (4u * 1024 * 1024)

// ============================================================================
// Internal types
// ============================================================================

// Snapshot header in a checkpoint stream.  On the wire it is 24 bytes,
// little-endian, field by field:
//   [0..3] version  [4] has_data  [5..7] reserved  [8..15] block_count
//   [16..19] block_size  [20..23] reserved
// (the layout the struct had when it was written whole, padding included,
// so existing checkpoints still read).
typedef struct {
    uint32_t version;
    uint8_t has_data; // 1 = consolidated (all blocks), 0 = quick (bitmap only)
    uint64_t block_count;
    uint32_t block_size;
} storage_snapshot_header_t;

#define STORAGE_SNAPSHOT_HEADER_BYTES 24

// Context for checkpoint streaming callbacks
typedef struct {
    checkpoint_t *checkpoint;
} checkpoint_stream_ctx_t;

// A guest write the disk thread has not written yet (write-behind).
typedef struct wb_entry {
    uint32_t lba;
    uint32_t version; // bumped by each write of the block
    off_t pos; // where the block goes in the delta (its slot is fixed until the next commit)
    bool queued; // in the write-back queue
    struct wb_entry *next_hash, *next_queue;
    uint8_t data[]; // block_size bytes: the newest data the guest wrote
} wb_entry_t;

// The storage instance
struct storage_t {
    source_t *base; // Original image, read-only (a locked wrapper: any thread may read)
    FILE *delta_fp; // Delta file, read-write, kept open
    FILE *journal_fp; // Preimage journal, append+read, kept open

    uint8_t *bitmap; // Current modification bitmap (in memory)
    uint8_t *committed_bitmap; // Bitmap at last successful checkpoint

    uint64_t block_count;
    uint32_t block_size; // Bytes per block (512 default, 532 ProFile); fixed for this instance
    size_t bitmap_bytes; // ceil(block_count / 8)

    uint32_t version; // STORAGE_DELTA_VERSION, or STORAGE_DELTA_VERSION_V1 for an old delta
    size_t bitmap_offset; // Byte offset to bitmaps in delta (the header size)
    size_t data_offset; // Byte offset to block data in delta

    // Version 2: the cluster tables (current and committed; NULL for v1).
    uint32_t cluster_blocks; // blocks per cluster
    uint64_t cluster_count; // ceil(block_count / cluster_blocks)
    uint32_t *table; // current: per cluster, 0 or slot + 1
    uint32_t *committed_table; // at the last commit
    size_t table_bytes; // 4 * cluster_count
    uint64_t slots_used; // slots allocated (the data area's high-water mark)
    uint64_t slots_committed; // slots_used at the last commit

    uint8_t *journaled; // In-memory index: 1 bit per block with a preimage in the journal
    size_t journal_count; // entries in the journal

    bool bitmap_dirty; // True if bitmap or table changed since last flush

    // The delta file, for an export view's own handle.
    char *delta_path;
    char *journal_path; // the journal's; kept for a lazy instance's first write
    // A lazy instance (storage_config_t.lazy) whose delta and journal do not
    // exist yet: created by the first write, so an image nothing writes to
    // never touches the filesystem.
    bool files_pending;
    int export_locks; // exports in flight: guest writes are refused
    struct storage_t *live_next; // the registry of live storages (export_view_end)

    // The base cache (STORAGE_BASE_CHUNK-byte chunks of the base in
    // chunk_cache_images(), keyed by this) and the disk thread (disk_io.h)
    char *base_key; // source_key(base) + "#blk"; NULL without a base
    uint32_t dio_id; // registered with the disk thread; 0 while not
    pthread_mutex_t dio_mu; // held by the disk thread while it works on this storage
    // Write-behind (disk_io.h): guest writes waiting for the disk thread,
    // which alone writes the delta and the journal while any are queued
    pthread_mutex_t wb_mu;
    pthread_cond_t wb_cv;
    wb_entry_t *wb_hash[STORAGE_WB_BUCKETS];
    wb_entry_t *wb_head, *wb_tail; // the queue, oldest first
    size_t wb_bytes; // held by entries
    int wb_inflight; // entries the disk thread is writing now
    status_t wb_error; // a write-back that failed: every later write fails too
};

// What the base cache and write-behind have done, all disks (storage_cache_stats)
static storage_cache_stats_t g_stats;
#define STAT_ADD(field, n) __atomic_fetch_add(&g_stats.field, (n), __ATOMIC_RELAXED)

// Every storage alive, so a view's end can tell whether the storage it
// locked still exists.
static storage_t *g_live_storages;

static void live_add(storage_t *s) {
    s->live_next = g_live_storages;
    g_live_storages = s;
}

static void live_remove(storage_t *s) {
    for (storage_t **pp = &g_live_storages; *pp; pp = &(*pp)->live_next) {
        if (*pp == s) {
            *pp = s->live_next;
            return;
        }
    }
}

static bool live_has(const storage_t *s) {
    for (storage_t *p = g_live_storages; p; p = p->live_next)
        if (p == s)
            return true;
    return false;
}

// ============================================================================
// Bitmap helpers
// ============================================================================

// Bit operations are relaxed atomics: the disk thread reads the bitmap
// while the emulator thread sets bits (a stale bit there costs one wrong
// prediction, nothing else).
static inline bool bitmap_test(const uint8_t *bm, uint32_t bit) {
    return (__atomic_load_n(&bm[bit >> 3], __ATOMIC_RELAXED) & (1u << (bit & 7))) != 0;
}

static inline void bitmap_set(uint8_t *bm, uint32_t bit) {
    __atomic_fetch_or(&bm[bit >> 3], (uint8_t)(1u << (bit & 7)), __ATOMIC_RELAXED);
}

static inline void bitmap_clear(uint8_t *bm, uint32_t bit) {
    __atomic_fetch_and(&bm[bit >> 3], (uint8_t) ~(1u << (bit & 7)), __ATOMIC_RELAXED);
}

// ============================================================================
// Byte order
// ============================================================================
//
// Every multi-byte field this file puts on disk or in a checkpoint stream is
// little-endian: the delta header, the journal's LBAs and the snapshot
// header go through common.h's RD_LE*/WR_LE*.  The cluster tables are arrays of
// uint32_t written and read in place, which is little-endian only on a
// little-endian host -- every target is one (x86-64, arm64, wasm32), and the
// assertion below stops a big-endian build rather than let it write deltas
// no other build reads.  The bitmaps are plain byte streams with no byte
// order: block N is bit (N & 7) of byte N >> 3, least significant bit first.
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__)
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "the delta's cluster tables are stored host-order (LE)");
#endif

// ============================================================================
// Journal helpers
// ============================================================================

// Whether block `lba` already has a preimage in the journal: one bit per
// block, so the check on every write to a committed block is O(1) however
// long the journal has grown since the last commit.
static bool journal_has_lba(const storage_t *s, uint32_t lba) {
    return bitmap_test(s->journaled, lba);
}

static void journal_index_add(storage_t *s, uint32_t lba) {
    bitmap_set(s->journaled, lba);
    s->journal_count++;
}

// Cut a partial entry off the journal again after a failed append: left in
// place it misaligns every later append, and journal_load_index would stop at
// it on reopen, dropping the preimages appended after it.
static void journal_trim_partial(storage_t *s) {
    off_t keep = (off_t)s->journal_count * (off_t)STORAGE_JOURNAL_ENTRY_SIZE(s);
    // Drop what the failed flush left buffered: glibc and musl discard it,
    // but BSD/macOS stdio keeps it and would write the partial entry back
    // after the trimmed end on the next flush.
#if defined(__GLIBC__) || defined(__EMSCRIPTEN__)
    __fpurge(s->journal_fp);
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    fpurge(s->journal_fp);
#endif
    clearerr(s->journal_fp);
    if (ftruncate(fileno(s->journal_fp), keep) != 0)
        LOG(0, "storage: cannot trim a partial journal entry (errno=%d)", errno);
    fseeko(s->journal_fp, 0, SEEK_END);
}

// Append a preimage entry to the journal file and index.
static status_t journal_append(storage_t *s, uint32_t lba, const uint8_t *data) {
    uint8_t le[4];
    WR_LE32(le, lba);
    // Write-ahead: the preimage has to leave this FILE's buffer before the
    // overwrite of the block it saves can leave the delta's (the next seek
    // on the delta flushes that one).  Deferring this to the checkpoint
    // would let a crash land the new block with no preimage to undo it.
    // The stream is buffered, so a short write (ENOSPC) may only show at
    // the flush.
    if (fwrite(le, sizeof(le), 1, s->journal_fp) != 1 || fwrite(data, s->block_size, 1, s->journal_fp) != 1 ||
        fflush(s->journal_fp) != 0) {
        journal_trim_partial(s);
        return STATUS_E_IO;
    }

    journal_index_add(s, lba);
    return STATUS_OK;
}

// Every seek in this file is fseeko with an off_t: a long is 32 bits on
// wasm32, where an fseek offset past 2 GiB wrapped and reads and writes
// landed at the wrong block with no error.
_Static_assert(sizeof(off_t) >= 8, "storage requires 64-bit off_t (build with _FILE_OFFSET_BITS=64)");

// Byte position of block `lba` in a file whose blocks start at `origin`,
// with the product formed in 64 bits before any narrowing.
static off_t block_pos(uint64_t origin, uint64_t lba, uint32_t block_size) {
    return (off_t)(origin + lba * block_size);
}

// Where a delta keeps its blocks: what a read needs, shared by the live
// storage and an export view's copy.
typedef struct {
    uint32_t block_size;
    uint64_t data_offset;
    uint32_t cluster_blocks; // 0 for a v1 (LBA-positioned) delta
    const uint32_t *table; // v2: the cluster table to resolve through
} delta_layout_t;

// Byte position of block `lba` in the delta, or -1 when its cluster has no
// slot yet (v2 only; a v1 delta has a place for every block).
static off_t delta_pos(const delta_layout_t *l, uint64_t lba) {
    if (!l->cluster_blocks)
        return block_pos(l->data_offset, lba, l->block_size);
    uint32_t slot = __atomic_load_n(&l->table[lba / l->cluster_blocks], __ATOMIC_RELAXED);
    if (!slot)
        return -1;
    uint64_t index = (uint64_t)(slot - 1) * l->cluster_blocks + lba % l->cluster_blocks;
    return block_pos(l->data_offset, index, l->block_size);
}

static delta_layout_t layout_of(const storage_t *s) {
    delta_layout_t l = {s->block_size, s->data_offset, s->version == STORAGE_DELTA_VERSION ? s->cluster_blocks : 0,
                        s->table};
    return l;
}

// Bytes of one slot.
static uint64_t slot_bytes(const storage_t *s) {
    return (uint64_t)s->cluster_blocks * s->block_size;
}

// Cut the data area back to the slots in use, dropping any slot allocated
// after them (v2).
static status_t delta_truncate_slots(storage_t *s) {
    if (s->version != STORAGE_DELTA_VERSION || !s->delta_fp)
        return STATUS_OK; // (no delta file yet: nothing was ever written)
    fflush(s->delta_fp);
    off_t want = (off_t)(s->data_offset + s->slots_used * slot_bytes(s));
    if (fseeko(s->delta_fp, 0, SEEK_END) != 0)
        return STATUS_E_IO;
    off_t have = ftello(s->delta_fp);
    if (have > want && ftruncate(fileno(s->delta_fp), want) != 0) {
        LOG(0, "storage: cannot truncate the delta to its committed slots (errno=%d)", errno);
        return STATUS_E_IO;
    }
    return STATUS_OK;
}

// Scan the journal file and rebuild the in-memory index.  The index is the
// longest valid prefix of the file: an entry that is cut short (a crash mid-
// append) or names a block outside the device ends it,
// and the file is truncated there so appends stay aligned and a replay
// never writes outside the delta's data area.
static status_t journal_load_index(storage_t *s) {
    s->journal_count = 0;
    memset(s->journaled, 0, s->bitmap_bytes);

    // storage_new opens the journal before it gets here: a missing handle
    // is a broken instance, not an empty journal.
    if (!s->journal_fp)
        return STATUS_ERROR;

    // ftello returns off_t (64-bit when _FILE_OFFSET_BITS=64) so a >2 GiB
    // journal doesn't silently truncate to int32 on wasm32.
    if (fseeko(s->journal_fp, 0, SEEK_END) != 0)
        return STATUS_E_IO;
    off_t size = ftello(s->journal_fp);
    if (size <= 0)
        return STATUS_OK;

    if (fseeko(s->journal_fp, 0, SEEK_SET) != 0)
        return STATUS_E_IO;
    uint64_t entries = (uint64_t)size / STORAGE_JOURNAL_ENTRY_SIZE(s);

    uint64_t valid = 0;
    for (; valid < entries; valid++) {
        uint8_t le[4];
        if (fread(le, sizeof(le), 1, s->journal_fp) != 1)
            break;
        uint32_t lba = RD_LE32(le);
        if (lba >= s->block_count) {
            LOG(0,
                "storage: journal entry %" PRIu64 " names block %" PRIu32 " of %" PRIu64 "; discarding it and the rest",
                valid, lba, s->block_count);
            break;
        }
        // Skip block data
        if (fseeko(s->journal_fp, (off_t)s->block_size, SEEK_CUR) != 0)
            break;
        journal_index_add(s, lba);
    }

    off_t keep = (off_t)valid * (off_t)STORAGE_JOURNAL_ENTRY_SIZE(s);
    if (keep != size) {
        if (valid == entries)
            LOG(0, "storage: journal ends in a partial entry; discarding it");
        if (ftruncate(fileno(s->journal_fp), keep) != 0)
            return STATUS_E_IO;
    }
    // Position at end for appending
    if (fseeko(s->journal_fp, 0, SEEK_END) != 0)
        return STATUS_E_IO;
    return STATUS_OK;
}

// ============================================================================
// Delta file I/O helpers
// ============================================================================

// Write the delta file header (v2: also on every commit, for slots_committed).
static status_t delta_write_header(storage_t *s) {
    uint8_t h[STORAGE_DELTA_HEADER_SIZE] = {0};
    memcpy(h, STORAGE_DELTA_MAGIC, STORAGE_DELTA_MAGIC_SIZE);
    WR_LE32(h + 4, s->version);
    WR_LE64(h + 8, s->block_count);
    WR_LE32(h + 16, s->block_size);
    size_t len = STORAGE_DELTA_HEADER_V1;
    if (s->version == STORAGE_DELTA_VERSION) {
        WR_LE32(h + 20, s->cluster_blocks);
        WR_LE64(h + 24, s->cluster_count);
        WR_LE64(h + 32, s->slots_committed);
        len = STORAGE_DELTA_HEADER_SIZE;
    }
    if (fseeko(s->delta_fp, 0, SEEK_SET) != 0 || fwrite(h, len, 1, s->delta_fp) != 1)
        return STATUS_E_IO;
    return STATUS_OK;
}

// Bytes of metadata (header, bitmaps, tables) before the data area,
// rounded to a whole sector.
static size_t delta_meta_bytes(const storage_t *s) {
    if (s->version != STORAGE_DELTA_VERSION)
        return STORAGE_DELTA_HEADER_V1 + 2 * s->bitmap_bytes;
    size_t n = STORAGE_DELTA_HEADER_SIZE + 2 * s->bitmap_bytes + 2 * s->table_bytes;
    return (n + 511) & ~(size_t)511;
}

// Size the per-version metadata from the geometry and allocate the tables.
static status_t delta_layout_init(storage_t *s) {
    s->bitmap_offset = s->version == STORAGE_DELTA_VERSION ? STORAGE_DELTA_HEADER_SIZE : STORAGE_DELTA_HEADER_V1;
    if (s->version == STORAGE_DELTA_VERSION) {
        s->cluster_count = (s->block_count + s->cluster_blocks - 1) / s->cluster_blocks;
        s->table_bytes = (size_t)s->cluster_count * sizeof(uint32_t);
        free(s->table);
        free(s->committed_table);
        s->table = calloc(1, s->table_bytes);
        s->committed_table = calloc(1, s->table_bytes);
        if (!s->table || !s->committed_table)
            return STATUS_E_NOMEM;
    }
    s->data_offset = delta_meta_bytes(s);
    return STATUS_OK;
}

// Read and validate the delta file header; sets the version and layout.
static status_t delta_read_header(storage_t *s) {
    uint8_t h[STORAGE_DELTA_HEADER_SIZE];
    if (fseeko(s->delta_fp, 0, SEEK_SET) != 0 || fread(h, STORAGE_DELTA_HEADER_V1, 1, s->delta_fp) != 1)
        return STATUS_E_IO;
    if (memcmp(h, STORAGE_DELTA_MAGIC, STORAGE_DELTA_MAGIC_SIZE) != 0)
        return STATUS_E_INVAL;
    uint32_t version = RD_LE32(h + 4);
    if (version != STORAGE_DELTA_VERSION && version != STORAGE_DELTA_VERSION_V1)
        return STATUS_E_INVAL;
    if (RD_LE64(h + 8) != s->block_count || RD_LE32(h + 16) != s->block_size)
        return STATUS_E_INVAL;
    s->version = version;
    if (version == STORAGE_DELTA_VERSION) {
        if (fread(h + STORAGE_DELTA_HEADER_V1, STORAGE_DELTA_HEADER_SIZE - STORAGE_DELTA_HEADER_V1, 1, s->delta_fp) !=
            1)
            return STATUS_E_IO;
        s->cluster_blocks = RD_LE32(h + 20);
        if (s->cluster_blocks == 0 || s->cluster_blocks > (1u << 20))
            return STATUS_E_INVAL;
        if (RD_LE64(h + 24) != (s->block_count + s->cluster_blocks - 1) / s->cluster_blocks)
            return STATUS_E_INVAL;
        s->slots_committed = RD_LE64(h + 32);
    }
    return delta_layout_init(s);
}

// Flush the metadata: both bitmaps, both cluster tables and the header's
// slot count.  The data the tables point at is flushed first, so a table
// never names a slot the file does not yet hold.
static status_t delta_flush_bitmaps(storage_t *s) {
    if (!s->delta_fp)
        return STATUS_OK; // a lazy instance nothing has written: no file to flush
    fflush(s->delta_fp);
    if (fseeko(s->delta_fp, (off_t)s->bitmap_offset, SEEK_SET) != 0)
        return STATUS_E_IO;
    if (fwrite(s->bitmap, s->bitmap_bytes, 1, s->delta_fp) != 1)
        return STATUS_E_IO;
    if (fwrite(s->committed_bitmap, s->bitmap_bytes, 1, s->delta_fp) != 1)
        return STATUS_E_IO;
    if (s->version == STORAGE_DELTA_VERSION) {
        if (fwrite(s->table, s->table_bytes, 1, s->delta_fp) != 1)
            return STATUS_E_IO;
        if (fwrite(s->committed_table, s->table_bytes, 1, s->delta_fp) != 1)
            return STATUS_E_IO;
        status_t rc = delta_write_header(s);
        if (rc != STATUS_OK)
            return rc;
    }
    fflush(s->delta_fp);
    return STATUS_OK;
}

// Read the bitmaps (and v2's tables) from the delta.  A v2 delta reopens at
// its last commit: slots past slots_committed are cut away, as a rollback
// would, and a current table naming one of them (a write-back torn by a
// crash) falls back to the committed state.
static status_t delta_read_bitmaps(storage_t *s) {
    if (fseeko(s->delta_fp, (off_t)s->bitmap_offset, SEEK_SET) != 0)
        return STATUS_E_IO;
    if (fread(s->bitmap, s->bitmap_bytes, 1, s->delta_fp) != 1)
        return STATUS_E_IO;
    if (fread(s->committed_bitmap, s->bitmap_bytes, 1, s->delta_fp) != 1)
        return STATUS_E_IO;
    if (s->version != STORAGE_DELTA_VERSION)
        return STATUS_OK;
    if (fread(s->table, s->table_bytes, 1, s->delta_fp) != 1)
        return STATUS_E_IO;
    if (fread(s->committed_table, s->table_bytes, 1, s->delta_fp) != 1)
        return STATUS_E_IO;
    bool torn = false;
    for (uint64_t c = 0; c < s->cluster_count; c++) {
        if (s->committed_table[c] > s->slots_committed)
            return STATUS_E_INVAL; // the committed state itself is inconsistent
        if (s->table[c] > s->slots_committed || (s->committed_table[c] && s->table[c] != s->committed_table[c]))
            torn = true;
    }
    if (torn) {
        LOG(0, "storage: delta's current tables name uncommitted slots; reopening at the last commit");
        memcpy(s->table, s->committed_table, s->table_bytes);
        memcpy(s->bitmap, s->committed_bitmap, s->bitmap_bytes);
    }
    s->slots_used = s->slots_committed;
    return delta_truncate_slots(s);
}

// Write a fresh delta's metadata: header, zero bitmaps and tables.
static status_t delta_create(storage_t *s) {
    status_t rc = delta_write_header(s);
    if (rc == STATUS_OK)
        rc = delta_flush_bitmaps(s);
    if (rc != STATUS_OK)
        return rc;
    // Pad the metadata to the data area, so slot 0 starts where it should.
    off_t end = (off_t)s->data_offset;
    if (ftruncate(fileno(s->delta_fp), end) != 0)
        return STATUS_E_IO;
    return STATUS_OK;
}

// Open (creating) the delta and journal files and load the journal index.
// Called once by storage_new, or by the first write of a lazy instance.
static status_t storage_open_files(storage_t *s) {
    // Open or create delta file. Try the "existing" path first so an
    // access()-then-fopen() race can't silently clobber the existing file
    // if a concurrent process deletes it between the two calls. ENOENT
    // means "go create one" — anything else is a real failure.
    bool delta_exists = false;
    s->delta_fp = fopen(s->delta_path, "r+b");
    if (s->delta_fp) {
        delta_exists = true;
    } else if (errno == ENOENT) {
        s->delta_fp = fopen(s->delta_path, "w+b");
    }
    if (!s->delta_fp)
        return STATUS_E_IO;
    // Unbuffered: block reads and writes are pread / pwrite on the file
    // descriptor (any thread; the disk thread writes the delta behind the
    // guest), so the stream must never hold a stale copy of a block.  Its
    // own calls -- the header, the bitmaps, a rollback -- go straight to the
    // file as well.
    setvbuf(s->delta_fp, NULL, _IONBF, 0);

    status_t rc;
    if (delta_exists) {
        // Read and validate existing header + bitmaps (either version)
        rc = delta_read_header(s);
        if (rc == STATUS_OK)
            rc = delta_read_bitmaps(s);
    } else {
        // A new delta is always version 2: header, empty bitmaps and tables
        s->version = STORAGE_DELTA_VERSION;
        s->cluster_blocks = STORAGE_DELTA_CLUSTER_BLOCKS;
        rc = delta_layout_init(s);
        if (rc == STATUS_OK)
            rc = delta_create(s);
    }
    if (rc != STATUS_OK)
        return rc;

    // Open or create journal
    s->journal_fp = fopen(s->journal_path, "a+b");
    if (!s->journal_fp)
        return STATUS_E_IO;

    // Load journal index (does not replay — caller decides).  It repairs a
    // damaged tail itself; failing here means it could not (the file could
    // not be read or truncated back into alignment).
    return journal_load_index(s);
}

// A lazy instance's files, created on its first write.
static status_t storage_files_ready(storage_t *s) {
    if (!s->files_pending)
        return STATUS_OK;
    s->files_pending = false;
    return storage_open_files(s);
}

// ============================================================================
// Checkpoint stream callbacks
// ============================================================================

static int checkpoint_storage_write_cb(void *ctx, const void *data, size_t size) {
    checkpoint_stream_ctx_t *c = (checkpoint_stream_ctx_t *)ctx;
    system_write_checkpoint_data(c->checkpoint, data, size);
    return checkpoint_has_error(c->checkpoint) ? -1 : 0;
}

static int checkpoint_storage_read_cb(void *ctx, void *data, size_t size) {
    checkpoint_stream_ctx_t *c = (checkpoint_stream_ctx_t *)ctx;
    system_read_checkpoint_data(c->checkpoint, data, size);
    // Negative on error so read_exact can distinguish "I/O error" from
    // "EOF / zero-byte read".
    return checkpoint_has_error(c->checkpoint) ? -1 : (int)size;
}

// ============================================================================
// Block I/O on the delta (any thread)
// ============================================================================

// One block of the delta at `pos`.  pread / pwrite, not the stream: they
// carry their own offset, so the disk thread and the emulator thread can
// both use the file.
static bool delta_pread(storage_t *s, off_t pos, void *buf) {
    return s->delta_fp && pread(fileno(s->delta_fp), buf, s->block_size, pos) == (ssize_t)s->block_size;
}

static bool delta_pwrite(storage_t *s, off_t pos, const void *buf) {
    return s->delta_fp && pwrite(fileno(s->delta_fp), buf, s->block_size, pos) == (ssize_t)s->block_size;
}

// Write a block to the delta at `pos`, journaling the committed data there
// first when the block was committed and has no preimage yet.  The emulator
// thread calls it for a write when no disk thread runs; the disk thread
// for every queued write when one does -- never both for one storage.
static status_t write_block_now(storage_t *s, uint32_t lba, off_t pos, const void *buf) {
    if (bitmap_test(s->committed_bitmap, lba) && !journal_has_lba(s, lba)) {
        uint8_t old[STORAGE_MAX_BLOCK_SIZE];
        if (!delta_pread(s, pos, old)) {
            LOG_ALERT("disk write failed: cannot read block %u's preimage from the delta %s: %s", lba, s->delta_path,
                      strerror(errno));
            return STATUS_E_IO;
        }
        status_t rc = journal_append(s, lba, old);
        if (rc != STATUS_OK) {
            LOG_ALERT("disk write failed: cannot journal block %u of %s (status %d)", lba, s->delta_path, rc);
            return rc;
        }
    }
    if (!delta_pwrite(s, pos, buf)) {
        LOG_ALERT("disk write failed: block %u to the delta %s: %s", lba, s->delta_path, strerror(errno));
        return STATUS_E_IO;
    }
    STAT_ADD(blocks_written, 1);
    return STATUS_OK;
}

// ============================================================================
// Write-behind (disk_io.h)
// ============================================================================

static wb_entry_t **wb_slot(storage_t *s, uint32_t lba) {
    wb_entry_t **pp = &s->wb_hash[lba % STORAGE_WB_BUCKETS];
    while (*pp && (*pp)->lba != lba)
        pp = &(*pp)->next_hash;
    return pp;
}

// Copy a queued block's newest data into `buf`: true when there is one.
// Any thread.
static bool wb_lookup(storage_t *s, uint32_t lba, void *buf) {
    if (!s->dio_id)
        return false; // never queued a write
    pthread_mutex_lock(&s->wb_mu);
    wb_entry_t *e = *wb_slot(s, lba);
    if (e)
        memcpy(buf, e->data, s->block_size);
    pthread_mutex_unlock(&s->wb_mu);
    return e != NULL;
}

// Queue a guest write for the disk thread.  Emulator thread.
static status_t wb_queue(storage_t *s, uint32_t lba, off_t pos, const void *buf) {
    pthread_mutex_lock(&s->wb_mu);
    if (s->wb_bytes >= STORAGE_WB_MAX && !s->wb_error) {
        STAT_ADD(wb_waits, 1);
        disk_io_kick();
        while (s->wb_bytes >= STORAGE_WB_MAX && !s->wb_error)
            pthread_cond_wait(&s->wb_cv, &s->wb_mu);
    }
    status_t err = s->wb_error;
    wb_entry_t **pp = wb_slot(s, lba);
    wb_entry_t *e = *pp;
    if (!err && !e) {
        e = calloc(1, sizeof(*e) + s->block_size);
        if (!e) {
            err = STATUS_E_NOMEM;
        } else {
            e->lba = lba;
            *pp = e;
            s->wb_bytes += sizeof(*e) + s->block_size;
        }
    }
    if (!err) {
        e->pos = pos;
        memcpy(e->data, buf, s->block_size);
        e->version++;
        if (!e->queued) {
            e->queued = true;
            e->next_queue = NULL;
            if (s->wb_tail)
                s->wb_tail->next_queue = e;
            else
                s->wb_head = e;
            s->wb_tail = e;
        }
        STAT_ADD(wb_queued, 1);
    }
    pthread_mutex_unlock(&s->wb_mu);
    if (!err)
        disk_io_kick();
    return err;
}

void storage_dio_write_back(storage_t *s, void (*written)(void *ctx, uint32_t lba), void *ctx) {
    uint8_t buf[STORAGE_MAX_BLOCK_SIZE];
    for (;;) {
        pthread_mutex_lock(&s->wb_mu);
        wb_entry_t *e = s->wb_error ? NULL : s->wb_head;
        if (!e) {
            pthread_mutex_unlock(&s->wb_mu);
            return;
        }
        s->wb_head = e->next_queue;
        if (!s->wb_head)
            s->wb_tail = NULL;
        e->queued = false;
        uint32_t version = e->version, lba = e->lba;
        off_t pos = e->pos;
        memcpy(buf, e->data, s->block_size);
        s->wb_inflight++;
        pthread_mutex_unlock(&s->wb_mu);

        status_t rc = write_block_now(s, lba, pos, buf);

        pthread_mutex_lock(&s->wb_mu);
        s->wb_inflight--;
        if (rc != STATUS_OK) {
            // The entry stays (reads keep seeing what the guest wrote); every
            // later write and the next commit fail
            s->wb_error = rc;
        } else if (e->version == version && !e->queued) {
            // Written as it stands: reads find it in the delta from now on
            wb_entry_t **pp = wb_slot(s, lba);
            *pp = e->next_hash;
            s->wb_bytes -= sizeof(*e) + s->block_size;
            free(e);
        }
        pthread_cond_broadcast(&s->wb_cv);
        pthread_mutex_unlock(&s->wb_mu);
        if (rc == STATUS_OK && written)
            written(ctx, lba);
    }
}

bool storage_dio_has_writes(storage_t *s) {
    pthread_mutex_lock(&s->wb_mu);
    bool any = s->wb_head != NULL && !s->wb_error;
    pthread_mutex_unlock(&s->wb_mu);
    return any;
}

// Wait until the disk thread has written every queued write of `s`: the
// delta and journal are then the emulator thread's again.  Emulator thread.
// The write-back's error, if one failed.
static status_t wb_drain(storage_t *s) {
    if (!s->dio_id)
        return STATUS_OK;
    pthread_mutex_lock(&s->wb_mu);
    if ((s->wb_head || s->wb_inflight) && !s->wb_error) {
        STAT_ADD(wb_drains, 1);
        disk_io_kick();
        while ((s->wb_head || s->wb_inflight) && !s->wb_error)
            pthread_cond_wait(&s->wb_cv, &s->wb_mu);
    }
    status_t rc = s->wb_error;
    pthread_mutex_unlock(&s->wb_mu);
    return rc;
}

// Forget every queued write and a write-back error: what a rollback or a
// restore does to uncommitted writes anyway.  After a drain.
static void wb_discard(storage_t *s) {
    if (!s->dio_id)
        return;
    pthread_mutex_lock(&s->wb_mu);
    for (int b = 0; b < STORAGE_WB_BUCKETS; b++) {
        for (wb_entry_t *e = s->wb_hash[b], *n; e; e = n) {
            n = e->next_hash;
            free(e);
        }
        s->wb_hash[b] = NULL;
    }
    s->wb_head = s->wb_tail = NULL;
    s->wb_bytes = 0;
    s->wb_error = STATUS_OK;
    pthread_cond_broadcast(&s->wb_cv);
    pthread_mutex_unlock(&s->wb_mu);
}

// Drain, then keep the disk thread off this storage (its read-ahead and
// index reads) while the caller rewrites the delta or its tables.
static status_t dio_exclusive_begin(storage_t *s) {
    status_t rc = wb_drain(s);
    pthread_mutex_lock(&s->dio_mu);
    return rc;
}

static void dio_exclusive_end(storage_t *s) {
    pthread_mutex_unlock(&s->dio_mu);
}

// True when this storage's writes go to the disk thread (registering it
// with the thread the first time).
static bool dio_on(storage_t *s) {
    if (!disk_io_running())
        return false;
    if (!s->dio_id)
        s->dio_id = disk_io_register(s);
    return s->dio_id != 0;
}

// ============================================================================
// The base cache
// ============================================================================

// chunk_fetch_fn: chunk `idx` of the base.
static int64_t base_fetch(void *ctx, uint64_t idx, uint8_t *buf, size_t cap) {
    storage_t *s = ctx;
    uint64_t size = source_size(s->base), off = idx * STORAGE_BASE_CHUNK;
    if (off >= size)
        return 0;
    size_t n = size - off < cap ? (size_t)(size - off) : cap;
    int rc = source_read_exact(s->base, off, buf, n);
    return rc != 0 ? rc : (int64_t)n;
}

// Bytes [off, off + len) of the base, a chunk at a time through the base
// cache (a long run straight from the base).  0 or a negative errno.
static int base_read(storage_t *s, uint64_t off, void *buf, size_t len) {
    if (!s->base_key || len >= STORAGE_BASE_DIRECT) {
        STAT_ADD(direct_reads, 1);
        return source_read_exact(s->base, off, buf, len);
    }
    uint8_t *out = buf;
    while (len) {
        uint64_t idx = off / STORAGE_BASE_CHUNK;
        size_t in = (size_t)(off % STORAGE_BASE_CHUNK);
        size_t n = STORAGE_BASE_CHUNK - in < len ? STORAGE_BASE_CHUNK - in : len;
        int how = CC_HIT;
        int64_t got = chunk_cache_get_traced(chunk_cache_images(), s->base_key, idx, STORAGE_BASE_CHUNK, in, out, n,
                                             base_fetch, s, &how);
        STAT_ADD(chunk_reads, 1);
        if (how == CC_FETCHED)
            STAT_ADD(chunk_fetches, 1);
        else if (how == CC_WAITED)
            STAT_ADD(chunk_waits, 1);
        if (got < 0)
            return (int)got;
        if ((size_t)got != n)
            return -EIO;
        out += n;
        off += n;
        len -= n;
    }
    return 0;
}

// ============================================================================
// The disk thread's side (storage_dio.h)
// ============================================================================

uint32_t storage_dio_block_size(const storage_t *s) {
    return s->block_size;
}

uint64_t storage_dio_block_count(const storage_t *s) {
    return s->block_count;
}

uint64_t storage_dio_base_size(storage_t *s) {
    return s->base ? source_size(s->base) : 0;
}

void storage_dio_lock(storage_t *s) {
    pthread_mutex_lock(&s->dio_mu);
}

void storage_dio_unlock(storage_t *s) {
    pthread_mutex_unlock(&s->dio_mu);
}

int storage_dio_prefetch(storage_t *s, uint64_t chunk, uint32_t n) {
    if (!s->base_key || n == 0)
        return 0;
    chunk_cache_t *c = chunk_cache_images();
    uint64_t size = source_size(s->base);
    uint64_t chunks = (size + STORAGE_BASE_CHUNK - 1) / STORAGE_BASE_CHUNK;
    if (chunk >= chunks)
        return 0;
    if (n > chunks - chunk)
        n = (uint32_t)(chunks - chunk);
    // Reserve the run of absent chunks from `chunk` (stopping at one held)
    uint32_t k = 0;
    while (k < n && chunk_cache_reserve(c, s->base_key, chunk + k))
        k++;
    if (k == 0)
        return 0;
    uint64_t off = chunk * STORAGE_BASE_CHUNK;
    size_t len =
        (size_t)(k * (uint64_t)STORAGE_BASE_CHUNK < size - off ? k * (uint64_t)STORAGE_BASE_CHUNK : size - off);
    uint8_t *buf = malloc(len);
    int rc = buf ? source_read_exact(s->base, off, buf, len) : -ENOMEM;
    for (uint32_t i = 0; i < k; i++) {
        size_t at = (size_t)i * STORAGE_BASE_CHUNK;
        if (rc == 0)
            chunk_cache_fill(c, s->base_key, chunk + i, buf + at,
                             len - at < STORAGE_BASE_CHUNK ? len - at : STORAGE_BASE_CHUNK);
        else
            chunk_cache_cancel(c, s->base_key, chunk + i);
    }
    free(buf);
    STAT_ADD(prefetch_reads, 1);
    return rc == 0 ? (int)k : rc;
}

// Bytes [off, off + len) of the base for the disk thread: through the base
// cache as read-ahead (never counted as the guest's), or straight from the
// base when the cache would not take the chunk.
static int base_read_dio(storage_t *s, uint64_t off, void *buf, size_t len) {
    uint8_t *out = buf;
    uint8_t *chunk = malloc(STORAGE_BASE_CHUNK);
    if (!chunk || !s->base_key) {
        free(chunk);
        return source_read_exact(s->base, off, buf, len);
    }
    int rc = 0;
    while (len && rc == 0) {
        uint64_t idx = off / STORAGE_BASE_CHUNK;
        size_t in = (size_t)(off % STORAGE_BASE_CHUNK);
        size_t n = STORAGE_BASE_CHUNK - in < len ? STORAGE_BASE_CHUNK - in : len;
        size_t have = 0;
        storage_dio_prefetch(s, idx, 1);
        if (chunk_cache_peek(chunk_cache_images(), s->base_key, idx, chunk, STORAGE_BASE_CHUNK, &have) &&
            have >= in + n)
            memcpy(out, chunk + in, n);
        else
            rc = source_read_exact(s->base, off, out, n);
        out += n;
        off += n;
        len -= n;
    }
    free(chunk);
    return rc;
}

int storage_dio_read(storage_t *s, uint64_t off, void *buf, size_t len) {
    uint32_t bs = s->block_size;
    uint8_t *out = buf;
    uint8_t blk[STORAGE_MAX_BLOCK_SIZE];
    while (len) {
        uint64_t lba = off / bs;
        size_t in = (size_t)(off % bs);
        size_t n = bs - in < len ? bs - in : len;
        if (lba >= s->block_count)
            return -EIO;
        if (bitmap_test(s->bitmap, (uint32_t)lba)) {
            // Written: the queue's copy, else the delta's
            if (!wb_lookup(s, (uint32_t)lba, blk)) {
                delta_layout_t l = layout_of(s);
                off_t pos = delta_pos(&l, lba);
                if (pos < 0 || !delta_pread(s, pos, blk))
                    return -EIO;
            }
            memcpy(out, blk + in, n);
        } else {
            // Unwritten: the run of the base up to the next written block
            size_t run = n;
            while (run < len) {
                uint64_t next = (off + run) / bs;
                if (next >= s->block_count || bitmap_test(s->bitmap, (uint32_t)next))
                    break;
                run += bs < len - run ? bs : len - run;
            }
            uint64_t bsize = s->base ? source_size(s->base) : 0;
            size_t avail = off < bsize ? (bsize - off < run ? (size_t)(bsize - off) : run) : 0;
            if (avail) {
                int rc = base_read_dio(s, off, out, avail);
                if (rc != 0)
                    return rc;
            }
            memset(out + avail, 0, run - avail); // past the base's end reads as zeros
            n = run;
        }
        out += n;
        off += n;
        len -= n;
    }
    return 0;
}

void storage_cache_stats(storage_cache_stats_t *out) {
    storage_cache_stats_t st;
    __atomic_load(&g_stats.chunk_reads, &st.chunk_reads, __ATOMIC_RELAXED);
    __atomic_load(&g_stats.chunk_fetches, &st.chunk_fetches, __ATOMIC_RELAXED);
    __atomic_load(&g_stats.chunk_waits, &st.chunk_waits, __ATOMIC_RELAXED);
    __atomic_load(&g_stats.direct_reads, &st.direct_reads, __ATOMIC_RELAXED);
    __atomic_load(&g_stats.prefetch_reads, &st.prefetch_reads, __ATOMIC_RELAXED);
    __atomic_load(&g_stats.wb_queued, &st.wb_queued, __ATOMIC_RELAXED);
    __atomic_load(&g_stats.blocks_written, &st.blocks_written, __ATOMIC_RELAXED);
    __atomic_load(&g_stats.wb_waits, &st.wb_waits, __ATOMIC_RELAXED);
    __atomic_load(&g_stats.wb_drains, &st.wb_drains, __ATOMIC_RELAXED);
    *out = st;
}

// ============================================================================
// Public API: Lifecycle
// ============================================================================

status_t storage_new(const storage_config_t *config, storage_t **out_storage) {
    if (!config || !out_storage || !config->delta_path || !config->journal_path)
        return STATUS_E_INVAL;
    // Block size must be word-aligned (the Lisa parallel bus is word-addressed)
    // and bounded so the journal/streaming stack buffers stay safe.  512 (flat
    // disks) and 532 (ProFile: 512 data + 20 inline tag) both pass.
    if (config->block_size < STORAGE_BLOCK_SIZE || config->block_size > STORAGE_MAX_BLOCK_SIZE ||
        (config->block_size % 4) != 0)
        return STATUS_E_INVAL;
    if (config->block_count == 0)
        return STATUS_E_INVAL;
    // LBAs are uint32_t internally — anything larger silently truncates
    // when an LBA is computed.
    if (config->block_count > UINT32_MAX)
        return STATUS_E_RANGE;

    storage_t *s = calloc(1, sizeof(storage_t));
    if (!s)
        return STATUS_E_NOMEM;
    pthread_mutex_init(&s->dio_mu, NULL);
    pthread_mutex_init(&s->wb_mu, NULL);
    pthread_cond_init(&s->wb_cv, NULL);

    s->block_count = config->block_count;
    s->block_size = config->block_size;
    s->delta_path = strdup(config->delta_path);
    s->journal_path = strdup(config->journal_path);
    s->bitmap_bytes = (size_t)((config->block_count + 7) / 8);
    status_t rc = STATUS_E_NOMEM; // what a `goto fail` reports

    // Allocate bitmaps
    s->bitmap = calloc(1, s->bitmap_bytes);
    s->committed_bitmap = calloc(1, s->bitmap_bytes);
    s->journaled = calloc(1, s->bitmap_bytes);
    if (!s->bitmap || !s->committed_bitmap || !s->journaled || !s->delta_path || !s->journal_path)
        goto fail;

    // The base (optional — NULL for a blank image).  Reads go through a
    // lock of its own: an export streams the base on the I/O worker while
    // the guest reads it here, and most sources are not thread-safe.
    if (config->base) {
        s->base = source_locked(config->base);
        if (!s->base)
            goto fail;
        // The base never changes (writes go to the delta), so its chunks are
        // cached by its key for as long as anything reads it
        const char *key = source_key(s->base);
        if (key && *key) {
            s->base_key = str_printf("%s#blk", key);
            if (!s->base_key)
                goto fail;
        }
    }

    if (config->lazy && access(config->delta_path, F_OK) != 0) {
        // Nothing on disk yet, and nothing is until the first write: the
        // layout of a fresh version-2 delta, in memory only.
        s->version = STORAGE_DELTA_VERSION;
        s->cluster_blocks = STORAGE_DELTA_CLUSTER_BLOCKS;
        rc = delta_layout_init(s);
        s->files_pending = true;
    } else {
        rc = storage_open_files(s);
    }
    if (rc != STATUS_OK)
        goto fail;

    // A base no other open disk reads starts with a cold cache: its key
    // (a host file's path, size and mtime to the second) cannot tell a file
    // rewritten in the same second, at the same size, from the old one.
    if (s->base_key) {
        bool shared = false;
        for (storage_t *o = g_live_storages; o && !shared; o = o->live_next)
            shared = o->base_key && strcmp(o->base_key, s->base_key) == 0;
        if (!shared)
            chunk_cache_drop_key(chunk_cache_images(), s->base_key);
    }
    live_add(s);
    *out_storage = s;
    return STATUS_OK;

fail:
    storage_delete(s);
    *out_storage = NULL;
    return rc;
}

status_t storage_delete(storage_t *storage) {
    if (!storage)
        return STATUS_OK;
    // The disk thread finishes the writes it holds, then lets go of the
    // storage (disk_io_unregister waits for what it is doing on it)
    if (wb_drain(storage) != STATUS_OK)
        LOG_ALERT("storage: %s closed with writes that could not be written back", storage->delta_path);
    if (storage->dio_id)
        disk_io_unregister(storage, storage->dio_id);
    for (int b = 0; b < STORAGE_WB_BUCKETS; b++)
        for (wb_entry_t *e = storage->wb_hash[b], *n; e; e = n) {
            n = e->next_hash;
            free(e);
        }
    pthread_mutex_destroy(&storage->dio_mu);
    pthread_mutex_destroy(&storage->wb_mu);
    pthread_cond_destroy(&storage->wb_cv);
    free(storage->base_key);
    live_remove(storage);
    free(storage->delta_path);
    free(storage->journal_path);
    source_release(storage->base);
    if (storage->delta_fp)
        fclose(storage->delta_fp);
    if (storage->journal_fp)
        fclose(storage->journal_fp);
    free(storage->bitmap);
    free(storage->committed_bitmap);
    free(storage->table);
    free(storage->committed_table);
    free(storage->journaled);
    free(storage);
    return STATUS_OK;
}

// ============================================================================
// Public API: Block I/O
// ============================================================================

bool storage_block_in_delta(const storage_t *storage, uint64_t lba) {
    if (!storage || lba >= storage->block_count)
        return false;
    return bitmap_test(storage->bitmap, (uint32_t)lba);
}

status_t storage_read_block(storage_t *storage, uint64_t offset, void *buffer) {
    if (!storage || !buffer)
        return STATUS_E_INVAL;
    if (offset % storage->block_size != 0)
        return STATUS_E_INVAL;

    uint64_t lba64 = offset / storage->block_size;
    if (lba64 >= storage->block_count)
        return STATUS_E_RANGE;
    uint32_t lba = (uint32_t)lba64;
    int rc;

    if (bitmap_test(storage->bitmap, lba)) {
        // Modified block -- one the disk thread has yet to write, else the delta
        if (wb_lookup(storage, lba, buffer))
            return STATUS_OK;
        delta_layout_t l = layout_of(storage);
        off_t pos = delta_pos(&l, lba);
        if (pos < 0 || !delta_pread(storage, pos, buffer)) {
            int e = errno;
            LOG_ALERT("disk read failed: block %u of the delta %s: %s", lba, storage->delta_path,
                      pos < 0 ? "no slot" : strerror(e));
            memset(buffer, 0, storage->block_size);
            return STATUS_E_IO;
        }
    } else if (storage->base) {
        // Unmodified block — read from the base.  A block the base does not
        // hold in full (a base shorter than the geometry) reads as zeros, as
        // the export stream serves it; a block it does hold and cannot read
        // is an error, as a failed delta read is, never silent zeros.
        uint64_t at = (uint64_t)block_pos(0, lba, storage->block_size);
        if (at + storage->block_size > source_size(storage->base)) {
            memset(buffer, 0, storage->block_size);
        } else if (base_read(storage, at, buffer, storage->block_size) != 0 &&
                   (rc = source_read_exact(storage->base, at, buffer, storage->block_size)) != 0) {
            // (a chunk that failed whole: this block alone, straight from the base)
            LOG_ALERT("disk read failed: block %u of the image %s: %s", lba, source_key(storage->base),
                      strerror(rc < 0 ? -rc : EIO));
            memset(buffer, 0, storage->block_size);
            return STATUS_E_IO;
        }
    } else {
        // No base file — unwritten block is zeros
        memset(buffer, 0, storage->block_size);
    }

    return STATUS_OK;
}

status_t storage_read_blocks(storage_t *storage, uint64_t offset, void *buffer, size_t count) {
    if (!storage || (!buffer && count))
        return STATUS_E_INVAL;
    if (offset % storage->block_size != 0)
        return STATUS_E_INVAL;
    uint64_t first = offset / storage->block_size;
    if (first > storage->block_count || count > storage->block_count - first)
        return STATUS_E_RANGE;

    uint8_t *out = buffer;
    size_t bs = storage->block_size;
    size_t i = 0;
    while (i < count) {
        uint32_t lba = (uint32_t)(first + i);
        if (!storage->base || bitmap_test(storage->bitmap, lba)) {
            // A modified block (the delta), or a blank disk's zeros.
            if (storage_read_block(storage, (uint64_t)lba * bs, out + i * bs) != STATUS_OK)
                return STATUS_E_IO;
            i++;
            continue;
        }
        // The run of unmodified blocks from here: one read of the base.  A
        // run the base cannot serve whole (a short base, a failed read) is
        // read again block by block, so each block reads exactly as
        // storage_read_block reads it.
        size_t run = 1;
        while (i + run < count && !bitmap_test(storage->bitmap, lba + (uint32_t)run))
            run++;
        if (base_read(storage, (uint64_t)block_pos(0, lba, bs), out + i * bs, run * bs) != 0) {
            for (size_t k = 0; k < run; k++)
                if (storage_read_block(storage, (uint64_t)(lba + k) * bs, out + (i + k) * bs) != STATUS_OK)
                    return STATUS_E_IO;
        }
        i += run;
    }
    // What the guest read, for the disk thread's read-ahead
    if (count && dio_on(storage))
        disk_io_note_read(storage->dio_id, first, count);
    return STATUS_OK;
}

status_t storage_write_block(storage_t *storage, uint64_t offset, const void *buffer) {
    if (!storage || !buffer)
        return STATUS_E_INVAL;
    if (offset % storage->block_size != 0)
        return STATUS_E_INVAL;

    uint64_t lba64 = offset / storage->block_size;
    if (lba64 >= storage->block_count)
        return STATUS_E_RANGE;
    uint32_t lba = (uint32_t)lba64;

    // An export in flight reads the delta through its own handle from a
    // bitmap it copied: a write now would tear its copy.  Refused, as a
    // drive being copied refuses.
    if (storage->export_locks > 0) {
        LOG_ALERT("disk write refused: block %u of %s while the drive is being exported", lba, storage->delta_path);
        return STATUS_ERROR;
    }

    status_t frc = storage_files_ready(storage);
    if (frc != STATUS_OK) {
        LOG_ALERT("disk write failed: cannot create the delta %s: %s", storage->delta_path, strerror(errno));
        return frc;
    }

    // Where the block goes.  The first write to any block of a cluster
    // gives the cluster the next slot at the end of the data area; a
    // committed block's cluster is committed too, so its slot is stable and
    // the preimage below is read from where the replay will write it.
    delta_layout_t l = layout_of(storage);
    off_t pos = delta_pos(&l, lba);
    if (pos < 0) {
        if (storage->slots_used >= UINT32_MAX)
            return STATUS_E_RANGE;
        storage->table[lba / storage->cluster_blocks] = (uint32_t)++storage->slots_used;
        storage->bitmap_dirty = true;
        pos = delta_pos(&l, lba);
    }

    // The data: queued for the disk thread, which journals the committed
    // preimage and writes the block behind the guest (reads see the queued
    // copy meanwhile), or written here and now when no disk thread runs.
    status_t rc = dio_on(storage) ? wb_queue(storage, lba, pos, buffer) : write_block_now(storage, lba, pos, buffer);
    if (rc != STATUS_OK)
        return rc;

    // Update the bitmap in memory only.  The delta's on-disk bitmap changes
    // at the next commit, which waits for the disk thread's queue to empty,
    // so the bitmap on disk never names a block that is not on disk.
    bitmap_set(storage->bitmap, lba);
    storage->bitmap_dirty = true;

    return STATUS_OK;
}

// ============================================================================
// Public API: Rollback
// ============================================================================

// Truncate the journal.  If ftruncate fails, journal_count is left alone so
// the in-memory index still matches whatever stayed on disk.
static status_t journal_clear(storage_t *storage) {
    if (storage->journal_fp) {
        int fd = fileno(storage->journal_fp);
        if (fd >= 0 && ftruncate(fd, 0) != 0) {
            LOG(0, "storage: ftruncate failed on journal (errno=%d); keeping in-memory index", errno);
            return STATUS_E_IO;
        }
        fseeko(storage->journal_fp, 0, SEEK_SET);
    }
    if (storage->journal_count)
        memset(storage->journaled, 0, storage->bitmap_bytes);
    storage->journal_count = 0;
    return STATUS_OK;
}

// True when anything was written since the last commit.
static bool uncommitted(const storage_t *s) {
    return s->journal_count > 0 || s->bitmap_dirty || s->slots_used != s->slots_committed;
}

static status_t apply_rollback(storage_t *storage);

status_t storage_apply_rollback(storage_t *storage) {
    if (!storage)
        return STATUS_E_INVAL;
    // (a write-back error still rolls back: the rollback is what undoes it)
    (void)dio_exclusive_begin(storage);
    wb_discard(storage);
    status_t rc = apply_rollback(storage);
    dio_exclusive_end(storage);
    return rc;
}

static status_t apply_rollback(storage_t *storage) {
    if (!uncommitted(storage))
        return STATUS_OK;

    // Replay journal: restore preimages to delta.  Every journaled block was
    // committed, so its cluster's slot is committed and unchanged.
    if (storage->journal_count > 0 && fseeko(storage->journal_fp, 0, SEEK_SET) != 0)
        return STATUS_E_IO;
    delta_layout_t l = layout_of(storage);
    for (size_t i = 0; i < storage->journal_count; i++) {
        uint8_t le[4];
        uint8_t data[STORAGE_MAX_BLOCK_SIZE];

        if (fread(le, sizeof(le), 1, storage->journal_fp) != 1)
            return STATUS_E_IO;
        uint32_t lba = RD_LE32(le);
        if (fread(data, storage->block_size, 1, storage->journal_fp) != 1)
            return STATUS_E_IO;

        // journal_load_index admitted only in-range blocks, but this reads
        // the file again: never write a block outside the device.
        if (lba >= storage->block_count)
            return STATUS_E_INVAL;
        // Write preimage back to delta
        off_t pos = delta_pos(&l, lba);
        if (pos < 0 || fseeko(storage->delta_fp, pos, SEEK_SET) != 0 ||
            fwrite(data, storage->block_size, 1, storage->delta_fp) != 1)
            return STATUS_E_IO;
    }

    // Restore bitmap and tables to the committed state; the slots allocated
    // since hold only blocks the committed bitmap does not name, so they go
    // wholesale.
    memcpy(storage->bitmap, storage->committed_bitmap, storage->bitmap_bytes);
    if (storage->version == STORAGE_DELTA_VERSION) {
        memcpy(storage->table, storage->committed_table, storage->table_bytes);
        storage->slots_used = storage->slots_committed;
        status_t rc = delta_truncate_slots(storage);
        if (rc != STATUS_OK)
            return rc;
    }

    // Flush bitmaps and truncate journal
    status_t rc = delta_flush_bitmaps(storage);
    if (rc != STATUS_OK)
        return rc;
    storage->bitmap_dirty = false;
    return journal_clear(storage);
}

// Make the current state the committed one, in memory and on disk.
static status_t commit_state(storage_t *storage) {
    memcpy(storage->committed_bitmap, storage->bitmap, storage->bitmap_bytes);
    if (storage->version == STORAGE_DELTA_VERSION) {
        memcpy(storage->committed_table, storage->table, storage->table_bytes);
        storage->slots_committed = storage->slots_used;
    }
    status_t rc = delta_flush_bitmaps(storage);
    if (rc != STATUS_OK)
        return rc;
    storage->bitmap_dirty = false;
    return journal_clear(storage);
}

status_t storage_clear_rollback(storage_t *storage) {
    if (!storage)
        return STATUS_E_INVAL;
    // The commit is a barrier: every write the disk thread holds is on disk
    // before the bitmaps that name them are, and before the journal that
    // protects them is cut.
    status_t rc = wb_drain(storage);
    if (rc != STATUS_OK)
        return rc;
    // Only do OPFS I/O if something changed since last commit.
    // This makes back-to-back checkpoints with no intervening writes free.
    if (!uncommitted(storage))
        return STATUS_OK;
    return commit_state(storage);
}

// ============================================================================
// Public API: Checkpointing
// ============================================================================

status_t storage_checkpoint(storage_t *storage, checkpoint_t *checkpoint) {
    if (!storage)
        return STATUS_E_INVAL;

    // A commit without a checkpoint stream is storage_clear_rollback.
    if (!checkpoint)
        return STATUS_E_INVAL;
    // A consolidated payload streams the delta: everything queued first
    status_t wrc = wb_drain(storage);
    if (wrc != STATUS_OK)
        return wrc;

    // Write snapshot header
    storage_snapshot_header_t header = {0};
    header.version = STORAGE_SNAPSHOT_VERSION;
    header.has_data = (checkpoint_get_kind(checkpoint) == CHECKPOINT_KIND_CONSOLIDATED) ? 1 : 0;
    header.block_count = storage->block_count;
    header.block_size = storage->block_size;
    uint8_t h[STORAGE_SNAPSHOT_HEADER_BYTES] = {0};
    WR_LE32(h, header.version);
    h[4] = header.has_data;
    WR_LE64(h + 8, header.block_count);
    WR_LE32(h + 16, header.block_size);
    system_write_checkpoint_data(checkpoint, h, sizeof(h));
    if (checkpoint_has_error(checkpoint))
        return STATUS_ERROR;

    if (header.has_data) {
        // Consolidated: stream all blocks
        checkpoint_stream_ctx_t ctx = {checkpoint};
        status_t rc = storage_save_state(storage, &ctx, checkpoint_storage_write_cb);
        if (rc != STATUS_OK)
            return rc;
    } else {
        // Quick: the current bitmap, then where the delta keeps those blocks
        // -- blocks per cluster (0 for a v1 delta), slots in use and the
        // cluster table -- which the commit below makes the delta's own.
        system_write_checkpoint_data(checkpoint, storage->bitmap, storage->bitmap_bytes);
        uint32_t cb = storage->version == STORAGE_DELTA_VERSION ? storage->cluster_blocks : 0;
        uint8_t le[8];
        WR_LE32(le, cb);
        system_write_checkpoint_data(checkpoint, le, 4);
        WR_LE64(le, storage->slots_used);
        system_write_checkpoint_data(checkpoint, le, 8);
        if (cb)
            system_write_checkpoint_data(checkpoint, storage->table, storage->table_bytes);
        if (checkpoint_has_error(checkpoint))
            return STATUS_ERROR;
    }

    return storage_clear_rollback(storage);
}

// Read a quick payload's layout fields after its bitmap.  The table goes to
// `table` (table_bytes of it) when non-NULL, else is skipped.
static status_t read_quick_layout(checkpoint_t *checkpoint, uint64_t block_count, uint32_t *cb, uint64_t *slots,
                                  uint32_t *table, size_t table_bytes) {
    uint8_t le[8];
    system_read_checkpoint_data(checkpoint, le, 4);
    *cb = RD_LE32(le);
    system_read_checkpoint_data(checkpoint, le, 8);
    *slots = RD_LE64(le);
    if (checkpoint_has_error(checkpoint))
        return STATUS_ERROR;
    if (!*cb)
        return STATUS_OK;
    if (*cb > (1u << 20))
        return STATUS_E_INVAL;
    size_t n = (size_t)((block_count + *cb - 1) / *cb) * sizeof(uint32_t);
    if (table && n != table_bytes)
        return STATUS_E_INVAL;
    uint32_t *buf = table ? table : malloc(n ? n : 1);
    if (!buf)
        return STATUS_E_NOMEM;
    system_read_checkpoint_data(checkpoint, buf, n);
    if (!table)
        free(buf);
    return checkpoint_has_error(checkpoint) ? STATUS_ERROR : STATUS_OK;
}

// Helper: skip/discard snapshot data from a checkpoint stream
static status_t storage_skip_snapshot(checkpoint_t *checkpoint, const storage_snapshot_header_t *header) {
    // The header is the checkpoint's word, and nothing else bounds it here: a
    // block size past the discard buffer below would read past it on the
    // stack, and a block count past what storage_new accepts sizes the
    // bitmap allocation.  storage_new refuses either geometry, so no
    // checkpoint this emulator wrote carries one.
    if (header->block_size < STORAGE_BLOCK_SIZE || header->block_size > STORAGE_MAX_BLOCK_SIZE ||
        header->block_count > UINT32_MAX) {
        LOG(0, "storage: snapshot geometry %" PRIu64 "x%u is out of range", header->block_count, header->block_size);
        return STATUS_E_INVAL;
    }
    if (header->has_data) {
        // Skip all block data (the geometry was bounded above)
        uint8_t discard[STORAGE_MAX_BLOCK_SIZE];
        for (uint64_t i = 0; i < header->block_count; i++) {
            system_read_checkpoint_data(checkpoint, discard, header->block_size);
            if (checkpoint_has_error(checkpoint))
                return STATUS_ERROR;
        }
    } else {
        // Skip bitmap
        size_t bm = (size_t)((header->block_count + 7) / 8);
        uint8_t *discard = malloc(bm);
        if (!discard)
            return STATUS_E_NOMEM;
        system_read_checkpoint_data(checkpoint, discard, bm);
        free(discard);
        if (checkpoint_has_error(checkpoint))
            return STATUS_ERROR;
        uint32_t cb;
        uint64_t slots;
        return read_quick_layout(checkpoint, header->block_count, &cb, &slots, NULL, 0);
    }
    return STATUS_OK;
}

static status_t restore_quick(storage_t *storage, checkpoint_t *checkpoint, const storage_snapshot_header_t *hdr);

status_t storage_restore_from_checkpoint(storage_t *storage, checkpoint_t *checkpoint) {
    if (!checkpoint)
        return STATUS_E_INVAL;

    // Read snapshot header
    uint8_t h[STORAGE_SNAPSHOT_HEADER_BYTES];
    system_read_checkpoint_data(checkpoint, h, sizeof(h));
    if (checkpoint_has_error(checkpoint))
        return STATUS_ERROR;
    storage_snapshot_header_t header = {
        .version = RD_LE32(h), .has_data = h[4], .block_count = RD_LE64(h + 8), .block_size = RD_LE32(h + 16)};
    if (header.version != STORAGE_SNAPSHOT_VERSION) {
        LOG(0, "storage: snapshot version mismatch (got %u, expected %u)", header.version, STORAGE_SNAPSHOT_VERSION);
        return STATUS_E_INVAL;
    }

    // NULL storage — consume and discard
    if (!storage)
        return storage_skip_snapshot(checkpoint, &header);

    // Validate geometry
    if (header.block_count != storage->block_count || header.block_size != storage->block_size) {
        LOG(0, "storage: geometry mismatch (snapshot %" PRIu64 "x%u, storage %" PRIu64 "x%u)", header.block_count,
            header.block_size, storage->block_count, storage->block_size);
        return STATUS_E_INVAL;
    }

    if (header.has_data) {
        // Consolidated: load all blocks
        checkpoint_stream_ctx_t ctx = {checkpoint};
        return storage_load_state(storage, &ctx, checkpoint_storage_read_cb);
    }
    (void)dio_exclusive_begin(storage); // the rollback below undoes a failed write-back too
    wb_discard(storage);
    status_t qrc = restore_quick(storage, checkpoint, &header);
    dio_exclusive_end(storage);
    return qrc;
}

// A quick checkpoint's restore (storage_restore_from_checkpoint), with the
// disk thread kept off the storage.
static status_t restore_quick(storage_t *storage, checkpoint_t *checkpoint, const storage_snapshot_header_t *hdr) {
    storage_snapshot_header_t header = *hdr;

    // Quick checkpoint: the delta may have been modified AFTER the checkpoint
    // was saved (the emulator kept running).  The journal has preimages for
    // those post-checkpoint overwrites, and the slots allocated since are
    // past the committed high-water mark.  Roll back first to restore the
    // delta to its committed (= checkpoint-time) state before applying the
    // checkpoint's bitmap and table.
    status_t rc = apply_rollback(storage);
    if (rc != STATUS_OK)
        return rc;

    // Now read the checkpoint bitmap and layout and set them as current
    system_read_checkpoint_data(checkpoint, storage->bitmap, storage->bitmap_bytes);
    if (checkpoint_has_error(checkpoint))
        return STATUS_ERROR;
    uint32_t cb = 0;
    uint64_t slots = 0;
    bool v2 = storage->version == STORAGE_DELTA_VERSION;
    rc = read_quick_layout(checkpoint, header.block_count, &cb, &slots, v2 ? storage->table : NULL,
                           storage->table_bytes);
    if (rc != STATUS_OK)
        return rc;
    if (cb != (v2 ? storage->cluster_blocks : 0) || (v2 && slots > storage->slots_committed)) {
        LOG(0,
            "storage: checkpoint's delta layout does not match the delta (clusters %u/%u, slots %" PRIu64 "/%" PRIu64
            ")",
            cb, v2 ? storage->cluster_blocks : 0, slots, storage->slots_committed);
        memcpy(storage->bitmap, storage->committed_bitmap, storage->bitmap_bytes);
        if (v2)
            memcpy(storage->table, storage->committed_table, storage->table_bytes);
        return STATUS_E_INVAL;
    }
    if (v2) {
        for (uint64_t c = 0; c < storage->cluster_count; c++)
            if (storage->table[c] > slots) {
                memcpy(storage->table, storage->committed_table, storage->table_bytes);
                memcpy(storage->bitmap, storage->committed_bitmap, storage->bitmap_bytes);
                return STATUS_E_INVAL;
            }
        storage->slots_used = slots;
        rc = delta_truncate_slots(storage);
        if (rc != STATUS_OK)
            return rc;
    }

    // Commit: the delta data now matches this bitmap
    return commit_state(storage);
}

// ============================================================================
// Public API: Streaming
// ============================================================================

// Where a block's data comes from.  This is the axis runs are coalesced
// along: consecutive blocks with the same source sit contiguously in the same
// file, so they can be read in one call.
typedef enum {
    BLOCK_SRC_DELTA, // modified — read from the delta
    BLOCK_SRC_BASE, // unmodified — read from the base image
    BLOCK_SRC_ZERO, // unmodified with no base file — reads as zeros
} block_src_t;

// The read side an export streams from: the live storage's own handles
// (the checkpoint, on the emulator thread) or a view's copies (an export on
// the I/O worker).
typedef struct {
    source_t *base;
    FILE *delta_fp;
    const uint8_t *bitmap;
    uint64_t block_count;
    uint32_t block_size;
    delta_layout_t layout; // where the delta keeps each modified block
} block_src_view_t;

static block_src_t block_source(const block_src_view_t *s, uint64_t block) {
    if (bitmap_test(s->bitmap, (uint32_t)block))
        return BLOCK_SRC_DELTA;
    return s->base ? BLOCK_SRC_BASE : BLOCK_SRC_ZERO;
}

// Stream every block through write_cb.  A status_t, or -ECANCELED when
// `cancellable` and the I/O job was cancelled.
static int stream_blocks(const block_src_view_t *storage, void *context, storage_write_callback_t write_cb,
                         bool cancellable) {
    // Chunk sized in whole blocks.  If the staging allocation fails, fall back
    // to a single block so a memory-starved host still exports, just slowly.
    uint64_t chunk_blocks = STORAGE_STREAM_CHUNK_BYTES / storage->block_size;
    if (chunk_blocks == 0)
        chunk_blocks = 1;
    uint8_t *buffer = malloc((size_t)chunk_blocks * storage->block_size);
    if (!buffer) {
        chunk_blocks = 1;
        buffer = malloc(storage->block_size);
        if (!buffer)
            return STATUS_E_NOMEM;
    }

    int rc = STATUS_OK;
    uint64_t block = 0;
    while (block < storage->block_count) {
        if (cancellable && io_check_cancelled()) {
            rc = -ECANCELED;
            break;
        }
        // Extend the run while the source stays the same, capped by the chunk.
        block_src_t src = block_source(storage, block);
        uint64_t max_run = storage->block_count - block;
        if (max_run > chunk_blocks)
            max_run = chunk_blocks;
        // A delta run also has to stay contiguous in the file: in a v2
        // delta, consecutive clusters sit wherever their slots were given.
        off_t pos = src == BLOCK_SRC_DELTA ? delta_pos(&storage->layout, block) : 0;
        uint64_t run = 1;
        while (run < max_run && block_source(storage, block + run) == src &&
               (src != BLOCK_SRC_DELTA ||
                delta_pos(&storage->layout, block + run) == pos + (off_t)(run * storage->block_size)))
            run++;

        size_t run_bytes = (size_t)run * storage->block_size;

        if (src == BLOCK_SRC_ZERO) {
            memset(buffer, 0, run_bytes);
        } else if (src == BLOCK_SRC_DELTA) {
            // The delta is written a block at a time and every bit-set
            // block therefore lies within EOF, so a short read there is
            // real corruption.
            size_t got = 0;
            if (pos >= 0 && fseeko(storage->delta_fp, pos, SEEK_SET) == 0)
                got = fread(buffer, 1, run_bytes, storage->delta_fp);
            if (got < run_bytes) {
                rc = STATUS_E_IO;
                break;
            }
        } else {
            // The base: the whole blocks of the run it holds must read,
            // exactly as storage_read_block reads them.  A block past the
            // base's end (a base shorter than the geometry, or its
            // trailing partial block) is blank media and streams as
            // zeros; a block the base holds and cannot read (a corrupt
            // compressed chunk, a host I/O error) fails the stream -- an
            // export or checkpoint never embeds zeros in its place.
            uint64_t at = block_pos(0, block, storage->block_size);
            uint64_t size = source_size(storage->base);
            uint64_t held64 = at < size ? size - at : 0;
            size_t held = held64 < run_bytes ? (size_t)held64 : run_bytes;
            held -= held % storage->block_size;
            if (held && source_read_exact(storage->base, at, buffer, held) != 0) {
                LOG(0, "storage: base unreadable within blocks %" PRIu64 "..%" PRIu64 "; stream abandoned", block,
                    block + held / storage->block_size - 1);
                rc = STATUS_E_IO;
                break;
            }
            memset(buffer + held, 0, run_bytes - held);
        }

        // One callback per block, not per run: the checkpoint stream is a
        // record format whose reader asserts each record's size, and
        // storage_load_state pulls it back a block at a time.
        for (uint64_t i = 0; i < run; i++) {
            if (write_cb(context, buffer + (size_t)i * storage->block_size, storage->block_size) != 0) {
                rc = STATUS_ERROR;
                break;
            }
        }
        if (rc != STATUS_OK)
            break;
        block += run;
        if (cancellable)
            io_report_progress(block * storage->block_size, storage->block_count * storage->block_size);
    }

    free(buffer);
    return rc;
}

status_t storage_save_state(storage_t *storage, void *context, storage_write_callback_t write_cb) {
    if (!storage || !context || !write_cb)
        return STATUS_E_INVAL;
    status_t wrc = wb_drain(storage);
    if (wrc != STATUS_OK)
        return wrc;
    block_src_view_t v = {
        .base = storage->base,
        .delta_fp = storage->delta_fp,
        .bitmap = storage->bitmap,
        .block_count = storage->block_count,
        .block_size = storage->block_size,
        .layout = layout_of(storage),
    };
    // Not cancellable, so the result is always a status_t
    return (status_t)stream_blocks(&v, context, write_cb, false);
}

// === Export views ============================================================

struct storage_export_view {
    block_src_view_t src;
    uint8_t *bitmap_copy;
    uint32_t *table_copy; // v2: the cluster table, as the bitmap
    storage_t *storage; // locked; checked against the live registry at end
};

bool storage_export_locked(const storage_t *storage) {
    return storage && storage->export_locks > 0;
}

storage_export_view_t *storage_export_view_begin(storage_t *storage) {
    if (!storage)
        return NULL;
    // What the guest wrote so far is in the delta file once the disk thread
    // has written it; the bitmap copy names those blocks.
    if (wb_drain(storage) != STATUS_OK)
        return NULL;
    storage_export_view_t *v = calloc(1, sizeof *v);
    if (!v)
        return NULL;
    if (storage->delta_fp)
        fflush(storage->delta_fp);
    v->bitmap_copy = malloc(storage->bitmap_bytes);
    if (!v->bitmap_copy) {
        free(v);
        return NULL;
    }
    memcpy(v->bitmap_copy, storage->bitmap, storage->bitmap_bytes);
    v->src.bitmap = v->bitmap_copy;
    v->src.block_count = storage->block_count;
    v->src.block_size = storage->block_size;
    v->src.layout = layout_of(storage);
    if (v->src.layout.cluster_blocks) {
        v->table_copy = malloc(storage->table_bytes);
        if (!v->table_copy) {
            free(v->bitmap_copy);
            free(v);
            return NULL;
        }
        memcpy(v->table_copy, storage->table, storage->table_bytes);
        v->src.layout.table = v->table_copy;
    }
    // The base source is shared (its reads are locked); the delta gets a
    // handle of its own.
    v->src.base = source_retain(storage->base);
    // A lazy instance nothing has written has no delta file: every block
    // comes from the base, and the (all-clear) bitmap never asks for one.
    v->src.delta_fp = storage->delta_fp ? fopen(storage->delta_path, "rb") : NULL;
    if (storage->delta_fp && !v->src.delta_fp) {
        source_release(v->src.base);
        free(v->bitmap_copy);
        free(v->table_copy);
        free(v);
        return NULL;
    }
    v->storage = storage;
    storage->export_locks++;
    return v;
}

int storage_export_view_write(storage_export_view_t *v, void *context, storage_write_callback_t write_cb) {
    if (!v || !context || !write_cb)
        return STATUS_E_INVAL;
    return stream_blocks(&v->src, context, write_cb, true);
}

void storage_export_view_end(storage_export_view_t *v) {
    if (!v)
        return;
    source_release(v->src.base);
    if (v->src.delta_fp)
        fclose(v->src.delta_fp);
    free(v->bitmap_copy);
    free(v->table_copy);
    if (v->storage && live_has(v->storage) && v->storage->export_locks > 0)
        v->storage->export_locks--;
    free(v);
}

static status_t read_exact(storage_read_callback_t read_cb, void *context, void *buf, size_t size) {
    int got = read_cb(context, buf, size);
    return (got == (int)size) ? STATUS_OK : STATUS_ERROR;
}

// The base's blocks [first, first + n) into `buf`, a run at a time, for
// storage_load_state's comparison.  A block the base does not wholly hold
// reads as zeros -- what storage_read_block reads there -- and so does one
// whose read fails, as when each block was read on its own.  One read per
// run, not per block: under WasmFS/OPFS every read is a call to the browser's
// storage thread, and a block at a time made loading a saved checkpoint of a
// 10 MB disk 20,480 of them (S1018-32).
static void read_base_run(storage_t *storage, uint64_t first, uint64_t n, uint8_t *buf) {
    const uint32_t bs = storage->block_size;
    memset(buf, 0, (size_t)n * bs);
    if (!storage->base)
        return;
    uint64_t off = first * bs;
    uint64_t size = source_size(storage->base);
    uint64_t whole = size > off ? (size - off) / bs : 0;
    if (whole > n)
        whole = n;
    if (whole && source_read_exact(storage->base, off, buf, (size_t)(whole * bs)) == 0)
        return;
    // The run would not read whole: block by block, as before.
    memset(buf, 0, (size_t)n * bs);
    for (uint64_t i = 0; i < whole; i++)
        if (source_read_exact(storage->base, off + i * bs, buf + (size_t)i * bs, bs) != 0)
            memset(buf + (size_t)i * bs, 0, bs);
}

static status_t load_state(storage_t *storage, void *context, storage_read_callback_t read_cb);

status_t storage_load_state(storage_t *storage, void *context, storage_read_callback_t read_cb) {
    if (!storage || !context || !read_cb)
        return STATUS_E_INVAL;
    (void)dio_exclusive_begin(storage); // (the state loaded replaces whatever a failed write-back left)
    wb_discard(storage);
    status_t rc = load_state(storage, context, read_cb);
    dio_exclusive_end(storage);
    return rc;
}

static status_t load_state(storage_t *storage, void *context, storage_read_callback_t read_cb) {
    status_t frc = storage_files_ready(storage);
    if (frc != STATUS_OK)
        return frc;

    // The stream yields a block at a time, but the delta is written a run at
    // a time: a seek and a write per block was a filesystem call per 512
    // bytes, which under WasmFS/OPFS made opening a Save State of a machine
    // with a hard disk take minutes.  A run is blocks whose delta positions
    // are contiguous, capped at the streaming chunk; if the staging
    // allocation fails, runs fall back to a single block.
    uint64_t chunk_blocks = STORAGE_STREAM_CHUNK_BYTES / storage->block_size;
    if (chunk_blocks == 0)
        chunk_blocks = 1;
    uint8_t one_block[STORAGE_MAX_BLOCK_SIZE];
    uint8_t one_base_block[STORAGE_MAX_BLOCK_SIZE];
    uint8_t *buffer = malloc((size_t)chunk_blocks * storage->block_size);
    // The base, read a run of the same length at a time to compare against.
    uint8_t *base_run = buffer ? malloc((size_t)chunk_blocks * storage->block_size) : NULL;
    if (!buffer || !base_run) {
        free(buffer);
        free(base_run);
        buffer = one_block;
        base_run = one_base_block;
        chunk_blocks = 1;
    }
    uint64_t base_first = 0, base_count = 0; // the blocks base_run holds

    status_t rc = STATUS_OK;
    uint64_t run = 0; // blocks staged in buffer
    off_t run_pos = 0; // delta position of the run's first block
    uint8_t incoming[STORAGE_MAX_BLOCK_SIZE];
    for (uint64_t block = 0; block < storage->block_count; block++) {
        if (read_exact(read_cb, context, incoming, storage->block_size) != STATUS_OK) {
            rc = STATUS_ERROR;
            break;
        }

        // A block that reads the same from the base (zeros where there is
        // none, as storage_read_block reads it) stays unmodified: only what
        // differs goes into the delta.  Every block used to be written, so
        // opening a Save State made a delta as large as the whole disk -- a
        // 500 MB disk took 500 MB of the browser's storage per restore, and
        // the second restore of a big machine ran out of quota and failed.
        if (block >= base_first + base_count) {
            base_first = block;
            base_count = storage->block_count - block < chunk_blocks ? storage->block_count - block : chunk_blocks;
            read_base_run(storage, base_first, base_count, base_run);
        }
        const uint8_t *original = base_run + (size_t)(block - base_first) * storage->block_size;
        if (memcmp(incoming, original, storage->block_size) == 0) {
            bitmap_clear(storage->bitmap, (uint32_t)block);
            continue;
        }

        // Where this block goes (a v2 delta gives each cluster a slot as it goes)
        delta_layout_t l = layout_of(storage);
        off_t pos = delta_pos(&l, block);
        if (pos < 0) {
            storage->table[block / storage->cluster_blocks] = (uint32_t)++storage->slots_used;
            pos = delta_pos(&l, block);
        }

        // Write out the staged run when this block does not extend it
        if (run && (run == chunk_blocks || pos != run_pos + (off_t)(run * storage->block_size))) {
            if (fseeko(storage->delta_fp, run_pos, SEEK_SET) != 0 ||
                fwrite(buffer, storage->block_size, run, storage->delta_fp) != run) {
                rc = STATUS_E_IO;
                break;
            }
            run = 0;
        }
        if (!run)
            run_pos = pos;

        memcpy(buffer + (size_t)run * storage->block_size, incoming, storage->block_size);
        run++;
        bitmap_set(storage->bitmap, (uint32_t)block);
    }
    if (rc == STATUS_OK && run &&
        (fseeko(storage->delta_fp, run_pos, SEEK_SET) != 0 ||
         fwrite(buffer, storage->block_size, run, storage->delta_fp) != run))
        rc = STATUS_E_IO;

    if (buffer != one_block) {
        free(buffer);
        free(base_run);
    }
    if (rc != STATUS_OK)
        return rc;

    // Commit: bitmaps → delta, clear journal
    return commit_state(storage);
}

// ============================================================================
// Public API: Maintenance
// ============================================================================

status_t storage_tick(storage_t *storage) {
    (void)storage;
    return STATUS_OK;
}
