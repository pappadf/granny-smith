// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_chunkmap.h
// The chunk-map engine: the decoded image of a Disk Copy 6 (NDIF), UDIF
// (.dmg) or QEMU QCOW2 file as a byte source read on demand.  Each format
// builds its map in its own module (image_ndif.c, image_udif.c,
// image_qcow2.c) and decodes its own compressed runs; this is what they
// share.
//
// All three formats describe the decoded disk as runs of sectors, each zero-fill,
// a raw copy of a range of the data fork, or a compressed range (ADC, zlib).
// The source maps a read to its runs: zero runs are zeros, raw runs are read
// straight through, and a compressed run is decoded whole for any read of
// it.  It holds nothing itself: it reports its runs as its units
// (source_chunk), and the image cache over it (source_cached, source.h)
// holds a compressed run whole and a zero run not at all, so a run is
// decoded once however many blocks of it are read.  Nothing is written to
// a scratch file; the decoded image never exists whole.
//
// Every run is validated when the map is built -- inside the decoded image,
// inside the data fork, a codec we implement, a compressed chunk under
// NDIF_MAX_CHUNK_BYTES -- so a source that opens reads without surprises
// short of a corrupt chunk.

#ifndef GS_IMAGE_CHUNKMAP_H
#define GS_IMAGE_CHUNKMAP_H

#include "source.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The sector size every chunk map is laid out in.
#define CM_SECTOR 512u

// What a run holds.
typedef enum {
    CM_RUN_ZERO, // zeros, nothing stored
    CM_RUN_RAW, // the bytes as stored in the data fork
    CM_RUN_CODED, // a compressed range, decoded by the format's cm_decode_fn
} cm_run_kind_t;

// One run of the decoded image.
typedef struct {
    uint64_t out_off, out_len; // bytes of the decoded image
    uint64_t in_off, in_len; // bytes of the data fork
    cm_run_kind_t kind;
    uint32_t type; // the format's own chunk type (NDIF / UDIF); QCOW2: the cluster bits
} cm_run_t;

// Decode one compressed run's stored bytes `in` into `buf` (`cap` bytes, at
// least the run's out_len), as the format's own policy says.  0 or a
// negative errno.
typedef int (*cm_decode_fn)(const cm_run_t *r, const uint8_t *in, uint8_t *buf, size_t cap);

// A map under construction (and, once published, the source's state).
typedef struct {
    source_t *data; // the data fork (retained)
    cm_run_t *runs; // sorted by out_off, non-overlapping once published
    size_t n_runs, cap_runs;
    uint64_t size; // decoded image size: the format sets it
    char *key;
    const char *what; // "ndif" / "udif" / "qcow2", for messages
    const char *what_upper; // "NDIF" / "UDIF" / "QCOW2", for the open log
    cm_decode_fn decode;
} cm_src_t;

// A new map over `data` (retained), keyed "<data key>#<what>".  NULL out of
// memory.
cm_src_t *cm_new(source_t *data, const char *what, const char *what_upper, cm_decode_fn decode);

// Free a map that was never published.  NULL is ignored.
void cm_free(cm_src_t *m);

// Append a run.  0 or -ENOMEM.
int cm_add(cm_src_t *m, cm_run_t r);

// The run's stored bytes lie inside the data fork of `dsize` bytes (a zero
// run stores none); checked without a wrapping add.  0 or -EINVAL.
int cm_check_bounds(const cm_run_t *r, uint64_t dsize);

// The one open tail: sort and check the map built into `m` (when `rc` is
// still 0) and publish it as a source, or log the failure ("UDIF '<key>':
// unusable block map (rc)"), free `m` and set *err.  `m` may be NULL when
// building it ran out of memory.
source_t *cm_publish(cm_src_t *m, int rc, const char *map_name, source_t *data, int *err);

// Why a Disk Copy or UDIF image would not open in place (format_t.why): the
// reason for the errno the chunk map refused it with, or NULL.
const char *cm_why(int rc);

#endif // GS_IMAGE_CHUNKMAP_H
