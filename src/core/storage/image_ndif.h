// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_ndif.h
// Parser for the Disk Copy 6.x / NDIF (New Disk Image Format) block map.
//
// An NDIF image is a dual-fork Mac file: the data fork holds the payload
// chunks and the resource fork holds a 'bcem' resource (ID 128) describing
// how to reassemble them.  This module parses that 'bcem' block map and
// decodes individual chunks (zero-fill / raw / ADC).  It does NOT know how
// the two forks are obtained — the caller supplies the resource-fork bytes
// (from the containing HFS volume's resource fork, an AppleDouble sidecar,
// etc.) and reads the data-fork slices.
//
// On-disk layout (big-endian), verified against real Disk Copy 6.3.3 images
// and cross-checked with Aaru's Aaru.Images/NDIF Structs.cs / Constants.cs.
// NB: this is the classic NDIF 'bcem' — a 128-byte header + 12-byte chunk
// descriptors with 8-bit type codes — NOT UDIF's 40-byte 'mish' entries.

#ifndef GS_IMAGE_NDIF_H
#define GS_IMAGE_NDIF_H

#include "source.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// NDIF chunk type codes (low byte of the descriptor's first word).
#define NDIF_CHUNK_ZERO    0x00 // zero-fill; no data-fork bytes
#define NDIF_CHUNK_COPY    0x02 // raw / uncompressed copy
#define NDIF_CHUNK_KENCODE 0x80 // KenCode (unsupported)
#define NDIF_CHUNK_RLE     0x81 // RLE (unsupported)
#define NDIF_CHUNK_LZH     0x82 // LZH (unsupported)
#define NDIF_CHUNK_ADC     0x83 // Apple Data Compression
#define NDIF_CHUNK_STUFFIT 0xF0 // StuffIt (unsupported)
#define NDIF_CHUNK_END     0xFF // terminator

// One decoded chunk descriptor.
typedef struct {
    uint32_t sector; // starting logical sector (512-byte units)
    uint32_t count; // number of logical sectors this chunk covers
    uint8_t type; // NDIF_CHUNK_*
    uint64_t offset; // byte offset of stored data in the data fork (incl. data_offset; 64-bit so the sum cannot wrap)
    uint32_t length; // stored byte length in the data fork (0 for zero-fill)
} ndif_chunk_t;

// Parsed block map.  Free with ndif_map_free().
typedef struct {
    uint32_t sectors; // total logical sectors of the decoded image
    uint32_t crc; // the header's checksum field (an undocumented algorithm; no standard CRC-32 reproduces it), unused
    char volume_name[64]; // image name from the 'bcem' header (MacRoman bytes)
    size_t n_chunks; // usable chunks (END terminator dropped)
    ndif_chunk_t *chunks; // n_chunks entries
} ndif_map_t;

// True if `rfork`/`rfork_len` is a resource fork carrying an NDIF 'bcem'
// block map (used for format detection).
bool ndif_detect(const uint8_t *rfork, size_t rfork_len);

// Parse the 'bcem' block map from a resource fork.  Returns 0 and sets *out
// (caller frees via ndif_map_free) on success, or a negative errno.
int ndif_parse(const uint8_t *rfork, size_t rfork_len, ndif_map_t **out);

void ndif_map_free(ndif_map_t *m);

// Decode one chunk: `src`/`src_len` are the stored data-fork bytes for the
// chunk, `dst`/`dst_len` the output (must be >= chunk->count*512).  Handles
// ZERO, COPY, and ADC; returns -EINVAL for unsupported types or bad
// arguments, -EIO for a corrupt stream (codec_errno) or one that runs past
// the chunk.  Returns 0 on success.
int ndif_decode_chunk(const ndif_chunk_t *chunk, const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len);

// Largest compressed chunk decoded in one buffer.  Disk Copy writes chunks
// of a few dozen KB; anything near this is a corrupt map, not a big disk.
// Uncompressed chunks are read straight through and have no such limit.
// The decoded image is served as a chunk-mapped source (image_chunkmap.h).
#define NDIF_MAX_CHUNK_BYTES (64u * 1024u * 1024u)

// === The decoded image as a source (image_chunkmap.h) ======================

// The decoded image of an NDIF file: `data` is its data fork, `rsrc` its
// resource fork (holding the 'bcem' map).  NULL with *err set when `rsrc` is
// not an NDIF map or the map is unusable.
source_t *ndif_source_open(source_t *data, source_t *rsrc, int *err);

// True when `rsrc` carries an NDIF 'bcem' map (reads at most the fork).
bool ndif_source_detect(source_t *rsrc);

// The format registry's row (format_registry.h).
struct format;
extern const struct format ndif_format;

#endif // GS_IMAGE_NDIF_H
