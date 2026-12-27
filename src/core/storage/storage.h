// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// storage.h
// Public API for the delta-file storage engine.
//
// Each disk image is backed by a base and two files:
//   base   — the original image, a read-only byte source (source.h), never
//            modified: a host file, or anything an adapter makes one
//   delta  — header (magic + bitmaps) + block data area for modified blocks
//   journal — append-only preimage log for crash recovery
//
// Reads check a bitmap: bit set → read from delta, bit clear → read from base.
// Writes go to the delta; the bitmap is updated in memory and flushed at
// checkpoint time.  A preimage journal captures old data before overwriting
// committed blocks, enabling crash recovery without a full sync step.

#ifndef STORAGE_H
#define STORAGE_H

#include <stddef.h>
#include <stdint.h>

#include "checkpoint.h"
#include "common.h"
#include "status.h"

#ifdef __cplusplus
extern "C" {
#endif

// Default block size in bytes.  Most disks (Mac SCSI HD, floppy data) use this;
// it is also the value every existing delta/checkpoint was written with.  A
// storage instance honours its own runtime block_size (see storage_config_t),
// so this is the default, not a universal truth.
#define STORAGE_BLOCK_SIZE 512

// Upper bound on a storage block.  Bounds the stack buffers used for journal
// preimages and block streaming so a variable block_size stays stack-safe.
// 512 (flat disks) and 532 (Lisa ProFile: 512 data + 20 inline tag) both fit.
#define STORAGE_MAX_BLOCK_SIZE 1024

// Opaque handle to a storage instance.
typedef struct storage_t storage_t;

// A byte source (source.h); storage reads its base through one.
typedef struct peel_source source_t; // source.h's byte source, without peeler.h

// Configuration passed to storage_new().
typedef struct {
    // The original image, read-only: any byte source -- a host file, a view
    // past a DiskCopy header, an NDIF chunk map, a member of an archive.
    // storage_new takes its own reference.  NULL for a blank disk.
    source_t *base;
    const char *delta_path; // Path to delta file (read-write, created if missing)
    const char *journal_path; // Path to preimage journal (created if missing)
    uint64_t block_count; // Number of logical blocks
    uint32_t block_size; // Bytes per block: a multiple of 4 in [512, STORAGE_MAX_BLOCK_SIZE] (512 default, 532 ProFile)
    // Create the delta and journal on the first write rather than now, when
    // they do not exist yet: a read-only image's scratch pair, which a probe
    // or a mount that never writes then never puts on disk.
    bool lazy;
    // Reopen a delta that was closed cleanly (storage_close_clean) at its
    // current state: its current tables, slots and journal, so a later
    // rollback still returns to the last commit.  A delta without the mark
    // (a crash) reopens at its last commit, as every delta does without
    // this.
    bool resume;
} storage_config_t;

// Callback signatures for streaming block data.
typedef int (*storage_write_callback_t)(void *context, const void *data, size_t size);

// === Exporting off the emulator thread ===
//
// An export view is a snapshot of the storage's READ side taken on the
// emulator thread -- its own handles on the base and delta files and a copy
// of the modification bitmap -- that another thread streams from with
// storage_export_view_write while the guest keeps reading the disk.  The
// storage is write-locked meanwhile: a guest write to it fails (what a
// drive being copied does), and storage_export_view_end lifts the lock
// (a storage deleted in between is recognised and skipped).
typedef struct storage_export_view storage_export_view_t;
storage_export_view_t *storage_export_view_begin(storage_t *storage);
// Any thread: streams every block (one callback per block, the checkpoint
// record shape), telling `progress` (may be NULL) before each run and
// stopping when it says so (common.h).  STATUS_OK; STATUS_E_IO when a block
// of the disk could not be read, STATUS_ERROR when write_cb failed, another
// STATUS_E_* failure, or -ECANCELED (a status_t is a negative errno,
// status.h, so one int holds all).
int storage_export_view_write(storage_export_view_t *v, void *context, storage_write_callback_t write_cb,
                              progress_fn progress, void *progress_ctx);
// Emulator thread: closes the view's handles and lifts the lock.  A read view
// (below) holds no lock, and may be ended on any thread.
void storage_export_view_end(storage_export_view_t *v);

// A read view: the same snapshot of the read side, taken on the emulator
// thread, without the write lock -- the guest keeps writing.  What a browser
// of an attached disk reads (image_live_source, image.h).  A block written
// before the view was taken reads from the delta as the slot holds it when
// read, so a block the guest rewrites since reads as rewritten; one first
// written since reads from the base.  A reader of a volume the guest is
// changing may therefore see it mid-update, as a second machine sharing the
// disk would.  Ended with storage_export_view_end.
storage_export_view_t *storage_read_view_begin(storage_t *storage);
// Any thread, one at a time: `count` blocks from block `first`, as
// storage_read_blocks reads them.  STATUS_E_RANGE outside the device,
// STATUS_E_IO when a block cannot be read.
status_t storage_view_read_blocks(storage_export_view_t *v, uint64_t first, void *buffer, size_t count);
// The view's blocks.
uint64_t storage_view_block_count(const storage_export_view_t *v);

// Changes to the blocks' contents since the storage was made: every write,
// rollback and load bumps it, so a read view taken at one count is current
// while the count stays the same.
uint64_t storage_changes(const storage_t *storage);
typedef int (*storage_read_callback_t)(void *context, void *data, size_t size);

// === Lifecycle ===
//
// The fallible calls below return a status_t: STATUS_OK, or STATUS_E_INVAL
// (a bad argument, or a delta / checkpoint payload that does not validate),
// STATUS_E_RANGE (a block or slot outside the device), STATUS_E_IO (a host
// file operation failed), STATUS_E_NOMEM, or STATUS_ERROR (the checkpoint
// stream reported an error, or the storage is locked by an export).

// Creates or opens a delta-file storage instance.
// If the delta file exists, reads its header and bitmaps.
// If the journal is non-empty, it is loaded (but NOT replayed automatically —
// call storage_apply_rollback() to replay before normal use if no checkpoint
// will be loaded).
status_t storage_new(const storage_config_t *config, storage_t **out_storage);

// Releases all resources (closes file handles, frees memory).
status_t storage_delete(storage_t *storage);

// Close cleanly: flush the held writes, write the current bitmap, cluster
// table and slot count to the delta and mark it closed clean, without
// committing and keeping the journal, then release everything as
// storage_delete does.  A reopen with storage_config_t.resume continues
// from exactly this state.
status_t storage_close_clean(storage_t *storage);

// True when the delta holds at least one block: written since the base,
// now or at the last commit.
bool storage_has_blocks(const storage_t *storage);

// === Checkpointing ===

// Serializes storage into a checkpoint stream.
// Quick checkpoints: commits (as storage_clear_rollback does) and writes the
// commit generation: the checkpoint's disk is the delta at that commit.
// Consolidated checkpoints: streams all block data via storage_save_state()
// and commits nothing.
// A NULL checkpoint is an error; to commit without one, call
// storage_clear_rollback().
status_t storage_checkpoint(storage_t *storage, checkpoint_t *checkpoint);

// Restores storage state from a checkpoint stream.
// Quick checkpoints: rolls the delta back to its last commit
// (storage_rollback_to_commit) and refuses it (STATUS_E_INVAL) unless that
// commit is the generation the checkpoint names.
// Consolidated checkpoints: loads all block data via storage_load_state().
// If storage is NULL, the serialized data is consumed and discarded.
status_t storage_restore_from_checkpoint(storage_t *storage, checkpoint_t *checkpoint);

// Pure, for a check (object_life_t.check): whether the snapshot at the read
// position is one storage_restore_from_checkpoint can read -- its version,
// a geometry storage_new accepts, its payload the checkpoint's kind (every
// block in a consolidated file, the commit generation in a quick one) and,
// with `block_count` non-zero, that many blocks.
bool storage_check_snapshot(checkpoint_t *checkpoint, uint64_t block_count);

// The commit generation: how many commits the delta has had since it was
// created (0 for a fresh one; a version-1 delta records none and reads 0).
uint64_t storage_generation(const storage_t *storage);

// The commit generation the delta file at `delta_path` records, read from
// its header without opening it as storage (a restore's probe, while the
// running machine may hold it).  STATUS_E_IO when it cannot be read,
// STATUS_E_INVAL when it is no delta.
status_t storage_peek_generation(const char *delta_path, uint64_t *generation);

// === Block I/O ===

// Reads one block (block_size bytes) at the given byte offset.  STATUS_E_IO
// (buffer zeroed) when the block cannot be read, from the delta or the base
// alike; a block past the end of a base shorter than the geometry reads as
// zeros.  A misaligned offset is STATUS_E_INVAL, one past the device
// STATUS_E_RANGE.
status_t storage_read_block(storage_t *storage, uint64_t offset, void *buffer);

// Reads `count` consecutive blocks at the given byte offset, as `count`
// storage_read_block calls would, but with one base read per run of
// unmodified blocks: a host file is read in large pieces, not per block.
status_t storage_read_blocks(storage_t *storage, uint64_t offset, void *buffer, size_t count);

// Writes one block (block_size bytes) at the given byte offset.
status_t storage_write_block(storage_t *storage, uint64_t offset, const void *buffer);

// True when block `lba` is in the delta: written since the base, as far as
// the in-memory modification bitmap knows (a consolidated restore clears
// the bit of a block equal to its base).  False out of range.
bool storage_block_in_delta(const storage_t *storage, uint64_t lba);

// === Rollback ===

// Replays the preimage journal: restores committed blocks in the delta,
// sets current bitmap = committed bitmap, truncates journal.
status_t storage_apply_rollback(storage_t *storage);

// Marks current state as committed: copies current bitmap to committed,
// flushes both bitmaps to delta header, truncates journal.
status_t storage_clear_rollback(storage_t *storage);

// storage_apply_rollback, and then the current tables made the committed ones
// whatever they hold (a reopened delta may name blocks written into clusters
// the commit had placed, which have no preimage): the delta exactly at its
// last commit.
status_t storage_rollback_to_commit(storage_t *storage);

// === Streaming (consolidated checkpoints / export) ===

// Streams the entire logical disk (block_count blocks) to write_cb.
status_t storage_save_state(storage_t *storage, void *context, storage_write_callback_t write_cb);

// Replaces all storage data from read_cb, sets all bitmap bits, commits.
status_t storage_load_state(storage_t *storage, void *context, storage_read_callback_t read_cb);

// === Maintenance ===

// The `files` process singleton, created at shell init.
void files_init(void);

#ifdef __cplusplus
}
#endif

#endif // STORAGE_H
