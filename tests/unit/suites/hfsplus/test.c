// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// HFS Plus catalog-walker unit tests.
//
// image_hfs.c reads an image_t through image_source(), whose only storage
// entry points are disk_read_data() and disk_size(), so we back them with an in-memory buffer holding a
// hand-built HFS+ volume (per Apple TN1150) and drive the public API
// directly — no real image/storage layer required.  The fixture is a
// minimal but spec-faithful volume:
//
//   Volume "TestVol"  (blockSize = nodeSize = 4096)
//     Sub/          (empty folder)
//     Hello         (data fork "Hello World", 11 bytes)
//     Bullet•       (empty file; non-ASCII UTF-16 name → 3-byte UTF-8)
//
// Allocation-block layout (4096-byte blocks):
//   block 0  boot area; HFS+ Volume Header sits at offset 1024
//   block 1  catalog B-tree node 0 (header node)
//   block 2  catalog B-tree node 1 (leaf node)
//   block 3  "Hello" data fork

#include "fs_layout.h"
#include "image_hfs.h"
#include "image_part.h"
#include "test_assert.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// ---- In-memory image backing ----------------------------------------------

#define BLK      4096u
#define IMG_SIZE (4u * BLK)

static uint8_t g_img[IMG_SIZE];

// Stub the one storage entry point image_hfs.c uses.  disk_read_data wants a
// 512-aligned offset+length; our fixture only ever issues such reads.
size_t disk_read_data(image_t *disk, uint64_t offset, uint8_t *buf, size_t size) {
    (void)disk;
    if (offset + size > IMG_SIZE)
        return 0; // short read
    memcpy(buf, g_img + offset, size);
    return size;
}

// The image's size: the whole fixture.
uint64_t disk_size(image_t *disk) {
    (void)disk;
    return IMG_SIZE;
}

uint32_t disk_block_size(image_t *disk) {
    (void)disk;
    return 512;
}

// ---- Big-endian writers ----------------------------------------------------

static void w8(size_t off, uint8_t v) {
    g_img[off] = v;
}
static void w16(size_t off, uint16_t v) {
    g_img[off] = (uint8_t)(v >> 8);
    g_img[off + 1] = (uint8_t)v;
}
static void w32(size_t off, uint32_t v) {
    w16(off, (uint16_t)(v >> 16));
    w16(off + 2, (uint16_t)v);
}
static void w64(size_t off, uint64_t v) {
    w32(off, (uint32_t)(v >> 32));
    w32(off + 4, (uint32_t)v);
}
// Write `n` UTF-16BE code units; returns bytes written (n*2).
static size_t wname(size_t off, const uint16_t *units, size_t n) {
    for (size_t i = 0; i < n; i++)
        w16(off + i * 2, units[i]);
    return n * 2;
}

// Write an 80-byte HFSPlusForkData (logicalSize + 1 extent).
static void wfork(size_t off, uint64_t logical, uint32_t start, uint32_t count) {
    w64(off + 0x00, logical); // logicalSize
    w32(off + 0x08, 0); // clumpSize
    w32(off + 0x0C, count); // totalBlocks
    w32(off + 0x10, start); // extents[0].startBlock
    w32(off + 0x14, count); // extents[0].blockCount
    // extents[1..7] left zero
}

// ---- Fixture builder -------------------------------------------------------

// Build the volume into g_img.  `sig` selects "H+" (0x482B) or "HX" (0x4858).
static void build_volume(uint16_t sig) {
    memset(g_img, 0, sizeof(g_img));

    // --- Volume Header at offset 1024 ---
    size_t vh = 1024;
    w16(vh + 0x00, sig); // signature
    w16(vh + 0x02, (sig == 0x4858) ? 5 : 4); // version
    w32(vh + 0x28, BLK); // blockSize
    w32(vh + 0x2C, 4); // totalBlocks
    // catalogFile fork: 2 nodes at blocks 1..2
    wfork(vh + 0x110, 2u * BLK, 1, 2);
    // extentsFile fork: empty (logicalSize 0) — wfork not needed (zeroed)

    // --- Catalog node 0 (header node) at block 1 ---
    size_t n0 = 1u * BLK;
    w8(n0 + 8, 1); // kind = header
    w16(n0 + 10, 3); // numRecords
    // header record at +14: only nodeSize(@+18) and firstLeafNode(@+10) read.
    size_t hdr = n0 + 14;
    w16(hdr + 0, 1); // treeDepth
    w32(hdr + 2, 1); // rootNode
    w32(hdr + 6, 5); // leafRecords
    w32(hdr + 10, 1); // firstLeafNode = node 1
    w32(hdr + 14, 1); // lastLeafNode
    w16(hdr + 18, BLK); // nodeSize

    // --- Catalog node 1 (leaf node) at block 2 ---
    size_t n1 = 2u * BLK;
    w32(n1 + 0, 0); // fLink = 0 (last leaf)
    w8(n1 + 8, 0xFF); // kind = leaf (-1)
    w8(n1 + 9, 1); // height
    w16(n1 + 10, 5); // numRecords

    const uint16_t volname[] = {'T', 'e', 's', 't', 'V', 'o', 'l'}; // 7 units
    const uint16_t nm_sub[] = {'S', 'u', 'b'};
    const uint16_t nm_hello[] = {'H', 'e', 'l', 'l', 'o'};
    const uint16_t nm_bullet[] = {'B', 'u', 'l', 'l', 'e', 't', 0x2022}; // "Bullet•"

    size_t p = n1 + 14;
    size_t off[6];

    // R0: root folder thread (key parentID=2, empty name) → volume name.
    off[0] = p - n1;
    w16(p, 6); // keyLength
    w32(p + 2, 2); // parentID = root folder CNID
    w16(p + 6, 0); // nameLength = 0
    {
        size_t d = p + 8; // record data
        w16(d + 0, 3); // recordType = folderThread
        w16(d + 2, 0); // reserved
        w32(d + 4, 1); // parentID = root parent
        w16(d + 8, 7); // nodeName.length
        wname(d + 10, volname, 7);
        p = d + 24;
    }

    // R1: root folder record (key parentID=1, name="TestVol", folderID=2).
    off[1] = p - n1;
    w16(p, 20); // keyLength = 4 + 2 + 14
    w32(p + 2, 1); // parentID = root parent
    w16(p + 6, 7); // nameLength
    wname(p + 8, volname, 7);
    {
        size_t d = p + 2 + 20;
        w16(d + 0x00, 1); // recordType = folder
        w32(d + 0x04, 3); // valence = 3 (Sub, Hello, Bullet)
        w32(d + 0x08, 2); // folderID = root CNID
        p = d + 88;
    }

    // R2: folder "Sub" (parent=2, folderID=16, valence=0).
    off[2] = p - n1;
    w16(p, 12); // keyLength = 4 + 2 + 6
    w32(p + 2, 2); // parentID = root
    w16(p + 6, 3); // nameLength
    wname(p + 8, nm_sub, 3);
    {
        size_t d = p + 2 + 12;
        w16(d + 0x00, 1); // folder
        w32(d + 0x04, 0); // valence
        w32(d + 0x08, 16); // folderID
        w32(d + 0x10, 0xB1000000u); // contentModDate (Mac seconds)
        p = d + 88;
    }

    // R3: file "Hello" (parent=2, fileID=17, data fork "Hello World").
    off[3] = p - n1;
    w16(p, 16); // keyLength = 4 + 2 + 10
    w32(p + 2, 2); // parentID
    w16(p + 6, 5); // nameLength
    wname(p + 8, nm_hello, 5);
    {
        size_t d = p + 2 + 16;
        w16(d + 0x00, 2); // recordType = file
        w32(d + 0x08, 17); // fileID
        w32(d + 0x10, 0xE0000000u); // contentModDate (Mac seconds)
        wfork(d + 0x58, 11, 3, 1); // dataFork: 11 bytes at block 3
        // resourceFork (@0xA8) left zero
        p = d + 248;
    }

    // R4: file "Bullet•" (parent=2, fileID=18, empty) — non-ASCII name.
    off[4] = p - n1;
    w16(p, 20); // keyLength = 4 + 2 + 14
    w32(p + 2, 2); // parentID
    w16(p + 6, 7); // nameLength
    wname(p + 8, nm_bullet, 7);
    {
        size_t d = p + 2 + 20;
        w16(d + 0x00, 2); // file
        w32(d + 0x08, 18); // fileID
        p = d + 248;
    }
    off[5] = p - n1; // free-space offset

    // Record offset table at the end of node 1 (reversed).
    for (int i = 0; i < 6; i++)
        w16(n1 + BLK - (size_t)(i + 1) * 2, (uint16_t)off[i]);

    // --- "Hello" data fork at block 3 ---
    memcpy(g_img + 3u * BLK, "Hello World", 11);
}

// ---- Tests ----------------------------------------------------------------

// A non-NULL dummy image handle; disk_read_data ignores it.
static image_t *const DUMMY = (image_t *)1;

// Open the fixture through the image's byte source, as storage_class does.
static hfs_volume_t *open_fixture(void) {
    source_t *src = image_source(DUMMY);
    hfs_volume_t *vol = hfs_open_source(src, 0, IMG_SIZE);
    source_release(src); // the volume holds its own reference
    return vol;
}

TEST(test_open_and_volume_name) {
    build_volume(0x482B); // "H+"
    hfs_volume_t *vol = open_fixture();
    ASSERT_TRUE(vol != NULL);
    ASSERT_EQ_INT(0, strcmp(hfs_volume_name(vol), "TestVol"));
    hfs_close(vol);
}

TEST(test_readdir_root) {
    build_volume(0x482B);
    hfs_volume_t *vol = open_fixture();
    ASSERT_TRUE(vol != NULL);

    hfs_dir_iter_t *it = hfs_opendir_cnid(vol, HFS_ROOT_ID);
    ASSERT_TRUE(it != NULL);
    int saw_sub = 0, saw_hello = 0, saw_bullet = 0, count = 0;
    hfs_dirent_t de;
    int r;
    while ((r = hfs_readdir_next(it, &de)) > 0) {
        count++;
        if (strcmp(de.name, "Sub") == 0) {
            saw_sub = 1;
            ASSERT_TRUE(de.is_dir);
            ASSERT_TRUE(de.mod_date == 0xB1000000u);
        } else if (strcmp(de.name, "Hello") == 0) {
            saw_hello = 1;
            ASSERT_TRUE(!de.is_dir);
            ASSERT_EQ_INT(11, (int)de.data_fork.logical_size);
            ASSERT_TRUE(de.mod_date == 0xE0000000u);
        } else if (strcmp(de.name, "Bullet\xe2\x80\xa2") == 0) {
            saw_bullet = 1; // UTF-16 U+2022 decoded to UTF-8 E2 80 A2
            ASSERT_TRUE(!de.is_dir);
            ASSERT_EQ_INT(0, (int)de.mod_date); // unset
        }
    }
    ASSERT_EQ_INT(0, r); // clean EOF
    ASSERT_EQ_INT(3, count);
    ASSERT_TRUE(saw_sub && saw_hello && saw_bullet);
    hfs_closedir_iter(it);
    hfs_close(vol);
}

TEST(test_lookup_and_read_fork) {
    build_volume(0x482B);
    hfs_volume_t *vol = open_fixture();
    ASSERT_TRUE(vol != NULL);

    const char *path[] = {"Hello"};
    hfs_dirent_t de;
    ASSERT_EQ_INT(0, hfs_lookup(vol, path, 1, &de));
    ASSERT_TRUE(!de.is_dir);
    ASSERT_EQ_INT(17, (int)de.cnid);
    ASSERT_EQ_INT(11, (int)de.data_fork.logical_size);

    char buf[32];
    size_t got = 0;
    memset(buf, 0, sizeof(buf));
    ASSERT_EQ_INT(0, hfs_read_fork(vol, &de.data_fork, 0, buf, 11, &got));
    ASSERT_EQ_INT(11, (int)got);
    ASSERT_EQ_INT(0, memcmp(buf, "Hello World", 11));

    // A reading past EOF yields zero bytes, not an error.
    got = 99;
    ASSERT_EQ_INT(0, hfs_read_fork(vol, &de.data_fork, 11, buf, 11, &got));
    ASSERT_EQ_INT(0, (int)got);

    hfs_close(vol);
}

TEST(test_lookup_nested_and_missing) {
    build_volume(0x482B);
    hfs_volume_t *vol = open_fixture();
    ASSERT_TRUE(vol != NULL);

    // "Sub" resolves as an (empty) directory.
    const char *sub[] = {"Sub"};
    hfs_dirent_t de;
    ASSERT_EQ_INT(0, hfs_lookup(vol, sub, 1, &de));
    ASSERT_TRUE(de.is_dir);

    // Descending through a file is ENOTDIR; an absent name is ENOENT.
    const char *under_file[] = {"Hello", "x"};
    ASSERT_TRUE(hfs_lookup(vol, under_file, 2, &de) < 0);
    const char *missing[] = {"Nope"};
    ASSERT_TRUE(hfs_lookup(vol, missing, 1, &de) < 0);

    hfs_close(vol);
}

TEST(test_hfsx_signature_accepted) {
    build_volume(0x4858); // "HX"
    hfs_volume_t *vol = open_fixture();
    ASSERT_TRUE(vol != NULL);
    ASSERT_EQ_INT(0, strcmp(hfs_volume_name(vol), "TestVol"));
    hfs_close(vol);
}

TEST(test_bad_signature_rejected) {
    build_volume(0x482B);
    g_img[1024] = 'X'; // corrupt the signature word
    g_img[1025] = 'Y';
    ASSERT_TRUE(open_fixture() == NULL);
}

// A malformed catalog record is dropped and counted, not lost silently.
// Only the classic HFS catalog walker counted (and logged) them; the HFS+
// walkers dropped them with no trace.
TEST(test_malformed_catalog_record_is_counted) {
    build_volume(0x482B);
    size_t n1 = 2u * BLK;
    size_t hello = (size_t)((g_img[n1 + BLK - 8] << 8) | g_img[n1 + BLK - 7]); // R3's offset
    w16(n1 + hello, 3); // keyLength 3: shorter than parentID + nameLength
    hfs_volume_t *vol = open_fixture();
    ASSERT_TRUE(vol != NULL);
    ASSERT_EQ_INT(1, (int)hfs_malformed_records(vol));
    hfs_dirent_t de;
    const char *hello_path[] = {"Hello"};
    ASSERT_EQ_INT(-ENOENT, hfs_lookup(vol, hello_path, 1, &de));
    const char *sub[] = {"Sub"};
    ASSERT_EQ_INT(0, hfs_lookup(vol, sub, 1, &de)); // its neighbours survive
    hfs_close(vol);
}

// A well-formed volume reports none.
TEST(test_clean_volume_has_no_malformed_records) {
    build_volume(0x482B);
    hfs_volume_t *vol = open_fixture();
    ASSERT_TRUE(vol != NULL);
    ASSERT_EQ_INT(0, (int)hfs_malformed_records(vol));
    hfs_close(vol);
}

// ---- The shared partition reader (image_part.c) ---------------------------

// A byte range that straddles a block boundary comes back exactly.
TEST(test_read_bytes_unaligned) {
    for (size_t i = 0; i < 1024; i++)
        g_img[i] = (uint8_t)(i * 7);
    uint8_t out[100];
    ASSERT_EQ_INT(0, image_read_bytes(DUMMY, 470, out, sizeof(out)));
    for (size_t i = 0; i < sizeof(out); i++)
        ASSERT_EQ_INT((uint8_t)((470 + i) * 7), out[i]);
}

// A range whose end wraps past 2^64 is outside the partition.  HFS's copy
// checked off + n > size, which the wrap slips past; UFS's did not.
TEST(test_read_partition_refuses_a_wrapping_range) {
    uint8_t out[100];
    ASSERT_EQ_INT(-EIO, image_read_partition(DUMMY, 0, IMG_SIZE, UINT64_MAX - 9, out, sizeof(out)));
    ASSERT_EQ_INT(-EIO, image_read_partition(DUMMY, 0, IMG_SIZE, IMG_SIZE - 99, out, sizeof(out)));
    ASSERT_EQ_INT(0, image_read_partition(DUMMY, 0, IMG_SIZE, IMG_SIZE - 100, out, sizeof(out)));
}

// ---- Extents and the layout index (disk_io.h's read-ahead) ---------------

typedef struct {
    uint32_t cnid[8], parent[8];
    uint8_t fork[8];
    uint64_t logical[8], disk[8], len[8];
    int n;
} extents_t;

static void collect(void *ctx, uint32_t cnid, uint32_t parent, uint8_t fork, uint64_t logical_off, uint64_t disk_off,
                    uint64_t len) {
    extents_t *x = ctx;
    if (x->n < 8) {
        x->cnid[x->n] = cnid;
        x->parent[x->n] = parent;
        x->fork[x->n] = fork;
        x->logical[x->n] = logical_off;
        x->disk[x->n] = disk_off;
        x->len[x->n] = len;
    }
    x->n++;
}

// Every file's extents in catalog order, then the catalog's own; an empty
// fork has none, and an extent is clipped to its fork's length.
TEST(test_foreach_extent) {
    build_volume(0x482B);
    hfs_volume_t *vol = open_fixture();
    ASSERT_TRUE(vol != NULL);
    extents_t x = {0};
    ASSERT_EQ_INT(0, hfs_foreach_extent(vol, collect, &x));
    ASSERT_EQ_INT(2, x.n); // Hello's data fork, the catalog (Bullet is empty, the extents file too)
    ASSERT_EQ_INT(17, (int)x.cnid[0]);
    ASSERT_EQ_INT(2, (int)x.parent[0]);
    ASSERT_EQ_INT(HFS_EXTENT_DATA, x.fork[0]);
    ASSERT_EQ_INT(0, (int)x.logical[0]);
    ASSERT_EQ_INT(3 * BLK, (int)x.disk[0]);
    ASSERT_EQ_INT(11, (int)x.len[0]);
    ASSERT_EQ_INT(4, (int)x.cnid[1]);
    ASSERT_EQ_INT(HFS_EXTENT_META, x.fork[1]);
    ASSERT_EQ_INT(BLK, (int)x.disk[1]);
    ASSERT_EQ_INT(2 * BLK, (int)x.len[1]);
    hfs_close(vol);
}

static uint64_t g_range_off, g_range_len;
static int g_ranges;

static void range(void *ctx, uint64_t off, uint64_t len) {
    (void)ctx;
    g_range_off = off;
    g_range_len = len;
    g_ranges++;
}

// The index finds the file a disk byte belongs to, and what follows it.
TEST(test_layout_index) {
    build_volume(0x482B);
    source_t *src = image_source(DUMMY);
    fs_layout_t *l = fs_layout_build(src);
    source_release(src);
    ASSERT_TRUE(l != NULL);
    ASSERT_EQ_INT(1, (int)l->volumes);
    ASSERT_EQ_INT(2, (int)l->n_files);
    const layout_extent_t *e = fs_layout_find(l, 3 * BLK + 5);
    ASSERT_TRUE(e != NULL);
    ASSERT_EQ_INT(LAYOUT_DATA, e->fork);
    ASSERT_EQ_INT(2, (int)l->files[e->file].dir);
    ASSERT_TRUE(fs_layout_find(l, 3 * BLK + 11) == NULL); // past the fork's end
    ASSERT_TRUE(fs_layout_find(l, 0) == NULL); // the boot blocks are in no file
    e = fs_layout_find(l, BLK);
    ASSERT_TRUE(e != NULL);
    ASSERT_EQ_INT(LAYOUT_META, e->fork);
    ASSERT_EQ_INT(0, (int)l->files[e->file].dir);
    // The rest of the catalog after its first node
    g_ranges = 0;
    fs_layout_fork_ranges(l, e->file, LAYOUT_META, BLK, 1u << 20, range, NULL);
    ASSERT_EQ_INT(1, g_ranges);
    ASSERT_EQ_INT(2 * BLK, (int)g_range_off);
    ASSERT_EQ_INT(BLK, (int)g_range_len);
    fs_layout_free(l);
}

int main(void) {
    RUN(test_open_and_volume_name);
    RUN(test_readdir_root);
    RUN(test_lookup_and_read_fork);
    RUN(test_lookup_nested_and_missing);
    RUN(test_hfsx_signature_accepted);
    RUN(test_bad_signature_rejected);
    RUN(test_malformed_catalog_record_is_counted);
    RUN(test_clean_volume_has_no_malformed_records);
    RUN(test_read_bytes_unaligned);
    RUN(test_read_partition_refuses_a_wrapping_range);
    RUN(test_foreach_extent);
    RUN(test_layout_index);
    fprintf(stderr, "All hfsplus tests passed.\n");
    return 0;
}
