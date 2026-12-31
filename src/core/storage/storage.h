// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// storage.h
// Public API for the delta-file storage engine.
//
// Each disk image is backed by a base and two files:
//   base   — the original image, a read-only byte source (source.h), never
//            modified: a host file, or anything an adapter makes one
//   delta  — header (magic + bitmaps) + block data area for modified blocks
//   journal — one record per commit: what it changed in the bitmap and tables
//
// Reads check a bitmap: bit set → read from delta, bit clear → read from base.
// Writes go to the delta, never over data a commit names, and the bitmap is
// updated in memory.  A commit syncs the delta and then appends its record to
// the journal, so a host that dies at any point leaves the disk at the last
// commit -- or, asked for by generation, at any one since the last published.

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

// Upper bound on a storage block.  Bounds the stack buffers used for block
// streaming so a variable block_size stays stack-safe.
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
    const char *journal_path; // Path to commit journal (created if missing)
    uint64_t block_count; // Number of logical blocks
    uint32_t block_size; // Bytes per block: a multiple of 4 in [512, STORAGE_MAX_BLOCK_SIZE] (512 default, 532 ProFile)
    // Create the delta and journal on the first write rather than now, when
    // they do not exist yet: a read-only image's scratch pair, which a probe
    // or a mount that never writes then never puts on disk.
    bool lazy;
    // Reopen a delta that was closed cleanly (storage_close_clean) at its
    // current state, so a later rollback still returns to the last commit.
    // One that was not (a crash) reopens at its last commit, as every delta
    // does without this.
    bool resume;
    // No later process will open these files (an instance deleted with its
    // image): commits work as ever, but nothing waits for the disk.
    bool transient;
} storage_config_t;

// Callback signatures for streaming block data.
typedef int (*storage_write_callback_t)(void *context, const void *data, size_t size);

// === Exporting off the emulator thread ===
//
// An export view is a snapshot of the storage's READ side taken on the
// emulator thread -- its own handles on the base and delta files and a copy
// of the modification bitmap -- that another thread streams from with
// storage_export_view_write while the guest keeps using the disk.  The
// disk streams as it was at the begin whatever the guest writes meanwhile:
// a write to a block the view reads goes to another slot of the delta, and
// storage_export_view_end gives the old ones back.  The storage may be
// deleted in between; if its files are then opened again, the stream fails.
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
// Emulator thread: closes the view's handles and lets go of what it read.  A
// read view (below) holds nothing, and may be ended on any thread.
void storage_export_view_end(storage_export_view_t *v);

// A read view: the same snapshot of the read side, taken on the emulator
// thread, that follows the guest's writes instead.  What a browser
// of an attached disk reads (image_live_source, image.h).  A block written
// before the view was taken reads from the delta as it is there when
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
// stream reported an error).

// Creates or opens a delta-file storage instance.
// An existing delta opens at its last commit, whatever a crash left after it
// (storage_config_t.resume apart); storage_rollback_to goes to an earlier
// one still kept.  An earlier build's delta is brought to its last commit,
// recovered if a crash cut that commit short, and rewritten for this one's
// journal.
status_t storage_new(const storage_config_t *config, storage_t **out_storage);

// Releases all resources (closes file handles, frees memory).
status_t storage_delete(storage_t *storage);

// Close cleanly: flush the held writes and record the current state in the
// journal, without committing, then release everything as storage_delete does.  A reopen with storage_config_t.resume
// continues from exactly this state.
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
// Quick checkpoints: rolls the delta back to the commit the checkpoint names
// (storage_rollback_to), refusing it (STATUS_E_INVAL) when that is not kept.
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

// Whether the delta and journal at these paths can be opened at commit
// `generation`, read without opening them as storage (a restore's probe,
// while the running machine may hold them).  STATUS_OK; STATUS_E_INVAL when
// they do not keep it, *last then the last commit they do, or are no delta;
// STATUS_E_IO when they cannot be read.
status_t storage_has_commit(const char *delta_path, const char *journal_path, uint64_t generation, uint64_t *last);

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

// Returns to the last commit, dropping what was written since.
status_t storage_apply_rollback(storage_t *storage);

// Commits the current state, when it differs from the last commit: a new
// generation, on the disk when this returns.  The commits before it are kept
// back to the last one published (storage_published), so a caller that fails
// to publish the checkpoint it committed for can still return to the one it
// published before.
status_t storage_clear_rollback(storage_t *storage);

// The checkpoint that names the last commit is published -- its file is
// complete under its name and on the disk -- so no older commit will be asked
// for: their space may be used again.
void storage_published(storage_t *storage);

// Returns to commit `generation`, which a checkpoint on the disk names, and
// drops every later one.  STATUS_E_INVAL, the storage at its last commit, when
// it is not kept: older than the last published, or never reached.
status_t storage_rollback_to(storage_t *storage, uint64_t generation);

// === Streaming (consolidated checkpoints / export) ===

// Streams the entire logical disk (block_count blocks) to write_cb.
status_t storage_save_state(storage_t *storage, void *context, storage_write_callback_t write_cb);

// Replaces all storage data from read_cb and commits, keeping no earlier
// commit.  On failure the storage is at its last commit.
status_t storage_load_state(storage_t *storage, void *context, storage_read_callback_t read_cb);

// === Maintenance ===

#ifdef __cplusplus
}
#endif

#endif // STORAGE_H
