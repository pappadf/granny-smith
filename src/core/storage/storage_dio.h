// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// storage_dio.h
// What the disk thread (disk_io.h) does to a storage, which only the
// storage engine can do: write its queued writes and fill its base's image
// cache ahead of the guest.  The disk thread calls these with the storage's
// lock held (storage_dio_lock), which keeps a rollback, a restore or a load
// from running under it.

#ifndef GS_STORAGE_DIO_H
#define GS_STORAGE_DIO_H

#include "storage.h"

#include <stdbool.h>
#include <stdint.h>

void storage_dio_lock(storage_t *s);
void storage_dio_unlock(storage_t *s);

uint32_t storage_dio_block_size(const storage_t *s);
// Bytes of the base (0 for a blank disk): the base cache covers these.
uint64_t storage_dio_base_size(storage_t *s);

// Write every queued write of `s` to the delta, journaling committed
// preimages first, in the order the guest wrote them.
void storage_dio_write_back(storage_t *s);

// Read bytes [off, off + len) of the base ahead of the guest into the image
// cache (source_prefetch): units held already are skipped.  The units
// read, or a negative errno; 0 when the base is not cached.
int storage_dio_prefetch(storage_t *s, uint64_t off, uint64_t len);

#endif // GS_STORAGE_DIO_H
