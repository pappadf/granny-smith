// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint.h
// Checkpoint file I/O interface for save/restore state snapshots.

#ifndef CHECKPOINT_H
#define CHECKPOINT_H

#include "common.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Opaque checkpoint stream; modules receive a pointer to it when saving and
// restoring state.  A header that only passes the pointer through can
// forward-declare `struct checkpoint` instead of including this file.
struct checkpoint;
typedef struct checkpoint checkpoint_t;

// Checkpoint kind: quick (auto-save) vs consolidated (full export)
typedef enum {
    CHECKPOINT_KIND_QUICK = 0,
    CHECKPOINT_KIND_CONSOLIDATED = 1,
} checkpoint_kind_t;

// === Checkpoint Handle Management ===

// Opens a checkpoint file for reading
checkpoint_t *checkpoint_open_read(const char *filename);

// Opens a checkpoint file for writing with the specified kind
checkpoint_t *checkpoint_open_write(const char *filename, checkpoint_kind_t kind);

// Opens a quick checkpoint that streams to `filename` as it is written,
// rather than into the memory buffer the I/O worker publishes: a large
// machine's RAM is never copied whole.  The write runs on the calling thread
// (the guest waits for it), and the publish -- the rename over the file
// checkpoint_set_publish names, and its callback -- happens inside
// checkpoint_close.  Used for machines past CHECKPOINT_LARGE_RAM_BYTES.
checkpoint_t *checkpoint_open_write_streamed(const char *filename);

// RAM above which a machine is large for checkpointing: in the browser its
// automatic checkpoints are off by default, and its quick checkpoints
// stream to their file (checkpoint_open_write_streamed).  A quick save
// built in memory needs a second, contiguous, RAM-sized allocation, which a
// 768 MB machine on the 2 GB wasm heap often cannot get.
#define CHECKPOINT_LARGE_RAM_BYTES (128u * 1024u * 1024u)

// The capacity of the quick checkpoints' memory buffer now (0 before the
// first buffered save): what the largest buffered save so far needed.
size_t checkpoint_quick_buffer_capacity(void);

// Whether the machine was running when the checkpoint was saved: an
// annotation for the caller of a load, which decides whether to run the
// restored machine.  It is not machine state and no load reads it (a
// restored machine is stopped).  Set before close; read after open.
void checkpoint_set_was_running(checkpoint_t *checkpoint, bool running);
bool checkpoint_was_running(const checkpoint_t *checkpoint);

// Whether the machine had switched its own supply off when it was saved
// (config_t.powered_off).  Machine state no object of the tree holds: the
// system layer sets it before close and restores it after a load.
void checkpoint_set_powered_off(checkpoint_t *checkpoint, bool off);
bool checkpoint_powered_off(const checkpoint_t *checkpoint);

// Closes a checkpoint file and frees resources.  A consolidated checkpoint
// is written to "<filename>.tmp" and renamed over `filename` here, when no
// error occurred (else the partial file is removed and `filename` is left
// as it was).  True when the checkpoint closed without error.
bool checkpoint_close(checkpoint_t *checkpoint);

// Returns true if the checkpoint has encountered an error.  A NULL handle
// counts as one already in error: it is true here, and
// checkpoint_set_error(NULL) has nothing left to mark.
bool checkpoint_has_error(checkpoint_t *checkpoint);

// Flag the checkpoint as having encountered an error (no-op on NULL; see
// checkpoint_has_error)
void checkpoint_set_error(checkpoint_t *checkpoint);

// Returns the kind of an open checkpoint
checkpoint_kind_t checkpoint_get_kind(checkpoint_t *checkpoint);

// === Parts ===
//
// A checkpoint is a set of named parts, each one contiguous run of blocks,
// found through the file's index by name (a machine's are its objects' paths,
// checkpoint_blocks.h).

// Writing: start the part `name`; what is written next belongs to it, until
// the next part begins.  A name longer than 63 bytes, or one already written,
// flags the checkpoint.  Blocks written before any part belong to an
// unnamed one.
void checkpoint_part_begin(checkpoint_t *checkpoint, const char *name);

// Reading: position the stream at the part `name` and limit reads to it.
// A part the file does not have, or one already read, flags the checkpoint
// and returns false.  Before any part is opened, reads run front to back
// through every part.
bool checkpoint_part_open(checkpoint_t *checkpoint, const char *name);

// Reading: position the stream at the part `name` without opening it: a
// probe reads it ahead of the restore, which then opens it as usual.  False
// (nothing flagged) when the file has no such part.
bool checkpoint_part_peek(checkpoint_t *checkpoint, const char *name);

// Reading: the size of the record at the read position (its payload, as
// decoded), without reading it: a class's check (object_life_t.check) after
// checkpoint_part_peek.  False when the part has no record left.
bool checkpoint_peek_record_size(checkpoint_t *checkpoint, uint64_t *size);

// Reading, for a check: the next `n` records' sizes are `sizes` (0: any), each
// skipped once seen.  False, logged with `path`, at the first that differs
// or is missing.
bool checkpoint_check_record_sizes(checkpoint_t *checkpoint, const char *path, const uint64_t *sizes, int n);

// Reading: walk every record of every part -- size, tag, encoding, payload
// -- and check that each lies inside its part and the last ends exactly at
// the part's end.  A file whose framing is damaged anywhere is refused here,
// before anything is built.  Flags the checkpoint and returns false.
bool checkpoint_validate_records(checkpoint_t *checkpoint);

// Reading: the open part's restore is done.  A part with bytes left unread
// was written by a save its restore disagrees with: flags the checkpoint
// and returns false.
bool checkpoint_part_end(checkpoint_t *checkpoint);

// Reading: the name of a part the file holds that no one opened, or NULL.
// A restore that built a machine without reading every part did not build
// the machine that was saved.
const char *checkpoint_unread_part(checkpoint_t *checkpoint);

// Whether the file (reading) or the stream so far (writing) has part `name`.
bool checkpoint_has_part(checkpoint_t *checkpoint, const char *name);

// Reading: the parts the index lists, by position (0 .. count-1): what a
// restore checks against the objects its description makes.
uint32_t checkpoint_part_count(checkpoint_t *checkpoint);
const char *checkpoint_part_name(checkpoint_t *checkpoint, uint32_t i);

// === Liveness during long checkpoint work ===

// Called on every block read or written.  A checkpoint of a machine with a
// disk streams every block of it, which can take many seconds in one
// synchronous request; a platform whose client watches for a stalled core
// (the browser's heartbeat watchdog) overrides this to prove the core is
// still working.  The default does nothing.  Other long synchronous requests
// (files.path_compare's whole-file compare) call it too, once per chunk.
void checkpoint_busy_heartbeat(void);

// The number of seeks the checkpoint readers have made since the process
// started.  A read seeks only when the next byte is behind it or more than
// the stdio buffer ahead: under musl (the wasm build) every seek throws the
// 1 MiB read buffer away, so the count is what a load costs there, and the
// unit suite bounds it (glibc keeps the buffer, so time alone hides it).
uint64_t checkpoint_read_seek_count(void);

// The number of times a checkpoint written to a file has gone back to fill
// in a size, since the process started.  Each one writes out the stdio
// buffer twice, so the count must not grow with the number of records; the
// unit suite bounds it.
uint64_t checkpoint_write_patch_count(void);

// === Block I/O (the call site's file:line names it in a diagnostic) ===

// Reads a data block from the checkpoint with size and tag validation
void system_read_checkpoint_data_loc(checkpoint_t *checkpoint, void *data, size_t size, const char *tag,
                                     const char *file, int line);

// Writes a data block to the checkpoint with size and tag header
void system_write_checkpoint_data_loc(checkpoint_t *checkpoint, const void *data, size_t size, const char *tag,
                                      const char *file, int line);

// === Block tags ===
//
// A machine's checkpoint is a set of named parts (checkpoint_blocks.h), found by
// name, so a part read by the wrong machine fails at that part.  Within a
// part, blocks are read in the order they were written, and the tags catch
// a part whose own save and restore disagree -- different sizes would
// surface as a confusing mismatch a block later, and **equal sizes would not
// be detected at all**: the IIfx once saved ASC -> ADB -> floppy and
// restored ASC -> floppy -> ADB.
//
// So every block carries a 32-bit tag beside its size.  Pass an optional
// fourth argument naming the block, on BOTH paths:
//
//     system_write_checkpoint_data(cp, &s->regs, sizeof(s->regs), "adb");
//     system_read_checkpoint_data(cp, &s->regs, sizeof(s->regs), "adb");
//
// Tag it inside the subsystem, next to the data it names -- not at the
// machine's call site.  One edit in adb.c then protects every machine that
// saves ADB, because a machine restoring floppy where adb was saved reads the
// wrong name and fails AT the swap.
//
// The three-argument form still works everywhere and writes tag 0, meaning
// "unchecked".  A comparison passes whenever either side is 0, so a block may
// gain a tag on the write side and the read side independently without the
// stream ever desynchronising -- the field is ALWAYS present, so the layout
// never depends on whether a caller chose to name its block.
//
// A source location cannot serve as the tag: the writer and the reader sit
// at different lines by construction.  The reader's __FILE__/__LINE__ names
// the failing read in a diagnostic; nothing of the writer's is stored.
#define CP_SELECT_4(p1, p2, p3, p4, NAME, ...) NAME
#define CP_READ_TAGGED(cp, data, size, tag)                                                                            \
    system_read_checkpoint_data_loc((cp), (data), (size), (tag), __FILE__, __LINE__)
#define CP_READ_PLAIN(cp, data, size) system_read_checkpoint_data_loc((cp), (data), (size), NULL, __FILE__, __LINE__)
#define CP_WRITE_TAGGED(cp, data, size, tag)                                                                           \
    system_write_checkpoint_data_loc((cp), (data), (size), (tag), __FILE__, __LINE__)
#define CP_WRITE_PLAIN(cp, data, size) system_write_checkpoint_data_loc((cp), (data), (size), NULL, __FILE__, __LINE__)

#define system_read_checkpoint_data(...)  CP_SELECT_4(__VA_ARGS__, CP_READ_TAGGED, CP_READ_PLAIN)(__VA_ARGS__)
#define system_write_checkpoint_data(...) CP_SELECT_4(__VA_ARGS__, CP_WRITE_TAGGED, CP_WRITE_PLAIN)(__VA_ARGS__)

// === Plain-data prefixes ===
//
// A device struct puts its plain data first and its pointers last
// (STYLE_GUIDE, "Device module conventions"), so the bytes before the first
// pointer are saved as one block.  Name that boundary once, beside the
// struct:
//     CHECKPOINT_PREFIX(via_t, scheduler);
// and save and restore it under the type's name as its tag:
//     checkpoint_save_prefix(cp, via, via_t);
//     checkpoint_load_prefix(cp, via, via_t);
// The tag means a swapped equal-sized restore is caught (see the tag note
// above), and no host pointer reaches the stream.
#define CHECKPOINT_PREFIX(type, member)     enum { type##_cp_prefix = offsetof(type, member) }
#define checkpoint_save_prefix(cp, p, type) system_write_checkpoint_data((cp), (p), (size_t)type##_cp_prefix, #type)
#define checkpoint_load_prefix(cp, p, type) system_read_checkpoint_data((cp), (p), (size_t)type##_cp_prefix, #type)

// === Field lists ===
//
// A save and its restore that walk the same fields are written once, as an
// X-macro over the direction (lisa_mmu.c's LISA_MMU_CP_FIELDS is the model):
//     #define DEV_CP_FIELDS(OP, cp, d) CP_FIELD(OP, cp, (d)->a); CP_FIELD(OP, cp, (d)->b)
//     DEV_CP_FIELDS(system_write_checkpoint_data, cp, d);   // save
//     DEV_CP_FIELDS(system_read_checkpoint_data, cp, d);    // restore
// What a load derives from the fields read goes after the list, never between
// its entries.
#define CP_FIELD(OP, cp, lv) OP((cp), &(lv), sizeof(lv))
#define CP_ARRAY(OP, cp, a)  OP((cp), (a), sizeof(a))

// An entry whose save and restore are two functions picks one by OP, as
// SWIM3_CP does (swim3.h): the plain-data prefix and a sparse buffer.
#define CP_PREFIX(OP, cp, p, type)                            CP_PREFIX_##OP(cp, p, type)
#define CP_PREFIX_system_write_checkpoint_data(cp, p, type)   checkpoint_save_prefix(cp, p, type)
#define CP_PREFIX_system_read_checkpoint_data(cp, p, type)    checkpoint_load_prefix(cp, p, type)
#define CP_SPARSE(OP, cp, buf, size, page)                    CP_SPARSE_##OP(cp, buf, size, page)
#define CP_SPARSE_system_write_checkpoint_data(cp, b, sz, pg) checkpoint_write_sparse((cp), (b), (sz), (pg))
#define CP_SPARSE_system_read_checkpoint_data(cp, b, sz, pg)  checkpoint_read_sparse((cp), (b), (sz), (pg))

// === Staging structs ===
//
// A device that saves a fixed-width snapshot struct (so `bool`s and the
// padding have one defined layout in the stream) still writes its field list
// once: the list moves each field between the snapshot and the live device,
// and OP picks the direction.
//     #define DEV_STAGE_FIELDS(OP, c, d) OP((c)->regs, (d)->regs); OP##_BOOL((c)->on, (d)->on)
//     DEV_STAGE_FIELDS(CP_STAGE_OUT, &c, d);   // save: live -> snapshot
//     DEV_STAGE_FIELDS(CP_STAGE_IN, &c, d);    // restore: snapshot -> live
// A snapshot field has the live field's size (checked at compile time); a
// `bool` is staged as a byte through the _BOOL forms, and reads back as
// "non-zero", whatever byte the file holds.
#define CP_STAGE_OUT(snap, live)                                                                                       \
    do {                                                                                                               \
        _Static_assert(sizeof(snap) == sizeof(live), "staged field size");                                             \
        memcpy(&(snap), &(live), sizeof(snap));                                                                        \
    } while (0)
#define CP_STAGE_IN(snap, live)                                                                                        \
    do {                                                                                                               \
        _Static_assert(sizeof(snap) == sizeof(live), "staged field size");                                             \
        memcpy(&(live), &(snap), sizeof(live));                                                                        \
    } while (0)
#define CP_STAGE_OUT_BOOL(snap, live) ((snap) = (live) ? 1u : 0u)
#define CP_STAGE_IN_BOOL(snap, live)  ((live) = (snap) != 0)

// === Bounded reads from an untrusted stream ===
//
// A checkpoint is a user-supplied file and the build-ID gate is not a defence
// (the ID is in the file).  Restore paths read counts and strings through
// these rather than trusting the writer, so an on-disk length cannot drive an
// allocation or a loop bound.

// Longest path a restore may claim for an image or its delta directory.
#define CHECKPOINT_MAX_PATH 4096u

// The longest part name (an object path) a checkpoint's index holds, with
// its NUL.
#define CHECKPOINT_PART_NAME_MAX 64 // the index entry's name field (scripts/lib/gscheckpoint.py reads it)

// Read a uint32 count, refusing and flagging the checkpoint when it exceeds
// `max`.  `what` names the items for the diagnostic ("images", "events").
// Returns false with *out = 0 when the value is rejected or the read failed.
bool checkpoint_read_count(checkpoint_t *checkpoint, uint32_t *out, uint32_t max, const char *what);

// Read a `uint32 length + bytes` string, bounded by `max` and ALWAYS
// NUL-terminated regardless of what the file claimed.  Returns NULL for an
// empty string and for a refused one; check checkpoint_has_error() to tell
// them apart.  Caller frees.
char *checkpoint_read_string(checkpoint_t *checkpoint, uint32_t max, const char *what);

// The writer checkpoint_read_string reads: `uint32 length + bytes`, the length
// counting the NUL.  NULL and "" both write length 0 (and read back as NULL).
void checkpoint_write_string(checkpoint_t *checkpoint, const char *s);

// A `uint32 length + bytes` blob; both carry `tag` (may be NULL).
void checkpoint_write_blob(checkpoint_t *checkpoint, const void *data, uint32_t len, const char *tag);

// Read what checkpoint_write_blob wrote, bounded by `max`: a malloc'd copy
// (caller frees) and its length in *len.  NULL with *len = 0 for an empty
// blob and for a refused one (over `max`, OOM, short read -- each flags the
// checkpoint; check checkpoint_has_error() to tell them apart).  `what`
// names the blob in the diagnostic and is its tag.
uint8_t *checkpoint_read_blob(checkpoint_t *checkpoint, uint32_t max, uint32_t *len, const char *what);

// A fixed-size buffer that is mostly zero, as only its non-zero `page`-byte
// pages: `uint32 count`, then per page `uint32 index + page bytes`.
void checkpoint_write_sparse(checkpoint_t *checkpoint, const uint8_t *buf, size_t size, uint32_t page);

// Read what checkpoint_write_sparse wrote into `buf` (zeroed first: absent
// pages are zero).  A count over size/page or an index past the buffer flags
// the checkpoint and stops.
void checkpoint_read_sparse(checkpoint_t *checkpoint, uint8_t *buf, size_t size, uint32_t page);

// === Description and files ===
//
// Before its first part a checkpoint carries the machine's description (what
// to build) and the files a build needs that the checkpoint holds itself,
// each found by a content id.  Writing either after a part has begun, the
// description twice, or a file with an empty or over-long id flags the
// checkpoint.

// Write the description: once, before any file or part.
void checkpoint_write_description(checkpoint_t *checkpoint, const void *data, size_t len);

// Write a file's bytes under `id` (at most 256 bytes): after the
// description, before any part.
void checkpoint_write_embedded(checkpoint_t *checkpoint, const char *id, const void *data, size_t len);

// A file whose bytes are a stream of blocks (system_write_checkpoint_data
// and the other writers), under `id`: begun after the description and before
// any part, every block written until checkpoint_embedded_end is the file's.
// For a stream too large to hold in memory (an ejected disk's blocks).
void checkpoint_embedded_begin(checkpoint_t *checkpoint, const char *id);
void checkpoint_embedded_end(checkpoint_t *checkpoint);

// Read such a file: position the reader at the start of `id`'s stream, so the
// block readers read it and nothing past it, until checkpoint_embedded_close
// puts the reader back (false, the checkpoint flagged, when the stream was
// not read to its end).  False when the checkpoint carries no file `id`.
bool checkpoint_embedded_open(checkpoint_t *checkpoint, const char *id);
bool checkpoint_embedded_close(checkpoint_t *checkpoint);

// The description, as a malloc'd copy (caller frees) of *len bytes; NULL
// with *len = 0 when the file has none or it could not be read (the latter
// flags the checkpoint).
void *checkpoint_read_description(checkpoint_t *checkpoint, size_t *len);

// Read the file `id`, exactly `len` bytes, into `dest`.  False when the
// checkpoint carries no file of that id and size (or the section is
// corrupt, which flags the checkpoint).
bool checkpoint_read_embedded(checkpoint_t *checkpoint, const char *id, void *dest, size_t len);

// Whether a checkpoint file was written by this build: it reads the
// signature and build ID only.  A file that cannot be opened or read, is
// too short or has no checkpoint signature is UNREADABLE -- not to be
// confused with a good checkpoint from another build (MISMATCH).
typedef enum {
    CHECKPOINT_BUILD_MATCH,
    CHECKPOINT_BUILD_MISMATCH,
    CHECKPOINT_BUILD_UNREADABLE,
} checkpoint_build_t;
checkpoint_build_t checkpoint_check_build_id(const char *filename);

// checkpoint_check_build_id(filename) == CHECKPOINT_BUILD_MATCH.
bool checkpoint_validate_build_id(const char *filename);

// === Object-model class descriptor =========================================
//
// `checkpoint` is a process-singleton namespace registered by core_init
// (alongside rom / vrom / machine). It exposes save / load / clear /
// probe / snapshot methods plus the auto_checkpoint attribute so
// callers can drive the checkpoint subsystem without going through the
// legacy `checkpoint --foo` shell-form parser.

struct class_desc;

// The quick save's publish.  checkpoint_set_publish names, on a quick
// checkpoint open for writing, the file it is renamed over at close and the
// callback that hears how the write ended (on the emulator thread: from the
// I/O worker's completion, or inline before checkpoint_close returns when
// there is no worker).  The write itself runs on the I/O worker
// (io/io_worker.h) when there is one, and while it is in flight the quick
// buffer is the worker's: checkpoint_quick_in_flight says so, a save due
// meanwhile is skipped, and a caller that must see the file complete (a
// snapshot, a load, a clear) waits with checkpoint_quick_wait, bounded by
// that one write.
typedef void (*checkpoint_published_fn)(bool ok, double ms, const char *error);
void checkpoint_set_publish(checkpoint_t *cp, const char *final_path, checkpoint_published_fn done);
bool checkpoint_quick_in_flight(void);
void checkpoint_quick_wait(void);

void checkpoint_init(void);
void checkpoint_delete(void);

#endif // CHECKPOINT_H
