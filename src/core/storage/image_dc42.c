// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_dc42.c
// DiskCopy 4.2: the header codec and checksum, the format registry's row,
// the LisaEm ProFile variant, the identity an image keeps, and the export
// writer.  See image_dc42.h.

#include "image_dc42.h"

#include "common.h"
#include "format_registry.h"
#include "log.h"
#include "vbuf.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(image);

// ============================================================================
// DiskCopy 4.2
// ============================================================================

bool dc42_parse_header(const uint8_t *hdr, size_t len, uint64_t file_size, uint32_t *data_size, uint32_t *tag_size) {
    if (len < DISKCOPY_HEADER_SIZE || file_size < DISKCOPY_HEADER_SIZE)
        return false;
    uint16_t magic = RD_BE16(hdr + 0x52);
    if (magic != 0x0100)
        return false;
    if (hdr[0] > DC42_NAME_MAX)
        return false; // the name's length byte
    uint32_t ds = RD_BE32(hdr + 0x40), ts = RD_BE32(hdr + 0x44);
    if (ds == 0 || (ds % 512) != 0)
        return false;
    // The data is one of the floppy sizes, or a ProFile image's (whole
    // 16-block units with 20-byte tags); the tags are none or one per block
    // -- 12 bytes on a floppy, 20 on a ProFile.  (diskFormat is not checked:
    // the ProFile variant carries arbitrary values there.)
    uint32_t blocks = ds / 512;
    bool floppy = ds == 409600 || ds == 819200 || ds == 737280 || ds == 1474560;
    bool profile = (ds % 8192) == 0 && ts == blocks * 20;
    if (!floppy && !profile)
        return false;
    if (ts != 0 && ts != blocks * 12 && !(profile && ts == blocks * 20))
        return false;
    if ((uint64_t)DISKCOPY_HEADER_SIZE + ds + ts > file_size)
        return false;
    if ((uint64_t)DISKCOPY_HEADER_SIZE + ds + ts != file_size)
        LOG(1, "DiskCopy 4.2: %llu bytes follow the image's data and tags; ignored",
            (unsigned long long)(file_size - DISKCOPY_HEADER_SIZE - ds - ts));
    if (data_size)
        *data_size = ds;
    if (tag_size)
        *tag_size = ts;
    return true;
}

uint8_t dc42_default_format_byte(uint8_t disk_format, bool media) {
    if (disk_format == 0)
        return media ? 0x02 : 0x12;
    return 0x22;
}

uint32_t dc42_checksum(uint32_t sum, const uint8_t *p, size_t n) {
    for (size_t i = 0; i + 1 < n; i += 2) {
        sum += RD_BE16(p + i); // add the big-endian word
        sum = (sum >> 1) | (sum << 31); // rotate right by one
    }
    return sum;
}

void dc42_name_field(uint8_t field[DC42_NAME_FIELD], const char *name) {
    memset(field, 0, DC42_NAME_FIELD);
    size_t n = name ? strlen(name) : 0;
    if (n > DC42_NAME_MAX)
        n = DC42_NAME_MAX;
    field[0] = (uint8_t)n; // Pascal length byte
    if (n)
        memcpy(field + 1, name, n);
}

void dc42_build_header(uint8_t hdr[DISKCOPY_HEADER_SIZE], const uint8_t name_field[DC42_NAME_FIELD], uint32_t data_size,
                       uint32_t tag_size, uint32_t data_sum, uint32_t tag_sum, uint8_t disk_format,
                       uint8_t format_byte) {
    memcpy(hdr, name_field, DC42_NAME_FIELD);
    WR_BE32(hdr + 0x40, data_size);
    WR_BE32(hdr + 0x44, tag_size);
    WR_BE32(hdr + DC42_OFF_DATA_SUM, data_sum);
    WR_BE32(hdr + DC42_OFF_TAG_SUM, tag_sum);
    hdr[DC42_OFF_DISK_FORMAT] = disk_format;
    hdr[DC42_OFF_FORMAT_BYTE] = format_byte;
    WR_BE16(hdr + 0x52, 0x0100); // the "private" word every DiskCopy 4.2 file carries
}

static bool dc42_detect(const format_probe_t *p) {
    return dc42_parse_header(p->p.head, p->p.head_len, p->p.size, NULL, NULL);
}

// The payload is the data section: a view past the header.
static int dc42_unwrap(const format_probe_t *p, source_t **data, source_t **rsrc) {
    uint32_t ds = 0;
    if (!dc42_parse_header(p->p.head, p->p.head_len, p->p.size, &ds, NULL))
        return -EINVAL;
    char *key = str_printf("%s#dc42", source_key(p->data));
    *data = source_view(p->data, DISKCOPY_HEADER_SIZE, ds, key);
    free(key);
    *rsrc = NULL;
    return *data ? 0 : -ENOMEM;
}

// ============================================================================
// LisaEm ProFile images (compatibility: DiskCopy 4.2, 20-byte tags,
// logical block order; see format_registry.h)
// ============================================================================

uint32_t lisaem_profile_blocks(const uint8_t *hdr, size_t len, uint64_t file_size) {
    uint32_t ds = 0, ts = 0;
    if (!dc42_parse_header(hdr, len, file_size, &ds, &ts))
        return 0;
    uint32_t blocks = ds / 512;
    if (blocks == 0 || (blocks % LISAEM_INTERLEAVE) != 0)
        return 0;
    if ((uint64_t)ts != (uint64_t)blocks * LISAEM_TAG_BYTES)
        return 0;
    return blocks;
}

static bool lisaem_detect(const format_probe_t *p) {
    return lisaem_profile_blocks(p->p.head, p->p.head_len, p->p.size) != 0;
}

#define LISAEM_BLOCK (512u + LISAEM_TAG_BYTES) // one ProFile block, tag first

typedef struct {
    source_t *file; // the DiskCopy file (borrowed: the source's parent)
    uint32_t blocks;
    char *key;
} lisaem_src_t;

// Read `len` bytes at `off` of the ProFile-order view: each 532-byte block is
// its 20 tag bytes, then its 512 data bytes, both taken from the logical
// block the interleave puts there.  The interleave only reorders blocks
// within a group of LISAEM_INTERLEAVE, so a group is read whole -- its data
// and its tags, two reads -- and assembled here: a host file is read in a
// few large pieces rather than twice per block.
static int64_t lisaem_read(source_t *s, uint64_t off, void *buf, size_t len) {
    lisaem_src_t *m = s->ctx;
    uint64_t size = (uint64_t)m->blocks * LISAEM_BLOCK;
    if (off >= size)
        return 0;
    if (len > size - off)
        len = (size_t)(size - off);
    uint64_t tags_at = DISKCOPY_HEADER_SIZE + (uint64_t)m->blocks * 512;
    uint8_t data[LISAEM_INTERLEAVE * 512];
    uint8_t tags[LISAEM_INTERLEAVE * LISAEM_TAG_BYTES];
    size_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint32_t group = (uint32_t)(pos / (LISAEM_BLOCK * LISAEM_INTERLEAVE)) * LISAEM_INTERLEAVE;
        int rc = source_read_exact(m->file, DISKCOPY_HEADER_SIZE + (uint64_t)group * 512, data, sizeof data);
        if (!rc)
            rc = source_read_exact(m->file, tags_at + (uint64_t)group * LISAEM_TAG_BYTES, tags, sizeof tags);
        if (rc)
            return done ? (int64_t)done : rc;
        // Copy what the request wants of this group, block by block.
        uint64_t group_end = (uint64_t)(group + LISAEM_INTERLEAVE) * LISAEM_BLOCK;
        while (done < len && off + done < group_end) {
            pos = off + done;
            uint32_t block = (uint32_t)(pos / LISAEM_BLOCK);
            uint32_t within = (uint32_t)(pos % LISAEM_BLOCK);
            uint32_t slot = lisaem_logical_block(block) - group;
            const uint8_t *from;
            size_t n;
            if (within < LISAEM_TAG_BYTES) {
                from = tags + slot * LISAEM_TAG_BYTES + within;
                n = LISAEM_TAG_BYTES - within;
            } else {
                from = data + slot * 512 + (within - LISAEM_TAG_BYTES);
                n = LISAEM_BLOCK - within;
            }
            if (n > len - done)
                n = len - done;
            memcpy((uint8_t *)buf + done, from, n);
            done += n;
        }
    }
    return (int64_t)done;
}

static uint64_t lisaem_size(source_t *s) {
    return (uint64_t)((lisaem_src_t *)s->ctx)->blocks * LISAEM_BLOCK;
}

static const char *lisaem_key(source_t *s) {
    return ((lisaem_src_t *)s->ctx)->key;
}

static source_tier_t lisaem_tier(source_t *s) {
    return source_tier(((lisaem_src_t *)s->ctx)->file); // pure arithmetic over the file
}

static void lisaem_close(source_t *s) {
    lisaem_src_t *m = s->ctx;
    if (m) {
        free(m->key);
        free(m);
    }
}

static const source_ops_t lisaem_ops = {lisaem_read, lisaem_size, lisaem_key, lisaem_tier, lisaem_close, NULL};

static int lisaem_unwrap(const format_probe_t *p, source_t **data, source_t **rsrc) {
    *data = *rsrc = NULL;
    uint32_t blocks = lisaem_profile_blocks(p->p.head, p->p.head_len, p->p.size);
    if (!blocks)
        return -EINVAL;
    lisaem_src_t *m = calloc(1, sizeof(*m));
    if (!m)
        return -ENOMEM;
    m->file = p->data;
    m->blocks = blocks;
    m->key = str_printf("%s#lisaem", source_key(p->data));
    if (!m->key) {
        free(m);
        return -ENOMEM;
    }
    // The file is the parent: retained for the view's life, and its poll
    // serves a remote file's "not yet".
    *data = source_new(&lisaem_ops, m, p->data);
    return *data ? 0 : -ENOMEM;
}

// ============================================================================
// An image's DiskCopy identity, and the export writer
// ============================================================================

uint32_t dc42_identity(source_t *dc42, uint8_t name_field[DC42_NAME_FIELD], uint8_t *format_byte, uint64_t *tags_at) {
    uint8_t header[DISKCOPY_HEADER_SIZE];
    if (source_read_exact(dc42, 0, header, sizeof(header)) != 0)
        return 0;
    // Every value is re-derived from this header and checked against this
    // file.  DiskCopy 4.2 sectors are 512 data bytes.
    uint32_t data_size = 0, tag_size = 0;
    if (!dc42_parse_header(header, sizeof(header), source_size(dc42), &data_size, &tag_size))
        return 0;
    memcpy(name_field, header, DC42_NAME_FIELD);
    *format_byte = header[DC42_OFF_FORMAT_BYTE];
    uint32_t count = data_size / DC42_SECTOR;
    if (tag_size == 0 || count == 0 || (tag_size % count) != 0)
        return 0; // no tags (or an unexpected layout)
    *tags_at = (uint64_t)DISKCOPY_HEADER_SIZE + data_size;
    return tag_size / count;
}

int dc42_disk_format(uint64_t data_bytes) {
    switch (data_bytes) {
    case 409600:
        return 0; // 400K GCR
    case 819200:
        return 1; // 800K GCR
    case 737280:
        return 2; // 720K MFM
    case 1474560:
        return 3; // 1440K MFM
    default:
        return DC42_FORMAT_NONE;
    }
}

// The data section streams through here on its way to the file, so the
// DiskCopy data checksum is taken in the same pass.
typedef struct {
    FILE *f;
    uint32_t sum; // running data checksum
    uint64_t bytes; // data bytes written
} dc42_stream_t;

// One piece of the data section: summed and written.
static int dc42_write_cb(void *ctx, const void *data, size_t size) {
    dc42_stream_t *d = (dc42_stream_t *)ctx;
    // Blocks are 512 bytes, so every piece is whole words.
    d->sum = dc42_checksum(d->sum, (const uint8_t *)data, size);
    d->bytes += size;
    return fwrite(data, 1, size, d->f) == size ? 0 : -1;
}

int dc42_write(FILE *f, const uint8_t name_field[DC42_NAME_FIELD], uint8_t disk_format, uint8_t format_byte,
               const uint8_t *tags, uint32_t tag_bytes, uint32_t tag_count, dc42_data_fn data, void *data_ctx) {
    // The header goes last, once the data checksum is known; a space is held
    // for it first.
    uint8_t hdr[DISKCOPY_HEADER_SIZE] = {0};
    if (fwrite(hdr, sizeof hdr, 1, f) != 1)
        return -EIO;
    dc42_stream_t d = {.f = f};
    int rc = data(data_ctx, &d, dc42_write_cb);
    if (rc != 0)
        return rc; // the stream's own failure, passed through
    if (d.bytes > UINT32_MAX)
        return -EFBIG;
    uint32_t sectors = (uint32_t)(d.bytes / DC42_SECTOR);
    if (!tags)
        tag_bytes = 0;
    // One tag per sector; a sector the tag area does not reach gets zeros.
    uint32_t tag_sum = 0;
    uint8_t zero[64] = {0};
    if (tag_bytes > sizeof zero)
        return -EINVAL; // (tags are 12 or 20 bytes)
    for (uint32_t i = 0; tag_bytes && i < sectors; i++) {
        const uint8_t *t = i < tag_count ? tags + (size_t)i * tag_bytes : zero;
        if (i > 0) // the first sector's tag is not summed (as DiskCopy does)
            tag_sum = dc42_checksum(tag_sum, t, tag_bytes);
        if (fwrite(t, 1, tag_bytes, f) != tag_bytes)
            return -EIO;
    }
    dc42_build_header(hdr, name_field, (uint32_t)d.bytes, sectors * tag_bytes, d.sum, tag_sum, disk_format,
                      format_byte);
    if (fseek(f, 0, SEEK_SET) != 0 || fwrite(hdr, sizeof hdr, 1, f) != 1)
        return -EIO;
    return 0;
}

// ============================================================================
// The format registry's rows
// ============================================================================

const format_t lisaem_format = {
    "lisaem", GS_FMT_WRAPPER, "LisaEm ProFile disk image", lisaem_detect, lisaem_unwrap, NULL, 0, "LisaEm ProFile"};
const format_t dc42_format = {"dc42",      GS_FMT_WRAPPER, "Disk Copy 4.2 disk image", dc42_detect,
                              dc42_unwrap, NULL,           GS_FMT_KEEPS_DC42_IDENTITY, "DiskCopy 4.2"};
