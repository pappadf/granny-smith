// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Recovery of damaged disk images (image_recover.h, image_cdraw.h).

#include "common.h"
#include "format_registry.h"
#include "image_cdraw.h"
#include "image_recover.h"
#include "mac_disk_layout.h"
#include "source.h"
#include "test_assert.h"

#include <stdlib.h>
#include <string.h>

// ---- An HFS volume the size of a 400K floppy, with a system on it ----------

#define BLK       512u
#define VOL       (800u * BLK)
#define FIRST     4u // drAlBlSt
#define NBLKS     (800u - FIRST - 2u)
#define CAT_LEN   4u // catalog file, in 512-byte allocation blocks from 0
#define SYS_AT    10u // the System file's resource fork
#define SYS_LEN   4u
#define FOLDER_ID 16u

// Where the volume starts in a partitioned image.
#define PART_AT 96u

typedef struct {
    bool system; // a System Folder with a System and a Finder
    bool second; // a second folder like it
    bool boot_res; // the System file carries 'boot' 1
} volume_opts_t;

// Append a catalog record to a leaf node: key (parent, name), then data.
static size_t put_record(uint8_t *node, int *n, size_t at, uint32_t parent, const char *name, const uint8_t *data,
                         size_t len) {
    size_t nl = strlen(name);
    WR_BE16(node + BLK - 2 * (*n + 1), at);
    node[at] = (uint8_t)(6 + nl);
    WR_BE32(node + at + 2, parent);
    node[at + 6] = (uint8_t)nl;
    memcpy(node + at + 7, name, nl);
    size_t body = at + 7 + nl;
    body += body & 1;
    memcpy(node + body, data, len);
    (*n)++;
    WR_BE16(node + 10, *n);
    WR_BE16(node + BLK - 2 * (*n + 1), body + len);
    return body + len;
}

static size_t put_folder(uint8_t *node, int *n, size_t at, uint32_t parent, const char *name, uint32_t id) {
    uint8_t d[70] = {1};
    WR_BE32(d + 6, id);
    return put_record(node, n, at, parent, name, d, sizeof d);
}

static size_t put_file(uint8_t *node, int *n, size_t at, uint32_t parent, const char *name, const char *type,
                       uint32_t id, uint32_t rsrc_len) {
    uint8_t d[102] = {2};
    memcpy(d + 4, type, 4);
    memcpy(d + 8, "MACS", 4);
    WR_BE32(d + 20, id);
    WR_BE32(d + 36, rsrc_len);
    WR_BE32(d + 40, SYS_LEN * BLK);
    if (rsrc_len) {
        WR_BE16(d + 86, SYS_AT);
        WR_BE16(d + 88, SYS_LEN);
    }
    return put_record(node, n, at, parent, name, d, sizeof d);
}

// Boot blocks as a system writes them, with recognisable code after the header.
static void put_boot_blocks(uint8_t *bb) {
    static const uint8_t head[] = {'L', 'K', 0x60, 0, 0, 0x86, 0x44, 0x18, 0, 0, 6, 'S', 'y', 's', 't', 'e', 'm'};
    memset(bb, 0x5A, 1024);
    memcpy(bb, head, sizeof head);
}

// A resource fork holding one resource, 'boot' 1.  Returns its length.
static uint32_t put_boot_fork(uint8_t *f) {
    const uint32_t data = 256, dlen = 4 + 1024, map = data + dlen;
    WR_BE32(f, data);
    WR_BE32(f + 4, map);
    WR_BE32(f + 8, dlen);
    WR_BE32(f + 12, 50);
    WR_BE32(f + data, 1024);
    put_boot_blocks(f + data + 4);
    f[data + 4 + 600] = 0xC3; // told apart from the volume's own copy
    uint8_t *m = f + map;
    memcpy(m, f, 16);
    WR_BE16(m + 24, 28); // type list
    WR_BE16(m + 26, 50); // name list
    WR_BE16(m + 28, 0); // one type
    memcpy(m + 30, "boot", 4);
    WR_BE16(m + 34, 0); // one resource
    WR_BE16(m + 36, 10);
    WR_BE16(m + 38, 1); // id
    WR_BE16(m + 40, 0xFFFF); // no name
    return map + 50;
}

static void make_volume(uint8_t *v, volume_opts_t o) {
    memset(v, 0, VOL);
    put_boot_blocks(v);
    uint8_t *m = v + 1024;
    WR_BE16(m + MDB_OFF_SIG, HFS_SIG_BD);
    WR_BE16(m + MDB_OFF_ATRB, MDB_ATRB_UNMOUNTED);
    WR_BE16(m + MDB_OFF_VBM_ST, 3);
    WR_BE16(m + MDB_OFF_NM_AL_BLKS, NBLKS);
    WR_BE32(m + MDB_OFF_AL_BLK_SIZ, BLK);
    WR_BE16(m + MDB_OFF_AL_BL_ST, FIRST);
    memcpy(m + MDB_OFF_VN, "\04Test", 5);
    WR_BE32(m + MDB_OFF_FNDR_INFO, o.system && !o.second ? FOLDER_ID : 0);
    WR_BE32(m + MDB_OFF_CT_FL_SIZE, CAT_LEN * BLK);
    WR_BE16(m + MDB_OFF_CT_EXT_REC, 0);
    WR_BE16(m + MDB_OFF_CT_EXT_REC + 2, CAT_LEN);
    // The System's resource fork: the 'boot' resource, or one byte of nothing.
    uint32_t rsrc = o.boot_res ? put_boot_fork(v + (FIRST + SYS_AT) * BLK) : 300;
    // The catalog: a header node and one leaf.
    uint8_t *h = v + FIRST * BLK, *leaf = h + BLK;
    h[8] = 1; // ndType: header
    WR_BE16(h + 10, 3);
    WR_BE16(h + BLK - 2, 14);
    WR_BE16(h + BLK - 4, 120);
    WR_BE16(h + BLK - 6, 248);
    WR_BE16(h + BLK - 8, 504);
    WR_BE16(h + 14, 1); // depth
    WR_BE32(h + 16, 1); // root
    WR_BE32(h + 24, 1); // first leaf
    WR_BE32(h + 28, 1); // last leaf
    WR_BE16(h + 32, BLK); // node size
    WR_BE16(h + 34, 37); // longest key
    WR_BE32(h + 36, CAT_LEN);
    leaf[8] = 0xFF; // ndType: leaf
    leaf[9] = 1;
    int n = 0;
    size_t at = put_folder(leaf, &n, 14, 1, "Test", 2);
    if (o.second)
        at = put_folder(leaf, &n, at, 2, "Old", FOLDER_ID + 9);
    if (o.system || o.second)
        at = put_folder(leaf, &n, at, 2, "SF", FOLDER_ID);
    if (o.system) {
        at = put_file(leaf, &n, at, FOLDER_ID, "F", "FNDR", 20, 0);
        at = put_file(leaf, &n, at, FOLDER_ID, "S", "zsys", 21, rsrc);
    }
    WR_BE32(h + 20, (uint32_t)n);
    if (o.second) {
        // Its System and Finder, in a second leaf.
        uint8_t *l2 = leaf + BLK;
        WR_BE32(leaf, 2); // fLink
        WR_BE32(l2 + 4, 1); // bLink
        WR_BE32(h + 28, 2);
        l2[8] = 0xFF;
        l2[9] = 1;
        int k = 0;
        at = put_file(l2, &k, 14, FOLDER_ID + 9, "F", "FNDR", 30, 0);
        put_file(l2, &k, at, FOLDER_ID + 9, "S", "zsys", 31, rsrc);
        WR_BE32(h + 20, (uint32_t)(n + k));
    }
    memcpy(v + VOL - 2 * BLK, m, BLK); // the alternate MDB
}

static const volume_opts_t with_system = {.system = true, .boot_res = true};
static const volume_opts_t data_only = {0};

// A partition map entry.
static void put_pm(uint8_t *e, uint32_t n, uint32_t start, uint32_t blocks, const char *type) {
    WR_BE16(e, APM_SIG_PM);
    WR_BE32(e + APM_OFF_MAP_BLKCNT, n);
    WR_BE32(e + APM_OFF_PY_START, start);
    WR_BE32(e + APM_OFF_PART_BLKCNT, blocks);
    memcpy(e + APM_OFF_TYPE, type, strlen(type));
}

// A partitioned disk of PART_AT + 800 blocks around a volume; `type3` adds an entry (NULL: none).
#define DISK (VOL + PART_AT * BLK)
static uint8_t *make_disk(volume_opts_t o, const char *type3) {
    uint8_t *d = calloc(1, DISK);
    WR_BE16(d, DDM_SIG_ER);
    WR_BE16(d + DDM_OFF_BLK_SIZE, BLK);
    put_pm(d + BLK, type3 ? 3 : 2, 1, 63, "Apple_partition_map");
    put_pm(d + 2 * BLK, type3 ? 3 : 2, PART_AT, 800, "Apple_HFS");
    if (type3)
        put_pm(d + 3 * BLK, 3, 64, 32, type3);
    make_volume(d + PART_AT * BLK, o);
    return d;
}

// ---- Recovery ----------------------------------------------------------------

static char g_note[FORMAT_NOTE_MAX];

// Recover the `len` bytes at `d`: the whole result (free it) and its length,
// or NULL when nothing was changed.
static uint8_t *recovered(const uint8_t *d, size_t len, size_t *out_len) {
    source_t *src = source_memory(d, len, false, "test");
    source_t *r = image_recover(src, g_note, sizeof g_note);
    uint8_t *all = NULL;
    *out_len = 0;
    if (r) {
        *out_len = (size_t)source_size(r);
        all = malloc(*out_len);
        ASSERT_EQ_INT(source_read_exact(r, 0, all, *out_len), 0);
    }
    source_release(r);
    source_release(src);
    return all;
}

// The recovery of `d` is exactly `want`, and says something with `word` in it.
static void expect_result(const uint8_t *d, size_t len, const uint8_t *want, size_t want_len, const char *word) {
    size_t n;
    uint8_t *got = recovered(d, len, &n);
    ASSERT_TRUE(got != NULL);
    ASSERT_EQ_INT(n, want_len);
    ASSERT_TRUE(memcmp(got, want, n) == 0);
    ASSERT_TRUE(strstr(g_note, word) != NULL);
    free(got);
}

static void expect_untouched(const uint8_t *d, size_t len) {
    size_t n;
    ASSERT_TRUE(recovered(d, len, &n) == NULL);
}

TEST(test_sound_images_are_untouched) {
    uint8_t *v = malloc(VOL);
    make_volume(v, with_system);
    expect_untouched(v, VOL);
    ASSERT_TRUE(!g_note[0]);
    // A data disk without boot blocks, or without a system, is no broken startup disk.
    make_volume(v, data_only);
    expect_untouched(v, VOL);
    memset(v, 0, 1024);
    expect_untouched(v, VOL);
    ASSERT_TRUE(!g_note[0]);
    uint8_t *d = make_disk(with_system, "Apple_Driver43");
    expect_untouched(d, DISK);
    ASSERT_TRUE(!g_note[0]);
    free(d);
    free(v);
}

TEST(test_boot_signature) {
    uint8_t *v = malloc(VOL), *want = malloc(VOL);
    make_volume(want, with_system);
    memcpy(v, want, VOL);
    memset(v, 0, 2);
    expect_result(v, VOL, want, VOL, "startup signature");
    // Without the System's copy too: nothing else is needed.
    make_volume(want, (volume_opts_t){.system = true});
    memcpy(v, want, VOL);
    memset(v, 0, 2);
    expect_result(v, VOL, want, VOL, "startup signature");
    free(v);
    free(want);
}

TEST(test_boot_blocks_from_the_system_file) {
    uint8_t *v = malloc(VOL), *want = malloc(VOL);
    make_volume(want, with_system);
    memcpy(v, want, VOL);
    memset(v, 0, 1024);
    want[600] = 0xC3; // the resource's copy, not the volume's old one
    expect_result(v, VOL, want, VOL, "copy in its System file");
    // A System without them: said, and left alone.
    make_volume(v, (volume_opts_t){.system = true});
    memset(v, 0, 1024);
    expect_untouched(v, VOL);
    ASSERT_TRUE(strstr(g_note, "cannot start") != NULL);
    free(v);
    free(want);
}

TEST(test_blessed_folder) {
    uint8_t *v = malloc(VOL), *want = malloc(VOL);
    make_volume(want, with_system);
    memcpy(v, want, VOL);
    WR_BE32(v + 1024 + MDB_OFF_FNDR_INFO, 0);
    expect_result(v, VOL, want, VOL, "only one it has");
    // A folder that is gone counts as none.
    WR_BE32(v + 1024 + MDB_OFF_FNDR_INFO, 999);
    expect_untouched(v, VOL); // boot blocks and a named folder: not looked into
    memset(v, 0, 2);
    expect_result(v, VOL, want, VOL, "only one it has");
    // Two of them: not ours to choose.
    make_volume(v, (volume_opts_t){.system = true, .second = true, .boot_res = true});
    expect_untouched(v, VOL);
    ASSERT_TRUE(strstr(g_note, "2 System Folders") != NULL);
    free(v);
    free(want);
}

TEST(test_volume_header) {
    uint8_t *v = malloc(VOL), *want = malloc(VOL);
    make_volume(want, with_system);
    memcpy(v, want, VOL);
    memset(v + 1024, 0, 2);
    expect_result(v, VOL, want, VOL, "signature");
    // The whole header gone: the alternate, marked for the File Manager's check.
    memset(v + 1024, 0, BLK);
    WR_BE16(want + 1024 + MDB_OFF_ATRB, 0);
    expect_result(v, VOL, want, VOL, "spare copy");
    // Both gone: no volume, and nothing invented.
    memset(v + VOL - 2 * BLK, 0, BLK);
    expect_untouched(v, VOL);
    free(v);
    free(want);
}

TEST(test_volume_without_a_map) {
    uint8_t *d = make_disk(with_system, NULL), *want = malloc(VOL);
    make_volume(want, with_system);
    memset(d + BLK, 0, 63 * BLK);
    expect_result(d, DISK, want, VOL, "49152 bytes into the image");
    // The map there, but its HFS entry points elsewhere.
    put_pm(d + BLK, 2, 1, 63, "Apple_partition_map");
    put_pm(d + 2 * BLK, 2, 5, 800, "Apple_HFS");
    expect_result(d, DISK, want, VOL, "partition map");
    // Behind an odd number of foreign bytes.
    uint8_t *j = malloc(VOL + 131);
    memset(j, 0x11, 131);
    memcpy(j + 131, want, VOL);
    expect_result(j, VOL + 131, want, VOL, "131 bytes into the image");
    // A volume whose catalog does not read is not claimed.
    memset(j + 131 + (FIRST + 1) * BLK, 0xEE, BLK);
    expect_untouched(j, VOL + 131);
    free(j);
    free(d);
    free(want);
}

TEST(test_foreign_disks_are_untouched) {
    // A/UX: its disc has a system and no boot blocks, and is meant to.
    uint8_t *d = make_disk(with_system, "Apple_UNIX_SVR2");
    memset(d + PART_AT * BLK, 0, 1024);
    expect_untouched(d, DISK);
    ASSERT_TRUE(!g_note[0]);
    // A PC disk, whatever lies in it.
    memset(d, 0, 64 * BLK);
    d[510] = 0x55;
    d[511] = 0xAA;
    expect_untouched(d, DISK);
    ASSERT_TRUE(!g_note[0]);
    // Noise.
    for (size_t i = 0; i < DISK; i++)
        d[i] = (uint8_t)(i * 2654435761u >> 13);
    expect_untouched(d, DISK);
    free(d);
}

TEST(test_floppy_sizes) {
    uint8_t *v = calloc(1, VOL + 700), *want = malloc(VOL);
    make_volume(want, with_system);
    memcpy(v, want, VOL);
    expect_result(v, VOL + 700, want, VOL, "700 extra bytes");
    // Cut short, the alternate MDB with the rest.
    expect_result(v, VOL - 5000, want, VOL, "cut short by 5000 bytes");
    free(v);
    free(want);
}

// A partitioned disk whose file ends inside the volume gets its length back,
// and is told of only when files were in the missing part.
TEST(test_disk_cut_short) {
    uint8_t *d = make_disk(with_system, NULL);
    const size_t cut = DISK - 50 * BLK;
    uint8_t *bitmap = d + (PART_AT + 3) * BLK;
    memset(bitmap, 0xFF, 5); // blocks 0..39 in use, all in what is left
    uint8_t *want = malloc(DISK);
    memcpy(want, d, DISK);
    size_t n;
    uint8_t *got = recovered(d, cut, &n);
    ASSERT_TRUE(got != NULL);
    ASSERT_EQ_INT(n, DISK);
    ASSERT_TRUE(memcmp(got, want, DISK) == 0); // zeros, and the alternate MDB
    ASSERT_TRUE(!g_note[0]);
    free(got);
    bitmap[(NBLKS - 1) / 8] |= 0x80u >> (NBLKS - 1) % 8; // and the last one
    memcpy(want, d, DISK);
    expect_result(d, cut, want, DISK, "cut short by 25600 bytes");
    free(want);
    free(d);
}

// A volume that cannot be used is told of, and left as it is.
TEST(test_unusable_volumes) {
    uint8_t *v = malloc(VOL);
    make_volume(v, with_system);
    WR_BE16(v + 1024 + MDB_OFF_NM_RT_DIRS, 1);
    memset(v + (FIRST + 1) * BLK, 0, BLK); // the catalog's records
    expect_untouched(v, VOL);
    ASSERT_TRUE(strstr(g_note, "is damaged") != NULL);
    // Only its end.
    make_volume(v, with_system);
    expect_untouched(v + 100 * BLK, VOL - 100 * BLK);
    ASSERT_TRUE(strstr(g_note, "only the end of the disk “Test”") != NULL);
    // An empty volume is no damaged one.
    make_volume(v, data_only);
    memset(v + (FIRST + 1) * BLK, 0, BLK);
    expect_untouched(v, VOL);
    ASSERT_TRUE(!g_note[0]);
    free(v);
}

TEST(test_raw_cd_sectors) {
    uint8_t *v = malloc(VOL), *raw = calloc(200, 2448);
    make_volume(v, with_system);
    static const struct {
        uint32_t stride, skip;
        uint8_t mode;
    } shapes[] = {
        {2352, 16, 1},
        {2352, 24, 2},
        {2448, 16, 1}
    };
    for (size_t s = 0; s < 3; s++) {
        memset(raw, 0, 200u * 2448);
        for (uint32_t i = 0; i < VOL / 2048; i++) {
            uint8_t *q = raw + i * shapes[s].stride;
            memset(q + 1, 0xFF, 10);
            q[15] = shapes[s].mode;
            memcpy(q + shapes[s].skip, v + i * 2048, 2048);
        }
        source_t *src = source_memory(raw, (size_t)(VOL / 2048) * shapes[s].stride, false, "raw");
        format_unwrapped_t u;
        format_unwrap(src, NULL, &u);
        ASSERT_TRUE(strcmp(u.chain, "cdraw") == 0);
        ASSERT_EQ_INT(source_size(u.data), VOL);
        uint8_t *all = malloc(VOL);
        ASSERT_EQ_INT(source_read_exact(u.data, 0, all, VOL), 0);
        ASSERT_TRUE(memcmp(all, v, VOL) == 0);
        ASSERT_EQ_INT(source_read_exact(u.data, 2047, all, 5000), 0); // across sectors
        ASSERT_TRUE(memcmp(all, v + 2047, 5000) == 0);
        free(all);
        format_unwrapped_free(&u);
        source_release(src);
    }
    free(raw);
    free(v);
}

// Every field of the headers the search trusts, set to extreme values: any
// answer will do, a crash or a stray read will not.
TEST(test_mutated_headers) {
    static const uint8_t values[] = {0x00, 0x01, 0x7F, 0x80, 0xFF};
    uint8_t *d = make_disk(with_system, NULL);
    const size_t vol = PART_AT * BLK;
    const struct {
        size_t at, len;
    } areas[] = {
        {0,                       32 },
        {BLK,                     100},
        {vol,                     16 },
        {vol + 1024,              170},
        {vol + FIRST * BLK,       48 },
        {vol + (FIRST + 1) * BLK, BLK},
        {vol + 14 * BLK,          16 },
        {vol + 14 * BLK + 1284,   50 },
    };
    for (int state = 0; state < 2; state++) {
        memset(d + vol, 0, 2 + (state ? 1022 : 0)); // the damage that makes it look
        for (size_t a = 0; a < sizeof areas / sizeof areas[0]; a++)
            for (size_t i = 0; i < areas[a].len; i++)
                for (size_t k = 0; k < sizeof values; k++) {
                    uint8_t was = d[areas[a].at + i];
                    d[areas[a].at + i] = values[k];
                    source_t *src = source_memory(d, DISK, false, "m");
                    source_t *r = image_recover(src, g_note, sizeof g_note);
                    uint8_t b[2048];
                    if (r)
                        source_read_exact(r, 0, b, sizeof b);
                    source_release(r);
                    source_release(src);
                    d[areas[a].at + i] = was;
                }
    }
    free(d);
}

int main(void) {
    RUN(test_sound_images_are_untouched);
    RUN(test_boot_signature);
    RUN(test_boot_blocks_from_the_system_file);
    RUN(test_blessed_folder);
    RUN(test_volume_header);
    RUN(test_volume_without_a_map);
    RUN(test_foreign_disks_are_untouched);
    RUN(test_floppy_sizes);
    RUN(test_disk_cut_short);
    RUN(test_unusable_volumes);
    RUN(test_raw_cd_sectors);
    RUN(test_mutated_headers);
    return 0;
}
