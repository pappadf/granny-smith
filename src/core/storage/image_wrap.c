// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_wrap.c
// Volume wrapper — see image_wrap.h and
// docs/internals/core/storage/bare-volume-wrapper.md.

#include "image_wrap.h"

#include "build_id.h"
#include "common.h"
#include "gsdisk_driver.h" // generated: gsdisk_drvr[] (src/core/storage/gsdisk/)
#include "image_internal.h"
#include "log.h"
#include "mac_disk_layout.h"
#include "out.h"

#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(image);

// pmPartStatus bits.
#define PM_VALID     0x01u
#define PM_ALLOCATED 0x02u
#define PM_IN_USE    0x04u
#define PM_BOOTABLE  0x08u
#define PM_READABLE  0x10u
#define PM_WRITABLE  0x20u
#define PM_BOOT_PIC  0x40u

#define BLK 512u

// 512-byte blocks in one of a CD-ROM drive's
#define CD_UNIT 4u

// Head read for the sniff: block 0 and the longest map the prefix itself
// would hold (entries 1..63).
#define SNIFF_BLOCKS (IMAGE_WRAP_MAP_START + IMAGE_WRAP_MAP_BLOCKS)

// Copy a NUL-padded string into a fixed field (never overflows it).
static void put_str(uint8_t *p, size_t cap, const char *s) {
    size_t n = strlen(s);
    memcpy(p, s, n < cap ? n : cap);
}

uint32_t image_wrap_boot_checksum(const uint8_t *code, size_t len) {
    uint16_t sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum = (uint16_t)(sum + code[i]); // add the byte ...
        sum = (uint16_t)((sum << 1) | (sum >> 15)); // ... and rotate left
    }
    return sum ? sum : 0xFFFFu; // the ROM reserves 0 for "no checksum"
}

// Write one partition map entry into `e` (a zeroed 512-byte block).
static void put_entry(uint8_t *e, uint32_t map_entries, uint32_t start, uint32_t blocks, const char *name,
                      const char *type, uint32_t status) {
    WR_BE16(e + APM_OFF_SIG, APM_SIG_PM);
    WR_BE32(e + APM_OFF_MAP_BLKCNT, map_entries);
    WR_BE32(e + APM_OFF_PY_START, start);
    WR_BE32(e + APM_OFF_PART_BLKCNT, blocks);
    put_str(e + APM_OFF_NAME, 32, name);
    put_str(e + APM_OFF_TYPE, 32, type);
    WR_BE32(e + APM_OFF_LG_DATA, 0);
    WR_BE32(e + APM_OFF_DATA_CNT, blocks);
    WR_BE32(e + APM_OFF_STATUS, status);
}

void image_wrap_build_prefix(uint8_t *out, uint64_t volume_blocks, const char *build_id) {
    image_wrap_build_prefix_boot(out, volume_blocks, build_id, NULL);
}

void image_wrap_build_prefix_boot(uint8_t *out, uint64_t volume_blocks, const char *build_id,
                                  const uint8_t *hfs_entry) {
    image_wrap_params_t p = {.kind = IMAGE_WRAP_BARE, .volume_blocks = volume_blocks};
    if (hfs_entry) {
        memcpy(p.hfs_entry, hfs_entry, BLK);
        p.has_entry = true;
    }
    image_wrap_build_prefix_for(out, &p, build_id);
}

// Copy the driver into its partition, with the emulator's build id stamped
// after its marker.
static void put_driver(uint8_t *drv, const uint8_t *code, uint32_t len, const char *build_id) {
    memcpy(drv, code, len);
    static const char marker[] = "GSDisk build ";
    for (uint32_t i = 0; build_id && i + sizeof(marker) - 1 + 24 <= len; i++) {
        if (memcmp(drv + i, marker, sizeof(marker) - 1) == 0) {
            uint8_t *stamp = drv + i + sizeof(marker) - 1;
            memset(stamp, 0, 24);
            put_str(stamp, 23, build_id); // keep a trailing NUL
            break;
        }
    }
}

// The driver partition's entry.  Its name must start "Maci" and its boot
// fields must checksum, or the IIci-and-later SCSI boot code refuses to run
// it.  `unit`: 512-byte blocks per block of the drive the entry is read at.
static void put_driver_entry(uint8_t *e, uint32_t entries, uint32_t unit, const uint8_t *drv, uint32_t len) {
    put_entry(e, entries, IMAGE_WRAP_DRIVER_START / unit, IMAGE_WRAP_DRIVER_BLOCKS / unit, "Macintosh", "Apple_Driver",
              PM_VALID | PM_ALLOCATED | PM_IN_USE | PM_BOOTABLE | PM_READABLE | PM_WRITABLE | PM_BOOT_PIC);
    WR_BE32(e + APM_OFF_LG_BOOT, 0);
    WR_BE32(e + APM_OFF_BOOT_SIZE, len);
    WR_BE32(e + APM_OFF_BOOT_ADDR, 0);
    WR_BE32(e + APM_OFF_BOOT_ENTRY, 0);
    WR_BE32(e + APM_OFF_BOOT_CKSUM, image_wrap_boot_checksum(drv, len));
    put_str(e + APM_OFF_PROCESSOR, 16, "68000");
}

// HFS partition `i` of a wrapped disk, as the map in the prefix lists it.
static void put_hfs_entry(uint8_t *e, uint32_t entries, const image_wrap_params_t *p, uint32_t i) {
    const uint32_t prefix = IMAGE_WRAP_PREFIX_BLOCKS;
    uint32_t start = prefix, blocks;
    if (p->n_parts) {
        start += p->parts[i].start;
        blocks = p->parts[i].blocks;
    } else {
        blocks = p->volume_blocks > 0xFFFFFFFFu - prefix ? 0xFFFFFFFFu - prefix : (uint32_t)p->volume_blocks;
    }
    put_entry(e, entries, start, blocks, "MacOS", "Apple_HFS",
              PM_VALID | PM_ALLOCATED | PM_IN_USE | PM_READABLE | PM_WRITABLE);
    // The volume's own boot fields, when its map had them: Mac OS X keeps
    // the XCOFF BootX of an Old World Mac in the HFS+ startup file and
    // points the partition entry's boot fields at it (block relative to the
    // partition, so the same volume behind the new map keeps them valid).
    if (p->has_entry) {
        WR_BE32(e + APM_OFF_STATUS, RD_BE32(e + APM_OFF_STATUS) | RD_BE32(p->hfs_entry + APM_OFF_STATUS));
        memcpy(e + APM_OFF_LG_BOOT, p->hfs_entry + APM_OFF_LG_BOOT,
               APM_OFF_PROCESSOR + APM_PROCESSOR_LEN - APM_OFF_LG_BOOT);
    }
}

void image_wrap_build_prefix_for(uint8_t *out, const image_wrap_params_t *p, const char *build_id) {
    const uint32_t prefix = IMAGE_WRAP_PREFIX_BLOCKS;
    const uint32_t vol = p->volume_blocks > 0xFFFFFFFFu - prefix ? 0xFFFFFFFFu - prefix : (uint32_t)p->volume_blocks;
    // 512-byte blocks per block of the drive
    const uint32_t unit = p->cd ? CD_UNIT : 1;
    const uint8_t *code = p->cd ? gsdisk_cd_drvr : gsdisk_drvr;
    const uint32_t len = p->cd ? (uint32_t)sizeof(gsdisk_cd_drvr) : (uint32_t)sizeof(gsdisk_drvr);
    memset(out, 0, (size_t)prefix * BLK);
    uint8_t *drv = out + (size_t)IMAGE_WRAP_DRIVER_START * BLK;
    put_driver(drv, code, len, build_id);

    // Block 0: one 68k driver (ddType 1) at the driver partition, counted in the drive's blocks.
    WR_BE16(out + DDM_OFF_SIG, DDM_SIG_ER);
    WR_BE16(out + DDM_OFF_BLK_SIZE, BLK * unit);
    WR_BE32(out + DDM_OFF_BLK_COUNT, (prefix + vol + unit - 1) / unit);
    WR_BE16(out + DDM_OFF_DEV_TYPE, 1);
    WR_BE16(out + DDM_OFF_DEV_ID, 1);
    WR_BE16(out + DDM_OFF_DRVR_COUNT, 1);
    WR_BE32(out + DDM_OFF_DD_BLOCK, IMAGE_WRAP_DRIVER_START / unit);
    WR_BE16(out + DDM_OFF_DD_SIZE, (len + BLK * unit - 1) / (BLK * unit));
    WR_BE16(out + DDM_OFF_DD_TYPE, 1);

    // The map: itself, the driver, the volumes.  A CD carries it twice, as
    // Apple's own discs do: entries every 512 bytes, for a reader that takes
    // the map as it is defined, and every 2048, for the ROM, which reads
    // the drive's block n for entry n.  Only the driver's extent differs
    // between them (HFS extents count 512-byte blocks in both).
    const uint32_t parts = p->n_parts ? p->n_parts : 1, n = 2 + parts;
    for (uint32_t u = 1; u <= unit; u += CD_UNIT - 1) {
        uint8_t *slot[2 + IMAGE_WRAP_MAX_PARTS];
        for (uint32_t i = 0; i < n; i++)
            slot[i] = out + (size_t)(i + 1) * u * BLK;
        uint32_t map = 0, hfs2 = 3;
        // Block 4 holds entry 4 of the one map and entry 1 of the other: the
        // second volume, which reads the same in both.
        if (u > 1 && parts > 1) {
            map = 3;
            hfs2 = 0;
        }
        put_entry(slot[map], n, IMAGE_WRAP_MAP_START, IMAGE_WRAP_MAP_BLOCKS / u, "Apple", "Apple_partition_map",
                  PM_VALID | PM_ALLOCATED | PM_IN_USE | PM_READABLE | PM_WRITABLE);
        put_driver_entry(slot[1], n, u, drv, len);
        put_hfs_entry(slot[2], n, p, 0);
        for (uint32_t i = 1; i < parts; i++) {
            uint8_t *e = slot[i == 1 ? hfs2 : 2 + i];
            memset(e, 0, BLK);
            put_hfs_entry(e, n, p, i);
        }
    }
}

// The map entry of the Apple_HFS partition at `start` in `head` (`len`
// bytes from block 0), or NULL.
static const uint8_t *find_hfs_entry(const uint8_t *head, size_t len, uint64_t start) {
    for (size_t b = IMAGE_WRAP_MAP_START; (b + 1) * BLK <= len && b < SNIFF_BLOCKS; b++) {
        const uint8_t *e = head + b * BLK;
        if (RD_BE16(e + APM_OFF_SIG) != APM_SIG_PM)
            break;
        if (RD_BE32(e + APM_OFF_PY_START) == start && memcmp(e + APM_OFF_TYPE, "Apple_HFS", 10) == 0)
            return e;
    }
    return NULL;
}

// Read `size` bytes at `offset` of the image without counting it as guest
// activity (the sniff is not).
static bool sniff(image_t *image, uint64_t offset, uint8_t *buf, size_t size) {
    uint64_t reads = image->reads;
    size_t got = disk_read_data(image, offset, buf, size);
    image->reads = reads;
    return got == size;
}

int image_wrap_apply(image_t *image, const image_wrap_params_t *p) {
    if (!image || !p || image->wrap_prefix || image->block_size != BLK)
        return -EINVAL;
    if (p->kind < IMAGE_WRAP_BARE || p->kind > IMAGE_WRAP_WHOLE || (p->kind == IMAGE_WRAP_WHOLE) != (p->n_parts > 0))
        return -EINVAL;
    // The parameters must fit the storage they are laid over: a recorded
    // medium's are checked against the image it was built as.
    uint64_t storage_blocks = image->raw_size / BLK;
    if (p->base % BLK || p->volume_blocks < 3 || p->base / BLK > storage_blocks ||
        p->volume_blocks > storage_blocks - p->base / BLK)
        return -EINVAL;
    // The driver could not address a larger volume (IMAGE_WRAP_MAX_VOLUME_BLOCKS)
    if (p->kind != IMAGE_WRAP_WHOLE && p->volume_blocks > IMAGE_WRAP_MAX_VOLUME_BLOCKS)
        return -EINVAL;
    if (p->n_parts > IMAGE_WRAP_MAX_PARTS)
        return -EINVAL;
    for (uint32_t i = 0; i < p->n_parts; i++)
        if (p->parts[i].start > p->volume_blocks || p->parts[i].blocks > p->volume_blocks - p->parts[i].start ||
            p->parts[i].blocks > IMAGE_WRAP_MAX_VOLUME_BLOCKS)
            return -EINVAL;
    uint8_t *prefix = (uint8_t *)malloc((size_t)IMAGE_WRAP_PREFIX_BLOCKS * BLK);
    if (!prefix)
        return -ENOMEM;
    image_wrap_build_prefix_for(prefix, p, build_id_get());
    image->wrap_params = *p;
    image->wrap_prefix = prefix;
    image->wrap_blocks = IMAGE_WRAP_PREFIX_BLOCKS;
    image->wrap_base = p->base;
    image->wrap_storage_size = image->raw_size;
    // A CD is whole 2048-byte blocks; what the volume lacks of the last reads as zeros
    uint64_t blocks = p->cd ? (p->volume_blocks + CD_UNIT - 1) / CD_UNIT * CD_UNIT : p->volume_blocks;
    image->raw_size = (IMAGE_WRAP_PREFIX_BLOCKS + blocks) * BLK;
    return 0;
}

// sniff as an image_wrap_read_fn
static bool sniff_cb(void *ctx, uint64_t offset, uint8_t *buf, size_t size) {
    return sniff((image_t *)ctx, offset, buf, size);
}

// The shape of a disk the ROM finds no driver on, as parameters; kind NONE
// when it is left as it is.
static void wrap_plan(image_t *image, bool cd, const uint8_t *head, size_t head_len, image_wrap_params_t *p) {
    uint64_t total = image->raw_size / BLK;
    if (image_wrap_is_bare_volume(head, head_len)) {
        if (!cd || image_wrap_can_start(sniff_cb, image, 0)) {
            p->kind = IMAGE_WRAP_BARE;
            p->volume_blocks = total;
        }
        return;
    }
    image_wrap_part_t parts[IMAGE_WRAP_MAX_PARTS];
    int n = image_wrap_list_hfs(head, head_len, total, parts, IMAGE_WRAP_MAX_PARTS);
    if (n < 1 || n > (int)IMAGE_WRAP_MAX_PARTS)
        return;
    uint64_t start = 0, blocks = 0;
    if (cd || !image_wrap_find_driverless_hfs(head, head_len, &start, &blocks)) {
        // Not a disk without any driver: one whose driver cannot be loaded.
        // Block 0 is a Driver Descriptor Map, or was one and is empty;
        // anything else in it (a PC's boot record) is another system's disk.
        bool empty = true;
        for (size_t i = 0; i < BLK; i++)
            empty = empty && head[i] == 0;
        if (!empty && RD_BE16(head + DDM_OFF_SIG) != DDM_SIG_ER)
            return;
        if (image_wrap_has_driver(sniff_cb, image, total, cd ? BLK * CD_UNIT : BLK))
            return;
    }
    // Every partition the map calls HFS must hold a volume.
    bool can_start = false;
    for (int i = 0; i < n; i++) {
        uint8_t vol[3 * BLK];
        uint64_t at = (uint64_t)parts[i].start * BLK;
        if (!sniff(image, at, vol, sizeof vol) || !image_wrap_is_bare_volume(vol, sizeof vol))
            return;
        can_start = can_start || image_wrap_can_start(sniff_cb, image, at);
    }
    if (cd && !can_start)
        return;
    if (n > 1) {
        p->kind = IMAGE_WRAP_WHOLE;
        p->volume_blocks = total;
        p->n_parts = (uint8_t)n;
        memcpy(p->parts, parts, (size_t)n * sizeof parts[0]);
        return;
    }
    const uint8_t *e = find_hfs_entry(head, head_len, parts[0].start);
    if (e) {
        memcpy(p->hfs_entry, e, BLK);
        p->has_entry = true;
    }
    p->kind = IMAGE_WRAP_DRIVERLESS;
    p->base = (uint64_t)parts[0].start * BLK;
    p->volume_blocks = parts[0].blocks;
}

// What wrapping the image would present, in `p`: 0, or -ENOMEM.
static int wrap_find(image_t *image, bool cd, image_wrap_params_t *p) {
    *p = (image_wrap_params_t){.kind = IMAGE_WRAP_NONE, .cd = cd};
    if (!image || image->wrap_prefix || image->block_size != BLK || image->raw_size < 3 * BLK)
        return 0;
    uint64_t total_blocks = image->raw_size / BLK;
    size_t head_len = (size_t)(total_blocks < SNIFF_BLOCKS ? total_blocks : SNIFF_BLOCKS) * BLK;
    uint8_t *head = (uint8_t *)malloc(head_len);
    if (!head)
        return -ENOMEM;
    if (sniff(image, 0, head, head_len))
        wrap_plan(image, cd, head, head_len, p);
    free(head);
    return 0;
}

bool image_wrap_needed(image_t *image, bool cd) {
    image_wrap_params_t p;
    return wrap_find(image, cd, &p) == 0 && p.kind != IMAGE_WRAP_NONE;
}

int image_wrap_volume(image_t *image, bool cd) {
    image_wrap_params_t p;
    int rc = wrap_find(image, cd, &p);
    if (rc < 0)
        return rc;
    if (p.kind == IMAGE_WRAP_NONE)
        return IMAGE_WRAP_NONE;
    const char *name = image->filename ? image->filename : "?";
    uint64_t largest = p.n_parts ? 0 : p.volume_blocks;
    for (uint32_t i = 0; i < p.n_parts; i++)
        largest = p.parts[i].blocks > largest ? p.parts[i].blocks : largest;
    // A partitioned disk needs the driver for Mac OS 9 and earlier only: it
    // is presented as it is, and Mac OS X and other systems read its own map.
    if (largest > IMAGE_WRAP_MAX_VOLUME_BLOCKS && p.kind != IMAGE_WRAP_BARE) {
        LOG(1, "not wrapping %s: a volume of %llu blocks, past the driver's 32-bit byte range", name,
            (unsigned long long)largest);
        image_add_notice(image, "The disk has no driver that Mac OS 9 or earlier can load, and none can be supplied "
                                "for a volume over 4 GB: only Mac OS X can use it.");
        return IMAGE_WRAP_NONE;
    }
    if (largest > IMAGE_WRAP_MAX_VOLUME_BLOCKS) {
        out_printf("image: '%s' holds a %llu MB HFS volume; the GSDisk driver addresses volumes under 4 GB only, "
                   "so it cannot be attached as a bare volume\n",
                   name, (unsigned long long)(largest >> 11));
        LOG(1, "not wrapping %s: %llu blocks, past the driver's 32-bit byte range", name, (unsigned long long)largest);
        return -EINVAL;
    }
    if (image_wrap_apply(image, &p) != 0)
        return -EINVAL;
    LOG(2, "wrapped %s for a %s: %u-block partition map + GSDisk driver in front of %llu blocks at block %llu (%s)",
        name, cd ? "CD-ROM drive" : "hard disk", IMAGE_WRAP_PREFIX_BLOCKS, (unsigned long long)p.volume_blocks,
        (unsigned long long)(p.base / BLK),
        p.kind == IMAGE_WRAP_BARE    ? "a bare volume"
        : p.kind == IMAGE_WRAP_WHOLE ? "a disk without a driver"
                                     : "the HFS partition of a disk without a driver");
    return p.kind;
}
