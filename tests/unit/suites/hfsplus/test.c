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

#include "image_hfs.h"
#include "image_part.h"
#include "macroman.h"
#include "test_assert.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// ---- In-memory image backing ----------------------------------------------

#define BLK      4096u
#define IMG_SIZE (32u * BLK) // room for the fragmented-fork and classic HFS fixtures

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

// ---- Fragmented forks (STOR-001) ------------------------------------------
//
// File 99's data fork is 24 allocation blocks, each filled with its fork
// block number + 10: blocks 0-7 in the 8 inline extents (volume blocks
// 8-15), the rest in two extents-overflow records -- fork blocks 8-15 at
// volume blocks 16-23 (two extents), and 16-23 at volume blocks 24-31.  The
// extents B-tree sits at volume blocks 4 (header) and 5 (leaf).

// One HFS+ extents-overflow leaf record for file 99's data fork.
static size_t w_xt_rec(size_t p, uint32_t start_block, const uint32_t (*ext)[2], int n_ext) {
    w16(p, 10); // keyLength
    w8(p + 2, 0); // forkType = data
    w8(p + 3, 0); // pad
    w32(p + 4, 99); // fileID
    w32(p + 8, start_block);
    for (int i = 0; i < n_ext; i++) {
        w32(p + 12 + (size_t)i * 8, ext[i][0]);
        w32(p + 12 + (size_t)i * 8 + 4, ext[i][1]);
    }
    return p + 12 + 64;
}

static void build_fragmented(hfs_fork_t *fork) {
    build_volume(0x482B);
    size_t vh = 1024;
    wfork(vh + 0xC0, 2u * BLK, 4, 2); // extentsFile fork: blocks 4..5
    // Extents header node (node 0).
    size_t h = 4u * BLK;
    w8(h + 8, 1);
    w16(h + 10, 3);
    w32(h + 14 + 10, 1); // firstLeafNode
    w16(h + 14 + 18, BLK); // nodeSize
    // Extents leaf node (node 1): two records.
    size_t l = 5u * BLK;
    w8(l + 8, 0xFF);
    w8(l + 9, 1);
    w16(l + 10, 2);
    const uint32_t r1[2][2] = {
        {16, 4},
        {20, 4}
    };
    const uint32_t r2[1][2] = {
        {24, 8}
    };
    size_t p = l + 14;
    size_t o0 = p - l;
    p = w_xt_rec(p, 8, r1, 2);
    size_t o1 = p - l;
    p = w_xt_rec(p, 16, r2, 1);
    w16(l + BLK - 2, (uint16_t)o0);
    w16(l + BLK - 4, (uint16_t)o1);
    w16(l + BLK - 6, (uint16_t)(p - l));
    for (uint32_t b = 0; b < 24; b++)
        memset(g_img + (8u + b) * BLK, (int)(b + 10), BLK);
    memset(fork, 0, sizeof(*fork));
    fork->logical_size = 24u * BLK;
    fork->file_id = 99;
    fork->fork_type = 0;
    for (int i = 0; i < 8; i++) {
        fork->extents[i].start_ablock = 8u + (uint32_t)i;
        fork->extents[i].num_ablocks = 1;
    }
}

// A read that starts inside the second or a later overflow record returns
// that record's data, not zeros: a record that lies wholly before the
// requested offset advances the walk without copying anything.
TEST(test_read_fork_at_offsets_past_overflow_records) {
    hfs_fork_t fork;
    build_fragmented(&fork);
    hfs_volume_t *vol = open_fixture();
    ASSERT_TRUE(vol != NULL);
    uint8_t buf[16];
    for (uint32_t b = 0; b < 24; b++) {
        size_t got = 0;
        memset(buf, 0xEE, sizeof(buf));
        ASSERT_EQ_INT(0, hfs_read_fork(vol, &fork, (uint64_t)b * BLK + 100, buf, sizeof(buf), &got));
        ASSERT_EQ_INT(16, (int)got);
        ASSERT_EQ_INT((int)(b + 10), buf[0]);
        ASSERT_EQ_INT((int)(b + 10), buf[15]);
    }
    // A read spanning the boundary between the two overflow records.
    static uint8_t span[2 * BLK];
    size_t got = 0;
    ASSERT_EQ_INT(0, hfs_read_fork(vol, &fork, 15u * BLK + BLK / 2, span, sizeof(span), &got));
    ASSERT_EQ_INT((int)sizeof(span), (int)got);
    ASSERT_EQ_INT(25, span[0]);
    ASSERT_EQ_INT(26, span[BLK]);
    ASSERT_EQ_INT(27, span[sizeof(span) - 1]);
    hfs_close(vol);
}

// ---- Classic HFS (STOR-006, STORG-013) ------------------------------------
//
// A classic HFS volume, 512-byte allocation blocks starting at volume block
// 0 (drAlBlSt = 0), 512-byte B-tree nodes:
//   blocks 4-5   extents B-tree (header, leaf)
//   blocks 8-10  catalog nodes 0-2 (drCTExtRec: three 1-block extents)
//   block 12     catalog node 3, reached only through an overflow record
//                for file 4 -- it is the catalog's only leaf
//   block 14     the data fork of "café"

#define HBLK 512u

static void wh16(size_t off, uint16_t v) {
    w16(off, v);
}

// One classic catalog leaf record: key {keyLen, 0, parID, name}, padded to
// an even length, then `data`.
static size_t w_cat_rec(size_t p, uint32_t parent, const char *mac_name, const uint8_t *data, size_t data_len) {
    size_t nl = strlen(mac_name);
    w8(p, (uint8_t)(6 + nl)); // keyLen: reserved + parID + nameLen + name
    w8(p + 1, 0);
    w32(p + 2, parent);
    w8(p + 6, (uint8_t)nl);
    memcpy(g_img + p + 7, mac_name, nl);
    size_t key = 1 + 6 + nl;
    if (key & 1)
        key++;
    memcpy(g_img + p + key, data, data_len);
    return p + key + data_len;
}

static void build_classic(void) {
    memset(g_img, 0, sizeof(g_img));
    size_t mdb = 1024;
    w16(mdb + 0, 0x4244); // "BD"
    w16(mdb + 18, 0); // drNmAlBlks (unused here)
    w32(mdb + 20, HBLK); // drAlBlkSiz
    w16(mdb + 28, 0); // drAlBlSt
    w8(mdb + 36, 4);
    memcpy(g_img + mdb + 37, "Clsc", 4);
    w32(mdb + 130, 2 * HBLK); // drXTFlSize
    wh16(mdb + 134, 4); // drXTExtRec[0] = {4, 2}
    wh16(mdb + 136, 2);
    w32(mdb + 146, 4 * HBLK); // drCTFlSize: four nodes
    for (int i = 0; i < 3; i++) { // drCTExtRec: blocks 8, 9, 10
        wh16(mdb + 150 + (size_t)i * 4, (uint16_t)(8 + i));
        wh16(mdb + 152 + (size_t)i * 4, 1);
    }
    // Extents header node.
    size_t h = 4u * HBLK;
    w8(h + 8, 1);
    w16(h + 10, 3);
    w32(h + 14 + 10, 1); // firstLeafNode
    w16(h + 14 + 18, HBLK);
    // Extents leaf: file 4 (catalog), data fork, start block 3 -> {12, 1}.
    size_t l = 5u * HBLK;
    w8(l + 8, 0xFF);
    w16(l + 10, 1);
    size_t p = l + 14;
    w8(p, 7);
    w8(p + 1, 0);
    w32(p + 2, 4);
    w16(p + 6, 3);
    wh16(p + 8, 12);
    wh16(p + 10, 1);
    w16(l + HBLK - 2, 14);
    w16(l + HBLK - 4, (uint16_t)(14 + 20));
    // Catalog header node at block 8.
    size_t c0 = 8u * HBLK;
    w8(c0 + 8, 1);
    w16(c0 + 10, 3);
    w32(c0 + 14 + 10, 3); // firstLeafNode = node 3 (block 12)
    w16(c0 + 14 + 18, HBLK);
    // Catalog leaf, node 3 at block 12: three files in the root.
    size_t c3 = 12u * HBLK;
    w8(c3 + 8, 0xFF);
    w16(c3 + 10, 3);
    uint8_t file[102];
    const char *names[3] = {"caf\x8E", "cr\x8Fme", "\xCFuvres"}; // café, crème, œuvres
    size_t offs[4];
    p = c3 + 14;
    for (int i = 0; i < 3; i++) {
        memset(file, 0, sizeof(file));
        file[0] = 2; // cdrType = file
        file[20] = 0, file[21] = 0, file[22] = 0, file[23] = (uint8_t)(20 + i); // filFlNum
        if (i == 0) {
            file[26 + 3] = 5; // filLgLen = 5
            file[74] = 0, file[75] = 14, file[76] = 0, file[77] = 1; // filExtRec[0] = {14, 1}
        }
        offs[i] = p - c3;
        p = w_cat_rec(p, 2, names[i], file, sizeof(file));
    }
    offs[3] = p - c3;
    for (int i = 0; i < 4; i++)
        w16(c3 + HBLK - (size_t)(i + 1) * 2, (uint16_t)offs[i]);
    memcpy(g_img + 14u * HBLK, "Hello", 5);
}

// A catalog leaf that only the extents-overflow file locates is read: the
// catalog follows its overflow extents like any other fork.
TEST(test_classic_catalog_past_its_inline_extents) {
    build_classic();
    hfs_volume_t *vol = open_fixture();
    ASSERT_TRUE(vol != NULL);
    ASSERT_EQ_INT(0, strcmp(hfs_volume_name(vol), "Clsc"));
    hfs_dirent_t de;
    const char *path[] = {"caf\xc3\xa9"};
    ASSERT_EQ_INT(0, hfs_lookup(vol, path, 1, &de));
    ASSERT_EQ_INT(20, (int)de.cnid);
    char buf[8] = {0};
    size_t got = 0;
    ASSERT_EQ_INT(0, hfs_read_fork(vol, &de.data_fork, 0, buf, 5, &got));
    ASSERT_EQ_INT(0, memcmp(buf, "Hello", 5));
    ASSERT_EQ_INT(0, hfs_lookup(vol, NULL, 0, &de));
    ASSERT_EQ_INT(3, (int)de.valence);
    hfs_close(vol);
}

// Classic HFS names compare as the File Manager compares them: a-z and the
// accented letters with a MacRoman capital fold (É/é, Œ/œ), other accented
// letters stay distinct (È is not è).
TEST(test_classic_names_fold_like_the_file_manager) {
    build_classic();
    hfs_volume_t *vol = open_fixture();
    ASSERT_TRUE(vol != NULL);
    hfs_dirent_t de;
    const char *cafe[] = {"CAF\xc3\x89"}; // CAFÉ
    ASSERT_EQ_INT(0, hfs_lookup(vol, cafe, 1, &de));
    const char *oeuvres[] = {"\xc5\x92UVRES"}; // ŒUVRES
    ASSERT_EQ_INT(0, hfs_lookup(vol, oeuvres, 1, &de));
    ASSERT_EQ_INT(22, (int)de.cnid);
    const char *creme_lc[] = {"cr\xc3\xa8me"}; // crème
    ASSERT_EQ_INT(0, hfs_lookup(vol, creme_lc, 1, &de));
    const char *creme[] = {"CR\xc3\x88ME"}; // CRÈME
    ASSERT_EQ_INT(-ENOENT, hfs_lookup(vol, creme, 1, &de));
    const char *nomac[] = {"\xe4\xb8\xad"}; // no MacRoman form
    ASSERT_EQ_INT(-ENOENT, hfs_lookup(vol, nomac, 1, &de));
    hfs_close(vol);
}

// HFS+ keeps the Unicode-style fold, which folds È/è too.
TEST(test_hfsplus_names_keep_the_unicode_fold) {
    build_volume(0x482B);
    hfs_volume_t *vol = open_fixture();
    ASSERT_TRUE(vol != NULL);
    hfs_dirent_t de;
    const char *hello[] = {"HELLO"};
    ASSERT_EQ_INT(0, hfs_lookup(vol, hello, 1, &de));
    ASSERT_TRUE(mac_name_eq("CR\xc3\x88ME", "cr\xc3\xa8me"));
    ASSERT_TRUE(macroman_name_eq("CR\xc3\x89ME", "cr\xc3\xa9me"));
    ASSERT_TRUE(!macroman_name_eq("CR\xc3\x88ME", "cr\xc3\xa8me"));
    ASSERT_TRUE(macroman_name_eq("a:b", "A:B"));
    // The strict decoder: an overlong NUL is not a character.
    uint8_t mr[8];
    ASSERT_EQ_INT(-EINVAL, macroman_from_utf8("a\xc0\x80", mr, sizeof mr));
    ASSERT_EQ_INT(2, macroman_from_utf8("\xc3\xa9z", mr, sizeof mr));
    hfs_close(vol);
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
    RUN(test_read_fork_at_offsets_past_overflow_records);
    RUN(test_classic_catalog_past_its_inline_extents);
    RUN(test_classic_names_fold_like_the_file_manager);
    RUN(test_hfsplus_names_keep_the_unicode_fold);
    fprintf(stderr, "All hfsplus tests passed.\n");
    return 0;
}
