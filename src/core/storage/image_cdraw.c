// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_cdraw.c
// Raw CD sector dumps.  See image_cdraw.h.

#include "image_cdraw.h"

#include "common.h"
#include "vbuf.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

// A CD-ROM sector as the drive reads it raw (ECMA-130, clause 14): 12 sync
// bytes, 4 header bytes (the last is the mode), then the data.  A dump may
// carry the 96 subchannel bytes after each sector.
#define RAW_SECTOR     2352u
#define RAW_SECTOR_SUB (2352u + 96u)
#define RAW_HEADER     16u
#define RAW_SUBHEADER  8u // Mode 2: the subheader before the data (CD-ROM XA)
#define USER_DATA      2048u

static const uint8_t s_sync[12] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0};

// The bytes from one sector to the next in a raw dump, or 0 when `head`
// does not start with two raw data sectors.
static uint32_t raw_stride(const uint8_t *head, size_t len) {
    if (len < RAW_HEADER || memcmp(head, s_sync, sizeof s_sync) != 0 || head[15] < 1 || head[15] > 2)
        return 0;
    static const uint32_t strides[] = {RAW_SECTOR, RAW_SECTOR_SUB};
    for (size_t i = 0; i < 2; i++)
        if (len >= strides[i] + sizeof s_sync && memcmp(head + strides[i], s_sync, sizeof s_sync) == 0)
            return strides[i];
    return 0;
}

// The user data of a raw dump's sectors, end to end.
typedef struct {
    uint32_t stride, skip; // bytes per sector, and before its user data
    uint64_t size; // user data bytes
    char *key;
} raw_src_t;

static int64_t raw_read(source_t *s, uint64_t off, void *buf, size_t len) {
    raw_src_t *r = s->ctx;
    if (off >= r->size)
        return 0;
    if (len > r->size - off)
        len = (size_t)(r->size - off);
    // Sectors are read a run at a time and split in memory.
    enum { RUN = 32 };
    uint64_t sector = off / USER_DATA;
    uint32_t within = (uint32_t)(off % USER_DATA);
    size_t n = (within + len + USER_DATA - 1) / USER_DATA;
    if (n > RUN)
        n = RUN;
    size_t span = (n - 1) * r->stride + r->skip + USER_DATA;
    uint8_t *run = malloc(span);
    if (!run)
        return -ENOMEM;
    int rc = source_read_exact(s->parent, sector * r->stride, run, span);
    if (rc != 0) {
        free(run);
        return rc;
    }
    size_t done = 0;
    for (size_t i = 0; i < n && done < len; i++, within = 0) {
        size_t take = USER_DATA - within < len - done ? USER_DATA - within : len - done;
        memcpy((uint8_t *)buf + done, run + i * r->stride + r->skip + within, take);
        done += take;
    }
    free(run);
    return (int64_t)done;
}

static uint64_t raw_size(source_t *s) {
    return ((raw_src_t *)s->ctx)->size;
}

static const char *raw_key(source_t *s) {
    return ((raw_src_t *)s->ctx)->key;
}

static source_tier_t raw_tier(source_t *s) {
    return source_tier(s->parent);
}

static void raw_close(source_t *s) {
    raw_src_t *r = s->ctx;
    if (r)
        free(r->key);
    free(r);
}

static const source_ops_t raw_ops = {raw_read, raw_size, raw_key, raw_tier, raw_close, NULL, NULL};

source_t *image_cdraw_open(source_t *src) {
    uint8_t head[RAW_SECTOR_SUB + sizeof s_sync];
    uint64_t size = src ? source_size(src) : 0;
    size_t len = size < sizeof head ? (size_t)size : sizeof head;
    if (len < RAW_HEADER || source_read_exact(src, 0, head, len) != 0)
        return NULL;
    uint32_t stride = raw_stride(head, len);
    if (!stride || size < stride)
        return NULL;
    raw_src_t *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->stride = stride;
    r->skip = head[15] == 2 ? RAW_HEADER + RAW_SUBHEADER : RAW_HEADER;
    r->size = size / stride * USER_DATA;
    r->key = str_printf("%s#cdraw", source_key(src) ? source_key(src) : "");
    if (!r->key) {
        free(r);
        return NULL;
    }
    return source_new(&raw_ops, r, src);
}

// === The registry's row =====================================================

static bool cdraw_detect(const format_probe_t *p) {
    return raw_stride(p->p.head, p->p.head_len) != 0;
}

static int cdraw_unwrap(const format_probe_t *p, source_t **data, source_t **rsrc) {
    *rsrc = NULL;
    *data = image_cdraw_open(p->data);
    return *data ? 0 : -EINVAL;
}

const format_t cdraw_format = {
    "cdraw", GS_FMT_WRAPPER, "raw CD sectors (2352 bytes each)", cdraw_detect, cdraw_unwrap, NULL, 0, "raw CD sector",
    NULL};
