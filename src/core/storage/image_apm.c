// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_apm.c
// Apple Partition Map parser.  Reads block 1 for the "PM" signature and
// map length, then walks entries 1..N at 512-byte offsets.  All multi-byte
// fields on disk are big-endian; we do the byte swaps here rather than
// rely on host-specific htonl macros.

// The parser reads a byte source (source.h); an open image's is
// image_source(img).  No image_t dependency, so unit tests link it with the
// source layer alone.

#include "image_apm.h"
#include "common.h"
#include "mac_disk_layout.h"
#include "source.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// Copy a 32-byte APM name/type field into a 33-byte NUL-terminated buffer,
// stripping trailing NULs and spaces for display.
static void copy_apm_str(char *dst, const uint8_t *src) {
    memcpy(dst, src, 32);
    dst[32] = '\0';
    for (int i = 31; i >= 0 && (dst[i] == '\0' || dst[i] == ' '); i--)
        dst[i] = '\0';
}

enum apm_fs_kind image_apm_classify_type(const char *type_string) {
    if (!type_string)
        return APM_FS_UNKNOWN;
    // Apple's strings vary in case over time (old tools emit Apple_HFS,
    // new ones sometimes differ); compare case-insensitively.
    if (strcasecmp(type_string, "Apple_HFS") == 0 || strcasecmp(type_string, "Apple_HFSX") == 0)
        return APM_FS_HFS;
    if (strcasecmp(type_string, "Apple_UNIX_SVR2") == 0)
        return APM_FS_UFS;
    if (strcasecmp(type_string, "Apple_partition_map") == 0)
        return APM_FS_PARTITION_MAP;
    // Apple_Driver, Apple_Driver43, Apple_Driver_ATA, Apple_Driver_IOKit...
    if (strncasecmp(type_string, "Apple_Driver", 12) == 0)
        return APM_FS_DRIVER;
    if (strcasecmp(type_string, "Apple_Free") == 0)
        return APM_FS_FREE;
    if (strcasecmp(type_string, "Apple_Patches") == 0)
        return APM_FS_PATCHES;
    return APM_FS_UNKNOWN;
}

const char *image_apm_fs_kind_label(enum apm_fs_kind kind) {
    switch (kind) {
    case APM_FS_HFS:
        return "HFS";
    case APM_FS_UFS:
        return "UFS";
    case APM_FS_MFS:
        return "MFS";
    case APM_FS_ISO9660:
        return "ISO";
    case APM_FS_PARTITION_MAP:
        return "map";
    case APM_FS_DRIVER:
        return "drvr";
    case APM_FS_FREE:
        return "free";
    case APM_FS_PATCHES:
        return "patch";
    default:
        return "--";
    }
}

// Error strings (declared in image_apm.h).
const char *const image_apm_err_nil = "image is NULL";
const char *const image_apm_err_read = "short read on APM block";
const char *const image_apm_err_sig = "APM signature missing on block 1";
const char *const image_apm_err_count = "pmMapBlkCnt out of range (1..256)";
const char *const image_apm_err_alloc = "out of memory";

apm_table_t *image_apm_parse_buffer(const uint8_t *buf, size_t buf_size, const char **errmsg) {
    if (!buf || buf_size < 2 * APM_BLOCK_SIZE) {
        if (errmsg)
            *errmsg = image_apm_err_read;
        return NULL;
    }

    const uint8_t *entry1 = buf + APM_BLOCK_SIZE;
    if (!image_apm_probe_magic(entry1)) {
        if (errmsg)
            *errmsg = image_apm_err_sig;
        return NULL;
    }

    uint32_t n = RD_BE32(entry1 + APM_OFF_MAP_BLKCNT);
    if (n == 0 || n > APM_MAX_PARTITIONS) {
        if (errmsg)
            *errmsg = image_apm_err_count;
        return NULL;
    }

    apm_table_t *table = calloc(1, sizeof(*table));
    if (!table) {
        if (errmsg)
            *errmsg = image_apm_err_alloc;
        return NULL;
    }
    table->map_block_count = n;
    table->partitions = calloc(n, sizeof(apm_partition_t));
    if (!table->partitions) {
        free(table);
        if (errmsg)
            *errmsg = image_apm_err_alloc;
        return NULL;
    }

    // Parse each entry.  On per-entry sig mismatch or buffer exhaustion
    // we stop and return the partial table — real Apple media is always
    // well-formed but surfacing what we have beats rejecting the whole
    // map on a single bad trailing entry.
    for (uint32_t i = 0; i < n; i++) {
        size_t offset = (size_t)(i + 1) * APM_BLOCK_SIZE;
        if (offset + APM_BLOCK_SIZE > buf_size)
            break;
        const uint8_t *block = buf + offset;
        if (RD_BE16(block + APM_OFF_SIG) != APM_SIG_PM)
            break;
        uint32_t start_block = RD_BE32(block + APM_OFF_PY_START);
        uint32_t size_blocks = RD_BE32(block + APM_OFF_PART_BLKCNT);
        // No size-vs-image cap here: this parser only sees the partition-map
        // scan window, not the full image.  Bounds-versus-image are checked
        // at read time in image_apm_parse and at use time by callers that
        // dereference start_block / size_blocks against disk_size(img).
        apm_partition_t *p = &table->partitions[table->n_partitions++];
        p->index = i + 1;
        p->start_block = start_block;
        p->size_blocks = size_blocks;
        p->status = RD_BE32(block + APM_OFF_STATUS);
        copy_apm_str(p->name, block + APM_OFF_NAME);
        copy_apm_str(p->type, block + APM_OFF_TYPE);
        p->boot_size = RD_BE32(block + APM_OFF_BOOT_SIZE);
        memcpy(p->processor, block + APM_OFF_PROCESSOR, 16);
        p->processor[16] = '\0';
        p->fs_kind = image_apm_classify_type(p->type);
    }

    if (table->n_partitions == 0) {
        free(table->partitions);
        free(table);
        if (errmsg)
            *errmsg = image_apm_err_sig;
        return NULL;
    }

    return table;
}

bool apm_partition_boots_powerpc(const apm_partition_t *p) {
    return p->boot_size > 0 && strcasecmp(p->processor, "powerpc") == 0;
}

void image_apm_free(apm_table_t *table) {
    if (!table)
        return;
    free(table->partitions);
    free(table);
}

// The cheap APM sniff: "PM" and a plausible map length in block 1
bool image_apm_probe_magic(const uint8_t *block1) {
    if (!block1)
        return false;
    // Signature "PM" must be present.
    if (RD_BE16(block1 + APM_OFF_SIG) != APM_SIG_PM)
        return false;
    // pmMapBlkCnt must be plausible: non-zero and not absurdly large.
    uint32_t map_blocks = RD_BE32(block1 + APM_OFF_MAP_BLKCNT);
    if (map_blocks == 0 || map_blocks > APM_MAX_PARTITIONS)
        return false;
    return true;
}

// Parse the map from the first blocks of a disk source
apm_table_t *image_apm_parse_source(source_t *src, const char **errmsg) {
    if (!src) {
        if (errmsg)
            *errmsg = image_apm_err_nil;
        return NULL;
    }
    // Read enough blocks to cover any plausible APM.  257 blocks = ~128KB
    // accommodates the largest partition map we will accept (256 entries
    // + block 0).  Cap to the image size so small fixtures work, in whole
    // blocks.
    uint64_t size = source_size(src);
    size_t scan_bytes = (size_t)(256 + 1) * APM_BLOCK_SIZE;
    if (scan_bytes > size)
        scan_bytes = (size_t)(size - size % APM_BLOCK_SIZE);
    if (scan_bytes < 2 * APM_BLOCK_SIZE) {
        if (errmsg)
            *errmsg = image_apm_err_read;
        return NULL;
    }
    uint8_t *buf = malloc(scan_bytes);
    if (!buf) {
        if (errmsg)
            *errmsg = image_apm_err_alloc;
        return NULL;
    }
    if (source_read_exact(src, 0, buf, scan_bytes) != 0) {
        free(buf);
        if (errmsg)
            *errmsg = image_apm_err_read;
        return NULL;
    }
    apm_table_t *table = image_apm_parse_buffer(buf, scan_bytes, errmsg);
    free(buf);
    return table;
}
