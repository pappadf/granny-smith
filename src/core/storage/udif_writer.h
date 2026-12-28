// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// udif_writer.h
// Write a UDIF (.dmg) image in one forward pass from the decoded disk's
// bytes, and verify one.
//
// The images this emulator stores are UDIF: zero runs cost nothing and the
// rest is deflated in 64 KB chunks, so a mostly-empty 2 GB disk is a few
// MB, and what a user downloads opens in hdiutil, 7-Zip and dmg2img.  UDIF
// is laid out for streaming -- payload first, block map and trailer last --
// so the writer never seeks back and never holds more than one chunk.
//
// The profile written (the "GS profile", marked by a gs-profile key in the
// property list):
//   - one segment, flattened, no resource fork, no encryption;
//   - one whole-disk 'mish' block table, starting at sector 0;
//   - chunks of chunk_sectors sectors (default 128 = 64 KB), each ZERO
//     (all zero; consecutive ones merge into a single entry), ZLIB (a
//     complete zlib stream) -- or, when the caller asks for xz, LZMA (a
//     complete xz stream, hdiutil's ULMO) -- or RAW (when compression does
//     not make it smaller);
//   - the table's CRC-32 over the decoded bytes, the trailer's over the
//     data fork, and the master checksum over the table checksums;
//   - a length that is not a whole number of sectors is zero-padded to the
//     next one, the true length recorded as gs-byte-length.
//
// Pure C, no platform code: built into both the browser and headless.

#ifndef GS_UDIF_WRITER_H
#define GS_UDIF_WRITER_H

#include "common.h"
#include "source.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct udif_writer udif_writer_t;

#define UDIF_WRITER_CHUNK_SECTORS 128u // 64 KB
#define UDIF_ORIGIN_MAX           4096u // bytes of gs-origin udif_info reports, terminator included

// The codec a writer compresses its chunks with.  zlib is the default:
// it decodes several times faster, which matters for an image read in
// place, and every UDIF reader opens it.  xz is 14-16% smaller, encodes
// at about zlib level 9's speed, and opens in hdiutil on macOS 10.15 and
// later (and here).
typedef enum {
    UDIF_CODEC_ZLIB = 0, // ZLIB chunks (UDZO)
    UDIF_CODEC_XZ, // LZMA chunks, each an xz stream (ULMO)
} udif_codec_t;

// "zlib" or "xz" (NULL or empty: zlib) as a codec; a negative errno for any other name.
int udif_codec_parse(const char *name, udif_codec_t *out);

typedef struct {
    uint32_t chunk_sectors; // power of two in 8..2048; 0 = UDIF_WRITER_CHUNK_SECTORS
    udif_codec_t codec; // what compressed chunks are coded with
    int level; // 0 = ZERO + RAW only (no compression); 1..9 effort; < 0 = the codec's default (zlib 1, xz 6)
    const char *source_name; // recorded as gs-source (may be NULL)
    const char *origin; // recorded as gs-origin: where the bytes came from, as the caller says (may be NULL)
} udif_writer_opts_t;

// Create `path` (it must not exist) to receive a decoded image.  NULL with a
// message in `err` on failure.
udif_writer_t *udif_writer_open(const char *path, const udif_writer_opts_t *opts, char *err, size_t errcap);

// Append `len` bytes of the decoded image.  Any length: at most one partial
// chunk is kept between calls.  0, or a negative errno (-ENOSPC when the
// file system is full); after an error only abort is meaningful.
int udif_writer_append(udif_writer_t *w, const void *buf, size_t len);

// Append `len` zero bytes without a buffer (a blank disk, a sparse run).
int udif_writer_append_zeros(udif_writer_t *w, uint64_t len);

typedef struct {
    uint64_t bytes_in; // decoded bytes appended (the true length)
    uint64_t sectors; // sectors in the image (bytes_in rounded up)
    uint64_t stored_bytes; // bytes of the finished file
    uint64_t zero_bytes; // decoded bytes stored as ZERO runs
    uint64_t extents; // block-table entries (terminator excluded)
    uint32_t crc; // CRC-32 of the decoded bytes (the table checksum)
} udif_writer_stats_t;

// Progress so far (bytes_in, stored data-fork bytes as stored_bytes).
void udif_writer_progress(const udif_writer_t *w, udif_writer_stats_t *out);

// Pad the tail to a sector, flush the last chunk, write the property list
// and the trailer, close.  Fills *stats (may be NULL).  0 or a negative
// errno; the writer is freed either way, and on failure the partial file is
// removed.  An image of zero bytes is refused (-EINVAL).
int udif_writer_finish(udif_writer_t *w, udif_writer_stats_t *stats);

// Abandon: close and remove the partial file, free the writer.
void udif_writer_abort(udif_writer_t *w);

// Write a GS-profile UDIF of `size` zero bytes (one ZERO extent; a couple of
// KB whatever the size).  0 or a negative errno (-EEXIST when `path` exists).
int udif_create_empty(const char *path, uint64_t size);

// Write the whole of `src` to a new UDIF at `dest` (opts as
// udif_writer_open takes them), then read it back through udif_verify:
// its decoded bytes must be `src`'s (whole sectors: a tail is zero-padded).
// `progress` (may be NULL) is told as the copy goes and may stop it.  0
// with *stats filled; else a negative errno -- -ECANCELED when stopped --
// with the reason in `err` (naming `src` as `name`), and no file left.
// What a conversion is, whatever the source (image_open_decoded).
int udif_write_source(source_t *src, const char *name, const char *dest, const udif_writer_opts_t *opts,
                      progress_fn progress, void *progress_ctx, udif_writer_stats_t *stats, char *err, size_t errcap);

// Stream a UDIF through every chunk: decode each, check every block table's
// CRC-32 and the data fork's.  0 when it is sound; a negative errno
// otherwise, with a message in `err`.  `stats` (may be NULL) gets what was
// seen: sectors, extents, stored and zero bytes, the decoded CRC when there
// is one table.
int udif_verify(source_t *data, udif_writer_stats_t *stats, char *err, size_t errcap);

// What a UDIF's trailer and block map say, read without decoding a chunk.
typedef struct {
    uint64_t sectors; // decoded size in sectors
    uint64_t byte_length; // decoded size in bytes (gs-byte-length when padded)
    uint64_t extents; // block-table entries
    uint64_t zero_bytes; // decoded bytes in ZERO / IGNORE runs
    uint64_t data_fork_bytes; // stored payload
    uint32_t tables; // 'mish' block tables
    uint32_t crc; // the block table's checksum, when there is one table
    uint64_t max_chunk_bytes; // largest decoded compressed chunk
    bool is_gs_profile; // written by this emulator
    char source_name[256]; // gs-source, or ""
    char origin[UDIF_ORIGIN_MAX]; // gs-origin, or "" (cut short when longer)
} udif_info_t;

// Read a UDIF's trailer and property list.  0, or a negative errno when it
// is not a UDIF this reader understands.
int udif_info(source_t *data, udif_info_t *out);

#endif // GS_UDIF_WRITER_H
