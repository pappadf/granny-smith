// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_ndif.c
// NDIF 'bcem' block-map parser + chunk decoder — see image_ndif.h.

#include "image_ndif.h"
#include "common.h"
#include "format_registry.h"
#include "image_chunkmap.h"

#include "codec.h"
#include "resource_fork.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#define NDIF_SECTOR_SIZE 512u
// 'bcem' resource, ID 128 (Aaru: NDIF_RESOURCE / NDIF_RESOURCEID).
#define BCEM_RESOURCE_ID 128
// Header size preceding the 12-byte chunk-descriptor array.
#define BCEM_HEADER_SIZE 0x80
#define BCEM_ENTRY_SIZE  12

// Header field offsets (big-endian), verified against real images.
#define BCEM_OFF_NAME       0x04 // Str63 (length byte + up to 63 chars)
#define BCEM_OFF_SECTORS    0x44
#define BCEM_OFF_DATAOFFSET 0x4C
#define BCEM_OFF_CRC        0x50
#define BCEM_OFF_CHUNKS     0x7C

static const uint8_t BCEM_TYPE[4] = {'b', 'c', 'e', 'm'};

// Locate the 'bcem' resource bytes in a parsed fork.  Prefers ID 128, then
// falls back to the first 'bcem' present.  On success returns 0 and sets
// *bytes (pointing into the caller's `rfork` buffer, which must outlive use)
// and *size; also returns the parsed rfork_t via *rf_out (caller frees).
static int locate_bcem(const uint8_t *rfork, size_t rfork_len, const uint8_t **bytes, size_t *size, rfork_t **rf_out) {
    const char *errmsg = NULL;
    rfork_t *rf = rfork_parse(rfork, rfork_len, &errmsg);
    if (!rf)
        return -EINVAL;
    const uint8_t *b = NULL;
    size_t sz = 0;
    if (rfork_lookup(rf, BCEM_TYPE, BCEM_RESOURCE_ID, &b, &sz, NULL, NULL) < 0) {
        if (rfork_num_resources(rf, BCEM_TYPE) == 0) {
            rfork_free(rf);
            return -ENOENT;
        }
        int16_t id = rfork_id_at(rf, BCEM_TYPE, 0);
        if (rfork_lookup(rf, BCEM_TYPE, id, &b, &sz, NULL, NULL) < 0) {
            rfork_free(rf);
            return -ENOENT;
        }
    }
    *bytes = b;
    *size = sz;
    *rf_out = rf;
    return 0;
}

bool ndif_detect(const uint8_t *rfork, size_t rfork_len) {
    if (!rfork || rfork_len < 16)
        return false;
    const uint8_t *b = NULL;
    size_t sz = 0;
    rfork_t *rf = NULL;
    if (locate_bcem(rfork, rfork_len, &b, &sz, &rf) != 0)
        return false;
    bool ok = (sz >= BCEM_HEADER_SIZE);
    rfork_free(rf);
    return ok;
}

int ndif_parse(const uint8_t *rfork, size_t rfork_len, ndif_map_t **out) {
    if (!rfork || !out)
        return -EINVAL;
    *out = NULL;

    const uint8_t *b = NULL;
    size_t sz = 0;
    rfork_t *rf = NULL;
    int rc = locate_bcem(rfork, rfork_len, &b, &sz, &rf);
    if (rc)
        return rc;
    if (sz < BCEM_HEADER_SIZE) {
        rfork_free(rf);
        return -EINVAL;
    }

    uint32_t sectors = RD_BE32(b + BCEM_OFF_SECTORS);
    uint32_t data_offset = RD_BE32(b + BCEM_OFF_DATAOFFSET);
    uint32_t crc = RD_BE32(b + BCEM_OFF_CRC);
    uint32_t n_entries = RD_BE32(b + BCEM_OFF_CHUNKS);

    // Bounds: the descriptor array must fit within the resource.
    if (n_entries == 0 || (uint64_t)n_entries * BCEM_ENTRY_SIZE > (uint64_t)(sz - BCEM_HEADER_SIZE)) {
        rfork_free(rf);
        return -EINVAL;
    }

    ndif_map_t *m = calloc(1, sizeof(*m));
    ndif_chunk_t *chunks = calloc(n_entries, sizeof(ndif_chunk_t));
    if (!m || !chunks) {
        free(m);
        free(chunks);
        rfork_free(rf);
        return -ENOMEM;
    }

    m->sectors = sectors;
    m->crc = crc;
    uint8_t nlen = b[BCEM_OFF_NAME];
    if (nlen > 63)
        nlen = 63;
    memcpy(m->volume_name, b + BCEM_OFF_NAME + 1, nlen);
    m->volume_name[nlen] = '\0';

    // Read raw descriptors first; the per-chunk sector count derives from the
    // next descriptor's starting sector (or the image total for the last one).
    const uint8_t *arr = b + BCEM_HEADER_SIZE;
    size_t nc = 0;
    for (uint32_t i = 0; i < n_entries; i++) {
        const uint8_t *e = arr + (size_t)i * BCEM_ENTRY_SIZE;
        uint32_t word = RD_BE32(e);
        uint8_t type = (uint8_t)(word & 0xFF);
        if (type == NDIF_CHUNK_END)
            break;
        uint32_t sector = word >> 8;
        uint32_t next_sector = sectors;
        if (i + 1 < n_entries) {
            uint32_t nword = RD_BE32(arr + (size_t)(i + 1) * BCEM_ENTRY_SIZE);
            next_sector = nword >> 8;
        }
        chunks[nc].sector = sector;
        chunks[nc].count = (next_sector > sector) ? (next_sector - sector) : 0;
        chunks[nc].type = type;
        chunks[nc].offset = (uint64_t)RD_BE32(e + 4) + data_offset;
        chunks[nc].length = RD_BE32(e + 8);
        nc++;
    }

    m->chunks = chunks;
    m->n_chunks = nc;
    rfork_free(rf);
    *out = m;
    return 0;
}

void ndif_map_free(ndif_map_t *m) {
    if (!m)
        return;
    free(m->chunks);
    free(m);
}

int ndif_decode_chunk(const ndif_chunk_t *chunk, const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len) {
    if (!chunk || !dst)
        return -EINVAL;
    size_t need = (size_t)chunk->count * NDIF_SECTOR_SIZE;
    if (dst_len < need)
        return -EINVAL;

    switch (chunk->type) {
    case NDIF_CHUNK_ZERO:
        memset(dst, 0, need);
        return 0;
    case NDIF_CHUNK_COPY:
        if (!src || src_len < need)
            return -EINVAL;
        memcpy(dst, src, need);
        return 0;
    case NDIF_CHUNK_ADC: {
        if (!src)
            return -EINVAL;
        // A well-formed chunk decodes to exactly `need` bytes; one whose
        // input runs out first keeps what it decoded, zero-padded, so
        // callers always get a full sector run.  Anything else is corrupt.
        codec_dec_opts_t o = {.in.src = src, .in.len = src_len, .out_len = need};
        codec_dec_t *d = codec_dec_new(CODEC_ADC, &o, NULL);
        if (!d)
            return -ENOMEM;
        size_t got = 0;
        int rc = codec_dec_run(d, dst, need, &got);
        codec_dec_free(d);
        if (rc < 0 && rc != CODEC_ERR_TRUNCATED)
            return codec_errno(rc);
        if (rc == 0)
            return -EIO; // decodes past the chunk's sectors: corrupt
        if (got < need)
            memset(dst + got, 0, need - got);
        return 0;
    }
    default:
        return -EINVAL; // KenCode / RLE / LZH / StuffIt not implemented
    }
}

// ============================================================================
// The decoded image as a chunk-mapped source
// ============================================================================

// An NDIF ADC run: an ADC chunk that runs short is zero-padded
// (ndif_decode_chunk).
static int ndif_decode_run(const cm_run_t *r, const uint8_t *in, uint8_t *buf, size_t cap) {
    ndif_chunk_t c = {.count = (uint32_t)(r->out_len / CM_SECTOR), .type = (uint8_t)r->type};
    return ndif_decode_chunk(&c, in, (size_t)r->in_len, buf, cap);
}

bool ndif_source_detect(source_t *rsrc) {
    if (!rsrc)
        return false;
    uint8_t *buf = NULL;
    size_t len = 0;
    if (source_read_all(rsrc, RFORK_MAX_FORK_LEN, &buf, &len) != 0)
        return false;
    bool yes = ndif_detect(buf, len);
    free(buf);
    return yes;
}

source_t *ndif_source_open(source_t *data, source_t *rsrc, int *err) {
    int e = 0;
    if (!err)
        err = &e;
    *err = -EINVAL;
    if (!data || !rsrc)
        return NULL;
    uint8_t *rbuf = NULL;
    size_t rlen = 0;
    if (source_read_all(rsrc, RFORK_MAX_FORK_LEN, &rbuf, &rlen) != 0)
        return NULL;
    ndif_map_t *map = NULL;
    int rc = ndif_detect(rbuf, rlen) ? ndif_parse(rbuf, rlen, &map) : -EINVAL;
    free(rbuf);
    if (rc != 0) {
        *err = rc;
        return NULL;
    }
    cm_src_t *m = cm_new(data, "ndif", "NDIF", ndif_decode_run);
    if (!m) {
        ndif_map_free(map);
        *err = -ENOMEM;
        return NULL;
    }
    m->size = (uint64_t)map->sectors * CM_SECTOR;
    uint64_t dsize = source_size(data);
    rc = 0;
    for (size_t i = 0; i < map->n_chunks && rc == 0; i++) {
        const ndif_chunk_t *c = &map->chunks[i];
        if (c->count == 0)
            continue;
        // Every chunk stays inside the image the header declares, and its
        // stored bytes inside the data fork; checked without a wrapping add.
        if (c->count > map->sectors || c->sector > map->sectors - c->count) {
            rc = -EINVAL;
            break;
        }
        cm_run_t r = {.out_off = (uint64_t)c->sector * CM_SECTOR,
                      .out_len = (uint64_t)c->count * CM_SECTOR,
                      .in_off = c->offset,
                      .in_len = c->length,
                      .type = c->type};
        if (c->type == NDIF_CHUNK_ZERO) {
            r.kind = CM_RUN_ZERO;
        } else if (c->type == NDIF_CHUNK_COPY) {
            r.kind = CM_RUN_RAW;
            if (c->length < r.out_len)
                rc = -EINVAL; // the map promises more sectors than the fork holds
        } else if (c->type == NDIF_CHUNK_ADC) {
            r.kind = CM_RUN_CODED;
            if (r.out_len > NDIF_MAX_CHUNK_BYTES || c->length > NDIF_MAX_CHUNK_BYTES)
                rc = -EFBIG;
        } else {
            rc = -ENOTSUP; // KenCode / RLE / LZH / StuffIt chunks
        }
        if (rc == 0)
            rc = cm_check_bounds(&r, dsize);
        if (rc == 0)
            rc = cm_add(m, r);
    }
    ndif_map_free(map);
    return cm_publish(m, rc, "block map", data, err);
}

// ---- The format registry's row ----

static bool ndif_detect_probe(const format_probe_t *p) {
    return p->rsrc && ndif_source_detect(p->rsrc);
}

static int ndif_unwrap(const format_probe_t *p, source_t **data, source_t **rsrc) {
    int err = 0;
    *data = ndif_source_open(p->data, p->rsrc, &err);
    *rsrc = NULL; // the decoded disk has no forks of its own
    return *data ? 0 : (err ? err : -EINVAL);
}

// Why an NDIF would not open in place.
static const char *ndif_why(int rc) {
    return rc == -EFBIG     ? "a chunk is too large to decode on demand; import it to re-chunk it"
           : rc == -ENOTSUP ? "it uses a compression this emulator does not decode"
                            : NULL;
}

const format_t ndif_format = {"ndif",      GS_FMT_WRAPPER, "Disk Copy 6 (NDIF) disk image", ndif_detect_probe,
                              ndif_unwrap, NULL,           GS_FMT_FAILURE_IS_FATAL,         "NDIF",
                              ndif_why};
