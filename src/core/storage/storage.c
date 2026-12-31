// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// storage.c
// Delta-file storage engine implementation.
//
// Layout of a delta file (version 2, what every new delta is):
//   [0..63]                      Header (magic, version, block_count, block_size,
//                                cluster_blocks, cluster_count, slots, clean mark,
//                                log mark, generation the journal must reach,
//                                commit generation)
//   [64 .. +bm]                  Current bitmap (1 bit per block)
//   [.. +bm]                     Committed bitmap
//   [.. +4*C]                    Current cluster table (u32 per cluster: 0 = no slot, k = slot k-1)
//   [.. +4*C]                    Committed cluster table
//   [data_offset ..]             Slots of cluster_blocks blocks each, in any order
//
// A block's data lives in the slot its cluster has, so the file grows with
// what the guest wrote, not with the highest block it wrote: the browser
// charges a file's logical length against the origin's quota, holes and all.
//
// Nothing a commit can still need is overwritten.  A write to a block the
// last commit names moves its cluster to another slot (copy on write), and
// the slot it leaves is used again only when no commit that can still be
// asked for names it.  A commit is one record appended to the journal, after
// the slots it names are on the disk: what changed in the committed bitmap
// and table, under a checksum.  The file's own tables are the base those
// records apply to; they are rewritten (delta_fold) when the journal has
// grown, and only from commits the journal still holds in full.
//
// So at every instant the disk is at the last commit whose record is whole,
// and at any earlier one back to the last published (storage_published).
//
// Journal format: records, each
//   [0..3] magic  [4..7] kind  [8..11] length, header included
//   [12..15] CRC-32 of the record with this field 0, continued from the
//            record before it, so a record left over from an earlier run of
//            the file never follows a newer one
//   [16..23] generation  [24..31] oldest generation still kept
//   [32..39] slots in use  [40..43] number of pieces  [44..47] reserved
//   then per piece: [u32 index][64 bytes] of the bitmap and table, as
//   storage_t.meta holds them
// The first record that does not check ends the journal.
//
// Deltas of earlier builds have no log mark in the header, and their journal
// holds preimages of blocks overwritten in place ([u32 LBA][block] each).
// legacy_open returns one to its last commit and marks it; a version-1 delta
// (block N at data_offset + N * block_size, after a 24-byte header and the
// two bitmaps) is rewritten as version 2.

#include "storage.h"

#include "checkpoint.h"
#include "codec.h" // codec_crc32
#include "common.h"
#include "host_file.h" // host_file_sync
#include "source.h"
#include "status.h"
#include "vbuf.h" // str_printf, gs_grow

#include "log.h"

LOG_USE_CLASS(image);

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// ============================================================================
// Constants
// ============================================================================

#define STORAGE_DELTA_MAGIC      "GSDL"
#define STORAGE_DELTA_MAGIC_SIZE 4
#define STORAGE_DELTA_VERSION_V1 1 // LBA-positioned; opened (and rewritten as 2), never created
#define STORAGE_DELTA_VERSION    2 // cluster-indexed
// Version 2 whose own tables are no longer a commit: slots they name have
// been used again, so the file means nothing without its journal, which must
// reach the generation at header offset 48.  A build that does not know the
// journal's records refuses this version rather than read those tables.
#define STORAGE_DELTA_VERSION_LOG 3
#define STORAGE_DELTA_HEADER_V1   24 // magic(4) + version(4) + block_count(8) + block_size(4) + reserved(4)
#define STORAGE_DELTA_HEADER_SIZE                                                                                      \
    64 // v1's fields + cluster_blocks(4) + cluster_count(8) + slots(8) + clean(4) + log mark(4) +
       // the generation the journal must reach(8) + generation(8)

// Header offset 40: earlier builds' mark that the current tables were
// written by a clean close.  Read by legacy_open only; written 0.
#define STORAGE_DELTA_CLEAN 0x4E454C43u // "CLEN"

// Header offset 44: the journal holds commit records, not preimages.
#define STORAGE_DELTA_LOG 0x474F4C43u // "CLOG"

// Blocks per cluster in a new delta: 64 x 512 B = 32 KB.  The header records
// it, so the choice is not frozen.
#define STORAGE_DELTA_CLUSTER_BLOCKS 64

// Journal records.
#define LOG_MAGIC   0x4C435347u // "GSCL"
#define LOG_HEADER  48
#define LOG_PIECE   64u // bytes of storage_t.meta per piece
#define LOG_COMMIT  1u // the state is at `generation`
#define LOG_CLEAN   2u // the uncommitted state a clean close left (storage_close_clean)
#define LOG_SETTLED 3u // no state: only the oldest generation kept moves on

// A journal this long is folded into the delta's own tables.  (A test folds
// sooner.)
#ifndef LOG_FOLD_BYTES
#define LOG_FOLD_BYTES (256u * 1024)
#endif

// Bytes written to the delta before they are synced ahead of the commit that
// will need them, so that a commit after a large copy does not wait for all
// of it at once.
#define DELTA_SYNC_AHEAD (8u << 20)

#define STORAGE_SNAPSHOT_VERSION 4 // 4: a quick payload is the commit generation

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
    uint8_t has_data; // 1 = consolidated (all blocks), 0 = quick (the commit generation)
    uint64_t block_count;
    uint32_t block_size;
} storage_snapshot_header_t;

#define STORAGE_SNAPSHOT_HEADER_BYTES 24

// Context for checkpoint streaming callbacks
typedef struct {
    checkpoint_t *checkpoint;
} checkpoint_stream_ctx_t;

// Where a delta's clusters are, for the views that read it on other threads:
// the live storage moves a cluster (copy on write) while a view reads, so the
// two share this table under its lock.  A view holds the lock across the
// read, and a slot is used again only after the table has left it, so a view
// never reads another cluster's data.
typedef struct {
    pthread_mutex_t mu;
    int refs; // the storage, and each view
    uint32_t *table;
} delta_map_t;

// A slot the current tables have left, and the last commit that names it.
typedef struct {
    uint32_t slot;
    uint64_t generation;
} retired_slot_t;

// The storage instance
struct storage_t {
    source_t *base; // Original image, read-only: cached or locked, so any thread may read it
    int delta_fd; // Delta file, read-write, kept open; -1 while a lazy instance has none
    int journal_fd; // Commit journal, the same
    uint8_t *wbuf; // guest writes not yet in the delta: one run, adjacent there (delta_flush)
    off_t wbuf_pos; // where the run goes in the delta
    size_t wbuf_len; // its bytes; 0 when empty

    // The metadata: the modification bitmap, then (at a multiple of
    // LOG_PIECE) the cluster table, whole pieces in all.  Current, and at the
    // last commit.
    uint8_t *meta, *committed_meta;
    size_t meta_len;
    uint8_t *bitmap, *committed_bitmap; // into them
    uint32_t *table, *committed_table; // per cluster, 0 or slot + 1

    uint64_t block_count;
    uint32_t block_size; // Bytes per block (512 default, 532 ProFile); fixed for this instance
    size_t bitmap_bytes; // ceil(block_count / 8)
    uint32_t cluster_blocks; // blocks per cluster
    uint64_t cluster_count; // ceil(block_count / cluster_blocks)
    size_t table_bytes; // 4 * cluster_count
    size_t data_offset; // Byte offset to block data in delta

    uint32_t version; // the header's: STORAGE_DELTA_VERSION or _LOG
    uint64_t base_generation; // the commit the file's own tables are
    uint64_t log_required; // the generation the journal must reach (base_generation in version 2)
    off_t log_end; // the journal's length in whole records
    uint32_t log_crc; // its last record's checksum, which the next continues

    // Commits made to this delta since it was created.  A quick checkpoint
    // names the generation it committed, and its restore returns to it.
    uint64_t generation;
    // The oldest commit that may still be asked for: the last one a published
    // checkpoint names.  `settled` is what the caller has said, `log_settled`
    // what the journal records -- only what is recorded frees a slot.
    uint64_t settled, log_settled;

    uint64_t slots_used; // the data area's high-water mark
    uint32_t *free_slots; // slots below it that nothing names, ascending
    size_t free_count, free_at; // how many, and the next to use
    retired_slot_t *retired; // slots a commit since log_settled names, and the current tables do not
    size_t retired_count, retired_cap;

    bool dirty; // the current state differs from the last commit
    bool delta_unsynced; // the delta has writes no sync has followed
    uint64_t unsynced_bytes; // how many bytes of them
    bool sync_failed; // a sync failed: what it covered may be lost, so no commit can be made
    bool files_new; // the files' directory entries are not synced yet

    bool resume; // storage_config_t.resume: keep a cleanly closed delta's current state
    bool transient; // storage_config_t.transient: no process reopens the files, so nothing is synced

    // The files, for a view's own handle and a lazy instance's first write.
    char *delta_path;
    char *journal_path;
    // A lazy instance (storage_config_t.lazy) whose delta and journal do not
    // exist yet: created by the first write, so an image nothing writes to
    // never touches the filesystem.
    bool files_pending;
    delta_map_t *map; // shared with the views, NULL when none was taken
    uint32_t *moved; // clusters moved since the map was last brought up to date
    size_t moved_count, moved_cap;
    uint64_t changes; // block-content changes: writes, rollbacks, loads (storage_changes)
};

// An export in flight, as the storage it reads sees it.  The slots its tables
// name are pinned: its storage writes none of the blocks it has in place, as
// for the last commit's, and gives none of them away, so what the export
// reads stays as it was when it began while the guest writes on.
struct pin {
    storage_t *storage; // NULL once deleted: the files stay as they are
    char *delta_path;
    const uint8_t *bitmap; // the export's own copies
    const uint32_t *table;
    atomic_bool lost; // the files were opened again, and may be written over it
    struct pin *next;
};

// Every export in flight (emulator thread).
static struct pin *s_pins;

// ============================================================================
// Bitmap helpers
// ============================================================================

static inline bool bitmap_test(const uint8_t *bm, uint32_t bit) {
    return (bm[bit >> 3] & (1u << (bit & 7))) != 0;
}

static inline void bitmap_set(uint8_t *bm, uint32_t bit) {
    bm[bit >> 3] |= (uint8_t)(1u << (bit & 7));
}

static inline void bitmap_clear(uint8_t *bm, uint32_t bit) {
    bm[bit >> 3] &= (uint8_t) ~(1u << (bit & 7));
}

// ============================================================================
// Byte order
// ============================================================================
//
// Every multi-byte field this file puts on disk or in a checkpoint stream is
// little-endian: the delta header, the journal's records and the snapshot
// header go through common.h's RD_LE*/WR_LE*.  The cluster tables are arrays of
// uint32_t written and read in place, there and in the journal's pieces,
// which is little-endian only on a little-endian host -- every target is one (x86-64, arm64, wasm32), and the
// assertion below stops a big-endian build rather than let it write deltas
// no other build reads.  The bitmaps are plain byte streams with no byte
// order: block N is bit (N & 7) of byte N >> 3, least significant bit first.
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__)
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "the delta's cluster tables are stored host-order (LE)");
#endif

// ============================================================================
// File helpers
// ============================================================================

// Every file position in this file is an off_t: a long is 32 bits on wasm32,
// where an offset past 2 GiB would wrap and land at the wrong block with no
// error.
_Static_assert(sizeof(off_t) >= 8, "storage requires 64-bit off_t (build with _FILE_OFFSET_BITS=64)");

// Byte position of block `lba` in a file whose blocks start at `origin`,
// with the product formed in 64 bits before any narrowing.
static off_t block_pos(uint64_t origin, uint64_t lba, uint32_t block_size) {
    return (off_t)(origin + lba * block_size);
}

// pread until `len` bytes or end of file, retrying an interrupted call.
// The bytes read, or -1.
static ssize_t pread_full(int fd, void *buf, size_t len, off_t pos) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = pread(fd, (uint8_t *)buf + got, len - got, pos + (off_t)got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return -EIO;
        if (n == 0)
            break;
        got += (size_t)n;
    }
    return (ssize_t)got;
}

// Read exactly `len` bytes; a file that ends first is an error.
static status_t read_at(int fd, void *buf, size_t len, off_t pos) {
    return pread_full(fd, buf, len, pos) == (ssize_t)len ? STATUS_OK : STATUS_E_IO;
}

// Write all `len` bytes at `pos`.
static status_t write_at(int fd, const void *buf, size_t len, off_t pos) {
    size_t put = 0;
    while (put < len) {
        ssize_t n = pwrite(fd, (const uint8_t *)buf + put, len - put, pos + (off_t)put);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return STATUS_E_IO;
        put += (size_t)n;
    }
    return STATUS_OK;
}

// The length of an open file, or -1.
static off_t fd_size(int fd) {
    struct stat st;
    return fstat(fd, &st) == 0 ? st.st_size : -1;
}

// Everything written to the delta so far is on the disk after this.  A sync
// that fails is never tried again: the host may have dropped the writes it
// covered, and a later sync would not say so.
static status_t delta_sync(storage_t *s) {
    if (s->sync_failed)
        return STATUS_E_IO;
    if (!s->delta_unsynced)
        return STATUS_OK;
    if (!s->transient) {
        int rc = host_file_sync(s->delta_fd);
        if (rc != 0) {
            LOG_ALERT("disk write failed: cannot sync the delta %s: %s", s->delta_path, strerror(-rc));
            s->sync_failed = true;
            return STATUS_E_IO;
        }
    }
    s->delta_unsynced = false;
    s->unsynced_bytes = 0;
    return STATUS_OK;
}

// Write to the delta, noted for the next sync.
static status_t delta_write(storage_t *s, const void *buf, size_t len, off_t pos) {
    s->delta_unsynced = true;
    s->unsynced_bytes += len;
    return write_at(s->delta_fd, buf, len, pos);
}

// ============================================================================
// Where blocks are
// ============================================================================

// Where a delta keeps its blocks: what a read needs, shared by the live
// storage and a view.
typedef struct {
    uint32_t block_size;
    uint64_t data_offset;
    uint32_t cluster_blocks;
    const uint32_t *table; // the cluster table to resolve through
} delta_layout_t;

// What delta_pos returns when the block's cluster has no slot yet.
#define DELTA_POS_NONE (-1)

// Byte position of block `lba` in the delta, or DELTA_POS_NONE when its cluster has no
// slot yet.
static off_t delta_pos(const delta_layout_t *l, uint64_t lba) {
    uint32_t slot = l->table ? l->table[lba / l->cluster_blocks] : 0;
    if (!slot)
        return DELTA_POS_NONE;
    uint64_t index = (uint64_t)(slot - 1) * l->cluster_blocks + lba % l->cluster_blocks;
    return block_pos(l->data_offset, index, l->block_size);
}

static delta_layout_t layout_of(const storage_t *s) {
    delta_layout_t l = {s->block_size, s->data_offset, s->cluster_blocks, s->table};
    return l;
}

// Bytes of one slot.
static uint64_t slot_bytes(const storage_t *s) {
    return (uint64_t)s->cluster_blocks * s->block_size;
}

// Byte position of slot `slot`.
static off_t slot_pos(const storage_t *s, uint64_t slot) {
    return (off_t)(s->data_offset + slot * slot_bytes(s));
}

// === The map the views share =================================================

static void map_release(delta_map_t *m) {
    if (!m)
        return;
    pthread_mutex_lock(&m->mu);
    bool last = --m->refs == 0;
    pthread_mutex_unlock(&m->mu);
    if (!last)
        return;
    pthread_mutex_destroy(&m->mu);
    free(m->table);
    free(m);
}

// The storage's map, with a reference for a view; made on first use.
static delta_map_t *map_acquire(storage_t *s) {
    if (!s->map) {
        delta_map_t *m = calloc(1, sizeof *m);
        if (!m || !(m->table = malloc(s->table_bytes))) {
            free(m);
            return NULL;
        }
        memcpy(m->table, s->table, s->table_bytes);
        pthread_mutex_init(&m->mu, NULL);
        m->refs = 1;
        s->map = m;
        s->moved_count = 0;
    }
    pthread_mutex_lock(&s->map->mu);
    s->map->refs++;
    pthread_mutex_unlock(&s->map->mu);
    return s->map;
}

// Drop the map again when no view is left.  Whether the storage still has one.
static bool map_wanted(storage_t *s) {
    if (!s->map)
        return false;
    pthread_mutex_lock(&s->map->mu);
    bool wanted = s->map->refs > 1;
    pthread_mutex_unlock(&s->map->mu);
    if (!wanted) {
        map_release(s->map);
        s->map = NULL;
        s->moved_count = 0;
    }
    return wanted;
}

// Give the views the whole current table: `table`, or NULL for one that names
// nothing.
static void map_replace(storage_t *s, const uint32_t *table) {
    s->moved_count = 0;
    if (!map_wanted(s))
        return;
    pthread_mutex_lock(&s->map->mu);
    if (table)
        memcpy(s->map->table, table, s->table_bytes);
    else
        memset(s->map->table, 0, s->table_bytes);
    pthread_mutex_unlock(&s->map->mu);
}

// Note that cluster `c` moved: the views follow once its data is in the file
// (map_catch_up).
static void map_moved(storage_t *s, uint32_t c) {
    if (!map_wanted(s))
        return;
    uint32_t *n = gs_grow(s->moved, &s->moved_cap, s->moved_count + 1, sizeof *n, 64);
    if (!n) {
        // No room to note it: a view that cannot follow reads an error
        map_replace(s, NULL);
        return;
    }
    s->moved = n;
    s->moved[s->moved_count++] = c;
}

// The held run is in the file: the views may read the clusters moved into it.
static void map_catch_up(storage_t *s) {
    if (!s->moved_count || !map_wanted(s))
        return;
    pthread_mutex_lock(&s->map->mu);
    for (size_t i = 0; i < s->moved_count; i++)
        s->map->table[s->moved[i]] = s->table[s->moved[i]];
    pthread_mutex_unlock(&s->map->mu);
    s->moved_count = 0;
}

// ============================================================================
// The held run
// ============================================================================

// The guest's writes reach the delta in runs: a write that lands right after
// the previous one in the delta joins it in memory, a write to a block the
// run already holds replaces it there, and the run goes out in one host
// write when the next write does not fit it, it is full, or a commit, an
// export or a clean close needs it in the file.  Reads do not send it out:
// delta_read serves what the run holds from memory and the rest from the
// file.  In the browser each host call is a round trip to the file system's
// thread (~1.4 ms), and a copy's 512-byte writes were each one.  What is held
// is only ever uncommitted.
#define DELTA_RUN_MAX (256u << 10)

// Write the held run to the delta.  On failure the run stays held (a later
// flush tries again), and the caller reports the error.
static status_t delta_flush(storage_t *s) {
    if (!s->wbuf_len)
        return STATUS_OK;
    if (delta_write(s, s->wbuf, s->wbuf_len, s->wbuf_pos) != STATUS_OK) {
        LOG_ALERT("disk write failed: %zu bytes at %lld of the delta %s: %s", s->wbuf_len, (long long)s->wbuf_pos,
                  s->delta_path, strerror(errno));
        return STATUS_E_IO;
    }
    s->wbuf_len = 0;
    map_catch_up(s);
    // Sync ahead of the next commit, on a disk that has them.  A failure is
    // the commit's to report (delta_sync).
    if (s->generation && s->unsynced_bytes >= DELTA_SYNC_AHEAD)
        (void)delta_sync(s);
    return STATUS_OK;
}

// Read `len` bytes at delta position `pos` without writing the held run:
// what the run holds comes from memory, the rest from the file.  STATUS_E_IO when
// the file holds less than the rest -- or, with `end`, zeros there, and *end
// is where the file ended (the run apart), relative to `pos`.
static status_t delta_read(storage_t *s, off_t pos, void *buf, size_t len, size_t *end_out) {
    off_t end = pos + (off_t)len;
    off_t ws = s->wbuf_pos, we = s->wbuf_pos + (off_t)s->wbuf_len;
    bool overlap = s->wbuf_len && ws < end && pos < we;
    size_t have = len;
    if (!(overlap && ws <= pos && end <= we)) {
        ssize_t got = pread_full(s->delta_fd, buf, len, pos);
        if (got < 0)
            return STATUS_E_IO;
        have = (size_t)got;
        // A short read is whole only when the run holds the missing tail.
        if (have < len && !end_out && !(overlap && ws <= pos + got && we >= end))
            return STATUS_E_IO;
        memset((uint8_t *)buf + have, 0, len - have);
    }
    if (overlap) {
        off_t from = ws > pos ? ws : pos;
        off_t to = we < end ? we : end;
        memcpy((uint8_t *)buf + (from - pos), s->wbuf + (from - ws), (size_t)(to - from));
    }
    if (end_out)
        *end_out = have;
    return STATUS_OK;
}

// Hold `len` bytes for delta position `pos`: in place when the run already
// holds that position, joined to the run when they follow it, else the run
// is written and a new one started.
static status_t delta_hold(storage_t *s, off_t pos, const void *data, size_t len) {
    off_t run_end = s->wbuf_pos + (off_t)s->wbuf_len;
    if (s->wbuf_len && pos >= s->wbuf_pos && pos + (off_t)len <= run_end) {
        memcpy(s->wbuf + (pos - s->wbuf_pos), data, len);
        return STATUS_OK;
    }
    if (s->wbuf_len && (pos != run_end || s->wbuf_len + len > DELTA_RUN_MAX)) {
        status_t rc = delta_flush(s);
        if (rc != STATUS_OK)
            return rc;
    }
    if (len > DELTA_RUN_MAX) // a delta made with larger clusters than this build's
        return delta_write(s, data, len, pos);
    if (!s->wbuf && !(s->wbuf = malloc(DELTA_RUN_MAX)))
        return STATUS_E_NOMEM;
    if (!s->wbuf_len)
        s->wbuf_pos = pos;
    memcpy(s->wbuf + s->wbuf_len, data, len);
    s->wbuf_len += len;
    return STATUS_OK;
}

// ============================================================================
// Slots
// ============================================================================

// Work out which slots are free: those below the high-water mark that
// neither table names, no kept commit does (s->retired) and no export reads.  The high-water
// mark drops to the last slot in use.
static void slots_rebuild(storage_t *s) {
    uint64_t high = 0;
    for (uint64_t c = 0; c < s->cluster_count; c++) {
        if (s->table[c] > high)
            high = s->table[c];
        if (s->committed_table[c] > high)
            high = s->committed_table[c];
    }
    for (size_t i = 0; i < s->retired_count; i++)
        if ((uint64_t)s->retired[i].slot + 1 > high)
            high = (uint64_t)s->retired[i].slot + 1;
    for (const struct pin *p = s_pins; p; p = p->next)
        for (uint64_t c = 0; p->storage == s && c < s->cluster_count; c++)
            if (p->table[c] > high)
                high = p->table[c];
    s->slots_used = high;
    free(s->free_slots);
    s->free_slots = NULL;
    s->free_count = s->free_at = 0;
    uint8_t *used = calloc(1, (size_t)(high / 8 + 1));
    if (!used)
        return; // none known free: the file grows instead
    for (uint64_t c = 0; c < s->cluster_count; c++) {
        if (s->table[c])
            bitmap_set(used, s->table[c] - 1);
        if (s->committed_table[c])
            bitmap_set(used, s->committed_table[c] - 1);
    }
    for (size_t i = 0; i < s->retired_count; i++)
        bitmap_set(used, s->retired[i].slot);
    for (const struct pin *p = s_pins; p; p = p->next)
        for (uint64_t c = 0; p->storage == s && c < s->cluster_count; c++)
            if (p->table[c])
                bitmap_set(used, p->table[c] - 1);
    size_t n = 0;
    for (uint64_t k = 0; k < high; k++)
        n += !bitmap_test(used, (uint32_t)k);
    if (n && (s->free_slots = malloc(n * sizeof *s->free_slots)) != NULL)
        for (uint64_t k = 0; k < high; k++)
            if (!bitmap_test(used, (uint32_t)k))
                s->free_slots[s->free_count++] = (uint32_t)k;
    free(used);
}

// Forget the retired slots no commit from `settled` on names.  Whether there
// were any.
static bool retired_release(storage_t *s, uint64_t settled) {
    size_t n = 0;
    for (size_t i = 0; i < s->retired_count; i++)
        if (s->retired[i].generation >= settled)
            s->retired[n++] = s->retired[i];
    bool any = n != s->retired_count;
    s->retired_count = n;
    return any;
}

// Room for `n` more retired slots.
static bool retired_reserve(storage_t *s, size_t n) {
    if (s->retired_cap - s->retired_count >= n)
        return true;
    size_t cap = s->retired_count + n;
    retired_slot_t *r = realloc(s->retired, cap * sizeof *r);
    if (!r)
        return false;
    s->retired = r;
    s->retired_cap = cap;
    return true;
}

// Cut the delta file back to the slots in use.
static status_t delta_truncate_slots(storage_t *s) {
    off_t want = slot_pos(s, s->slots_used);
    off_t have = fd_size(s->delta_fd);
    if (have > want) {
        s->delta_unsynced = true;
        if (ftruncate(s->delta_fd, want) != 0) {
            LOG(0, "storage: cannot truncate the delta to its committed slots (errno=%d)", errno);
            return STATUS_E_IO;
        }
    }
    return have < 0 ? STATUS_E_IO : STATUS_OK;
}

// Whether an export in flight reads block `lba` from `slot` (its number + 1).
static bool block_pinned(const storage_t *s, uint32_t lba, uint32_t slot) {
    for (const struct pin *p = s_pins; p; p = p->next)
        if (p->storage == s && p->table[lba / s->cluster_blocks] == slot && bitmap_test(p->bitmap, lba))
            return true;
    return false;
}

// Hold block `lba`'s new data where it belongs.  A cluster with no slot gets
// one, and so does one whose slot the last commit (or an export) needs as it is -- the
// commit names this block there: the cluster's other blocks are copied to the
// new slot with it, in one read and (held with what follows) one write.  A
// block the commit does not name may go into the commit's own slot, whose
// bitmap then still says it is not there.
static status_t place_block(storage_t *s, uint32_t lba, const void *data) {
    uint32_t c = lba / s->cluster_blocks;
    size_t within = (size_t)(lba % s->cluster_blocks) * s->block_size;
    uint32_t slot = s->table[c];
    bool move = slot && ((slot == s->committed_table[c] && bitmap_test(s->committed_bitmap, lba)) ||
                         block_pinned(s, lba, slot));
    if (slot && !move)
        return delta_hold(s, slot_pos(s, slot - 1) + (off_t)within, data, s->block_size);

    bool reuse = s->free_at < s->free_count;
    uint64_t to = reuse ? s->free_slots[s->free_at] : s->slots_used;
    if (to >= UINT32_MAX - 1)
        return STATUS_E_RANGE;
    status_t rc;
    if (move) {
        size_t bytes = (size_t)slot_bytes(s), end = 0;
        uint8_t *cluster = malloc(bytes);
        if (!cluster)
            return STATUS_E_NOMEM;
        off_t from = slot_pos(s, slot - 1);
        rc = delta_read(s, from, cluster, bytes, &end);
        // The slot's tail may lie past the end of the file, but only where
        // it holds no block.
        for (uint32_t i = (uint32_t)(end / s->block_size); rc == STATUS_OK && i < s->cluster_blocks; i++) {
            uint64_t b = (uint64_t)c * s->cluster_blocks + i;
            off_t at = from + (off_t)((uint64_t)i * s->block_size);
            bool held = s->wbuf_len && at >= s->wbuf_pos && at < s->wbuf_pos + (off_t)s->wbuf_len;
            if (b < s->block_count && bitmap_test(s->bitmap, (uint32_t)b) && !held)
                rc = STATUS_E_IO;
        }
        if (rc != STATUS_OK) {
            LOG_ALERT("disk write failed: cannot read the blocks around %u of the delta %s", lba, s->delta_path);
        } else {
            memcpy(cluster + within, data, s->block_size);
            rc = delta_hold(s, slot_pos(s, to), cluster, bytes);
        }
        free(cluster);
    } else {
        rc = delta_hold(s, slot_pos(s, to) + (off_t)within, data, s->block_size);
    }
    if (rc != STATUS_OK)
        return rc;
    if (reuse)
        s->free_at++;
    else
        s->slots_used++;
    s->table[c] = (uint32_t)to + 1;
    map_moved(s, c);
    return STATUS_OK;
}

// ============================================================================
// The delta's own metadata
// ============================================================================

// The header as it stands in `h` (STORAGE_DELTA_HEADER_SIZE bytes).
static void header_encode(const storage_t *s, uint8_t *h) {
    memset(h, 0, STORAGE_DELTA_HEADER_SIZE);
    memcpy(h, STORAGE_DELTA_MAGIC, STORAGE_DELTA_MAGIC_SIZE);
    WR_LE32(h + 4, s->version);
    WR_LE64(h + 8, s->block_count);
    WR_LE32(h + 16, s->block_size);
    WR_LE32(h + 20, s->cluster_blocks);
    WR_LE64(h + 24, s->cluster_count);
    WR_LE64(h + 32, s->slots_used);
    WR_LE32(h + 44, STORAGE_DELTA_LOG);
    WR_LE64(h + 48, s->log_required);
    WR_LE64(h + 56, s->base_generation);
}

static status_t delta_write_header(storage_t *s) {
    uint8_t h[STORAGE_DELTA_HEADER_SIZE];
    header_encode(s, h);
    return delta_write(s, h, sizeof h, 0);
}

// Where the file keeps each of its metadata's copies.
static off_t file_bitmap_pos(const storage_t *s, bool committed) {
    return (off_t)(STORAGE_DELTA_HEADER_SIZE + (committed ? s->bitmap_bytes : 0));
}
static off_t file_table_pos(const storage_t *s, bool committed) {
    return (off_t)(STORAGE_DELTA_HEADER_SIZE + 2 * s->bitmap_bytes + (committed ? s->table_bytes : 0));
}

// Write one of the file's metadata copies.
static status_t delta_write_tables(storage_t *s, bool committed, const uint8_t *bitmap, const uint32_t *table) {
    if (delta_write(s, bitmap, s->bitmap_bytes, file_bitmap_pos(s, committed)) != STATUS_OK)
        return STATUS_E_IO;
    return delta_write(s, table, s->table_bytes, file_table_pos(s, committed));
}

// Size the metadata from the geometry and allocate it.
static status_t delta_layout_init(storage_t *s) {
    s->cluster_count = (s->block_count + s->cluster_blocks - 1) / s->cluster_blocks;
    s->table_bytes = (size_t)s->cluster_count * sizeof(uint32_t);
    // Header, both bitmaps, both tables, rounded to a whole sector
    s->data_offset = (STORAGE_DELTA_HEADER_SIZE + 2 * s->bitmap_bytes + 2 * s->table_bytes + 511) & ~(size_t)511;
    size_t table_at = (s->bitmap_bytes + LOG_PIECE - 1) & ~(size_t)(LOG_PIECE - 1);
    s->meta_len = (table_at + s->table_bytes + LOG_PIECE - 1) & ~(size_t)(LOG_PIECE - 1);
    free(s->meta);
    free(s->committed_meta);
    s->meta = calloc(1, s->meta_len);
    s->committed_meta = calloc(1, s->meta_len);
    if (!s->meta || !s->committed_meta)
        return STATUS_E_NOMEM;
    s->bitmap = s->meta;
    s->committed_bitmap = s->committed_meta;
    s->table = (uint32_t *)(void *)(s->meta + table_at);
    s->committed_table = (uint32_t *)(void *)(s->committed_meta + table_at);
    return STATUS_OK;
}

// Whether every block `bitmap` names is in a cluster `table` gives a slot.
static bool blocks_have_slots(const storage_t *s, const uint8_t *bitmap, const uint32_t *table) {
    for (uint64_t c = 0; c < s->cluster_count; c++) {
        if (table[c])
            continue;
        uint64_t first = c * s->cluster_blocks, end = first + s->cluster_blocks;
        if (end > s->block_count)
            end = s->block_count;
        for (uint64_t b = first; b < end; b++)
            if (bitmap_test(bitmap, (uint32_t)b))
                return false;
    }
    return true;
}

// Whether a table names only slots the file can have: those it holds, and at
// most one a cluster past its end (writes a host that died had not kept).
static bool slots_in_range(const storage_t *s, const uint32_t *table) {
    off_t size = fd_size(s->delta_fd);
    uint64_t held = size > (off_t)s->data_offset ? ((uint64_t)size - s->data_offset) / slot_bytes(s) + 1 : 0;
    for (uint64_t c = 0; c < s->cluster_count; c++)
        if (table[c] > held + s->cluster_count)
            return false;
    return true;
}

// ============================================================================
// The journal
// ============================================================================

// One record's header.
typedef struct {
    uint32_t kind, len, crc, pieces;
    uint64_t generation, settled;
} journal_record_t;

// Read the record at `pos` whose checksum continues `seed`: its header, and
// the whole of it in *bytes (malloc'd, the pieces at LOG_HEADER).  False when
// there is no whole record there.
static bool log_read(int fd, off_t pos, off_t size, uint32_t seed, journal_record_t *r, uint8_t **bytes) {
    uint8_t h[LOG_HEADER];
    *bytes = NULL;
    if (size - pos < LOG_HEADER || read_at(fd, h, sizeof h, pos) != STATUS_OK || RD_LE32(h) != LOG_MAGIC)
        return false;
    r->kind = RD_LE32(h + 4);
    r->len = RD_LE32(h + 8);
    r->crc = RD_LE32(h + 12);
    r->generation = RD_LE64(h + 16);
    r->settled = RD_LE64(h + 24);
    r->pieces = RD_LE32(h + 40);
    if (r->len != LOG_HEADER + (uint64_t)r->pieces * (4 + LOG_PIECE) || (off_t)r->len > size - pos)
        return false;
    uint8_t *b = malloc(r->len);
    if (!b)
        return false;
    bool ok = read_at(fd, b, r->len, pos) == STATUS_OK;
    if (ok) {
        WR_LE32(b + 12, 0);
        ok = codec_crc32(seed, b, r->len) == r->crc;
    }
    if (!ok) {
        free(b);
        return false;
    }
    *bytes = b;
    return true;
}

// What the journal holds, for a delta whose own tables are commit `base` and
// whose header keeps nothing before `oldest`.
typedef struct {
    uint64_t last; // the last commit (`base` when there is no record of one)
    uint64_t settled; // the oldest commit kept
    off_t end; // the end of the records, a clean close's apart
    uint32_t crc; // the last one's checksum
    bool clean; // a clean close's record ends the journal, at `end`
    bool found; // the commit asked for is kept
    off_t found_end; // the end of its record, and its checksum
    uint32_t found_crc;
} log_scan_t;

static void log_scan(int fd, uint64_t base, uint64_t oldest, uint64_t want, log_scan_t *out) {
    off_t size = fd_size(fd), pos = 0;
    uint32_t crc = 0;
    bool any = false;
    memset(out, 0, sizeof *out);
    out->last = base;
    out->settled = oldest;
    out->found = want == base;
    journal_record_t r;
    uint8_t *bytes;
    while (log_read(fd, pos, size, crc, &r, &bytes)) {
        free(bytes);
        out->clean = r.kind == LOG_CLEAN;
        if (out->clean)
            break; // (nothing follows one: a reopen cuts it off first)
        pos += r.len;
        crc = r.crc;
        if (r.settled > out->settled)
            out->settled = r.settled;
        if (r.kind == LOG_COMMIT) {
            any = true;
            out->last = r.generation;
            if (r.generation == want) {
                out->found = true;
                out->found_end = pos;
                out->found_crc = crc;
            }
        }
    }
    out->end = pos;
    out->crc = crc;
    if (any && out->last < base) {
        // Records older than the tables: those were folded into them, and
        // the journal's truncation did not reach the disk.
        memset(out, 0, sizeof *out);
        out->last = base;
        out->settled = oldest;
        out->found = want == base;
    }
    if (want < out->settled)
        out->found = false;
    if (want == out->last) {
        out->found_end = out->end;
        out->found_crc = out->crc;
    }
}

// Append a record: the pieces of `meta` that differ from `from` (none when
// NULL), and with `sync` have it on the disk before it counts.  On failure
// the journal is cut back to what it was.
static status_t log_append(storage_t *s, uint32_t kind, uint64_t generation, uint64_t settled, const uint8_t *meta,
                           const uint8_t *from, bool sync) {
    size_t n = 0, pieces = meta ? s->meta_len / LOG_PIECE : 0;
    for (size_t i = 0; i < pieces; i++)
        n += memcmp(meta + i * LOG_PIECE, from + i * LOG_PIECE, LOG_PIECE) != 0;
    size_t len = LOG_HEADER + n * (4 + LOG_PIECE);
    uint8_t *b = calloc(1, len);
    if (!b)
        return STATUS_E_NOMEM;
    WR_LE32(b, LOG_MAGIC);
    WR_LE32(b + 4, kind);
    WR_LE32(b + 8, (uint32_t)len);
    WR_LE64(b + 16, generation);
    WR_LE64(b + 24, settled);
    WR_LE64(b + 32, s->slots_used);
    WR_LE32(b + 40, (uint32_t)n);
    uint8_t *p = b + LOG_HEADER;
    for (size_t i = 0; i < pieces && n; i++) {
        if (memcmp(meta + i * LOG_PIECE, from + i * LOG_PIECE, LOG_PIECE) == 0)
            continue;
        WR_LE32(p, (uint32_t)i);
        memcpy(p + 4, meta + i * LOG_PIECE, LOG_PIECE);
        p += 4 + LOG_PIECE;
    }
    uint32_t crc = codec_crc32(s->log_crc, b, len);
    WR_LE32(b + 12, crc);
    status_t rc = write_at(s->journal_fd, b, len, s->log_end);
    free(b);
    int e = errno;
    if (rc == STATUS_OK && sync && !s->transient) {
        int src = host_file_sync(s->journal_fd);
        if (src != 0) {
            rc = STATUS_E_IO;
            e = -src;
        }
    }
    if (rc != STATUS_OK) {
        LOG_ALERT("disk write failed: cannot record a commit in %s: %s", s->journal_path, strerror(e));
        if (ftruncate(s->journal_fd, s->log_end) != 0)
            LOG(0, "storage: cannot trim the journal (errno=%d)", errno);
        return rc;
    }
    s->log_end += (off_t)len;
    s->log_crc = crc;
    return STATUS_OK;
}

// Put a record's pieces into `meta`.  False when one lies outside it.
static bool log_apply(const storage_t *s, const journal_record_t *r, const uint8_t *bytes, uint8_t *meta) {
    const uint8_t *p = bytes + LOG_HEADER;
    for (uint32_t i = 0; i < r->pieces; i++, p += 4 + LOG_PIECE) {
        uint64_t at = (uint64_t)RD_LE32(p) * LOG_PIECE;
        if (at + LOG_PIECE > s->meta_len)
            return false;
        memcpy(meta + at, p + 4, LOG_PIECE);
    }
    return true;
}

// Say in the delta's header that its own tables are no longer a commit --
// slots they name are used again, or are about to be -- and that nothing
// before `oldest` is kept (STORAGE_DELTA_VERSION_LOG), and have that on the
// disk before going on.
static status_t delta_retire_base(storage_t *s, uint64_t oldest) {
    uint32_t version = s->version;
    uint64_t required = s->log_required;
    s->version = STORAGE_DELTA_VERSION_LOG;
    s->log_required = oldest;
    status_t rc = delta_write_header(s);
    if (rc == STATUS_OK)
        rc = delta_sync(s);
    if (rc != STATUS_OK) {
        s->version = version;
        s->log_required = required;
    }
    return rc;
}

// The oldest commit the delta's header lets be asked for; the journal's
// records may say a later one.
static uint64_t header_oldest(uint32_t version, uint64_t base, uint64_t required) {
    return version == STORAGE_DELTA_VERSION_LOG && required > base ? required : base;
}

// Read the state from the files: commit `target` when `pick`, else the last
// one (and with storage_config_t.resume what a clean close left on top of
// it).  Later commits are dropped from the journal: what is written next may
// use their slots.  STATUS_E_INVAL when the target is not kept -- nothing has
// changed then -- or the files do not hold together.
static status_t state_load(storage_t *s, bool pick, uint64_t target) {
    log_scan_t log;
    uint64_t oldest = header_oldest(s->version, s->base_generation, s->log_required);
    log_scan(s->journal_fd, s->base_generation, oldest, target, &log);
    if (s->version == STORAGE_DELTA_VERSION_LOG && log.last < s->log_required) {
        LOG(0, "storage: the journal of %s does not reach the commit the delta needs", s->delta_path);
        return STATUS_E_INVAL;
    }
    if (pick && !log.found)
        return STATUS_E_INVAL;
    bool resume = !pick && s->resume && log.clean;
    uint64_t at = pick ? target : log.last;
    off_t keep = pick ? log.found_end : log.end;

    memset(s->committed_meta, 0, s->meta_len);
    if (read_at(s->delta_fd, s->committed_bitmap, s->bitmap_bytes, file_bitmap_pos(s, true)) != STATUS_OK ||
        read_at(s->delta_fd, s->committed_table, s->table_bytes, file_table_pos(s, true)) != STATUS_OK)
        return STATUS_E_IO;

    // Each commit up to the target over the last, noting the slots it left
    uint32_t *before = malloc(s->table_bytes);
    if (!before)
        return STATUS_E_NOMEM;
    status_t rc = STATUS_OK;
    s->retired_count = 0;
    uint64_t prev = s->base_generation;
    uint32_t crc = 0;
    for (off_t pos = 0; pos < keep && rc == STATUS_OK;) {
        journal_record_t r;
        uint8_t *bytes;
        if (!log_read(s->journal_fd, pos, keep, crc, &r, &bytes)) {
            rc = STATUS_E_IO;
            break;
        }
        pos += r.len;
        crc = r.crc;
        if (r.kind == LOG_COMMIT) {
            memcpy(before, s->committed_table, s->table_bytes);
            if (!log_apply(s, &r, bytes, s->committed_meta))
                rc = STATUS_E_INVAL;
            size_t left = 0;
            for (uint64_t c = 0; prev >= log.settled && c < s->cluster_count; c++)
                left += before[c] && before[c] != s->committed_table[c];
            if (left && !retired_reserve(s, left))
                rc = STATUS_E_NOMEM;
            for (uint64_t c = 0; left && rc == STATUS_OK && c < s->cluster_count; c++)
                if (before[c] && before[c] != s->committed_table[c])
                    s->retired[s->retired_count++] = (retired_slot_t){before[c] - 1, prev};
            prev = r.generation;
        }
        free(bytes);
    }
    free(before);
    memcpy(s->meta, s->committed_meta, s->meta_len);
    if (rc == STATUS_OK && resume) {
        journal_record_t r;
        uint8_t *bytes;
        if (log_read(s->journal_fd, log.end, fd_size(s->journal_fd), log.crc, &r, &bytes)) {
            if (!log_apply(s, &r, bytes, s->meta))
                rc = STATUS_E_INVAL;
            free(bytes);
        }
    }
    if (rc != STATUS_OK)
        return rc;
    if (!blocks_have_slots(s, s->committed_bitmap, s->committed_table) || !blocks_have_slots(s, s->bitmap, s->table)) {
        LOG(0, "storage: the tables of %s name blocks that have no slot", s->delta_path);
        return STATUS_E_INVAL;
    }
    if (!slots_in_range(s, s->committed_table) || !slots_in_range(s, s->table)) {
        LOG(0, "storage: the tables of %s name slots the file does not have", s->delta_path);
        return STATUS_E_INVAL;
    }

    // Cut the journal behind what was read.  When that drops commits it must
    // reach the disk before a slot of theirs is written to, and what the
    // dropped records said about the oldest kept, the header says first.
    // (A commit that frees slots says so too, but a crash may have come
    // between the two.)
    if (log.settled > oldest && (at != log.last || s->version == STORAGE_DELTA_VERSION) &&
        (rc = delta_retire_base(s, log.settled)) != STATUS_OK)
        return rc;
    if (fd_size(s->journal_fd) > keep) {
        if (ftruncate(s->journal_fd, keep) != 0)
            return STATUS_E_IO;
        if (at != log.last && !s->transient && host_file_sync(s->journal_fd) != 0)
            return STATUS_E_IO;
    }
    s->log_end = keep;
    s->log_crc = pick ? log.found_crc : log.crc;
    s->generation = at;
    s->settled = s->log_settled = log.settled;
    s->dirty = resume;
    // Whoever made the first commit synced the directory, and whoever made the
    // last one its data; a clean close left what it held to the next.
    s->files_new = at == 0;
    s->delta_unsynced = resume || at == 0;
    s->wbuf_len = 0;
    slots_rebuild(s);
    return delta_truncate_slots(s);
}

// Fold the journal into the delta's own tables and empty it.  Only at a
// published commit: the tables are rewritten in place, so while that is going
// on nothing older can be read back.  The journal says so first -- which also
// puts the rename that published the checkpoint on the disk, on a file system
// that orders its metadata -- and still holds everything the tables are to
// say until they are synced.
static status_t delta_fold(storage_t *s) {
    if (s->settled != s->generation)
        return STATUS_OK;
    status_t rc = log_append(s, LOG_SETTLED, s->generation, s->generation, NULL, NULL, true);
    if (rc != STATUS_OK)
        return rc;
    s->log_settled = s->generation;
    uint64_t base = s->base_generation;
    s->version = STORAGE_DELTA_VERSION;
    s->base_generation = s->log_required = s->generation;
    if (delta_write_tables(s, true, s->committed_bitmap, s->committed_table) != STATUS_OK ||
        delta_write_tables(s, false, s->committed_bitmap, s->committed_table) != STATUS_OK ||
        delta_write_header(s) != STATUS_OK || delta_sync(s) != STATUS_OK) {
        LOG(0, "storage: cannot rewrite the tables of %s; its journal stays", s->delta_path);
        s->base_generation = s->log_required = base;
        return STATUS_E_IO;
    }
    if (ftruncate(s->journal_fd, 0) != 0)
        return STATUS_OK; // the records stay, and say what the tables say
    s->log_end = 0;
    s->log_crc = 0;
    if (retired_release(s, s->log_settled))
        slots_rebuild(s);
    return STATUS_OK;
}

// ============================================================================
// Opening
// ============================================================================

// Write a fresh delta's metadata: header, zero bitmaps and tables.  Whatever
// journal is there belongs to another delta and goes first.
static status_t delta_create(storage_t *s) {
    s->version = STORAGE_DELTA_VERSION;
    s->cluster_blocks = STORAGE_DELTA_CLUSTER_BLOCKS;
    status_t rc = delta_layout_init(s);
    if (rc != STATUS_OK)
        return rc;
    s->files_new = true;
    if (ftruncate(s->journal_fd, 0) != 0 || ftruncate(s->delta_fd, 0) != 0)
        return STATUS_E_IO;
    rc = delta_write_header(s);
    if (rc == STATUS_OK)
        rc = delta_write_tables(s, false, s->bitmap, s->table);
    if (rc == STATUS_OK)
        rc = delta_write_tables(s, true, s->committed_bitmap, s->committed_table);
    if (rc != STATUS_OK)
        return rc;
    // Pad the metadata to the data area, so slot 0 starts where it should.
    return ftruncate(s->delta_fd, (off_t)s->data_offset) == 0 ? STATUS_OK : STATUS_E_IO;
}

// Whether the delta's creation never finished: the file ends inside its
// metadata, or that is all zeros (its length reached the disk and its bytes
// did not).  Nothing was ever committed to it then -- a commit syncs it
// first.
static bool delta_unborn(const storage_t *s, const uint8_t *h, ssize_t header_got) {
    off_t size = fd_size(s->delta_fd);
    if (size < STORAGE_DELTA_HEADER_V1 || header_got < STORAGE_DELTA_HEADER_V1)
        return true;
    if (RD_LE32(h + 4) == STORAGE_DELTA_VERSION && memcmp(h, STORAGE_DELTA_MAGIC, STORAGE_DELTA_MAGIC_SIZE) == 0) {
        if (header_got < STORAGE_DELTA_HEADER_SIZE)
            return true;
        uint64_t cb = RD_LE32(h + 20), bm = (RD_LE64(h + 8) + 7) / 8;
        return RD_LE64(h + 56) == 0 && cb &&
               (uint64_t)size < STORAGE_DELTA_HEADER_SIZE + 2 * bm + 8 * ((RD_LE64(h + 8) + cb - 1) / cb);
    }
    // All zeros as far as a delta of this geometry keeps metadata
    uint64_t end = STORAGE_DELTA_HEADER_SIZE + 2 * s->bitmap_bytes +
                   8 * ((s->block_count + STORAGE_DELTA_CLUSTER_BLOCKS - 1) / STORAGE_DELTA_CLUSTER_BLOCKS);
    uint8_t b[4096];
    for (uint64_t pos = 0; pos < end;) {
        ssize_t n = pread_full(s->delta_fd, b, end - pos < sizeof b ? (size_t)(end - pos) : sizeof b, (off_t)pos);
        if (n < 0)
            return false;
        for (ssize_t i = 0; i < n; i++)
            if (b[i])
                return false;
        if (n == 0)
            break;
        pos += (uint64_t)n;
    }
    return true;
}

// === Deltas of earlier builds ================================================

// Put back the blocks an earlier build overwrote since the last commit: the
// journal's preimages, first one last, into the place each block has in
// `table` (version 2) or by its number (version 1).  A trailing part of an
// entry, and everything from an entry that names no block of this device, is
// ignored.
static status_t legacy_undo(storage_t *s, const uint8_t *bitmap, const uint32_t *table) {
    size_t entry = 4 + (size_t)s->block_size;
    off_t size = fd_size(s->journal_fd);
    if (size < 0)
        return STATUS_E_IO;
    uint64_t n = (uint64_t)size / entry, valid = 0;
    uint8_t b[4 + STORAGE_MAX_BLOCK_SIZE];
    for (; valid < n; valid++) {
        if (read_at(s->journal_fd, b, 4, (off_t)(valid * entry)) != STATUS_OK)
            return STATUS_E_IO;
        if (RD_LE32(b) >= s->block_count) {
            LOG(0,
                "storage: journal entry %" PRIu64 " names block %" PRIu32 " of %" PRIu64 "; ignoring it and the rest",
                valid, RD_LE32(b), s->block_count);
            break;
        }
    }
    delta_layout_t l = {s->block_size, s->data_offset, s->cluster_blocks, table};
    for (uint64_t i = valid; i-- > 0;) {
        if (read_at(s->journal_fd, b, entry, (off_t)(i * entry)) != STATUS_OK)
            return STATUS_E_IO;
        uint32_t lba = RD_LE32(b);
        off_t pos =
            table ? delta_pos(&l, lba) : block_pos(STORAGE_DELTA_HEADER_V1 + 2 * s->bitmap_bytes, lba, s->block_size);
        if (pos < 0 || !bitmap_test(bitmap, lba))
            continue; // (a commit cut short: the block was not in the one before it)
        if (delta_write(s, b + 4, s->block_size, pos) != STATUS_OK)
            return STATUS_E_IO;
    }
    return STATUS_OK;
}

// Whether the current tables of an earlier build's version-2 delta are a
// whole state: every block in a slot, no slot twice, every block's data in
// the file.
static bool legacy_current_whole(const storage_t *s) {
    if (!blocks_have_slots(s, s->bitmap, s->table))
        return false;
    off_t size = fd_size(s->delta_fd);
    uint64_t slots =
        size > (off_t)s->data_offset ? ((uint64_t)size - s->data_offset + slot_bytes(s) - 1) / slot_bytes(s) : 0;
    uint8_t *seen = calloc(1, (size_t)(slots / 8 + 1));
    bool whole = seen != NULL;
    for (uint64_t c = 0; c < s->cluster_count && whole; c++) {
        uint32_t k = s->table[c];
        if (!k)
            continue;
        whole = k <= slots && !bitmap_test(seen, k - 1);
        if (whole)
            bitmap_set(seen, k - 1);
    }
    free(seen);
    delta_layout_t l = layout_of(s);
    for (uint64_t b = 0; b < s->block_count && whole; b++)
        if (bitmap_test(s->bitmap, (uint32_t)b))
            whole = delta_pos(&l, b) + (off_t)s->block_size <= size;
    return whole;
}

// Rewrite an earlier build's version-1 delta, whose blocks `bitmap` names,
// as version 2: a new file beside it, renamed over it once it is whole.
static status_t legacy_convert_v1(storage_t *s, const uint8_t *bitmap) {
    uint64_t v1_data = STORAGE_DELTA_HEADER_V1 + 2 * s->bitmap_bytes;
    s->cluster_blocks = STORAGE_DELTA_CLUSTER_BLOCKS;
    s->version = STORAGE_DELTA_VERSION;
    uint8_t *keep = malloc(s->bitmap_bytes); // (`bitmap` may be what the layout replaces)
    if (!keep)
        return STATUS_E_NOMEM;
    memcpy(keep, bitmap, s->bitmap_bytes);
    char *tmp = str_printf("%s.tmp", s->delta_path);
    uint8_t *slot = NULL;
    int from = s->delta_fd, to = -1;
    status_t rc = tmp ? delta_layout_init(s) : STATUS_E_NOMEM;
    if (rc == STATUS_OK && !(slot = malloc((size_t)slot_bytes(s))))
        rc = STATUS_E_NOMEM;
    if (rc == STATUS_OK && (to = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0666)) < 0)
        rc = STATUS_E_IO;
    if (rc == STATUS_OK)
        memcpy(s->bitmap, keep, s->bitmap_bytes);
    s->slots_used = 0;
    for (uint64_t c = 0; rc == STATUS_OK && c < s->cluster_count; c++) {
        bool any = false;
        memset(slot, 0, (size_t)slot_bytes(s));
        for (uint32_t i = 0; rc == STATUS_OK && i < s->cluster_blocks; i++) {
            uint64_t b = c * s->cluster_blocks + i;
            if (b >= s->block_count || !bitmap_test(keep, (uint32_t)b))
                continue;
            any = true;
            rc = read_at(from, slot + (size_t)i * s->block_size, s->block_size, block_pos(v1_data, b, s->block_size));
        }
        if (rc == STATUS_OK && any) {
            rc = write_at(to, slot, (size_t)slot_bytes(s), slot_pos(s, s->slots_used));
            s->table[c] = (uint32_t)++s->slots_used;
        }
    }
    if (rc == STATUS_OK) {
        s->delta_fd = to;
        rc = delta_write_tables(s, false, s->bitmap, s->table);
        if (rc == STATUS_OK)
            rc = delta_write_tables(s, true, s->bitmap, s->table);
        if (rc == STATUS_OK)
            rc = delta_write_header(s);
        if (rc == STATUS_OK && fd_size(to) < (off_t)s->data_offset && ftruncate(to, (off_t)s->data_offset) != 0)
            rc = STATUS_E_IO;
        if (rc == STATUS_OK)
            rc = delta_sync(s);
        s->delta_fd = from;
    }
    if (to >= 0 && close(to) != 0 && rc == STATUS_OK)
        rc = STATUS_E_IO;
    if (rc == STATUS_OK) {
        // Neither file is open across the rename: OPFS moves no open file
        close(from);
        s->delta_fd = -1;
        if (rename(tmp, s->delta_path) != 0)
            rc = STATUS_E_IO;
        else if (!s->transient && host_file_sync_parent(s->delta_path) != 0)
            rc = STATUS_E_IO;
        s->delta_fd = open(s->delta_path, O_RDWR | O_CLOEXEC);
        if (s->delta_fd < 0)
            rc = STATUS_E_IO;
    }
    if (rc != STATUS_OK) {
        LOG(0, "storage: cannot rewrite the version-1 delta %s (errno=%d)", s->delta_path, errno);
        if (tmp && to >= 0)
            unlink(tmp);
    }
    free(slot);
    free(keep);
    free(tmp);
    return rc;
}

// Bring a delta an earlier build wrote to its last commit, or (resuming one
// it closed cleanly) to the state it was closed in, and mark it as one whose
// journal holds commit records.  Those builds rewrote the tables in place,
// the current pair first, the committed pair, then the header; a delta cut
// short in the middle of that is recovered: forward to the new commit when
// the current pair is already whole -- its data was written before any table
// -- and else back, without the blocks whose slots the committed table does
// not have.  Every step can be cut short and run again.
static status_t legacy_open(storage_t *s, const uint8_t *h) {
    size_t bm = s->bitmap_bytes;
    status_t rc;
    if (RD_LE32(h + 4) == STORAGE_DELTA_VERSION_V1) {
        uint8_t *bits = malloc(bm);
        if (!bits)
            return STATUS_E_NOMEM;
        // Resumed, the current bitmap is the state; else the committed one
        rc = read_at(s->delta_fd, bits, bm, STORAGE_DELTA_HEADER_V1 + (off_t)(s->resume ? 0 : bm));
        if (rc == STATUS_OK && !s->resume)
            rc = legacy_undo(s, bits, NULL);
        if (rc == STATUS_OK)
            rc = delta_sync(s);
        if (rc == STATUS_OK)
            rc = legacy_convert_v1(s, bits);
        free(bits);
    } else {
        s->version = STORAGE_DELTA_VERSION;
        s->base_generation = RD_LE64(h + 56);
        uint64_t slots = RD_LE64(h + 32);
        if (read_at(s->delta_fd, s->bitmap, bm, file_bitmap_pos(s, false)) != STATUS_OK ||
            read_at(s->delta_fd, s->committed_bitmap, bm, file_bitmap_pos(s, true)) != STATUS_OK ||
            read_at(s->delta_fd, s->table, s->table_bytes, file_table_pos(s, false)) != STATUS_OK ||
            read_at(s->delta_fd, s->committed_table, s->table_bytes, file_table_pos(s, true)) != STATUS_OK)
            return STATUS_E_IO;
        bool resume = s->resume && RD_LE32(h + 40) == STORAGE_DELTA_CLEAN && legacy_current_whole(s);
        bool torn = !blocks_have_slots(s, s->committed_bitmap, s->committed_table);
        for (uint64_t c = 0; c < s->cluster_count && !torn; c++)
            torn = s->committed_table[c] > slots;
        bool forward = !resume && torn && memcmp(s->bitmap, s->committed_bitmap, bm) == 0 && legacy_current_whole(s);
        if (torn && !resume)
            LOG(0, "storage: the last commit of %s was cut short; recovering the %s", s->delta_path,
                forward ? "new state" : "state before it");
        if (forward)
            s->base_generation++;
        s->log_required = s->base_generation;
        if (!resume && !forward) {
            for (uint64_t c = 0; torn && c < s->cluster_count; c++) {
                if (s->committed_table[c] > slots)
                    s->committed_table[c] = 0;
                for (uint32_t i = 0; !s->committed_table[c] && i < s->cluster_blocks; i++)
                    if (c * s->cluster_blocks + i < s->block_count)
                        bitmap_clear(s->committed_bitmap, (uint32_t)(c * s->cluster_blocks + i));
            }
            rc = legacy_undo(s, s->committed_bitmap, s->committed_table);
            if (rc == STATUS_OK)
                rc = delta_sync(s);
            if (rc != STATUS_OK)
                return rc;
            memcpy(s->meta, s->committed_meta, s->meta_len);
        }
        // The committed pair first, and synced, while the current pair can
        // still say the same again; the header with the mark last
        slots_rebuild(s);
        rc = delta_write_tables(s, true, s->bitmap, s->table);
        if (rc == STATUS_OK)
            rc = delta_sync(s);
        if (rc == STATUS_OK)
            rc = delta_write_tables(s, false, s->bitmap, s->table);
        if (rc == STATUS_OK)
            rc = delta_sync(s);
        if (rc == STATUS_OK)
            rc = delta_write_header(s);
        if (rc == STATUS_OK)
            rc = delta_sync(s);
    }
    // The preimages are used up, and the header says they are not records
    if (rc == STATUS_OK && ftruncate(s->journal_fd, 0) != 0)
        rc = STATUS_E_IO;
    return rc;
}

// Check a delta's header against the geometry asked for.  STATUS_E_INVAL
// when it is no delta, or one of another disk.
static status_t header_check(const storage_t *s, const uint8_t *h, size_t got) {
    if (got < STORAGE_DELTA_HEADER_V1 || memcmp(h, STORAGE_DELTA_MAGIC, STORAGE_DELTA_MAGIC_SIZE) != 0)
        return STATUS_E_INVAL;
    uint32_t version = RD_LE32(h + 4);
    if (version < STORAGE_DELTA_VERSION_V1 || version > STORAGE_DELTA_VERSION_LOG)
        return STATUS_E_INVAL;
    if (RD_LE64(h + 8) != s->block_count || RD_LE32(h + 16) != s->block_size)
        return STATUS_E_INVAL;
    if (version == STORAGE_DELTA_VERSION_V1)
        return STATUS_OK;
    if (got < STORAGE_DELTA_HEADER_SIZE)
        return STATUS_E_IO;
    uint32_t cb = RD_LE32(h + 20);
    if (cb == 0 || cb > (1u << 20) || RD_LE64(h + 24) != (s->block_count + cb - 1) / cb)
        return STATUS_E_INVAL;
    return STATUS_OK;
}

// Open (creating) the delta and journal files and read the state.  Called
// once by storage_new, or by the first write of a lazy instance.
static status_t storage_open_files(storage_t *s) {
    s->delta_fd = open(s->delta_path, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (s->delta_fd < 0)
        return STATUS_E_IO;
    s->journal_fd = open(s->journal_path, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (s->journal_fd < 0)
        return STATUS_E_IO;

    uint8_t h[STORAGE_DELTA_HEADER_SIZE] = {0};
    ssize_t got = pread_full(s->delta_fd, h, sizeof h, 0);
    if (got < 0)
        return STATUS_E_IO;
    if (delta_unborn(s, h, got)) {
        // A journal with commits in it says otherwise: the delta lost them
        log_scan_t log;
        log_scan(s->journal_fd, 0, 0, 0, &log);
        if (log.last != 0) {
            LOG(0, "storage: the delta %s is empty, and its journal is not", s->delta_path);
            return STATUS_E_INVAL;
        }
        return delta_create(s);
    }
    status_t rc = header_check(s, h, (size_t)got);
    if (rc != STATUS_OK)
        return rc;
    s->version = RD_LE32(h + 4);
    s->cluster_blocks = s->version == STORAGE_DELTA_VERSION_V1 ? STORAGE_DELTA_CLUSTER_BLOCKS : RD_LE32(h + 20);
    rc = delta_layout_init(s);
    if (rc != STATUS_OK)
        return rc;
    if (s->version == STORAGE_DELTA_VERSION_V1 || RD_LE32(h + 44) != STORAGE_DELTA_LOG) {
        rc = legacy_open(s, h);
        if (rc != STATUS_OK)
            return rc;
    } else {
        s->base_generation = RD_LE64(h + 56);
        s->log_required = RD_LE64(h + 48);
    }
    return state_load(s, false, 0);
}

static void storage_close_files(storage_t *s) {
    if (s->delta_fd >= 0)
        close(s->delta_fd);
    if (s->journal_fd >= 0)
        close(s->journal_fd);
    s->delta_fd = s->journal_fd = -1;
}

// A lazy instance's files, created on its first write.
static status_t storage_files_ready(storage_t *s) {
    if (!s->files_pending)
        return STATUS_OK;
    status_t rc = storage_open_files(s);
    if (rc == STATUS_OK) {
        s->files_pending = false;
    } else { // the next write tries again
        storage_close_files(s);
    }
    return rc;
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

    s->block_count = config->block_count;
    s->block_size = config->block_size;
    s->delta_fd = s->journal_fd = -1;
    s->resume = config->resume;
    s->transient = config->transient;
    s->delta_path = strdup(config->delta_path);
    s->journal_path = strdup(config->journal_path);
    s->bitmap_bytes = (size_t)((config->block_count + 7) / 8);
    status_t rc = STATUS_E_NOMEM; // what a `goto fail` reports

    if (!s->delta_path || !s->journal_path)
        goto fail;

    // The base (optional — NULL for a blank image).  Any thread may read it:
    // an export streams it on the I/O worker while the guest reads it here.
    // A cached base (source_cached, what the image layer gives) is
    // thread-safe already, and a lock over it would make the guest's cache
    // hits wait behind the export's reads; anything else gets a lock of its
    // own, since most sources are not thread-safe.
    if (config->base) {
        s->base = source_is_cached(config->base) ? source_retain(config->base) : source_locked(config->base);
        if (!s->base)
            goto fail;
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

    // An export of these files' last instance can no longer count on them
    for (struct pin *p = s_pins; p; p = p->next)
        if (!p->storage && strcmp(p->delta_path, s->delta_path) == 0)
            atomic_store(&p->lost, true);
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
    for (struct pin *p = s_pins; p; p = p->next)
        if (p->storage == storage)
            p->storage = NULL;
    free(storage->delta_path);
    free(storage->journal_path);
    source_release(storage->base);
    // (A held run is dropped: it is uncommitted, and a clean close wrote it.)
    storage_close_files(storage);
    map_release(storage->map); // the views keep theirs
    free(storage->moved);
    free(storage->wbuf);
    free(storage->meta);
    free(storage->committed_meta);
    free(storage->free_slots);
    free(storage->retired);
    free(storage);
    return STATUS_OK;
}

status_t storage_close_clean(storage_t *storage) {
    if (!storage)
        return STATUS_OK;
    // What is not committed goes into a record of its own at the journal's
    // end, not synced: the reopen it is for is this process's.
    status_t rc = STATUS_OK;
    if (storage->dirty) {
        rc = delta_flush(storage);
        if (rc == STATUS_OK)
            rc = log_append(storage, LOG_CLEAN, storage->generation, storage->log_settled, storage->meta,
                            storage->committed_meta, false);
    }
    storage_delete(storage);
    return rc;
}

bool storage_has_blocks(const storage_t *storage) {
    if (!storage || !storage->bitmap)
        return false;
    for (size_t i = 0; i < storage->bitmap_bytes; i++)
        if (storage->bitmap[i] || storage->committed_bitmap[i])
            return true;
    return false;
}

// ============================================================================
// Public API: Block I/O
// ============================================================================

bool storage_block_in_delta(const storage_t *storage, uint64_t lba) {
    if (!storage || lba >= storage->block_count)
        return false;
    return bitmap_test(storage->bitmap, (uint32_t)lba);
}

// The base's blocks [lba, lba + n) into `buf`.  A block the base does not
// hold in full (a base shorter than the geometry) reads as zeros, as the
// export stream serves it; a block it does hold and cannot read is an
// error (0, or the source's negated errno / positive code), never silent
// zeros.  Shared by the guest read path, streaming and the load comparison.
static int base_read_blocks(source_t *base, uint64_t lba, uint64_t n, uint32_t bs, uint8_t *buf) {
    uint64_t at = (uint64_t)block_pos(0, lba, bs);
    uint64_t want = n * bs;
    uint64_t size = source_size(base);
    uint64_t held = at < size ? size - at : 0;
    if (held > want)
        held = want;
    held -= held % bs;
    memset(buf + held, 0, (size_t)(want - held));
    return held ? source_read_exact(base, at, buf, (size_t)held) : 0;
}

// The number of blocks from `lba` (at most `max`) that are modified and
// lie contiguously in the delta from `pos`.
static uint64_t delta_run_len(const delta_layout_t *l, const uint8_t *bitmap, uint64_t lba, off_t pos, uint64_t max) {
    uint64_t run = 1;
    while (run < max && bitmap_test(bitmap, (uint32_t)(lba + run)) &&
           delta_pos(l, lba + run) == pos + (off_t)(run * l->block_size))
        run++;
    return run;
}

// Read `n` modified blocks from `lba`, contiguous in the delta at `pos`.
static status_t read_delta_blocks(storage_t *s, uint32_t lba, off_t pos, uint64_t n, uint8_t *buf) {
    if (pos < 0 || delta_read(s, pos, buf, (size_t)n * s->block_size, NULL) != STATUS_OK) {
        int e = errno;
        LOG_ALERT("disk read failed: blocks %u..%llu of the delta %s: %s", lba, (unsigned long long)(lba + n - 1),
                  s->delta_path, pos < 0 ? "no slot" : strerror(e));
        memset(buf, 0, (size_t)n * s->block_size);
        return STATUS_E_IO;
    }
    return STATUS_OK;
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
        // Modified block — read from delta
        delta_layout_t l = layout_of(storage);
        return read_delta_blocks(storage, lba, delta_pos(&l, lba), 1, buffer);
    } else if (storage->base) {
        // Unmodified block — read from the base.
        if ((rc = base_read_blocks(storage->base, lba, 1, storage->block_size, buffer)) != 0) {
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
    delta_layout_t l = layout_of(storage);
    size_t i = 0;
    while (i < count) {
        uint32_t lba = (uint32_t)(first + i);
        if (bitmap_test(storage->bitmap, lba)) {
            // The run of modified blocks contiguous in the delta: one read
            // (the held write run served from memory, not written first).
            off_t pos = delta_pos(&l, lba);
            uint64_t run = pos < 0 ? 1 : delta_run_len(&l, storage->bitmap, lba, pos, count - i);
            if (read_delta_blocks(storage, lba, pos, run, out + i * bs) != STATUS_OK)
                return STATUS_E_IO;
            i += (size_t)run;
            continue;
        }
        // The run of unmodified blocks from here: one read of the base, or
        // a blank disk's zeros.
        size_t run = 1;
        while (i + run < count && !bitmap_test(storage->bitmap, lba + (uint32_t)run))
            run++;
        if (!storage->base) {
            memset(out + i * bs, 0, run * bs);
        } else if (base_read_blocks(storage->base, lba, run, (uint32_t)bs, out + i * bs) != 0) {
            // Read again block by block, so the failing block is named.
            for (size_t k = 0; k < run; k++)
                if (storage_read_block(storage, (uint64_t)(lba + k) * bs, out + (i + k) * bs) != STATUS_OK)
                    return STATUS_E_IO;
        }
        i += run;
    }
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

    status_t frc = storage_files_ready(storage);
    if (frc != STATUS_OK) {
        LOG_ALERT("disk write failed: cannot create the delta %s: %s", storage->delta_path, strerror(errno));
        return frc;
    }

    // Where the block goes, and the block itself (held while the next write
    // may join it)
    status_t hrc = place_block(storage, lba, buffer);
    if (hrc != STATUS_OK)
        return hrc;

    // The bitmap in memory only: the disk's follows at the next commit,
    // after the block data.
    bitmap_set(storage->bitmap, lba);
    storage->dirty = true;
    storage->changes++;

    return STATUS_OK;
}

// ============================================================================
// Public API: Rollback
// ============================================================================

status_t storage_apply_rollback(storage_t *storage) {
    if (!storage)
        return STATUS_E_INVAL;
    if (!storage->dirty)
        return STATUS_OK;
    storage->changes++; // what a read view snapshotted no longer holds
    // Nothing the last commit names was overwritten, so its tables are its
    // state; the held run holds only writes being rolled back.
    storage->wbuf_len = 0;
    memcpy(storage->meta, storage->committed_meta, storage->meta_len);
    storage->dirty = false;
    map_replace(storage, storage->table);
    slots_rebuild(storage);
    return delta_truncate_slots(storage);
}

// Make the current state the committed one, a new commit generation.  The
// slots it names reach the disk, then the record that names them: the commit
// is made when that record is whole on the disk, and not before.
static status_t commit_state(storage_t *s) {
    status_t rc = delta_flush(s);
    if (rc == STATUS_OK)
        rc = delta_sync(s);
    if (rc != STATUS_OK)
        return rc;
    // The slots this commit leaves are still the last one's
    size_t left = 0;
    for (uint64_t c = 0; c < s->cluster_count; c++)
        left += s->committed_table[c] && s->committed_table[c] != s->table[c];
    if (!retired_reserve(s, left))
        return STATUS_E_NOMEM;
    rc = log_append(s, LOG_COMMIT, s->generation + 1, s->settled, s->meta, s->committed_meta, true);
    if (rc != STATUS_OK)
        return rc;
    if (s->files_new && !s->transient && host_file_sync_parent(s->delta_path) != 0)
        LOG(1, "storage: cannot sync the directory of %s", s->delta_path);
    s->files_new = false;
    for (uint64_t c = 0; left && c < s->cluster_count; c++)
        if (s->committed_table[c] && s->committed_table[c] != s->table[c])
            s->retired[s->retired_count++] = (retired_slot_t){s->committed_table[c] - 1, s->generation};
    memcpy(s->committed_meta, s->meta, s->meta_len);
    s->generation++;
    s->log_settled = s->settled;
    s->dirty = false;
    // What only commits before `settled` named is free now that the disk
    // says nobody will ask for them.
    bool release = false;
    for (size_t i = 0; i < s->retired_count && !release; i++)
        release = s->retired[i].generation < s->log_settled;
    if (release && (s->version == STORAGE_DELTA_VERSION_LOG || delta_retire_base(s, s->log_settled) == STATUS_OK) &&
        retired_release(s, s->log_settled))
        slots_rebuild(s);
    return STATUS_OK;
}

status_t storage_clear_rollback(storage_t *storage) {
    if (!storage)
        return STATUS_E_INVAL;
    // Only do OPFS I/O if something changed since last commit.
    // This makes back-to-back checkpoints with no intervening writes free.
    if (!storage->dirty)
        return STATUS_OK;
    return commit_state(storage);
}

void storage_published(storage_t *storage) {
    if (!storage || storage->delta_fd < 0)
        return;
    storage->settled = storage->generation;
    if (storage->log_end >= LOG_FOLD_BYTES)
        (void)delta_fold(storage); // (it says why, and the journal still has everything)
}

status_t storage_rollback_to(storage_t *storage, uint64_t generation) {
    if (!storage)
        return STATUS_E_INVAL;
    status_t rc = storage_apply_rollback(storage);
    if (rc != STATUS_OK)
        return rc;
    if (generation != storage->generation) {
        if (storage->delta_fd < 0)
            return STATUS_E_INVAL;
        rc = state_load(storage, true, generation);
        if (rc != STATUS_OK)
            return rc;
        storage->changes++;
        map_replace(storage, storage->table);
    }
    storage->settled = generation;
    return STATUS_OK;
}

uint64_t storage_changes(const storage_t *storage) {
    return storage ? storage->changes : 0;
}

uint64_t storage_generation(const storage_t *storage) {
    return storage ? storage->generation : 0;
}

status_t storage_has_commit(const char *delta_path, const char *journal_path, uint64_t generation, uint64_t *last) {
    *last = 0;
    if (!delta_path || !journal_path)
        return STATUS_E_IO;
    int fd = open(delta_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return STATUS_E_IO;
    uint8_t h[STORAGE_DELTA_HEADER_SIZE] = {0};
    ssize_t got = pread_full(fd, h, sizeof h, 0);
    close(fd);
    if (got < STORAGE_DELTA_HEADER_V1 || memcmp(h, STORAGE_DELTA_MAGIC, STORAGE_DELTA_MAGIC_SIZE) != 0)
        return STATUS_E_INVAL;
    // An earlier build's delta is at the one commit its header names; a
    // version-1 delta records none: 0
    uint32_t version = RD_LE32(h + 4);
    *last = version == STORAGE_DELTA_VERSION_V1 ? 0 : RD_LE64(h + 56);
    if (version == STORAGE_DELTA_VERSION_V1 || RD_LE32(h + 44) != STORAGE_DELTA_LOG)
        return generation == *last ? STATUS_OK : STATUS_E_INVAL;
    int jfd = open(journal_path, O_RDONLY | O_CLOEXEC);
    if (jfd < 0)
        return STATUS_E_IO;
    log_scan_t log;
    log_scan(jfd, *last, header_oldest(version, *last, RD_LE64(h + 48)), generation, &log);
    close(jfd);
    *last = log.last;
    return log.found ? STATUS_OK : STATUS_E_INVAL;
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
        // A consolidated save touches no storage
        return storage_save_state(storage, &ctx, checkpoint_storage_write_cb);
    }
    // Quick: commit, and name the commit.  The delta at that commit is the
    // checkpoint's disk; a restore rolls back to it, and refuses a delta that
    // has been committed since (or never reached it).
    status_t rc = storage_clear_rollback(storage);
    if (rc != STATUS_OK)
        return rc;
    uint8_t le[8];
    WR_LE64(le, storage->generation);
    system_write_checkpoint_data(checkpoint, le, sizeof le, "storage_generation");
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
        uint8_t le[8];
        system_read_checkpoint_data(checkpoint, le, sizeof le, "storage_generation");
        if (checkpoint_has_error(checkpoint))
            return STATUS_ERROR;
    }
    return STATUS_OK;
}

bool storage_check_snapshot(checkpoint_t *checkpoint, uint64_t block_count) {
    uint8_t h[STORAGE_SNAPSHOT_HEADER_BYTES];
    system_read_checkpoint_data(checkpoint, h, sizeof(h));
    if (checkpoint_has_error(checkpoint))
        return false;
    storage_snapshot_header_t header = {
        .version = RD_LE32(h), .has_data = h[4], .block_count = RD_LE64(h + 8), .block_size = RD_LE32(h + 16)};
    const char *bad = NULL;
    bool consolidated = checkpoint_get_kind(checkpoint) == CHECKPOINT_KIND_CONSOLIDATED;
    if (header.version != STORAGE_SNAPSHOT_VERSION)
        bad = "its version is not this build's";
    else if (header.block_size < STORAGE_BLOCK_SIZE || header.block_size > STORAGE_MAX_BLOCK_SIZE ||
             header.block_size % 4 || header.block_count == 0 || header.block_count > UINT32_MAX)
        bad = "its geometry is out of range";
    else if (block_count && header.block_count != block_count)
        bad = "its block count is not the medium's";
    else if ((header.has_data != 0) != consolidated)
        bad = consolidated ? "a consolidated checkpoint's disk carries no blocks"
                           : "a quick checkpoint's disk carries blocks";
    if (bad) {
        LOG(0, "Error: the checkpoint's disk snapshot is unreadable (%s)", bad);
        return false;
    }
    return true;
}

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

    // Quick: the checkpoint's disk is the delta at the commit it names.  The
    // delta may have been written since (the emulator kept running), and even
    // committed (a later save whose file was not published): the journal
    // still has the commit.  A delta that no longer keeps it, or never reached
    // it, is not the checkpoint's disk, and the restore is refused.
    uint8_t le[8];
    system_read_checkpoint_data(checkpoint, le, sizeof le, "storage_generation");
    if (checkpoint_has_error(checkpoint))
        return STATUS_ERROR;
    uint64_t generation = RD_LE64(le);
    status_t rc = storage_rollback_to(storage, generation);
    if (rc == STATUS_E_INVAL)
        LOG(0, "storage: the delta is at commit %" PRIu64 ", and does not keep %" PRIu64 ", the checkpoint's",
            storage->generation, generation);
    return rc;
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
    int delta_fd;
    const uint8_t *bitmap;
    uint64_t block_count;
    uint32_t block_size;
    delta_layout_t layout; // where the delta keeps each modified block
    delta_map_t *map; // a view's: held while `layout` is followed and what it names read
} block_src_view_t;

static void view_lock(const block_src_view_t *v) {
    if (v->map)
        pthread_mutex_lock(&v->map->mu);
}
static void view_unlock(const block_src_view_t *v) {
    if (v->map)
        pthread_mutex_unlock(&v->map->mu);
}

static block_src_t block_source(const block_src_view_t *s, uint64_t block) {
    if (bitmap_test(s->bitmap, (uint32_t)block))
        return BLOCK_SRC_DELTA;
    return s->base ? BLOCK_SRC_BASE : BLOCK_SRC_ZERO;
}

// Stream every block through write_cb, telling `progress` (may be NULL)
// before each run.  A status_t, or -ECANCELED when `progress` stopped it.
static int stream_blocks(const block_src_view_t *storage, void *context, storage_write_callback_t write_cb,
                         progress_fn progress, void *progress_ctx) {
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
        if (progress &&
            progress(progress_ctx, block * storage->block_size, storage->block_count * storage->block_size) != 0) {
            rc = -ECANCELED;
            break;
        }
        // Extend the run while the source stays the same, capped by the chunk.
        block_src_t src = block_source(storage, block);
        uint64_t max_run = storage->block_count - block;
        if (max_run > chunk_blocks)
            max_run = chunk_blocks;
        // A delta run also has to stay contiguous in the file: consecutive
        // clusters sit wherever their slots were given.
        if (src == BLOCK_SRC_DELTA)
            view_lock(storage);
        off_t pos = src == BLOCK_SRC_DELTA ? delta_pos(&storage->layout, block) : 0;
        uint64_t run = 1;
        if (src == BLOCK_SRC_DELTA)
            run = pos < 0 ? 1 : delta_run_len(&storage->layout, storage->bitmap, block, pos, max_run);
        else
            while (run < max_run && block_source(storage, block + run) == src)
                run++;

        size_t run_bytes = (size_t)run * storage->block_size;

        if (src == BLOCK_SRC_ZERO) {
            memset(buffer, 0, run_bytes);
        } else if (src == BLOCK_SRC_DELTA) {
            // The delta is written a block at a time and every bit-set
            // block therefore lies within EOF, so a short read there is
            // real corruption.
            bool whole = pos >= 0 && read_at(storage->delta_fd, buffer, run_bytes, pos) == STATUS_OK;
            view_unlock(storage);
            if (!whole) {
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
            if (base_read_blocks(storage->base, block, run, storage->block_size, buffer) != 0) {
                LOG(0, "storage: base unreadable within blocks %" PRIu64 "..%" PRIu64 "; stream abandoned", block,
                    block + run - 1);
                rc = STATUS_E_IO;
                break;
            }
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
    }
    if (rc == STATUS_OK && progress) // the whole of it: the last report
        progress(progress_ctx, storage->block_count * storage->block_size, storage->block_count * storage->block_size);

    free(buffer);
    return rc;
}

status_t storage_save_state(storage_t *storage, void *context, storage_write_callback_t write_cb) {
    if (!storage || !context || !write_cb)
        return STATUS_E_INVAL;
    if (delta_flush(storage) != STATUS_OK)
        return STATUS_E_IO;
    block_src_view_t v = {
        .base = storage->base,
        .delta_fd = storage->delta_fd,
        .bitmap = storage->bitmap,
        .block_count = storage->block_count,
        .block_size = storage->block_size,
        .layout = layout_of(storage),
    };
    // Not cancellable, so the result is always a status_t
    return (status_t)stream_blocks(&v, context, write_cb, NULL, NULL);
}

// === Export views ============================================================

struct storage_export_view {
    block_src_view_t src;
    uint8_t *bitmap_copy;
    uint32_t *table_copy; // an export's: the clusters as they were (pin)
    struct pin pin; // in s_pins when it has a delta_path
};

storage_export_view_t *storage_read_view_begin(storage_t *storage) {
    if (!storage)
        return NULL;
    storage_export_view_t *v = calloc(1, sizeof *v);
    if (!v)
        return NULL;
    v->src.delta_fd = -1;
    // What the guest wrote so far is in the delta file once flushed; the
    // bitmap copy names those blocks.
    if (delta_flush(storage) != STATUS_OK) {
        free(v);
        return NULL;
    }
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
    v->src.map = map_acquire(storage);
    v->src.layout.table = v->src.map ? v->src.map->table : NULL;
    // The base source is shared (its reads are locked); the delta gets a
    // handle of its own.
    v->src.base = source_retain(storage->base);
    // A lazy instance nothing has written has no delta file: every block
    // comes from the base, and the (all-clear) bitmap never asks for one.
    if (storage->delta_fd >= 0)
        v->src.delta_fd = open(storage->delta_path, O_RDONLY | O_CLOEXEC);
    if (!v->src.map || (storage->delta_fd >= 0 && v->src.delta_fd < 0)) {
        storage_export_view_end(v);
        return NULL;
    }
    return v;
}

storage_export_view_t *storage_export_view_begin(storage_t *storage) {
    storage_export_view_t *v = storage_read_view_begin(storage);
    if (!v)
        return NULL;
    // Its own table in place of the one that follows the guest
    v->table_copy = malloc(storage->table_bytes);
    v->pin.delta_path = strdup(storage->delta_path);
    if (!v->table_copy || !v->pin.delta_path) {
        free(v->pin.delta_path);
        v->pin.delta_path = NULL;
        storage_export_view_end(v);
        return NULL;
    }
    memcpy(v->table_copy, storage->table, storage->table_bytes);
    v->src.layout.table = v->table_copy;
    map_release(v->src.map);
    v->src.map = NULL;
    v->pin.storage = storage;
    v->pin.bitmap = v->bitmap_copy;
    v->pin.table = v->table_copy;
    v->pin.next = s_pins;
    s_pins = &v->pin;
    return v;
}

status_t storage_view_read_blocks(storage_export_view_t *v, uint64_t first, void *buffer, size_t count) {
    if (!v || (!buffer && count))
        return STATUS_E_INVAL;
    const block_src_view_t *s = &v->src;
    if (first > s->block_count || count > s->block_count - first)
        return STATUS_E_RANGE;
    uint8_t *out = buffer;
    size_t bs = s->block_size;
    for (size_t i = 0; i < count; i++) {
        uint64_t lba = first + i;
        uint8_t *dst = out + i * bs;
        block_src_t src = block_source(s, lba);
        if (src == BLOCK_SRC_ZERO) {
            memset(dst, 0, bs);
        } else if (src == BLOCK_SRC_DELTA) {
            // The view's own handle, where the block is now: one the guest
            // has since rewritten reads as rewritten (a later, never
            // another block).
            view_lock(s);
            off_t pos = delta_pos(&s->layout, lba);
            bool whole = pos >= 0 && read_at(s->delta_fd, dst, bs, pos) == STATUS_OK;
            view_unlock(s);
            if (!whole) {
                memset(dst, 0, bs);
                return STATUS_E_IO;
            }
        } else {
            // The base, as storage_read_block reads it: past its end, zeros.
            uint64_t at = block_pos(0, lba, (uint32_t)bs);
            if (at + bs > source_size(s->base))
                memset(dst, 0, bs);
            else if (source_read_exact(s->base, at, dst, bs) != 0) {
                memset(dst, 0, bs);
                return STATUS_E_IO;
            }
        }
    }
    return STATUS_OK;
}

uint64_t storage_view_block_count(const storage_export_view_t *v) {
    return v ? v->src.block_count : 0;
}

int storage_export_view_write(storage_export_view_t *v, void *context, storage_write_callback_t write_cb,
                              progress_fn progress, void *progress_ctx) {
    if (!v || !context || !write_cb)
        return STATUS_E_INVAL;
    int rc = stream_blocks(&v->src, context, write_cb, progress, progress_ctx);
    return rc == STATUS_OK && atomic_load(&v->pin.lost) ? STATUS_E_IO : rc;
}

void storage_export_view_end(storage_export_view_t *v) {
    if (!v)
        return;
    source_release(v->src.base);
    if (v->src.delta_fd >= 0)
        close(v->src.delta_fd);
    map_release(v->src.map);
    if (v->pin.delta_path) {
        struct pin **pp = &s_pins;
        while (*pp != &v->pin)
            pp = &(*pp)->next;
        *pp = v->pin.next;
        if (v->pin.storage)
            slots_rebuild(v->pin.storage); // what only the export named is free
        free(v->pin.delta_path);
    }
    free(v->table_copy);
    free(v->bitmap_copy);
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
// 10 MB disk 20,480 of them.
static void read_base_run(storage_t *storage, uint64_t first, uint64_t n, uint8_t *buf) {
    const uint32_t bs = storage->block_size;
    if (!storage->base) {
        memset(buf, 0, (size_t)n * bs);
        return;
    }
    if (base_read_blocks(storage->base, first, n, bs, buf) == 0)
        return;
    // The run would not read whole: block by block, a failed one as zeros.
    for (uint64_t i = 0; i < n; i++)
        if (base_read_blocks(storage->base, first + i, 1, bs, buf + (size_t)i * bs) != 0)
            memset(buf + (size_t)i * bs, 0, bs);
}

status_t storage_load_state(storage_t *storage, void *context, storage_read_callback_t read_cb) {
    if (!storage || !context || !read_cb)
        return STATUS_E_INVAL;
    status_t frc = storage_files_ready(storage);
    if (frc != STATUS_OK)
        return frc;
    storage->changes++;

    // The stream replaces the whole disk, so nothing of the current state
    // stays: no block, no slot.  The last commit's slots are left alone, as
    // for any write.
    storage->wbuf_len = 0;
    memset(storage->meta, 0, storage->meta_len);
    storage->dirty = true;
    map_replace(storage, NULL);
    slots_rebuild(storage);

    // The base is read a run at a time to compare against, as the delta is
    // written (delta_hold): a call per block was a filesystem round trip per
    // 512 bytes, which under WasmFS/OPFS made opening a Save State of a
    // machine with a hard disk take minutes.  If the allocation fails, a run
    // is a single block.
    uint64_t chunk_blocks = STORAGE_STREAM_CHUNK_BYTES / storage->block_size;
    uint8_t one_base_block[STORAGE_MAX_BLOCK_SIZE];
    uint8_t *base_run = malloc((size_t)chunk_blocks * storage->block_size);
    if (!base_run) {
        base_run = one_base_block;
        chunk_blocks = 1;
    }
    uint64_t base_first = 0, base_count = 0; // the blocks base_run holds

    status_t rc = STATUS_OK;
    uint8_t incoming[STORAGE_MAX_BLOCK_SIZE];
    for (uint64_t block = 0; block < storage->block_count; block++) {
        if (read_exact(read_cb, context, incoming, storage->block_size) != STATUS_OK) {
            rc = STATUS_ERROR;
            break;
        }

        // A block that reads the same from the base (zeros where there is
        // none, as storage_read_block reads it) stays unmodified: only what
        // differs goes into the delta.  Writing every block would make the
        // delta of an opened Save State as large as the whole disk (500 MB of
        // the browser's storage per restore of a 500 MB disk).
        if (block >= base_first + base_count) {
            base_first = block;
            base_count = storage->block_count - block < chunk_blocks ? storage->block_count - block : chunk_blocks;
            read_base_run(storage, base_first, base_count, base_run);
        }
        const uint8_t *original = base_run + (size_t)(block - base_first) * storage->block_size;
        if (memcmp(incoming, original, storage->block_size) == 0)
            continue;
        rc = place_block(storage, (uint32_t)block, incoming);
        if (rc != STATUS_OK)
            break;
        bitmap_set(storage->bitmap, (uint32_t)block);
    }
    if (base_run != one_base_block)
        free(base_run);
    if (rc == STATUS_OK)
        rc = commit_state(storage);
    if (rc != STATUS_OK) {
        (void)storage_apply_rollback(storage); // the last commit again
        return rc;
    }
    // It came from a consolidated checkpoint, which needs no commit of this disk
    storage->settled = storage->generation;
    map_replace(storage, storage->table);
    return STATUS_OK;
}
