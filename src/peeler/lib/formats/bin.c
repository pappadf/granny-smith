// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// bin.c — MacBinary II (.bin) format peeler.
//
// Format spec: docs/bin.md
//
// MacBinary wraps a single Macintosh file (both forks + metadata) in a
// simple container (bin.md § 3):
//
//   1. 128-byte header — filename, type/creator, Finder flags, fork
//      lengths, CRC-16.  (bin.md § 4)
//
//   2. Data fork — raw bytes, padded to 128-byte boundary.  (bin.md § 10)
//
//   3. Resource fork — raw bytes, padded to 128-byte boundary.  (bin.md § 10)

#include "internal.h"

// ============================================================================
// Constants and Macros
// ============================================================================

// bin.md § 2.2 — header and alignment block size.
#define MB_BLOCK 128

// bin.md § 4.1 — maximum filename length in a MacBinary header.
#define MB_NAME_MAX 63

// bin.md § 8.1 — Finder flag bits to clear on decode: kIsOnDesk and
// kHasBeenInited (internal.h).  Every other flag, the colour label and
// kHasCustomIcon among them, is kept.
#define FINDER_CLEAR_MASK PEEL_FINDER_CLEAR_ON_DECODE

// ============================================================================
// Type Definitions (Private)
// ============================================================================

// Parsed fields from the MacBinary header.
// bin.md § 4.1 — field offsets and types.
typedef struct {
    char name[MB_NAME_MAX + 1]; // Filename (null-terminated)
    uint8_t name_len; // Original filename length
    uint32_t mac_type; // File type (offset 65)
    uint32_t mac_creator; // Creator code (offset 69)
    uint16_t finder_flags; // Finder flags (offsets 73 + 101)
    uint32_t data_len; // Data fork length (offset 83)
    uint32_t rsrc_len; // Resource fork length (offset 87)
    uint16_t sec_hdr_len; // Secondary header length (offset 120)
} bin_header_t;

// ============================================================================
// Static Helpers
// ============================================================================

// bin.md § 2.2 — compute padding to the next 128-byte boundary.
static size_t pad128(size_t n) {
    return (MB_BLOCK - (n % MB_BLOCK)) % MB_BLOCK;
}

// bin.md § 6 — validate a 128-byte header buffer as MacBinary II.
// Returns true if the buffer passes all required validation checks.
static bool bin_validate(const uint8_t *hdr) {
    // bin.md § 6.1 — byte 0 must be 0 for file records
    if (hdr[0] != 0) {
        return false;
    }

    // bin.md § 6.1 — byte 74 must be 0
    if (hdr[74] != 0) {
        return false;
    }

    // bin.md § 6.3 — filename length must be 1–63
    uint8_t name_len = hdr[1];
    if (name_len == 0 || name_len > MB_NAME_MAX) {
        return false;
    }

    // bin.md § 6.2 — CRC-16/XMODEM over bytes 0–123, stored at 124–125
    uint16_t crc_calc = codec_crc16_xmodem(0, hdr, 124);
    uint16_t crc_stored = codec_be16(hdr + 124);
    if (crc_calc != crc_stored) {
        // bin.md § 6.2 — MacBinary I fallback: accept if byte 82 is 0 and,
        // since a MacBinary I header has nothing after its fork lengths and
        // dates, bytes 99-127 are zero (bin.md § 6.3).
        if (hdr[82] != 0) {
            return false;
        }
        for (int i = 99; i < MB_BLOCK; i++)
            if (hdr[i] != 0)
                return false;
    }

    return true;
}

// bin.md § 6.3 — the forks the header declares fit in a file of `size`
// bytes, laid out as the decoder lays them out (each fork after the header,
// the optional secondary header and the previous fork, padded to 128).
static bool bin_layout_fits(const uint8_t *hdr, uint64_t size) {
    uint64_t data_len = codec_be32(hdr + 83), rsrc_len = codec_be32(hdr + 87);
    uint64_t sec = codec_be16(hdr + 120);
    if (data_len > PEEL_MAX_FORK || rsrc_len > PEEL_MAX_FORK)
        return false;
    uint64_t data_off = MB_BLOCK + (sec ? sec + pad128((size_t)sec) : 0);
    uint64_t rsrc_off = data_off + data_len + pad128((size_t)data_len);
    return data_off + data_len <= size && rsrc_off + rsrc_len <= size;
}

// bin.md § 4.1 — extract metadata fields from a validated 128-byte header.
static bin_header_t bin_parse_header(const uint8_t *hdr) {
    bin_header_t h;
    memset(&h, 0, sizeof(h));

    // bin.md § 4.1 — filename: Pascal string at offset 1 (length) / 2 (data)
    h.name_len = hdr[1];
    size_t copy = h.name_len;
    if (copy > MB_NAME_MAX) {
        copy = MB_NAME_MAX;
    }
    memcpy(h.name, hdr + 2, copy);
    h.name[copy] = '\0';

    // bin.md § 4.1 — file type at offset 65, creator at offset 69
    h.mac_type = codec_be32(hdr + 65);
    h.mac_creator = codec_be32(hdr + 69);

    // bin.md § 4.2 — Finder flags: high byte at offset 73, low byte at 101
    h.finder_flags = (uint16_t)((uint16_t)hdr[73] << 8 | (uint16_t)hdr[101]);

    // bin.md § 4.1 — data fork length at offset 83, resource fork at 87
    h.data_len = codec_be32(hdr + 83);
    h.rsrc_len = codec_be32(hdr + 87);

    // bin.md § 4.1 — secondary header length at offset 120
    h.sec_hdr_len = codec_be16(hdr + 120);

    return h;
}

// ============================================================================
// Static Helpers — Full Decode Pipeline
// ============================================================================

// Decode a MacBinary file into a peel_file_t with both forks and metadata.
// This is the shared implementation for both peel_bin and peel_bin_file.
// bin.md § 14.1 — decoding steps for a MacBinary II file record.  0, or -1
// with *err set (and nothing allocated).
static int bin_decode(const uint8_t *src, size_t len, peel_file_t *file, peel_err_t **err) {
    memset(file, 0, sizeof(*file));
    // bin.md § 14.1 step 1 — need at least 128 bytes for the header
    if (len < MB_BLOCK) {
        *err = make_err("MacBinary: input too short (%zu bytes)", len);
        return -1;
    }
    // bin.md § 14.1 step 2 — validate header
    if (!bin_validate(src)) {
        *err = make_err("MacBinary: invalid header");
        return -1;
    }
    bin_header_t hdr = bin_parse_header(src);
    // bin.md § 6.3 — bounds-check fork lengths, against the same limit as
    // every other format.
    if (hdr.data_len > PEEL_MAX_FORK || hdr.rsrc_len > PEEL_MAX_FORK) {
        *err = make_err("MacBinary: fork length exceeds maximum");
        return -1;
    }
    // bin.md § 14.1 step 3 — advance past header and optional secondary header
    size_t pos = MB_BLOCK;
    if (hdr.sec_hdr_len > 0)
        pos += hdr.sec_hdr_len + pad128(hdr.sec_hdr_len); // bin.md § 9.2
    // bin.md § 14.1 steps 4 and 5 — the forks, each padded to 128 bytes
    // (bin.md § 10.1); both checked before either is copied.
    size_t data_off = pos, rsrc_off = data_off + hdr.data_len + pad128(hdr.data_len);
    if (!peel_extent_fits(data_off, hdr.data_len, len)) {
        *err = make_err("MacBinary: data fork truncated");
        return -1;
    }
    if (!peel_extent_fits(rsrc_off, hdr.rsrc_len, len)) {
        *err = make_err("MacBinary: resource fork truncated");
        return -1;
    }
    uint8_t *data = hdr.data_len ? malloc(hdr.data_len) : NULL;
    uint8_t *rsrc = hdr.rsrc_len ? malloc(hdr.rsrc_len) : NULL;
    if ((hdr.data_len && !data) || (hdr.rsrc_len && !rsrc)) {
        free(data);
        free(rsrc);
        *err = make_err("MacBinary: out of memory");
        return -1;
    }
    if (data) {
        memcpy(data, src + data_off, hdr.data_len);
        file->data_fork = (peel_buf_t){.data = data, .size = hdr.data_len, .owned = true};
    }
    if (rsrc) {
        memcpy(rsrc, src + rsrc_off, hdr.rsrc_len);
        file->resource_fork = (peel_buf_t){.data = rsrc, .size = hdr.rsrc_len, .owned = true};
    }
    size_t np = 0; // one sanitised component (peel_append_segment)
    peel_append_segment(file->meta.name, sizeof(file->meta.name), &np, (const uint8_t *)hdr.name, hdr.name_len);
    file->meta.mac_type = hdr.mac_type;
    file->meta.mac_creator = hdr.mac_creator;
    // bin.md § 14.1 step 8 / § 8.1 — sanitize Finder flags
    file->meta.finder_flags = hdr.finder_flags & (uint16_t)~FINDER_CLEAR_MASK;
    return 0;
}

// ============================================================================
// Operations (Public API) — Detection
// ============================================================================

// bin.md § 6 — probe input for a valid MacBinary II header.
bool bin_detect(const uint8_t *src, size_t len) {
    if (len < MB_BLOCK) {
        return false;
    }
    return bin_validate(src) && bin_layout_fits(src, len);
}

// ============================================================================
// Operations (Public API) — Wrapper Peel
// ============================================================================

// Decode a MacBinary file and return a single fork as a flat buffer.
// bin.md § 10.3 — if the data fork does not begin with a recognized StuffIt
// signature and a resource fork exists, prefer the resource fork (common
// pattern for .sea.bin self-extracting archives).
peel_buf_t peel_bin(const uint8_t *src, size_t len, peel_err_t **err) {
    *err = NULL;
    peel_file_t file;
    if (bin_decode(src, len, &file, err) != 0)
        return (peel_buf_t){0};

    // bin.md § 10.3 — apply fork selection heuristic.  Whether the data
    // fork is a StuffIt archive is sit.c's own detector's call: this file
    // kept a second copy of its signature tables.
    peel_buf_t result;
    bool data_is_sit = file.data_fork.data && sit_detect(file.data_fork.data, file.data_fork.size);

    if (data_is_sit || file.resource_fork.size == 0) {
        // Data fork is a StuffIt archive, or no resource fork — use data fork
        result = file.data_fork;
        peel_free(&file.resource_fork);
    } else {
        // bin.md § 16.2 — prefer resource fork for downstream processing
        result = file.resource_fork;
        peel_free(&file.data_fork);
    }

    return result;
}

// Decode a MacBinary file and return both forks plus metadata.
peel_file_t peel_bin_file(const uint8_t *src, size_t len, peel_err_t **err) {
    *err = NULL;
    peel_file_t file;
    bin_decode(src, len, &file, err);
    return file;
}

// ============================================================================
// Structure-first access (peeler.h: peel_open)
// ============================================================================
//
// One entry, both forks stored: each fork is a view of the source at its
// 128-byte-aligned offset, so nothing is ever copied or decoded.

static bool bin_detect_probe(const peel_probe_t *p) {
    return p->head_len >= MB_BLOCK && bin_validate(p->head) && bin_layout_fits(p->head, p->size);
}

// Parse the header and lay out the forks.  The same checks, in the same
// order and words, as bin_decode.
static int bin_open(peel_archive_t *a, const peel_probe_t *p, peel_err_t **err) {
    if (p->head_len < MB_BLOCK) {
        *err = make_err("MacBinary: input too short (%zu bytes)", p->head_len);
        return -1;
    }
    if (!bin_validate(p->head)) {
        *err = make_err("MacBinary: invalid header");
        return -1;
    }
    bin_header_t hdr = bin_parse_header(p->head);
    if (hdr.data_len > PEEL_MAX_FORK || hdr.rsrc_len > PEEL_MAX_FORK) {
        *err = make_err("MacBinary: fork length exceeds maximum");
        return -1;
    }
    uint64_t pos = MB_BLOCK;
    if (hdr.sec_hdr_len > 0)
        pos += hdr.sec_hdr_len + pad128(hdr.sec_hdr_len);
    uint64_t data_off = pos;
    if (data_off + hdr.data_len > p->size) {
        *err = make_err("MacBinary: data fork truncated");
        return -1;
    }
    uint64_t rsrc_off = data_off + hdr.data_len + pad128(hdr.data_len);
    if (rsrc_off + hdr.rsrc_len > p->size) {
        *err = make_err("MacBinary: resource fork truncated");
        return -1;
    }
    peel_entry_t *e = peel_archive_add(a);
    if (!e) {
        *err = make_err("MacBinary: out of memory");
        return -1;
    }
    size_t np = 0;
    peel_append_segment(e->path, sizeof(e->path), &np, (const uint8_t *)hdr.name, hdr.name_len);
    e->mac_type = hdr.mac_type;
    e->mac_creator = hdr.mac_creator;
    e->finder_flags = hdr.finder_flags & (uint16_t)~FINDER_CLEAR_MASK;
    e->data_len = e->data_packed = hdr.data_len;
    e->rsrc_len = e->rsrc_packed = hdr.rsrc_len;
    e->data_off = data_off;
    e->rsrc_off = rsrc_off;
    e->data_tier = e->rsrc_tier = PEEL_TIER_RANDOM;
    return 0;
}

// A fork is a plain copy of its range.
static peel_buf_t bin_decode_fork(peel_archive_t *a, int i, int fork, peel_err_t **err) {
    const peel_entry_t *e = &a->entries[i];
    uint64_t off = fork == PEEL_FORK_RSRC ? e->rsrc_off : e->data_off;
    uint64_t len = fork == PEEL_FORK_RSRC ? e->rsrc_len : e->data_len;
    uint8_t *buf = peel_archive_read(a, off, len, "MacBinary fork", err);
    if (!buf)
        return (peel_buf_t){0};
    return (peel_buf_t){.data = buf, .size = (size_t)len, .owned = true};
}

const peel_fmt_t peel_fmt_bin = {
    .desc = {"bin", true, bin_detect_probe},
    .open = bin_open,
    .decode = bin_decode_fork,
};
