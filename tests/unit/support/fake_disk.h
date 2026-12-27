// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// fake_disk.h
// A drive suite's medium: the real image layer (image.c, storage.c) over
// bytes in memory, so a drive model reads and writes through
// disk_read_data / disk_write_data exactly as in the product -- the delta,
// the sector tags and the image cache included -- with no file of media.
//
// The bytes are the medium's base, read through a path opener this helper
// installs ("fake:<name>"); the guest's writes land in the image's delta,
// in the scratch root (removed when the image closes), never in the bytes.  A suite reads the disk as the
// guest has it with fake_disk_read.  Link with USE_IMAGE_LAYER := 1 and
// STUBS += fake_disk.

#ifndef FAKE_DISK_H
#define FAKE_DISK_H

#include "image.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Open `size` bytes at `bytes` (borrowed: they must outlive the image) as a
// medium of `kind`, writable or not.  NULL when the image layer refuses it.
image_t *fake_disk_open(const char *name, const void *bytes, size_t size, image_kind_t kind, bool writable);

// Make every read of the base that touches 512-byte sector `sector` fail
// from now on (-1: none), as a corrupt chunk or a host I/O error would.
void fake_disk_fail_sector(image_t *img, long sector);

// The disk as the guest has it (base + delta): `n` bytes at byte `off`.
// 0, or a negative errno.
int fake_disk_read(image_t *img, uint64_t off, void *buf, size_t n);

// Close the image (its delta goes with it).
void fake_disk_close(image_t *img);

#endif // FAKE_DISK_H
