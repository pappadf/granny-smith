// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// storage.c
// Delta-file storage engine implementation.
//
// Layout of a delta file (version 2, what every new delta is):
//   [0..63]                      Header (magic, version, block_count, block_size,
//                                cluster_blocks, cluster_count, slots_committed,
//                                clean mark, slots_used, commit generation)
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

#include "checkpoint.h"
#include "common.h"
#include "source.h"
#include "status.h"

#include "log.h"

LOG_USE_CLASS(image);

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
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
    64 // v1's fields + cluster_blocks(4) + cluster_count(8) + slots_committed(8) + clean(4) + reserved(4) +
       // slots_used(8) + generation(8)

// The clean-close mark (header offset 40): the current tables and the slot
// count at offset 48 were written by storage_close_clean, so a resuming
// reopen may keep them.  Zero in every other header, old ones included.
#define STORAGE_DELTA_CLEAN 0x4E454C43u // "CLEN"

// Blocks per cluster in a new delta: 64 x 512 B = 32 KB.  The header records
// it, so the choice is not frozen.
#define STORAGE_DELTA_CLUSTER_BLOCKS 64

// One journal entry = LBA(4) + one block of data.  Block size is per-instance
// (storage->block_size), so the stride is computed at runtime, not fixed.
#define STORAGE_JOURNAL_ENTRY_SIZE(s) (4 + (size_t)(s)->block_size)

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

// The storage instance
struct storage_t {
    source_t *base; // Original image, read-only: cached or locked, so any thread may read it
    FILE *delta_fp; // Delta file, read-write, kept open
    uint8_t *wbuf; // guest writes not yet in delta_fp: one run, adjacent in the delta (delta_flush)
    uint32_t *wbuf_lba; // the block each of the run's blocks is
    off_t wbuf_pos; // where the run goes in the delta
    size_t wbuf_len; // its bytes; 0 when empty
    uint8_t *jbuf; // staging for the run's journal entries (delta_journal_run)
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
    // Commits made to this delta since it was created: the header's, bumped by
    // every commit.  A quick checkpoint names the generation it committed, and
    // its restore refuses a delta at any other (storage_restore_from_checkpoint).
    uint64_t generation;

    uint8_t *journaled; // In-memory index: 1 bit per block with a preimage in the journal
    size_t journal_count; // entries in the journal

    bool bitmap_dirty; // True if bitmap or table changed since last flush

    bool resume; // storage_config_t.resume: keep a cleanly closed delta's current state
    uint32_t clean; // the header's clean-close mark: STORAGE_DELTA_CLEAN or 0
    uint64_t slots_saved; // the header's slot count, as a clean close wrote it

    // The delta file, for an export view's own handle.
    char *delta_path;
    char *journal_path; // the journal's; kept for a lazy instance's first write
    // A lazy instance (storage_config_t.lazy) whose delta and journal do not
    // exist yet: created by the first write, so an image nothing writes to
    // never touches the filesystem.
    bool files_pending;
    int export_locks; // exports in flight: guest writes are refused
    uint64_t changes; // block-content changes: writes, rollbacks, loads (storage_changes)
    struct storage_t *live_next; // the registry of live storages (export_view_end)
};

// Every storage alive, so a view's end can tell whether the storage it
// locked still exists.
static storage_t *s_live_storages;

static void live_add(storage_t *s) {
    s->live_next = s_live_storages;
    s_live_storages = s;
}

static void live_remove(storage_t *s) {
    for (storage_t **pp = &s_live_storages; *pp; pp = &(*pp)->live_next) {
        if (*pp == s) {
            *pp = s->live_next;
            return;
        }
    }
}

static bool live_has(const storage_t *s) {
    for (storage_t *p = s_live_storages; p; p = p->live_next)
        if (p == s)
            return true;
    return false;
}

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

// What delta_pos returns when the block's cluster has no slot yet.
#define DELTA_POS_NONE (-1)

// Byte position of block `lba` in the delta, or DELTA_POS_NONE when its cluster has no
// slot yet (v2 only; a v1 delta has a place for every block).
static off_t delta_pos(const delta_layout_t *l, uint64_t lba) {
    if (!l->cluster_blocks)
        return block_pos(l->data_offset, lba, l->block_size);
    uint32_t slot = l->table[lba / l->cluster_blocks];
    if (!slot)
        return DELTA_POS_NONE;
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

// The guest's writes reach the delta in runs: a write that lands right after
// the previous one in the delta joins it in memory, a write to a block the
// run already holds replaces it there, and the run goes out in one host
// write when the next write does not fit it, it is full, or anything else
// writes the file or seeks it -- every such access goes through delta_seek,
// which writes the run first.  Reads do not: delta_read serves what the run
// holds from memory and the rest from the file.  In the browser each host
// call is a round trip to the file system's thread (~1.4 ms), and a copy's
// 512-byte writes were each one.  What is held is only ever uncommitted: a
// commit, a checkpoint and an export flush first, and the bitmap on disk
// never names a block still held.
#define DELTA_RUN_MAX (256u << 10)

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

// Journal the preimages the held run needs, before the run may overwrite
// them (write-ahead): every held block that was committed and has no
// preimage yet.  Their delta slots still hold the committed data -- the run
// is what would overwrite it -- so they are read straight from the file, in
// one read from the first such block to the last (the run is contiguous in
// the delta, and a committed block's slot lies inside the file), and
// appended in one write, flushed before the run is written.  On failure the
// journal is cut back to its last whole entry and nothing is indexed.
static status_t delta_journal_run(storage_t *s) {
    size_t bs = s->block_size;
    size_t n = s->wbuf_len / bs;
    size_t lo = n, hi = 0, need = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t lba = s->wbuf_lba[i];
        if (bitmap_test(s->committed_bitmap, lba) && !bitmap_test(s->journaled, lba)) {
            if (lo == n)
                lo = i;
            hi = i;
            need++;
        }
    }
    if (!need)
        return STATUS_OK;
    size_t entry = 4 + bs;
    size_t span = (hi - lo + 1) * bs;
    if (!s->jbuf && !(s->jbuf = malloc((DELTA_RUN_MAX / STORAGE_BLOCK_SIZE) * (4 + STORAGE_MAX_BLOCK_SIZE))))
        return STATUS_E_NOMEM;
    uint8_t *old = malloc(span);
    if (!old)
        return STATUS_E_NOMEM;
    off_t at = s->wbuf_pos + (off_t)(lo * bs);
    if (fflush(s->delta_fp) != 0 || pread_full(fileno(s->delta_fp), old, span, at) != (ssize_t)span) {
        LOG_ALERT("disk write failed: cannot read preimages from the delta %s: %s", s->delta_path, strerror(errno));
        clearerr(s->delta_fp);
        free(old);
        return STATUS_E_IO;
    }
    size_t k = 0;
    for (size_t i = lo; i <= hi; i++) {
        uint32_t lba = s->wbuf_lba[i];
        if (!bitmap_test(s->committed_bitmap, lba) || bitmap_test(s->journaled, lba))
            continue;
        WR_LE32(s->jbuf + k * entry, lba);
        memcpy(s->jbuf + k * entry + 4, old + (i - lo) * bs, bs);
        k++;
    }
    free(old);
    // The stream is buffered, so a short write (ENOSPC) may only show at
    // the flush.
    if (fwrite(s->jbuf, entry, need, s->journal_fp) != need || fflush(s->journal_fp) != 0) {
        LOG_ALERT("disk write failed: cannot journal %zu preimage(s) of %s", need, s->delta_path);
        journal_trim_partial(s);
        return STATUS_E_IO;
    }
    for (size_t i = lo; i <= hi; i++) {
        uint32_t lba = s->wbuf_lba[i];
        if (bitmap_test(s->committed_bitmap, lba) && !bitmap_test(s->journaled, lba))
            journal_index_add(s, lba);
    }
    return STATUS_OK;
}

// Write the held run to the delta, its preimages journaled first.  On
// failure the run stays held (a later flush tries again), and the caller
// reports the error.
static status_t delta_flush(storage_t *s) {
    if (!s->wbuf_len)
        return STATUS_OK;
    status_t jrc = delta_journal_run(s);
    if (jrc != STATUS_OK)
        return jrc;
    if (fseeko(s->delta_fp, s->wbuf_pos, SEEK_SET) != 0 || fwrite(s->wbuf, s->wbuf_len, 1, s->delta_fp) != 1) {
        LOG_ALERT("disk write failed: %zu bytes at %lld of the delta %s: %s", s->wbuf_len, (long long)s->wbuf_pos,
                  s->delta_path, strerror(errno));
        clearerr(s->delta_fp);
        return STATUS_E_IO;
    }
    s->wbuf_len = 0;
    return STATUS_OK;
}

// fseeko on the delta, the held run written first.  0 or a negative errno, as fseeko.
static int delta_seek(storage_t *s, off_t pos, int whence) {
    if (delta_flush(s) != STATUS_OK)
        return -EINVAL;
    return fseeko(s->delta_fp, pos, whence);
}

// Read `len` bytes at delta position `pos` without writing the held run:
// what the run holds comes from memory, the rest from the file (stdio's own
// buffer flushed first, so the file reads as written).  STATUS_E_IO when
// the file holds less than the rest.
static status_t delta_read(storage_t *s, off_t pos, void *buf, size_t len) {
    off_t end = pos + (off_t)len;
    off_t ws = s->wbuf_pos, we = s->wbuf_pos + (off_t)s->wbuf_len;
    bool overlap = s->wbuf_len && ws < end && pos < we;
    if (!(overlap && ws <= pos && end <= we)) {
        if (fflush(s->delta_fp) != 0) {
            clearerr(s->delta_fp);
            return STATUS_E_IO;
        }
        ssize_t got = pread_full(fileno(s->delta_fp), buf, len, pos);
        if (got < 0)
            return STATUS_E_IO;
        // A short read is whole only when the run holds the missing tail.
        if ((size_t)got < len && !(overlap && ws <= pos + got && we >= end))
            return STATUS_E_IO;
    }
    if (overlap) {
        off_t from = ws > pos ? ws : pos;
        off_t to = we < end ? we : end;
        memcpy((uint8_t *)buf + (from - pos), s->wbuf + (from - ws), (size_t)(to - from));
    }
    return STATUS_OK;
}

// Hold block `lba` for delta position `pos`: in place when the run already
// holds that position, joined to the run when it follows it, else the run
// is written and a new one started.
static status_t delta_hold(storage_t *s, off_t pos, uint32_t lba, const void *block) {
    size_t bs = s->block_size;
    if (s->wbuf_len && pos >= s->wbuf_pos && pos < s->wbuf_pos + (off_t)s->wbuf_len &&
        (pos - s->wbuf_pos) % (off_t)bs == 0) {
        memcpy(s->wbuf + (pos - s->wbuf_pos), block, bs);
        return STATUS_OK;
    }
    if (s->wbuf_len && (pos != s->wbuf_pos + (off_t)s->wbuf_len || s->wbuf_len + bs > DELTA_RUN_MAX)) {
        status_t rc = delta_flush(s);
        if (rc != STATUS_OK)
            return rc;
    }
    if (!s->wbuf && !(s->wbuf = malloc(DELTA_RUN_MAX)))
        return STATUS_E_NOMEM;
    if (!s->wbuf_lba && !(s->wbuf_lba = malloc((DELTA_RUN_MAX / STORAGE_BLOCK_SIZE) * sizeof(uint32_t))))
        return STATUS_E_NOMEM;
    if (!s->wbuf_len)
        s->wbuf_pos = pos;
    s->wbuf_lba[s->wbuf_len / bs] = lba;
    memcpy(s->wbuf + s->wbuf_len, block, bs);
    s->wbuf_len += bs;
    return STATUS_OK;
}

// Cut the data area back to the slots in use, dropping any slot allocated
// after them (v2).
static status_t delta_truncate_slots(storage_t *s) {
    if (s->version != STORAGE_DELTA_VERSION || !s->delta_fp)
        return STATUS_OK; // (no delta file yet: nothing was ever written)
    if (delta_flush(s) != STATUS_OK)
        return STATUS_E_IO;
    fflush(s->delta_fp);
    off_t want = (off_t)(s->data_offset + s->slots_used * slot_bytes(s));
    if (delta_seek(s, 0, SEEK_END) != 0)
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
        WR_LE32(h + 40, s->clean);
        WR_LE64(h + 48, s->slots_used);
        WR_LE64(h + 56, s->generation);
        len = STORAGE_DELTA_HEADER_SIZE;
    }
    if (delta_seek(s, 0, SEEK_SET) != 0 || fwrite(h, len, 1, s->delta_fp) != 1)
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
    if (delta_seek(s, 0, SEEK_SET) != 0 || fread(h, STORAGE_DELTA_HEADER_V1, 1, s->delta_fp) != 1)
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
        s->clean = RD_LE32(h + 40) == STORAGE_DELTA_CLEAN ? STORAGE_DELTA_CLEAN : 0;
        s->slots_saved = RD_LE64(h + 48);
        s->generation = RD_LE64(h + 56);
    }
    return delta_layout_init(s);
}

// Flush the metadata: both bitmaps, both cluster tables and the header's
// slot count.  The data the tables point at is flushed first, so a table
// never names a slot the file does not yet hold.
static status_t delta_flush_bitmaps(storage_t *s) {
    if (!s->delta_fp)
        return STATUS_OK; // a lazy instance nothing has written: no file to flush
    if (delta_flush(s) != STATUS_OK)
        return STATUS_E_IO;
    fflush(s->delta_fp);
    if (delta_seek(s, (off_t)s->bitmap_offset, SEEK_SET) != 0)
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

// Whether a cleanly closed delta's current state is whole: every slot its
// tables name is below the saved slot count.  (A slot's tail may lie past
// the end of the file: its blocks were never written, and are not read.)
static bool clean_state_whole(const storage_t *s) {
    if (s->slots_saved < s->slots_committed)
        return false;
    for (uint64_t c = 0; c < s->cluster_count; c++)
        if (s->table[c] > s->slots_saved || s->committed_table[c] > s->slots_committed)
            return false;
    return true;
}

// Read the bitmaps (and v2's tables) from the delta.  A v2 delta reopens at
// its last commit: slots past slots_committed are cut away, as a rollback
// would, and a current table naming one of them (a write-back torn by a
// crash) falls back to the committed state.  Asked to resume, a delta closed
// cleanly keeps its current state instead (storage_close_clean).  The mark
// is cleared either way, so a crash from here on is not taken for a clean
// close.
static status_t delta_read_bitmaps(storage_t *s) {
    if (delta_seek(s, (off_t)s->bitmap_offset, SEEK_SET) != 0)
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
    bool was_clean = s->clean == STORAGE_DELTA_CLEAN;
    s->clean = 0;
    if (was_clean && s->resume && clean_state_whole(s)) {
        s->slots_used = s->slots_saved;
        status_t rc = delta_truncate_slots(s);
        return rc == STATUS_OK ? delta_write_header(s) : rc;
    }
    if (was_clean && s->resume)
        LOG(0, "storage: a cleanly closed delta's current state is not whole; reopening at the last commit");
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
    status_t rc = delta_truncate_slots(s);
    return rc == STATUS_OK && was_clean ? delta_write_header(s) : rc;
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
    s->resume = config->resume;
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
    live_remove(storage);
    free(storage->delta_path);
    free(storage->journal_path);
    source_release(storage->base);
    if (storage->delta_fp) {
        delta_flush(storage); // (uncommitted, but the next open may keep it: a lazy commit, a reboot)
        fclose(storage->delta_fp);
    }
    free(storage->wbuf);
    free(storage->wbuf_lba);
    free(storage->jbuf);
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

status_t storage_close_clean(storage_t *storage) {
    if (!storage)
        return STATUS_OK;
    status_t rc = STATUS_OK;
    if (storage->delta_fp) {
        storage->clean = storage->version == STORAGE_DELTA_VERSION ? STORAGE_DELTA_CLEAN : 0;
        // The data, then both bitmaps and tables and (v2) the header with
        // the mark.  A v1 delta reopens at its current bitmap anyway.
        rc = delta_flush_bitmaps(storage);
        if (storage->journal_fp)
            fflush(storage->journal_fp);
    }
    storage_delete(storage);
    return rc;
}

bool storage_has_blocks(const storage_t *storage) {
    if (!storage)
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

// Give block `lba`'s cluster a slot if it has none (v2: the next one at the
// end of the data area) and return the block's delta position, or a negative errno when
// the slot numbers are exhausted.
static off_t place_block(storage_t *s, uint32_t lba) {
    delta_layout_t l = layout_of(s);
    off_t pos = delta_pos(&l, lba);
    if (pos >= 0)
        return pos;
    if (s->slots_used >= UINT32_MAX)
        return -EINVAL;
    s->table[lba / s->cluster_blocks] = (uint32_t)++s->slots_used;
    s->bitmap_dirty = true;
    return delta_pos(&l, lba);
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
    if (pos < 0 || delta_read(s, pos, buf, (size_t)n * s->block_size) != STATUS_OK) {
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
    // its preimage is read from where the replay will write it -- when the
    // held run goes out (delta_journal_run), before the new data can.
    off_t pos = place_block(storage, lba);
    if (pos < 0)
        return STATUS_E_RANGE;

    // Write new data to delta (held while the next write may join it)
    status_t hrc = delta_hold(storage, pos, lba, buffer);
    if (hrc != STATUS_OK)
        return hrc;

    // Update the bitmap in memory only.  The delta's on-disk bitmap changes
    // at the next commit, and delta_flush_bitmaps flushes the block data
    // first, so the bitmap on disk never names a block whose write is still
    // held or sitting in this FILE's buffer.
    bitmap_set(storage->bitmap, lba);
    storage->bitmap_dirty = true;
    storage->changes++;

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

status_t storage_apply_rollback(storage_t *storage) {
    if (!storage)
        return STATUS_E_INVAL;
    if (!uncommitted(storage))
        return STATUS_OK;
    storage->changes++; // what a read view snapshotted no longer holds

    // The held run is dropped unwritten: it holds only writes being rolled
    // back, and a committed block in it that has no preimage yet was never
    // overwritten in the file (its preimage is journaled when the run goes
    // out, delta_journal_run), so the file still holds its committed data.
    storage->wbuf_len = 0;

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
        if (pos < 0 || delta_seek(storage, pos, SEEK_SET) != 0 ||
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

// Make the current state the committed one, in memory and on disk: a new
// commit generation.
static status_t commit_state(storage_t *storage) {
    // The held run out first, while the committed bitmap still says which
    // of its blocks need a preimage.
    if (storage->delta_fp && delta_flush(storage) != STATUS_OK)
        return STATUS_E_IO;
    storage->generation++;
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
    // Only do OPFS I/O if something changed since last commit.
    // This makes back-to-back checkpoints with no intervening writes free.
    if (!uncommitted(storage))
        return STATUS_OK;
    return commit_state(storage);
}

status_t storage_rollback_to_commit(storage_t *storage) {
    status_t rc = storage_apply_rollback(storage);
    if (rc != STATUS_OK)
        return rc;
    // A reopened delta may still name blocks written after the commit into
    // clusters the commit had already placed (no preimage: they were never
    // committed), which the rollback above does not see: the committed
    // tables are the state.
    bool v2 = storage->version == STORAGE_DELTA_VERSION;
    if (memcmp(storage->bitmap, storage->committed_bitmap, storage->bitmap_bytes) == 0 &&
        (!v2 || memcmp(storage->table, storage->committed_table, storage->table_bytes) == 0))
        return STATUS_OK;
    storage->changes++;
    memcpy(storage->bitmap, storage->committed_bitmap, storage->bitmap_bytes);
    if (v2)
        memcpy(storage->table, storage->committed_table, storage->table_bytes);
    rc = delta_flush_bitmaps(storage);
    if (rc == STATUS_OK)
        storage->bitmap_dirty = false;
    return rc;
}

uint64_t storage_changes(const storage_t *storage) {
    return storage ? storage->changes : 0;
}

uint64_t storage_generation(const storage_t *storage) {
    return storage ? storage->generation : 0;
}

status_t storage_peek_generation(const char *delta_path, uint64_t *generation) {
    *generation = 0;
    FILE *f = delta_path ? fopen(delta_path, "rb") : NULL;
    if (!f)
        return STATUS_E_IO;
    uint8_t h[STORAGE_DELTA_HEADER_SIZE];
    size_t got = fread(h, 1, sizeof h, f);
    fclose(f);
    if (got < STORAGE_DELTA_HEADER_V1 || memcmp(h, STORAGE_DELTA_MAGIC, STORAGE_DELTA_MAGIC_SIZE) != 0)
        return STATUS_E_INVAL;
    if (RD_LE32(h + 4) != STORAGE_DELTA_VERSION || got < sizeof h)
        return STATUS_OK; // a version-1 delta records no generation: 0
    *generation = RD_LE64(h + 56);
    return STATUS_OK;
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
    // delta may have been written since (the emulator kept running): roll it
    // back to its last commit, which is that one exactly when the generations
    // agree.  A delta committed since -- a later quick save -- or one that
    // never reached it -- a save whose file was not published -- is not the
    // checkpoint's disk, and the restore is refused.
    uint8_t le[8];
    system_read_checkpoint_data(checkpoint, le, sizeof le, "storage_generation");
    if (checkpoint_has_error(checkpoint))
        return STATUS_ERROR;
    uint64_t generation = RD_LE64(le);
    status_t rc = storage_rollback_to_commit(storage);
    if (rc != STATUS_OK)
        return rc;
    if (generation != storage->generation) {
        LOG(0, "storage: the delta is at commit %" PRIu64 ", the checkpoint was saved at commit %" PRIu64,
            storage->generation, generation);
        return STATUS_E_INVAL;
    }
    return STATUS_OK;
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
        // A delta run also has to stay contiguous in the file: in a v2
        // delta, consecutive clusters sit wherever their slots were given.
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
    if (storage->delta_fp && delta_flush(storage) != STATUS_OK)
        return STATUS_E_IO;
    block_src_view_t v = {
        .base = storage->base,
        .delta_fp = storage->delta_fp,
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
    uint32_t *table_copy; // v2: the cluster table, as the bitmap
    storage_t *storage; // locked; checked against the live registry at end
};

storage_export_view_t *storage_read_view_begin(storage_t *storage) {
    if (!storage)
        return NULL;
    storage_export_view_t *v = calloc(1, sizeof *v);
    if (!v)
        return NULL;
    // What the guest wrote so far is in the delta file once flushed; the
    // bitmap copy names those blocks.
    if (storage->delta_fp && (delta_flush(storage) != STATUS_OK || fflush(storage->delta_fp) != 0)) {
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
    return v;
}

storage_export_view_t *storage_export_view_begin(storage_t *storage) {
    storage_export_view_t *v = storage_read_view_begin(storage);
    if (!v)
        return NULL;
    v->storage = storage;
    storage->export_locks++;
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
            // The view's own handle; a slot the guest has since rewritten
            // reads as it is now (a later, never a torn-in-the-index, block).
            off_t pos = delta_pos(&s->layout, lba);
            if (pos < 0 || fseeko(s->delta_fp, pos, SEEK_SET) != 0 || fread(dst, bs, 1, s->delta_fp) != 1) {
                clearerr(s->delta_fp);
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
    return stream_blocks(&v->src, context, write_cb, progress, progress_ctx);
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
        off_t pos = place_block(storage, (uint32_t)block);
        if (pos < 0) {
            rc = STATUS_E_RANGE;
            break;
        }

        // Write out the staged run when this block does not extend it
        if (run && (run == chunk_blocks || pos != run_pos + (off_t)(run * storage->block_size))) {
            if (delta_seek(storage, run_pos, SEEK_SET) != 0 ||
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
        (delta_seek(storage, run_pos, SEEK_SET) != 0 ||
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
