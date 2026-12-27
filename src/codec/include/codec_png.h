// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// codec_png.h
// PNG images (ISO/IEC 15948): an encoder and a decoder for 8-bit RGBA
// pixels, the one form the emulator's screenshots, golden images and video
// frames meet.
//
// The encoder writes a complete file image: signature, IHDR (8-bit RGBA,
// not interlaced), one IDAT holding a zlib stream (level 6) of the rows
// with filter 0, and IEND.  The decoder reads what such a file holds and
// what other tools write at 8 bits per channel: greyscale, RGB and RGBA,
// every row filter (None, Sub, Up, Average, Paeth), IDAT split over any
// number of chunks; ancillary chunks are skipped.  It refuses, with
// CODEC_ERR_UNSUPPORTED, interlaced images, other bit depths and palette or
// grey-alpha images.  The input is untrusted: every length is checked.

#ifndef CODEC_PNG_H
#define CODEC_PNG_H

#include "codec.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The largest width or height either direction handles
#define CODEC_PNG_MAX_DIM 16384u

// Encode a w x h image of RGBA8888 pixels (top row first, w * 4 bytes a
// row) as a PNG file image in a fresh buffer, *out (free() it) and
// *out_len.  Returns 0 or a CODEC_ERR_* code.
int codec_png_encode_rgba(const uint8_t *rgba, uint32_t w, uint32_t h, uint8_t **out, size_t *out_len);

// Decode the PNG file image `png` (`len` bytes) into a fresh buffer of
// RGBA8888 pixels, *rgba (free() it), with its size in *w and *h; an image
// without alpha reads as opaque.  Returns 0 or a CODEC_ERR_* code
// (CODEC_ERR_DATA for a file that is not a PNG or is damaged,
// CODEC_ERR_UNSUPPORTED for one using a form this decoder does not read).
int codec_png_decode_rgba(const uint8_t *png, size_t len, uint32_t *w, uint32_t *h, uint8_t **rgba);

#ifdef __cplusplus
}
#endif

#endif // CODEC_PNG_H
