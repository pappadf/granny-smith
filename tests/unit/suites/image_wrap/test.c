// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The volume wrapper's layout and sniffs.  See Makefile.

#include "common.h"
#include "image_apm.h"
#include "image_internal.h"
#include "image_wrap.h"
#include "test_assert.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --- stubs for what image_wrap.c reaches outside the layout code -------------

const char *build_id_get(void) {
    return "test-build";
}

// image_wrap_volume's sniff reads through here: the bytes of g_disk (zeros
// past its end, or when there is none).
static const uint8_t *g_disk;
static size_t g_disk_len;
size_t disk_read_data(image_t *disk, uint64_t offset, uint8_t *buf, size_t size) {
    (void)disk;
    memset(buf, 0, size);
    if (g_disk && offset < g_disk_len)
        memcpy(buf, g_disk + offset, size < g_disk_len - offset ? size : g_disk_len - offset);
    return size;
}

// --- helpers ---------------------------------------------------------------------

#define BLK 512u

// A buffer holding the prefix followed by the first blocks of a volume, so
// the APM parser sees a whole-disk head.
static uint8_t *build(uint64_t vol_blocks) {
    size_t n = (size_t)IMAGE_WRAP_PREFIX_BLOCKS * BLK;
    uint8_t *buf = (uint8_t *)calloc(1, n + 4 * BLK);
    ASSERT_TRUE(buf != NULL);
    image_wrap_build_prefix(buf, vol_blocks, "test-build");
    return buf;
}

// A three-block head of a bare HFS volume (boot blocks, then the MDB at 1024).
static void bare_head(uint8_t *head) {
    memset(head, 0, 3 * BLK);
    head[0] = 'L';
    head[1] = 'K';
    head[2 * BLK] = 'B';
    head[2 * BLK + 1] = 'D';
}

// Write map entry `i` (1-based) of an `n`-entry map into `head`.
static void map_entry(uint8_t *head, uint32_t i, uint32_t n, uint32_t start, uint32_t blocks, const char *type) {
    uint8_t *e = head + (size_t)i * BLK;
    memset(e, 0, BLK);
    e[0] = 'P';
    e[1] = 'M';
    WR_BE32(e + 4, n);
    WR_BE32(e + 8, start);
    WR_BE32(e + 12, blocks);
    memcpy(e + 48, type, strlen(type));
}

// The head of a Disk Copy / SheepShaver disk: a DDM naming no drivers and a
// three-entry map — the map itself, Apple_HFS at 64, an Apple_Free tail.
// `head` holds DL_HEAD_BLOCKS blocks.
#define DL_HEAD_BLOCKS 64u
static void driverless_head(uint8_t *head) {
    memset(head, 0, DL_HEAD_BLOCKS * BLK);
    head[0] = 'E';
    head[1] = 'R';
    head[2] = 0x02; // sbBlkSize 512
    WR_BE32(head + 4, 245760);
    map_entry(head, 1, 3, 1, 63, "Apple_partition_map");
    map_entry(head, 2, 3, 64, 245680, "Apple_HFS");
    map_entry(head, 3, 3, 245744, 16, "Apple_Free");
}

// --- tests -----------------------------------------------------------------------

// Block 0 is a Driver Descriptor Map naming one 68k driver at the driver
// partition, sized to cover the whole disk.
TEST(test_ddm_names_one_68k_driver) {
    const uint64_t vol = 51200; // a 25 MB volume
    uint8_t *buf = build(vol);
    ASSERT_EQ_INT(RD_BE16(buf + 0), 0x4552); // 'ER'
    ASSERT_EQ_INT(RD_BE16(buf + 2), 512);
    ASSERT_EQ_INT(RD_BE32(buf + 4), (uint32_t)(IMAGE_WRAP_PREFIX_BLOCKS + vol));
    ASSERT_EQ_INT(RD_BE16(buf + 16), 1); // sbDrvrCount
    ASSERT_EQ_INT(RD_BE32(buf + 18), IMAGE_WRAP_DRIVER_START); // ddBlock
    ASSERT_TRUE(RD_BE16(buf + 22) >= 1 && RD_BE16(buf + 22) <= IMAGE_WRAP_DRIVER_BLOCKS); // ddSize
    ASSERT_EQ_INT(RD_BE16(buf + 24), 1); // ddType: Mac OS 68k
    free(buf);
}

// The in-tree parser reads exactly three partitions: the map, the driver and
// the volume, with the volume starting right after the prefix.
TEST(test_partition_map_parses_to_three_entries) {
    const uint64_t vol = 20480;
    uint8_t *buf = build(vol);
    const char *err = NULL;
    apm_table_t *t = image_apm_parse_buffer(buf, (size_t)(IMAGE_WRAP_PREFIX_BLOCKS + 4) * BLK, &err);
    ASSERT_TRUE(t != NULL);
    ASSERT_EQ_INT(t->n_partitions, 3);
    ASSERT_EQ_INT(t->partitions[0].fs_kind, APM_FS_PARTITION_MAP);
    ASSERT_EQ_INT(t->partitions[0].start_block, IMAGE_WRAP_MAP_START);
    ASSERT_EQ_INT(t->partitions[0].size_blocks, IMAGE_WRAP_MAP_BLOCKS);
    ASSERT_EQ_INT(t->partitions[1].fs_kind, APM_FS_DRIVER);
    ASSERT_TRUE(strcmp(t->partitions[1].type, "Apple_Driver") == 0);
    ASSERT_EQ_INT(t->partitions[1].start_block, IMAGE_WRAP_DRIVER_START);
    ASSERT_EQ_INT(t->partitions[2].fs_kind, APM_FS_HFS);
    ASSERT_EQ_INT(t->partitions[2].start_block, IMAGE_WRAP_PREFIX_BLOCKS);
    ASSERT_EQ_INT(t->partitions[2].size_blocks, vol);
    image_apm_free(t);
    free(buf);
}

// What the IIci-and-later SCSI boot code checks before running the driver:
// the entry is named "Maci…", starts at ddBlock, and pmBootCksum matches the
// checksum of pmBootSize bytes of the loaded driver.
TEST(test_driver_partition_passes_the_rom_checks) {
    uint8_t *buf = build(20480);
    const uint8_t *e = buf + 2 * BLK; // second map entry
    ASSERT_TRUE(memcmp(e + 16, "Maci", 4) == 0);
    ASSERT_EQ_INT(RD_BE32(e + 8), RD_BE32(buf + 18));
    uint32_t size = RD_BE32(e + 96);
    ASSERT_TRUE(size > 0 && size <= (uint32_t)RD_BE16(buf + 22) * BLK);
    const uint8_t *drv = buf + (size_t)IMAGE_WRAP_DRIVER_START * BLK;
    ASSERT_EQ_INT(RD_BE32(e + 116), image_wrap_boot_checksum(drv, size));
    ASSERT_TRUE(memcmp(e + 120, "68000", 5) == 0);
    // The ROM JSRs to the first byte: a BRA over the DRVR header.
    ASSERT_EQ_INT(drv[0], 0x60);
    free(buf);
}

// The build id lands after the driver's stamp marker, and changes the
// checksum with it (the checksum is computed after stamping).
TEST(test_build_id_is_stamped_into_the_driver) {
    uint8_t *buf = build(20480);
    const uint8_t *drv = buf + (size_t)IMAGE_WRAP_DRIVER_START * BLK;
    size_t size = RD_BE32(buf + 2 * BLK + 96);
    const uint8_t *hit = NULL;
    for (size_t i = 0; i + 13 < size && !hit; i++)
        if (memcmp(drv + i, "GSDisk build ", 13) == 0)
            hit = drv + i + 13;
    ASSERT_TRUE(hit != NULL);
    ASSERT_TRUE(strcmp((const char *)hit, "test-build") == 0);
    uint8_t *other = (uint8_t *)calloc(1, (size_t)IMAGE_WRAP_PREFIX_BLOCKS * BLK);
    ASSERT_TRUE(other != NULL);
    image_wrap_build_prefix(other, 20480, "another-build");
    ASSERT_TRUE(RD_BE32(other + 2 * BLK + 116) != RD_BE32(buf + 2 * BLK + 116));
    free(other);
    free(buf);
}

// The checksum: add each byte into a 16-bit sum, rotate left one; a zero
// result is reported as 0xFFFF.
TEST(test_boot_checksum_matches_the_rom_algorithm) {
    ASSERT_EQ_INT(image_wrap_boot_checksum(NULL, 0), 0xFFFF);
    const uint8_t one[] = {0x01};
    ASSERT_EQ_INT(image_wrap_boot_checksum(one, 1), 0x0002);
    const uint8_t two[] = {0x80, 0x00};
    // 0x80 -> rol -> 0x0100; +0 -> rol -> 0x0200
    ASSERT_EQ_INT(image_wrap_boot_checksum(two, 2), 0x0200);
    const uint8_t wrap[] = {0xFF, 0xFF};
    // 0xFF -> 0x01FE; +0xFF = 0x02FD -> 0x05FA
    ASSERT_EQ_INT(image_wrap_boot_checksum(wrap, 2), 0x05FA);
}

// Only a bare HFS/HFS+ volume is wrapped: not a partitioned disk, not a
// headerless blank, not something too short to hold an MDB.
TEST(test_bare_volume_sniff) {
    uint8_t head[3 * BLK];
    bare_head(head);
    ASSERT_TRUE(image_wrap_is_bare_volume(head, sizeof(head)));
    head[2 * BLK] = 'H';
    head[2 * BLK + 1] = '+';
    ASSERT_TRUE(image_wrap_is_bare_volume(head, sizeof(head))); // HFS+
    ASSERT_TRUE(!image_wrap_is_bare_volume(head, 2 * BLK)); // too short
    head[2 * BLK + 1] = 'X';
    ASSERT_TRUE(!image_wrap_is_bare_volume(head, sizeof(head))); // HFSX: no classic Mac OS mounts it
    head[2 * BLK] = 0xD2;
    head[2 * BLK + 1] = 0xD7;
    ASSERT_TRUE(!image_wrap_is_bare_volume(head, sizeof(head))); // MFS: a floppy-only volume

    bare_head(head);
    head[0] = 'E';
    head[1] = 'R';
    ASSERT_TRUE(!image_wrap_is_bare_volume(head, sizeof(head))); // has a DDM

    bare_head(head);
    head[BLK] = 'P';
    head[BLK + 1] = 'M';
    ASSERT_TRUE(!image_wrap_is_bare_volume(head, sizeof(head))); // has a map

    memset(head, 0, sizeof(head));
    ASSERT_TRUE(!image_wrap_is_bare_volume(head, sizeof(head))); // blank

    // A wrapped prefix is itself partitioned: never wrapped twice.
    uint8_t *buf = build(20480);
    ASSERT_TRUE(!image_wrap_is_bare_volume(buf, 3 * BLK));
    free(buf);
}

// A partition map with no driver and one Apple_HFS partition is found, and
// the partition's extent is reported; with no DDM at all as well.
TEST(test_driverless_disk_is_found) {
    uint8_t head[DL_HEAD_BLOCKS * BLK];
    uint64_t start = 0, blocks = 0;
    driverless_head(head);
    ASSERT_TRUE(image_wrap_find_driverless_hfs(head, sizeof(head), &start, &blocks));
    ASSERT_EQ_INT(start, 64);
    ASSERT_EQ_INT(blocks, 245680);
    ASSERT_TRUE(!image_wrap_is_bare_volume(head, sizeof(head))); // the other shape

    memset(head, 0, BLK); // no DDM, the map alone
    start = blocks = 0;
    ASSERT_TRUE(image_wrap_find_driverless_hfs(head, sizeof(head), &start, &blocks));
    ASSERT_EQ_INT(start, 64);
}

// A CD's map (its DDM in 2048-byte blocks) names drivers, and carries
// driver partitions, for a CD-ROM drive: attached as a 512-byte hard disk it
// has no driver the ROM can load, so its HFS partition is found (decision
// 30).  A hard disk's (512-byte) DDM naming a driver is still left alone.
TEST(test_cd_map_is_driverless) {
    uint8_t head[DL_HEAD_BLOCKS * BLK];
    uint64_t start = 0, blocks = 0;
    driverless_head(head);
    head[2] = 0x08; // sbBlkSize 2048
    head[3] = 0x00;
    head[17] = 1; // names a driver, in 2048-byte blocks
    map_entry(head, 3, 3, 245744, 16, "Apple_Driver43");
    ASSERT_TRUE(image_wrap_find_driverless_hfs(head, sizeof(head), &start, &blocks));
    ASSERT_EQ_INT(start, 64);
    head[2] = 0x02; // the same at 512 bytes: a hard disk with a driver
    ASSERT_TRUE(!image_wrap_find_driverless_hfs(head, sizeof(head), &start, &blocks));
}

// Anything that has a driver, more or less than one HFS partition, an A/UX
// partition, or a map the buffer cannot hold whole is left alone.
TEST(test_driverless_sniff_rejects) {
    uint8_t head[DL_HEAD_BLOCKS * BLK];
    uint64_t start = 0, blocks = 0;

    driverless_head(head);
    head[17] = 1; // the DDM names a driver
    ASSERT_TRUE(!image_wrap_find_driverless_hfs(head, sizeof(head), &start, &blocks));

    driverless_head(head);
    map_entry(head, 3, 3, 245744, 16, "Apple_Driver43"); // a driver partition
    ASSERT_TRUE(!image_wrap_find_driverless_hfs(head, sizeof(head), &start, &blocks));

    driverless_head(head);
    map_entry(head, 3, 3, 245744, 16, "Apple_HFS"); // two HFS partitions
    ASSERT_TRUE(!image_wrap_find_driverless_hfs(head, sizeof(head), &start, &blocks));

    driverless_head(head);
    map_entry(head, 2, 3, 64, 245680, "Apple_Free"); // no HFS partition
    ASSERT_TRUE(!image_wrap_find_driverless_hfs(head, sizeof(head), &start, &blocks));

    driverless_head(head);
    map_entry(head, 3, 3, 245744, 16, "Apple_UNIX_SVR2"); // A/UX reads the map
    ASSERT_TRUE(!image_wrap_find_driverless_hfs(head, sizeof(head), &start, &blocks));

    driverless_head(head);
    ASSERT_TRUE(!image_wrap_find_driverless_hfs(head, 3 * BLK, &start, &blocks)); // map cut short

    uint8_t bare[3 * BLK];
    bare_head(bare);
    ASSERT_TRUE(!image_wrap_find_driverless_hfs(bare, sizeof(bare), &start, &blocks)); // no map

    // The wrapper's own prefix has a driver: never wrapped twice.
    uint8_t *buf = build(20480);
    ASSERT_TRUE(!image_wrap_find_driverless_hfs(buf, (size_t)DL_HEAD_BLOCKS * BLK, &start, &blocks));
    free(buf);
}

// Set an HFS MDB's size fields: drNmAlBlks, drAlBlkSiz, drAlBlSt.
static void set_mdb(uint8_t *head, uint32_t nm, uint32_t size, uint32_t first) {
    uint8_t *m = head + 2 * BLK;
    m[18] = (uint8_t)(nm >> 8);
    m[19] = (uint8_t)nm;
    WR_BE32(m + 20, size);
    m[28] = (uint8_t)(first >> 8);
    m[29] = (uint8_t)first;
}

// An in-memory image file for image_wrap_extended_blocks.
typedef struct {
    const uint8_t *data;
    uint64_t len;
} mem_file_t;

static bool mem_read(void *ctx, uint64_t offset, uint8_t *buf, size_t size) {
    const mem_file_t *f = (const mem_file_t *)ctx;
    if (offset > f->len || size > f->len - offset)
        return false;
    memcpy(buf, f->data + offset, size);
    return true;
}

// A volume's claimed length: HFS counts its allocation blocks plus the
// alternate MDB and the reserved block; HFS+ its totalBlocks.
TEST(test_volume_blocks) {
    uint8_t head[3 * BLK];
    bare_head(head);
    set_mdb(head, 50314, 1024, 16); // the trimmed archive.org Mac OS 8.1 volume
    ASSERT_EQ_INT(image_wrap_volume_blocks(head, sizeof(head)), 100646);
    set_mdb(head, 50314, 1000, 16); // not a whole number of sectors
    ASSERT_EQ_INT(image_wrap_volume_blocks(head, sizeof(head)), 0);
    set_mdb(head, 50314, 0, 16);
    ASSERT_EQ_INT(image_wrap_volume_blocks(head, sizeof(head)), 0);

    memset(head + 2 * BLK, 0, BLK);
    head[2 * BLK] = 'H';
    head[2 * BLK + 1] = '+';
    WR_BE32(head + 2 * BLK + 40, 4096);
    WR_BE32(head + 2 * BLK + 44, 1000);
    ASSERT_EQ_INT(image_wrap_volume_blocks(head, sizeof(head)), 8000);

    memset(head, 0, sizeof(head));
    ASSERT_EQ_INT(image_wrap_volume_blocks(head, sizeof(head)), 0); // no volume
    ASSERT_EQ_INT(image_wrap_volume_blocks(head, 2 * BLK), 0); // too short
}

// A bare volume trimmed short of its MDB's claim is opened at the claim; a
// whole one, an oversized claim, or a non-volume keeps the file's length.
TEST(test_extended_blocks_bare) {
    const uint64_t file_blocks = 1000;
    uint8_t *img = (uint8_t *)calloc(file_blocks, BLK);
    ASSERT_TRUE(img != NULL);
    mem_file_t f = {img, file_blocks * BLK};
    bare_head(img);
    set_mdb(img, 600, 1024, 16); // 16 + 1200 + 2 = 1218 blocks
    ASSERT_EQ_INT(image_wrap_extended_blocks(mem_read, &f, file_blocks, NULL), 1218);

    set_mdb(img, 480, 1024, 16); // 978 blocks: fits, file has slack
    ASSERT_EQ_INT(image_wrap_extended_blocks(mem_read, &f, file_blocks, NULL), file_blocks);

    set_mdb(img, 65535, 64 * 1024, 16); // ~4 GiB claimed of a 500 KB file
    ASSERT_EQ_INT(image_wrap_extended_blocks(mem_read, &f, file_blocks, NULL), file_blocks);

    memset(img, 0, 3 * BLK); // not a volume
    ASSERT_EQ_INT(image_wrap_extended_blocks(mem_read, &f, file_blocks, NULL), file_blocks);
    ASSERT_EQ_INT(image_wrap_extended_blocks(mem_read, &f, 2, NULL), 2); // too short to sniff
    free(img);
}

// A driverless disk's HFS partition is extended to its volume's claim, but
// never past its map entry.
TEST(test_extended_blocks_driverless) {
    const uint64_t file_blocks = 2000;
    uint8_t *img = (uint8_t *)calloc(file_blocks, BLK);
    ASSERT_TRUE(img != NULL);
    mem_file_t f = {img, file_blocks * BLK};
    img[0] = 'E';
    img[1] = 'R';
    map_entry(img, 1, 2, 1, 63, "Apple_partition_map");
    map_entry(img, 2, 2, 64, 3000, "Apple_HFS");
    uint8_t *vol = img + 64 * BLK;
    bare_head(vol);
    set_mdb(vol, 1100, 1024, 16); // 2218 blocks from 64: 2282
    uint64_t start = 0;
    ASSERT_EQ_INT(image_wrap_extended_blocks(mem_read, &f, file_blocks, &start), 2282);
    ASSERT_EQ_INT(start, 64);

    map_entry(img, 2, 2, 64, 2100, "Apple_HFS"); // the map is shorter still
    ASSERT_EQ_INT(image_wrap_extended_blocks(mem_read, &f, file_blocks, NULL), 2164);
    free(img);
}

// --- Old World boot fields -------------------------------------------------------

// Mac OS X's boot fields on its Apple_HFS map entry `e` (the 10.1 installer's,
// as measured on an installed disk): the XCOFF BootX in the HFS+ startup file.
static void put_boot_fields(uint8_t *e) {
    WR_BE32(e + 88, 0x4000003B); // pmPartStatus: valid, allocated, bootable, r/w
    WR_BE32(e + 92, 0x20E0); // pmLgBootStart, partition-relative
    WR_BE32(e + 96, 0xB4000); // pmBootSize
    WR_BE32(e + 100, 0x01C00000); // pmBootAddr
    WR_BE32(e + 108, 0x01C00510); // pmBootEntry
    memcpy(e + 120, "powerpc", 7); // pmProcessor
}

static void check_boot_fields(const uint8_t *e) {
    ASSERT_EQ_INT(0x20E0, (int)RD_BE32(e + 92));
    ASSERT_EQ_INT(0xB4000, (int)RD_BE32(e + 96));
    ASSERT_EQ_INT(0x01C00000, (int)RD_BE32(e + 100));
    ASSERT_EQ_INT(0x01C00510, (int)RD_BE32(e + 108));
    ASSERT_EQ_INT(0, memcmp(e + 120, "powerpc", 8));
    ASSERT_TRUE((RD_BE32(e + 88) & 0x08) != 0); // bootable
    ASSERT_TRUE((RD_BE32(e + 88) & 0x40000000u) != 0); // the volume's own bits kept
    ASSERT_TRUE((RD_BE32(e + 88) & 0x04) != 0); // and in use, as the wrapper marks it
}

// The volume's own boot fields ride into the synthesised Apple_HFS entry,
// which otherwise keeps the wrapper's placement.
TEST(test_boot_fields_are_carried) {
    uint8_t entry[BLK] = {0};
    entry[0] = 'P';
    entry[1] = 'M';
    put_boot_fields(entry);
    uint8_t *buf = (uint8_t *)calloc(1, (size_t)IMAGE_WRAP_PREFIX_BLOCKS * BLK);
    image_wrap_build_prefix_boot(buf, 20480, "test-build", entry);
    const uint8_t *hfs = buf + 3 * BLK;
    ASSERT_EQ_INT(0, memcmp(hfs + 48, "Apple_HFS", 10));
    ASSERT_EQ_INT((int)IMAGE_WRAP_PREFIX_BLOCKS, (int)RD_BE32(hfs + 8));
    ASSERT_EQ_INT(20480, (int)RD_BE32(hfs + 12));
    check_boot_fields(hfs);
    // Without an entry there is nothing to boot from the partition.
    image_wrap_build_prefix(buf, 20480, "test-build");
    ASSERT_EQ_INT(0, (int)RD_BE32(hfs + 92));
    ASSERT_EQ_INT(0, (int)RD_BE32(hfs + 96));
    ASSERT_TRUE((RD_BE32(hfs + 88) & 0x08) == 0);
    free(buf);
}

// Wrapping a driverless disk whose Apple_HFS entry has boot fields keeps them.
TEST(test_wrap_volume_keeps_boot_fields) {
    size_t blocks = 200;
    uint8_t *disk = (uint8_t *)calloc(1, blocks * BLK);
    driverless_head(disk);
    put_boot_fields(disk + 2 * BLK); // entry 2: the Apple_HFS at 64
    bare_head(disk + 64 * BLK);
    g_disk = disk;
    g_disk_len = blocks * BLK;
    image_t img;
    memset(&img, 0, sizeof img);
    img.block_size = BLK;
    img.raw_size = blocks * BLK;
    ASSERT_EQ_INT(IMAGE_WRAP_DRIVERLESS, image_wrap_volume(&img, false));
    ASSERT_TRUE(img.wrap_prefix != NULL);
    check_boot_fields(img.wrap_prefix + 3 * BLK);
    free(img.wrap_prefix);
    g_disk = NULL;
    free(disk);
}

// A volume of 4 GiB or more is not wrapped: the driver bounds requests by
// the partition's byte size in 32 bits, which would wrap.
TEST(test_wrap_refuses_4gib_volumes) {
    image_t img;
    memset(&img, 0, sizeof img);
    img.block_size = BLK;
    img.raw_size = (uint64_t)0x900000 * BLK;
    image_wrap_params_t p = {.kind = IMAGE_WRAP_BARE, .base = 0, .volume_blocks = 0x800000};
    ASSERT_EQ_INT(-EINVAL, image_wrap_apply(&img, &p));
    ASSERT_TRUE(img.wrap_prefix == NULL);
    p.volume_blocks = IMAGE_WRAP_MAX_VOLUME_BLOCKS;
    ASSERT_EQ_INT(0, image_wrap_apply(&img, &p));
    free(img.wrap_prefix);
}

// A disk of `blocks` blocks with startable volumes at `at` (n of them), a
// driver partition at 64 and a DDM counting in `unit` bytes that names it.
static uint8_t *disk_with_driver(uint32_t blocks, const uint32_t *at, uint32_t n, uint32_t unit) {
    uint8_t *d = (uint8_t *)calloc(blocks, BLK);
    WR_BE16(d, DDM_SIG_ER);
    WR_BE16(d + DDM_OFF_BLK_SIZE, unit);
    WR_BE16(d + DDM_OFF_DRVR_COUNT, 1);
    WR_BE32(d + DDM_OFF_DD_BLOCK, 64 * BLK / unit);
    WR_BE16(d + DDM_OFF_DD_SIZE, 1);
    WR_BE16(d + DDM_OFF_DD_TYPE, 1);
    map_entry(d, 1, 2 + n, 1, 63, "Apple_partition_map");
    map_entry(d, 2, 2 + n, 64, 32, "Apple_Driver43");
    d[64 * BLK] = 0x60;
    for (uint32_t i = 0; i < n; i++) {
        map_entry(d, 3 + i, 2 + n, at[i], 50, "Apple_HFS");
        bare_head(d + at[i] * BLK);
        WR_BE32(d + at[i] * BLK + 1024 + MDB_OFF_FNDR_INFO, 16); // a System Folder
    }
    return d;
}

// What wrapping `d` for a kind of drive answers; the wrapped image in *img.
static int wrap_disk(const uint8_t *d, uint32_t blocks, bool cd, image_t *img) {
    g_disk = d;
    g_disk_len = blocks * BLK;
    memset(img, 0, sizeof *img);
    img->block_size = BLK;
    img->raw_size = blocks * BLK;
    bool needed = image_wrap_needed(img, cd);
    int rc = image_wrap_volume(img, cd);
    ASSERT_TRUE(needed == (rc != IMAGE_WRAP_NONE));
    return rc;
}

// The image layer's notice, as image.c keeps it
void image_add_notice(image_t *image, const char *text) {
    free(image->notice);
    image->notice = strdup(text);
}

// A partitioned disk without a driver whose volume is past the driver's reach
// (a Mac OS X disk) is left as it is, with a notice.
TEST(test_large_partitioned_disk_is_left_alone) {
    const uint32_t vol = 0x1400000; // 10 GiB, and its map entry says so
    uint8_t *d = (uint8_t *)calloc(200, BLK);
    WR_BE16(d, DDM_SIG_ER);
    map_entry(d, 1, 2, 1, 63, "Apple_partition_map");
    map_entry(d, 2, 2, 100, vol, "Apple_HFS");
    bare_head(d + 100 * BLK);
    g_disk = d;
    g_disk_len = 200 * BLK;
    image_t img;
    memset(&img, 0, sizeof img);
    img.block_size = BLK;
    img.raw_size = (uint64_t)(100 + vol) * BLK;
    ASSERT_EQ_INT(IMAGE_WRAP_NONE, image_wrap_volume(&img, false));
    ASSERT_TRUE(img.wrap_prefix == NULL);
    ASSERT_TRUE(img.raw_size == (uint64_t)(100 + vol) * BLK);
    ASSERT_TRUE(img.notice != NULL);
    free(img.notice);
    g_disk = NULL;
    free(d);
}

// A driver counts when the ROM can load it: named by a DDM in the drive's
// own blocks, inside the disk, and not empty.
TEST(test_unloadable_drivers) {
    const uint32_t at = 100, blocks = 200;
    image_t img;
    uint8_t *d = disk_with_driver(blocks, &at, 1, 512);
    ASSERT_EQ_INT(IMAGE_WRAP_NONE, wrap_disk(d, blocks, false, &img)); // sound
    // ... for a hard disk; a CD-ROM drive counts in other blocks.
    ASSERT_EQ_INT(IMAGE_WRAP_DRIVERLESS, wrap_disk(d, blocks, true, &img));
    ASSERT_EQ_INT(img.wrap_base, at * BLK);
    free(img.wrap_prefix);
    d[64 * BLK] = 0; // no code
    ASSERT_EQ_INT(IMAGE_WRAP_DRIVERLESS, wrap_disk(d, blocks, false, &img));
    free(img.wrap_prefix);
    d[64 * BLK] = 0x60;
    WR_BE32(d + DDM_OFF_DD_BLOCK, 5000); // outside the disk
    ASSERT_EQ_INT(IMAGE_WRAP_DRIVERLESS, wrap_disk(d, blocks, false, &img));
    free(img.wrap_prefix);
    memset(d, 0, BLK); // no DDM
    ASSERT_EQ_INT(IMAGE_WRAP_DRIVERLESS, wrap_disk(d, blocks, false, &img));
    free(img.wrap_prefix);
    d[510] = 0x55; // a PC's boot record instead: another system's disk
    d[511] = 0xAA;
    ASSERT_EQ_INT(IMAGE_WRAP_NONE, wrap_disk(d, blocks, false, &img));
    free(d);
    d = disk_with_driver(blocks, &at, 1, 2048);
    ASSERT_EQ_INT(IMAGE_WRAP_NONE, wrap_disk(d, blocks, true, &img)); // a sound CD
    g_disk = NULL;
    free(d);
}

// A CD is wrapped only when it can start a Macintosh.
TEST(test_data_cds_are_left_alone) {
    image_t img;
    uint8_t *d = (uint8_t *)calloc(20, BLK);
    bare_head(d);
    ASSERT_EQ_INT(IMAGE_WRAP_NONE, wrap_disk(d, 20, true, &img)); // names no System Folder
    ASSERT_EQ_INT(IMAGE_WRAP_BARE, wrap_disk(d, 20, false, &img)); // as a hard disk it needs a driver to mount
    free(img.wrap_prefix);
    WR_BE32(d + 1024 + MDB_OFF_FNDR_INFO, 16);
    ASSERT_EQ_INT(IMAGE_WRAP_BARE, wrap_disk(d, 19, true, &img));
    ASSERT_EQ_INT(img.raw_size, (IMAGE_WRAP_PREFIX_BLOCKS + 20) * BLK); // whole 2048-byte blocks
    free(img.wrap_prefix);
    d[0] = 0; // no boot blocks
    ASSERT_EQ_INT(IMAGE_WRAP_NONE, wrap_disk(d, 20, true, &img));
    g_disk = NULL;
    free(d);
}

// The CD's prefix, read as the ROM reads it: entry n of the map at the
// drive's block n, the driver where the DDM and its entry agree, its
// checksum good; and as a reader of 512-byte entries does.
TEST(test_cd_prefix) {
    const uint32_t at[] = {101, 151}, blocks = 204;
    for (uint32_t n = 1; n <= 2; n++) {
        uint8_t *d = disk_with_driver(blocks, at, n, 512);
        image_t img;
        ASSERT_EQ_INT(n == 1 ? IMAGE_WRAP_DRIVERLESS : IMAGE_WRAP_WHOLE, wrap_disk(d, blocks, true, &img));
        const uint8_t *p = img.wrap_prefix;
        ASSERT_EQ_INT(RD_BE16(p + DDM_OFF_BLK_SIZE), 2048);
        ASSERT_EQ_INT(RD_BE32(p + DDM_OFF_BLK_COUNT) * 2048u, img.raw_size);
        uint32_t drv = RD_BE32(p + DDM_OFF_DD_BLOCK), drivers = 0, volumes = 0;
        ASSERT_EQ_INT(drv * 2048, IMAGE_WRAP_DRIVER_START * BLK);
        for (uint32_t i = 1; i <= 2 + n; i++) {
            const uint8_t *e = p + i * 2048;
            ASSERT_EQ_INT(RD_BE16(e), APM_SIG_PM);
            ASSERT_EQ_INT(RD_BE32(e + APM_OFF_MAP_BLKCNT), 2 + n);
            if (memcmp(e + APM_OFF_TYPE, "Apple_Driver", 13) == 0) {
                drivers++;
                ASSERT_EQ_INT(RD_BE32(e + APM_OFF_PY_START), drv);
                uint32_t len = RD_BE32(e + APM_OFF_BOOT_SIZE);
                ASSERT_TRUE(len <= RD_BE16(p + DDM_OFF_DD_SIZE) * 2048u);
                ASSERT_EQ_INT(RD_BE32(e + APM_OFF_BOOT_CKSUM), image_wrap_boot_checksum(p + drv * 2048, len));
            }
            volumes += memcmp(e + APM_OFF_TYPE, "Apple_HFS", 10) == 0;
        }
        ASSERT_EQ_INT(drivers, 1);
        ASSERT_EQ_INT(volumes, n);
        apm_table_t *t = image_apm_parse_buffer(p, IMAGE_WRAP_PREFIX_BLOCKS * BLK, NULL);
        ASSERT_TRUE(t != NULL);
        ASSERT_EQ_INT(t->n_partitions, 2 + n);
        ASSERT_EQ_INT(t->partitions[1].start_block, IMAGE_WRAP_DRIVER_START);
        for (uint32_t i = 0; i < n; i++)
            ASSERT_EQ_INT(t->partitions[2 + i].start_block, IMAGE_WRAP_PREFIX_BLOCKS + (n == 1 ? 0 : at[i]));
        image_apm_free(t);
        // The parameters alone make the same prefix again (a restore).
        image_t again;
        memset(&again, 0, sizeof again);
        again.block_size = BLK;
        again.raw_size = blocks * BLK;
        ASSERT_EQ_INT(0, image_wrap_apply(&again, &img.wrap_params));
        ASSERT_EQ_INT(0, memcmp(again.wrap_prefix, p, IMAGE_WRAP_PREFIX_BLOCKS * BLK));
        ASSERT_EQ_INT(again.raw_size, img.raw_size);
        free(again.wrap_prefix);
        free(img.wrap_prefix);
        free(d);
    }
    g_disk = NULL;
}

int main(void) {
    RUN(test_ddm_names_one_68k_driver);
    RUN(test_partition_map_parses_to_three_entries);
    RUN(test_driver_partition_passes_the_rom_checks);
    RUN(test_build_id_is_stamped_into_the_driver);
    RUN(test_boot_checksum_matches_the_rom_algorithm);
    RUN(test_bare_volume_sniff);
    RUN(test_driverless_disk_is_found);
    RUN(test_driverless_sniff_rejects);
    RUN(test_cd_map_is_driverless);
    RUN(test_volume_blocks);
    RUN(test_extended_blocks_bare);
    RUN(test_extended_blocks_driverless);
    RUN(test_boot_fields_are_carried);
    RUN(test_wrap_volume_keeps_boot_fields);
    RUN(test_wrap_refuses_4gib_volumes);
    RUN(test_large_partitioned_disk_is_left_alone);
    RUN(test_unloadable_drivers);
    RUN(test_data_cds_are_left_alone);
    RUN(test_cd_prefix);
    fprintf(stderr, "All image_wrap tests passed\n");
    return 0;
}
