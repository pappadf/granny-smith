// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_volume.c
// The disk / volume classifier.  See image_volume.h.

#include "image_volume.h"

#include "common.h"
#include "image_apm.h"
#include "image_wrap.h"
#include "mac_disk_layout.h"

#include <stdlib.h>
#include <string.h>

// The 512-byte block a Mac volume header occupies.
#define HEADER_BLOCK 512u

// The signature word of the volume header at 1024, or 0 when the volume is
// too small to hold the 512-byte block it starts (the HFS and MFS openers'
// own minimum) or the head does not reach it.
static uint16_t header_sig(const uint8_t *head, size_t len, uint64_t size) {
    if (size < MAC_VOLUME_HEADER_OFF + HEADER_BLOCK || len < MAC_VOLUME_HEADER_OFF + 2)
        return 0;
    return RD_BE16(head + MAC_VOLUME_HEADER_OFF);
}

// A UFS superblock: the magic, big-endian -- the order A/UX writes and
// ufs_open_source reads -- in a volume as large as it needs.
static bool is_ufs(const uint8_t *head, size_t len, uint64_t size) {
    if (size < UFS_SBOFF + 2048 || len < UFS_SBOFF + UFS_SB_MAGIC_OFF + 4)
        return false;
    return RD_BE32(head + UFS_SBOFF + UFS_SB_MAGIC_OFF) == UFS_FS_MAGIC;
}

// An ISO 9660 primary volume descriptor (type 1, "CD001", version 1) at
// sector 16, in a volume that holds the whole descriptor sector.
static bool is_iso(const uint8_t *head, size_t len, uint64_t size) {
    if (size < VOLUME_SNIFF_HEAD || len < ISO9660_VD_OFF + 7)
        return false;
    const uint8_t *vd = head + ISO9660_VD_OFF;
    return vd[0] == 1 && memcmp(vd + 1, ISO9660_ID, 5) == 0 && vd[6] == 1;
}

volume_sniff_t volume_sniff(const uint8_t *head, size_t len, uint64_t size) {
    volume_sniff_t r = {VOL_NONE, false};
    if (!head)
        return r;
    r.iso = is_iso(head, len, size);
    // The map's first entry is block 1.
    uint16_t sig = header_sig(head, len, size);
    if (size >= 2 * APM_BLOCK_SIZE && len >= 2 * APM_BLOCK_SIZE && image_apm_probe_magic(head + APM_BLOCK_SIZE))
        r.kind = VOL_APM;
    else if (sig == HFS_SIG_BD)
        r.kind = VOL_HFS;
    else if (sig == HFS_SIG_HP)
        r.kind = VOL_HFSPLUS;
    else if (sig == HFS_SIG_HX)
        r.kind = VOL_HFSX;
    else if (is_ufs(head, len, size))
        r.kind = VOL_UFS;
    else if (sig == MFS_SIG)
        r.kind = VOL_MFS;
    else if (r.iso)
        r.kind = VOL_ISO;
    return r;
}

volume_sniff_t volume_sniff_source(source_t *src, uint64_t off, uint64_t size) {
    volume_sniff_t r = {VOL_NONE, false};
    if (!src)
        return r;
    // Read no further than the volume (or the source) reaches.
    uint64_t avail = source_size(src);
    avail = avail > off ? avail - off : 0;
    if (avail > size)
        avail = size;
    size_t len = (size_t)(avail < VOLUME_SNIFF_HEAD ? avail : VOLUME_SNIFF_HEAD);
    uint8_t *head = malloc(len ? len : 1);
    if (!head)
        return r;
    if (source_read_exact(src, off, head, len) == 0)
        r = volume_sniff(head, len, size);
    free(head);
    return r;
}

bool volume_kind_is_hfs(volume_kind_t kind) {
    return kind == VOL_HFS || kind == VOL_HFSPLUS || kind == VOL_HFSX;
}

const char *volume_kind_label(volume_kind_t kind) {
    switch (kind) {
    case VOL_APM:
        return "APM";
    case VOL_HFS:
        return "HFS";
    case VOL_HFSPLUS:
        return "HFS+";
    case VOL_HFSX:
        return "HFSX";
    case VOL_MFS:
        return "MFS";
    case VOL_UFS:
        return "UFS";
    case VOL_ISO:
        return "ISO 9660";
    default:
        return NULL;
    }
}

uint64_t volume_hfs_blocks(const uint8_t hdr[512]) {
    if (!hdr)
        return 0;
    uint16_t sig = RD_BE16(hdr + MDB_OFF_SIG);
    if (sig == HFS_SIG_BD) {
        // HFS: the allocation blocks start drAlBlSt blocks in, and the
        // alternate MDB and one reserved block follow the last of them.
        uint32_t nm = RD_BE16(hdr + MDB_OFF_NM_AL_BLKS), al = RD_BE32(hdr + MDB_OFF_AL_BLK_SIZ);
        uint32_t first = RD_BE16(hdr + MDB_OFF_AL_BL_ST);
        if (al == 0 || al % HEADER_BLOCK)
            return 0;
        return (uint64_t)first + (uint64_t)nm * (al / HEADER_BLOCK) + 2;
    }
    if (sig == HFS_SIG_HP || sig == HFS_SIG_HX) {
        // HFS Plus / HFSX: totalBlocks allocation blocks cover the whole
        // volume, the alternate header included.
        uint32_t al = RD_BE32(hdr + VH_OFF_BLOCK_SIZE), total = RD_BE32(hdr + VH_OFF_TOTAL_BLKS);
        if (al == 0 || al % HEADER_BLOCK)
            return 0;
        return (uint64_t)total * (al / HEADER_BLOCK);
    }
    return 0;
}

// ============================================================================
// The bare-volume wrapper's sniffs and sizing (image_wrap.h)
// ============================================================================
//
// Which images the wrapper wraps, and how long a trimmed volume really is:
// classifying and sizing a volume is the classifier's job.  Apart from
// image_wrap.c, which embeds the GSDisk driver, so the image layer (and a
// unit suite) links them without the driver.

#define WRAP_BLK 512u

// Head read for the sniff: block 0 and the longest map the prefix itself
// would hold (entries 1..63).
#define SNIFF_BLOCKS (IMAGE_WRAP_MAP_START + IMAGE_WRAP_MAP_BLOCKS)

bool image_wrap_is_bare_volume(const uint8_t *head, size_t len) {
    if (!head || len < 3 * WRAP_BLK)
        return false;
    // A partitioned disk: DDM in block 0 or map entries in block 1 (any
    // "PM", even one the classifier finds implausible, rules a volume out).
    if (RD_BE16(head + DDM_OFF_SIG) == DDM_SIG_ER || RD_BE16(head + WRAP_BLK + APM_OFF_SIG) == APM_SIG_PM)
        return false;
    // An HFS or HFS Plus volume at the bare position.  Not HFSX, which no
    // classic Mac OS the GSDisk driver serves can mount, and not MFS, which
    // the system mounts from floppies only: either is left to read as the
    // raw disk it is.
    volume_kind_t k = volume_sniff(head, len, len).kind;
    return k == VOL_HFS || k == VOL_HFSPLUS;
}

uint64_t image_wrap_volume_blocks(const uint8_t *vol, size_t len) {
    if (!vol || len < 3 * WRAP_BLK)
        return 0;
    return volume_hfs_blocks(vol + MAC_VOLUME_HEADER_OFF);
}

bool image_wrap_find_driverless_hfs(const uint8_t *head, size_t len, uint64_t *start, uint64_t *blocks) {
    if (!head || len < 2 * WRAP_BLK || !image_apm_probe_magic(head + WRAP_BLK))
        return false;
    // A CD's DDM counts in 2048-byte blocks: the drivers it names (and the
    // driver partitions it carries: Apple_Driver43, _CD, _ATAPI) are for a
    // CD-ROM drive.  Attached as a 512-byte hard disk the ROM looks for them
    // at a quarter of their place, and loads garbage or nothing: the disc
    // has no driver as a hard disk, so it is wrapped too (decision 30).
    bool ddm = RD_BE16(head + DDM_OFF_SIG) == DDM_SIG_ER;
    bool disc = ddm && RD_BE16(head + DDM_OFF_BLK_SIZE) == 2048;
    // A DDM that names a driver means the disk has one (or claims to): leave
    // it to the ROM.
    if (ddm && !disc && RD_BE16(head + DDM_OFF_DRVR_COUNT) != 0)
        return false;
    apm_table_t *t = image_apm_parse_buffer(head, len, NULL);
    if (!t)
        return false;
    // A map cut short (by the buffer or a bad entry) could hide a driver.
    bool ok = t->n_partitions == t->map_block_count;
    const apm_partition_t *hfs = NULL;
    for (uint32_t i = 0; ok && i < t->n_partitions; i++) {
        const apm_partition_t *p = &t->partitions[i];
        // A driver means the ROM can boot it already; an A/UX partition is
        // reached by A/UX through the map, which the wrapper would hide.
        if ((p->fs_kind == APM_FS_DRIVER && !disc) || p->fs_kind == APM_FS_UFS)
            ok = false;
        else if (p->fs_kind == APM_FS_HFS) {
            if (hfs)
                ok = false; // exactly one: the guest sees only it
            hfs = p;
        }
    }
    ok = ok && hfs && hfs->start_block >= 2 && hfs->size_blocks >= 3;
    if (ok) {
        *start = hfs->start_block;
        *blocks = hfs->size_blocks;
    }
    image_apm_free(t);
    return ok;
}

int image_wrap_list_hfs(const uint8_t *head, size_t len, uint64_t raw_blocks, image_wrap_part_t *parts, int max) {
    if (!head || len < 2 * WRAP_BLK || !image_apm_probe_magic(head + WRAP_BLK))
        return 0;
    apm_table_t *t = image_apm_parse_buffer(head, len, NULL);
    if (!t)
        return 0;
    int n = t->n_partitions == t->map_block_count ? 0 : -1;
    for (uint32_t i = 0; n >= 0 && i < t->n_partitions; i++) {
        const apm_partition_t *p = &t->partitions[i];
        if (p->fs_kind == APM_FS_UFS)
            n = -1;
        if (p->fs_kind != APM_FS_HFS)
            continue;
        if (n < 0 || p->start_block < 2 || p->size_blocks < 3 || p->start_block + (uint64_t)3 > raw_blocks) {
            n = -1;
            break;
        }
        uint64_t left = raw_blocks - p->start_block;
        if (n < max)
            parts[n] = (image_wrap_part_t){(uint32_t)p->start_block,
                                           (uint32_t)(p->size_blocks < left ? p->size_blocks : left)};
        n++;
    }
    image_apm_free(t);
    return n < 0 ? 0 : n;
}

bool image_wrap_has_driver(image_wrap_read_fn read, void *ctx, uint64_t raw_blocks, uint32_t unit) {
    uint8_t ddm[WRAP_BLK], code[WRAP_BLK];
    if (raw_blocks < 2 || !read(ctx, 0, ddm, sizeof ddm) || RD_BE16(ddm + DDM_OFF_SIG) != DDM_SIG_ER ||
        RD_BE16(ddm + DDM_OFF_BLK_SIZE) != unit)
        return false;
    uint32_t n = RD_BE16(ddm + DDM_OFF_DRVR_COUNT);
    // A descriptor is 8 bytes; the block holds 61 of them.
    for (uint32_t i = 0; i < n && i < 61; i++) {
        const uint8_t *d = ddm + DDM_OFF_DD_BLOCK + 8 * i;
        uint64_t at = (uint64_t)RD_BE32(d) * unit, size = (uint64_t)RD_BE16(d + 4) * unit;
        if (at == 0 || size == 0 || at + size > raw_blocks * WRAP_BLK || !read(ctx, at, code, sizeof code))
            continue;
        for (size_t b = 0; b < sizeof code; b++)
            if (code[b])
                return true;
    }
    return false;
}

bool image_wrap_can_start(image_wrap_read_fn read, void *ctx, uint64_t offset) {
    uint8_t bb[WRAP_BLK], mdb[WRAP_BLK];
    return read(ctx, offset, bb, sizeof bb) && read(ctx, offset + MAC_VOLUME_HEADER_OFF, mdb, sizeof mdb) &&
           RD_BE16(bb + BB_OFF_ID) == BB_SIG_LK && RD_BE16(mdb + MDB_OFF_SIG) == HFS_SIG_BD &&
           RD_BE32(mdb + MDB_OFF_FNDR_INFO) != 0;
}

uint64_t image_wrap_extended_blocks(image_wrap_read_fn read, void *ctx, uint64_t raw_blocks, uint64_t *volume_start) {
    if (volume_start)
        *volume_start = 0;
    if (!read || raw_blocks < 3)
        return raw_blocks;
    size_t head_len = (size_t)(raw_blocks < SNIFF_BLOCKS ? raw_blocks : SNIFF_BLOCKS) * WRAP_BLK;
    uint8_t *head = (uint8_t *)malloc(head_len);
    if (!head)
        return raw_blocks;
    uint64_t need = 0, start = 0, blocks = 0;
    if (read(ctx, 0, head, head_len)) {
        if (image_wrap_is_bare_volume(head, head_len))
            need = image_wrap_volume_blocks(head, head_len);
        else if (image_wrap_find_driverless_hfs(head, head_len, &start, &blocks) && start + 3 <= raw_blocks &&
                 read(ctx, start * WRAP_BLK, head, 3 * WRAP_BLK) && image_wrap_is_bare_volume(head, 3 * WRAP_BLK)) {
            // The partition holds no more than its map entry says.
            uint64_t vol = image_wrap_volume_blocks(head, 3 * WRAP_BLK);
            need = vol ? start + (vol < blocks ? vol : blocks) : 0;
        }
    }
    free(head);
    // A header claiming far more than the file has is no trimmed tail but
    // garbage (or a sparse stub): left at the file's own length.
    if (need <= raw_blocks || need - raw_blocks > IMAGE_WRAP_MAX_EXTEND_BLOCKS ||
        need > 0xFFFFFFFFu - IMAGE_WRAP_PREFIX_BLOCKS)
        return raw_blocks;
    if (volume_start)
        *volume_start = start;
    return need;
}
