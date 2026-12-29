// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_cdraw.h
// A CD dumped as raw sectors (a .bin, some .cdr and .toast files): each
// 2048-byte data sector inside its 2352-byte frame of sync, header and
// error-correction bytes.  Read raw, no structure of the disc is where a
// drive would find it; this wrapper serves the user data alone, which is
// what a CD-ROM drive returns.

#ifndef IMAGE_CDRAW_H
#define IMAGE_CDRAW_H

#include "format_registry.h"
#include "source.h"

// The user data of the raw dump `src`, or NULL when it is none.
source_t *image_cdraw_open(source_t *src);

// The format registry's row.
extern const format_t cdraw_format;

#endif // IMAGE_CDRAW_H
