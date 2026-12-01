// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// storage_dio.h
// What the disk thread (disk_io.h) does to a storage, which only the
// storage engine can do: write its queued writes, fill its base cache ahead
// of the guest, and read the disk as the guest would see it from another
// thread (for the layout index).  The disk thread calls these with the
// storage's lock held (storage_dio_lock), which keeps a rollback, a restore
// or a load from running under it -- except storage_dio_read for the index
// build, which is long: that reads without the lock and gives up when one
// starts.

#ifndef GS_STORAGE_DIO_H
#define GS_STORAGE_DIO_H

#include "storage.h"

#include <stdbool.h>
#include <stdint.h>

void storage_dio_lock(storage_t *s);
void storage_dio_unlock(storage_t *s);

uint32_t storage_dio_block_size(const storage_t *s);
uint64_t storage_dio_block_count(const storage_t *s);
// Bytes of the base (0 for a blank disk): the base cache covers these.
uint64_t storage_dio_base_size(storage_t *s);

// Write every queued write of `s` to the delta, journaling committed
// preimages first, in the order the guest wrote them.  `written` (may be
// NULL) hears of each block once it is on disk.
void storage_dio_write_back(storage_t *s, void (*written)(void *ctx, uint32_t lba), void *ctx);

// Read bytes [off, off + len) of the base ahead of the guest into the image
// cache (source_prefetch): units held already are skipped.  The units
// read, or a negative errno; 0 when the base is not cached.
int storage_dio_prefetch(storage_t *s, uint64_t off, uint64_t len);

// Bytes [off, off + len) of the disk as the guest sees it: queued writes,
// the delta, the base.  For the disk thread (whose base reads are
// speculative: they fill the image cache, never as the guest's).  0 or a
// negative errno; -ECANCELED while a rollback, a restore or a load is
// rewriting the disk.
int storage_dio_read(storage_t *s, uint64_t off, void *buf, size_t len);

#endif // GS_STORAGE_DIO_H
