// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// disk_io.h -- the disk thread: read-ahead and write-behind for disk images.
//
// A guest disk read completes inside the guest instruction that issues it,
// in zero guest time.  Whatever host work it needs -- a read of the base
// image, a chunk to inflate, a round trip to the browser's file system --
// is done on the emulator thread meanwhile, and the guest's timeline waits.
// The disk thread moves that work off the emulator thread without moving
// the timeline: the data a read returns never depends on it.
//
// Read-ahead.  A disk's base is read through the image cache (source.h,
// source_cached), whoever reads it.  Each guest read is noted to this
// thread through a small queue (never waited on; when it is full a note is
// dropped, since predictions are advisory), and the thread reads what the
// guest is likely to read next: being the speculative thread, what it
// reads lands in the cache as speculative chunks (chunk_cache.h), so the
// guest's read finds it there.  A read that misses
// still fetches for itself on the emulator thread, or waits for the fetch
// of that chunk already in flight.  The prediction is sequential: a read
// that starts where the previous one ended is followed by the next 256 KB.
// (An index of the disk's files to predict from was measured -- on a boot
// and on a large Finder copy it saved under a second -- and not kept.)
//
// Write-behind.  A guest write is queued in memory (storage.c) and this
// thread writes it to the delta -- runs of adjacent blocks in one host
// write -- journaling committed preimages first; reads see the queued copy
// meanwhile.  A commit (a checkpoint) waits until
// the queue is empty, so a checkpoint never names a write that is not on
// disk; a full queue makes the next write wait.
//
// Without the thread (--io=sync, a unit suite) none of this runs: writes
// are written on the emulator thread and nothing is read ahead.  One code
// path, as io_worker.h does it.

#ifndef GS_DISK_IO_H
#define GS_DISK_IO_H

#include <stdbool.h>
#include <stdint.h>

typedef struct storage_t storage_t;

// Start the thread (once, at boot); false when it could not be created.
bool disk_io_start(void);
// Stop it, after it has written every queued write (tests, shutdown).
void disk_io_stop(void);
bool disk_io_running(void);

// Read-ahead on (the default) or off (write-behind still runs).  For
// measuring.
void disk_io_set_readahead(bool on);
bool disk_io_readahead(void);

// The storage engine's side.  A storage registers on its first read or
// write while the thread runs (0: it could not, and works without it), and
// unregisters when it is deleted, which waits for anything the thread is
// doing on it.
uint32_t disk_io_register(storage_t *s);
void disk_io_unregister(uint32_t id);
// The guest read blocks [first, first + count) of storage `id`.
void disk_io_note_read(uint32_t id, uint64_t first, uint64_t count);
// Work is waiting (a write was queued, a barrier waits for the queue).
void disk_io_kick(void);

typedef struct {
    uint64_t notes; // guest reads noted
    uint64_t notes_dropped; // ...dropped because the queue was full
    uint64_t predicted; // ranges predicted
    uint64_t prefetched; // units of the image cache read ahead
} disk_io_stats_t;
void disk_io_stats(disk_io_stats_t *out);

#endif // GS_DISK_IO_H
