// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Storage engine unit tests (delta-file model)

#include "source.h"
#include "status.h"
#include "storage.h"
#include "test_assert.h"

#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#define SANDBOX_DIR   "_test_sandbox"
#define BASE_FILE     SANDBOX_DIR "/disk.img"
#define DELTA_FILE    SANDBOX_DIR "/disk.img.delta"
#define JOURNAL_FILE  SANDBOX_DIR "/disk.img.journal"
#define BASE2_FILE    SANDBOX_DIR "/disk2.img"
#define DELTA2_FILE   SANDBOX_DIR "/disk2.img.delta"
#define JOURNAL2_FILE SANDBOX_DIR "/disk2.img.journal"
#define STATE_FILE    SANDBOX_DIR "/state.bin"
#define TEST_BLOCKS   128

#define ASSERT_OK(expr)        ASSERT_EQ_INT(STATUS_OK, (expr))
#define ASSERT_ERR(expr, code) ASSERT_EQ_INT((code), (expr))

// ============================================================================
// Helpers
// ============================================================================

static void cleanup_dir(const char *path) {
    DIR *dir = opendir(path);
    if (!dir) {
        remove(path);
        return;
    }
    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char child[1024];
        snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
        cleanup_dir(child);
    }
    closedir(dir);
    rmdir(path);
}

static void setup_sandbox(void) {
    cleanup_dir(SANDBOX_DIR);
    if (mkdir(SANDBOX_DIR, 0777) != 0) {
        /* Tolerate EEXIST: a stale sandbox left by an interrupted prior run
         * (where cleanup_dir couldn't remove the directory) is fine as long
         * as it's a directory we can write into.  Per-test files use fixed
         * names and get overwritten unconditionally, so stale contents at
         * this point don't affect subsequent test logic. */
        int saved_errno = errno;
        struct stat st;
        if (saved_errno != EEXIST || stat(SANDBOX_DIR, &st) != 0 || !S_ISDIR(st.st_mode)) {
            fprintf(stderr, "setup_sandbox: mkdir(%s) failed: %s\n", SANDBOX_DIR, strerror(saved_errno));
            ASSERT_TRUE(0);
        }
    }
}

// Base sources opened by make_config: storage takes its own reference, so
// the test's are dropped when the sandbox goes.
static source_t *g_bases[128];
static int g_n_bases;

static void teardown_sandbox(void) {
    while (g_n_bases > 0)
        source_release(g_bases[--g_n_bases]);
    cleanup_dir(SANDBOX_DIR);
}

// Create a base image file filled with a pattern.
// Each block: byte[i] = (base_salt + lba + i) % 256
static void create_base_image(const char *path, uint64_t blocks, uint8_t base_salt) {
    FILE *f = fopen(path, "wb");
    ASSERT_TRUE(f != NULL);
    uint8_t buf[STORAGE_BLOCK_SIZE];
    for (uint64_t lba = 0; lba < blocks; lba++) {
        for (size_t i = 0; i < STORAGE_BLOCK_SIZE; i++)
            buf[i] = (uint8_t)(base_salt + lba + i);
        ASSERT_TRUE(fwrite(buf, STORAGE_BLOCK_SIZE, 1, f) == 1);
    }
    fclose(f);
}

static storage_config_t make_config(const char *base, const char *delta, const char *journal, uint64_t blocks) {
    storage_config_t config = {0};
    // The base is a byte source; a path with no file (a brand-new image)
    // is no base, as a missing base file always was.
    config.base = base ? source_host(base, NULL) : NULL;
    if (config.base && g_n_bases < (int)(sizeof(g_bases) / sizeof(g_bases[0])))
        g_bases[g_n_bases++] = config.base;
    config.delta_path = delta;
    config.journal_path = journal;
    config.block_count = blocks;
    config.block_size = STORAGE_BLOCK_SIZE;
    return config;
}

static void fill_block(size_t lba, uint8_t salt, uint8_t *buffer) {
    for (size_t i = 0; i < STORAGE_BLOCK_SIZE; i++)
        buffer[i] = (uint8_t)(salt + lba + i);
}

static void expect_block(size_t lba, uint8_t salt, const uint8_t *buffer) {
    for (size_t i = 0; i < STORAGE_BLOCK_SIZE; i++)
        ASSERT_TRUE(buffer[i] == (uint8_t)(salt + lba + i));
}

static int file_write_cb(void *ctx, const void *data, size_t size) {
    FILE *f = (FILE *)ctx;
    return (fwrite(data, 1, size, f) == size) ? 0 : -1;
}

static int file_read_cb(void *ctx, void *data, size_t size) {
    FILE *f = (FILE *)ctx;
    size_t r = fread(data, 1, size, f);
    return (int)r;
}

// ============================================================================
// Tests
// ============================================================================

TEST(storage_invalid_arguments) {
    setup_sandbox();
    create_base_image(BASE_FILE, TEST_BLOCKS, 0x00);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, TEST_BLOCKS);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));

    uint8_t buffer[STORAGE_BLOCK_SIZE];
    memset(buffer, 0xAA, sizeof(buffer));

    ASSERT_ERR(storage_read_block(NULL, 0, buffer), STATUS_E_INVAL);
    ASSERT_ERR(storage_write_block(NULL, 0, buffer), STATUS_E_INVAL);
    ASSERT_ERR(storage_read_block(storage, 1, buffer), STATUS_E_INVAL); // unaligned
    ASSERT_ERR(storage_write_block(storage, STORAGE_BLOCK_SIZE / 2, buffer), STATUS_E_INVAL);
    ASSERT_ERR(storage_checkpoint(NULL, NULL), STATUS_E_INVAL);
    ASSERT_ERR(storage_save_state(NULL, NULL, file_write_cb), STATUS_E_INVAL);
    ASSERT_ERR(storage_load_state(NULL, NULL, file_read_cb), STATUS_E_INVAL);

    ASSERT_OK(storage_delete(storage));

    storage_t *dummy = NULL;
    storage_config_t bad = make_config(NULL, DELTA_FILE, JOURNAL_FILE, TEST_BLOCKS);
    // A NULL base is allowed (new image with no base), but NULL delta is not
    bad.delta_path = NULL;
    ASSERT_ERR(storage_new(&bad, &dummy), STATUS_E_INVAL);
    bad = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, 0);
    ASSERT_ERR(storage_new(&bad, &dummy), STATUS_E_INVAL);

    teardown_sandbox();
}

TEST(storage_basic_read_write) {
    setup_sandbox();
    uint8_t base_salt = 0x55;
    create_base_image(BASE_FILE, TEST_BLOCKS, base_salt);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, TEST_BLOCKS);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));

    // Read unmodified block — should come from base image
    uint8_t buffer[STORAGE_BLOCK_SIZE];
    ASSERT_OK(storage_read_block(storage, 0, buffer));
    expect_block(0, base_salt, buffer);

    // Write a block — should be readable with new data
    fill_block(3, 0x11, buffer);
    ASSERT_OK(storage_write_block(storage, 3 * STORAGE_BLOCK_SIZE, buffer));

    uint8_t verify[STORAGE_BLOCK_SIZE];
    ASSERT_OK(storage_read_block(storage, 3 * STORAGE_BLOCK_SIZE, verify));
    expect_block(3, 0x11, verify);

    // Unmodified block still reads from base
    ASSERT_OK(storage_read_block(storage, 5 * STORAGE_BLOCK_SIZE, verify));
    expect_block(5, base_salt, verify);

    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

TEST(storage_state_roundtrip) {
    setup_sandbox();
    create_base_image(BASE_FILE, TEST_BLOCKS, 0x00);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, TEST_BLOCKS);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));

    // Write some blocks
    uint8_t buffer[STORAGE_BLOCK_SIZE];
    for (size_t lba = 0; lba < 8; lba++) {
        fill_block(lba, 0x20, buffer);
        ASSERT_OK(storage_write_block(storage, lba * STORAGE_BLOCK_SIZE, buffer));
    }

    // Save state to file
    FILE *state = fopen(STATE_FILE, "wb+");
    ASSERT_TRUE(state != NULL);
    ASSERT_OK(storage_save_state(storage, state, file_write_cb));
    fclose(state);
    ASSERT_OK(storage_delete(storage));

    // Load state into a fresh storage instance
    create_base_image(BASE2_FILE, TEST_BLOCKS, 0x00);
    storage_config_t config2 = make_config(BASE2_FILE, DELTA2_FILE, JOURNAL2_FILE, TEST_BLOCKS);
    storage_t *reloaded = NULL;
    ASSERT_OK(storage_new(&config2, &reloaded));
    state = fopen(STATE_FILE, "rb");
    ASSERT_TRUE(state != NULL);
    ASSERT_OK(storage_load_state(reloaded, state, file_read_cb));
    fclose(state);

    // Verify written blocks
    for (size_t lba = 0; lba < 8; lba++) {
        ASSERT_OK(storage_read_block(reloaded, lba * STORAGE_BLOCK_SIZE, buffer));
        expect_block(lba, 0x20, buffer);
    }

    ASSERT_OK(storage_delete(reloaded));
    teardown_sandbox();
}

TEST(storage_delta_persistence) {
    // Verify that closing and reopening preserves modified blocks
    setup_sandbox();
    create_base_image(BASE_FILE, TEST_BLOCKS, 0xAA);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, TEST_BLOCKS);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));

    // Write a block and commit
    uint8_t buffer[STORAGE_BLOCK_SIZE];
    fill_block(7, 0x30, buffer);
    ASSERT_OK(storage_write_block(storage, 7 * STORAGE_BLOCK_SIZE, buffer));
    ASSERT_OK(storage_clear_rollback(storage)); // commit

    ASSERT_OK(storage_delete(storage));

    // Reopen — modified block should persist from delta
    storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));

    uint8_t verify[STORAGE_BLOCK_SIZE];
    ASSERT_OK(storage_read_block(storage, 7 * STORAGE_BLOCK_SIZE, verify));
    expect_block(7, 0x30, verify);

    // Unmodified block still reads from base
    ASSERT_OK(storage_read_block(storage, 0, verify));
    expect_block(0, 0xAA, verify);

    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

TEST(storage_rollback) {
    setup_sandbox();
    create_base_image(BASE_FILE, TEST_BLOCKS, 0xBB);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, TEST_BLOCKS);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));

    // Write block 5, commit
    uint8_t block[STORAGE_BLOCK_SIZE];
    fill_block(5, 0x10, block);
    ASSERT_OK(storage_write_block(storage, 5 * STORAGE_BLOCK_SIZE, block));
    ASSERT_OK(storage_clear_rollback(storage)); // commit

    // Overwrite block 5 (uncommitted — preimage captured in journal)
    fill_block(5, 0x40, block);
    ASSERT_OK(storage_write_block(storage, 5 * STORAGE_BLOCK_SIZE, block));

    // Current read should show new data
    uint8_t verify[STORAGE_BLOCK_SIZE];
    ASSERT_OK(storage_read_block(storage, 5 * STORAGE_BLOCK_SIZE, verify));
    expect_block(5, 0x40, verify);

    // Rollback should restore committed data
    ASSERT_OK(storage_apply_rollback(storage));
    ASSERT_OK(storage_read_block(storage, 5 * STORAGE_BLOCK_SIZE, verify));
    expect_block(5, 0x10, verify);

    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// A committed block is never overwritten where the commit has it: its first
// rewrite after a commit moves its cluster to another slot, further ones go
// there, and once a commit is published the slots only older ones named are
// used again, so rewriting the same blocks over many saves does not grow the
// delta.  The journal gets one record per commit and nothing between.
TEST(storage_rewrites_reuse_slots) {
    setup_sandbox();
    create_base_image(BASE_FILE, TEST_BLOCKS, 0x21);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, TEST_BLOCKS);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    // A commit takes a checkpoint stream or goes through clear_rollback.
    ASSERT_ERR(storage_checkpoint(storage, NULL), STATUS_E_INVAL);

    uint8_t block[STORAGE_BLOCK_SIZE], verify[STORAGE_BLOCK_SIZE];
    struct stat st;
    off_t meta = 0;
    ASSERT_TRUE(stat(DELTA_FILE, &st) == 0);
    meta = st.st_size;
    const off_t slot = 64 * STORAGE_BLOCK_SIZE;
    for (uint32_t round = 0; round < 20; round++) {
        off_t journal = 0;
        ASSERT_TRUE(stat(JOURNAL_FILE, &st) == 0);
        journal = st.st_size;
        for (uint8_t again = 0; again < 3; again++) {
            fill_block(9, (uint8_t)(round * 3 + again), block);
            ASSERT_OK(storage_write_block(storage, 9 * STORAGE_BLOCK_SIZE, block));
            fill_block(100, (uint8_t)(round * 3 + again), block); // the other cluster: the run goes out
            ASSERT_OK(storage_write_block(storage, 100 * STORAGE_BLOCK_SIZE, block));
        }
        fill_block(10 + round, 0x77, block); // a neighbour, which the next move copies
        ASSERT_OK(storage_write_block(storage, (10 + round) * STORAGE_BLOCK_SIZE, block));
        ASSERT_TRUE(stat(JOURNAL_FILE, &st) == 0 && st.st_size == journal);
        ASSERT_OK(storage_clear_rollback(storage));
        ASSERT_TRUE(stat(JOURNAL_FILE, &st) == 0 && st.st_size > journal);
        storage_published(storage);
        // Two clusters: this commit's slots, the last one's, and the ones being written
        ASSERT_TRUE(stat(DELTA_FILE, &st) == 0 && st.st_size <= meta + 6 * slot);
    }
    // Uncommitted rewrites go away; the last commit is there
    fill_block(9, 0xEE, block);
    ASSERT_OK(storage_write_block(storage, 9 * STORAGE_BLOCK_SIZE, block));
    ASSERT_OK(storage_apply_rollback(storage));
    for (int reopened = 0; reopened < 2; reopened++) {
        ASSERT_OK(storage_read_block(storage, 9 * STORAGE_BLOCK_SIZE, verify));
        expect_block(9, 19 * 3 + 2, verify);
        for (uint32_t round = 0; round < 20; round++) {
            ASSERT_OK(storage_read_block(storage, (10 + round) * STORAGE_BLOCK_SIZE, verify));
            expect_block(10 + round, 0x77, verify);
        }
        ASSERT_OK(storage_read_block(storage, 40 * STORAGE_BLOCK_SIZE, verify));
        expect_block(40, 0x21, verify); // never written: the base
        ASSERT_OK(storage_delete(storage));
        ASSERT_OK(storage_new(&config, &storage));
    }
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// Commits not yet published stay reachable by generation, the published one
// is the oldest kept, and returning to one drops those after it.
TEST(storage_rollback_to_a_kept_commit) {
    setup_sandbox();
    create_base_image(BASE_FILE, TEST_BLOCKS, 0x21);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, TEST_BLOCKS);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    uint8_t block[STORAGE_BLOCK_SIZE], verify[STORAGE_BLOCK_SIZE];
    uint64_t last = 0;
    for (uint8_t gen = 1; gen <= 6; gen++) {
        fill_block(9, gen, block);
        ASSERT_OK(storage_write_block(storage, 9 * STORAGE_BLOCK_SIZE, block));
        ASSERT_OK(storage_clear_rollback(storage));
        ASSERT_EQ_INT(gen, (int)storage_generation(storage));
        if (gen == 3)
            storage_published(storage); // 4, 5 and 6: saves whose files never landed
    }
    ASSERT_ERR(storage_has_commit(DELTA_FILE, JOURNAL_FILE, 2, &last), STATUS_E_INVAL);
    ASSERT_EQ_INT(6, (int)last);
    ASSERT_ERR(storage_has_commit(DELTA_FILE, JOURNAL_FILE, 7, &last), STATUS_E_INVAL);
    for (uint64_t gen = 3; gen <= 6; gen++)
        ASSERT_OK(storage_has_commit(DELTA_FILE, JOURNAL_FILE, gen, &last));
    ASSERT_ERR(storage_rollback_to(storage, 2), STATUS_E_INVAL);
    ASSERT_OK(storage_read_block(storage, 9 * STORAGE_BLOCK_SIZE, verify));
    expect_block(9, 6, verify);
    ASSERT_OK(storage_delete(storage));

    ASSERT_OK(storage_new(&config, &storage)); // the last one, and back to 3
    ASSERT_EQ_INT(6, (int)storage_generation(storage));
    ASSERT_OK(storage_rollback_to(storage, 3));
    ASSERT_OK(storage_read_block(storage, 9 * STORAGE_BLOCK_SIZE, verify));
    expect_block(9, 3, verify);
    ASSERT_ERR(storage_has_commit(DELTA_FILE, JOURNAL_FILE, 4, &last), STATUS_E_INVAL);
    fill_block(9, 0x44, block); // generation 4 again, another one
    ASSERT_OK(storage_write_block(storage, 9 * STORAGE_BLOCK_SIZE, block));
    ASSERT_OK(storage_clear_rollback(storage));
    ASSERT_OK(storage_delete(storage));
    ASSERT_OK(storage_new(&config, &storage));
    ASSERT_EQ_INT(4, (int)storage_generation(storage));
    ASSERT_OK(storage_read_block(storage, 9 * STORAGE_BLOCK_SIZE, verify));
    expect_block(9, 0x44, verify);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// --- Variable block size -------------------------------------------------
// The engine is block-size-agnostic: 512 (flat disks), 532 (Lisa ProFile:
// 512 data + 20 inline tag), or any multiple of 4 in [512, STORAGE_MAX_BLOCK_SIZE].
// The delta's data area follows the runtime block_size, and the size is recorded in the delta header so a reopen
// self-describes its geometry.

// Create a base image of `blocks` blocks of `bsize` bytes; byte[i] = salt+lba+i.
static void create_base_image_bs(const char *path, uint64_t blocks, uint32_t bsize, uint8_t salt) {
    FILE *f = fopen(path, "wb");
    ASSERT_TRUE(f != NULL);
    uint8_t buf[STORAGE_MAX_BLOCK_SIZE];
    for (uint64_t lba = 0; lba < blocks; lba++) {
        for (uint32_t i = 0; i < bsize; i++)
            buf[i] = (uint8_t)(salt + lba + i);
        ASSERT_TRUE(fwrite(buf, bsize, 1, f) == 1);
    }
    fclose(f);
}

static void fill_block_bs(size_t lba, uint32_t bsize, uint8_t salt, uint8_t *buffer) {
    for (uint32_t i = 0; i < bsize; i++)
        buffer[i] = (uint8_t)(salt + lba + i);
}

static void expect_block_bs(size_t lba, uint32_t bsize, uint8_t salt, const uint8_t *buffer) {
    for (uint32_t i = 0; i < bsize; i++)
        ASSERT_TRUE(buffer[i] == (uint8_t)(salt + lba + i));
}

// Round-trip read/write + commit/reopen at a given non-default block size.
static void run_block_size_roundtrip(uint32_t bsize) {
    const uint64_t blocks = 16;
    const uint8_t base_salt = 0x55;
    setup_sandbox();
    create_base_image_bs(BASE_FILE, blocks, bsize, base_salt);

    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    config.block_size = bsize;
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));

    uint8_t buffer[STORAGE_MAX_BLOCK_SIZE];
    uint8_t verify[STORAGE_MAX_BLOCK_SIZE];

    // Unmodified block comes from the base image.
    ASSERT_OK(storage_read_block(storage, 0, buffer));
    expect_block_bs(0, bsize, base_salt, buffer);

    // Write block 4 (offset = 4 * bsize), read it back.
    fill_block_bs(4, bsize, 0x11, buffer);
    ASSERT_OK(storage_write_block(storage, (size_t)4 * bsize, buffer));
    ASSERT_OK(storage_read_block(storage, (size_t)4 * bsize, verify));
    expect_block_bs(4, bsize, 0x11, verify);

    // Commit, overwrite, then roll back to the committed value.
    ASSERT_OK(storage_clear_rollback(storage));
    fill_block_bs(4, bsize, 0x99, buffer);
    ASSERT_OK(storage_write_block(storage, (size_t)4 * bsize, buffer));
    ASSERT_OK(storage_read_block(storage, (size_t)4 * bsize, verify));
    expect_block_bs(4, bsize, 0x99, verify);
    ASSERT_OK(storage_apply_rollback(storage));
    ASSERT_OK(storage_read_block(storage, (size_t)4 * bsize, verify));
    expect_block_bs(4, bsize, 0x11, verify);

    ASSERT_OK(storage_delete(storage));

    // Reopen — the delta header records block_size, so the modified block
    // persists and unmodified blocks still read from the base.
    storage = NULL;
    config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    config.block_size = bsize;
    ASSERT_OK(storage_new(&config, &storage));
    ASSERT_OK(storage_read_block(storage, (size_t)4 * bsize, verify));
    expect_block_bs(4, bsize, 0x11, verify);
    ASSERT_OK(storage_read_block(storage, 0, verify));
    expect_block_bs(0, bsize, base_salt, verify);

    // A delta written at one block size must be rejected when reopened with a
    // different one (the header validates block_size).
    ASSERT_OK(storage_delete(storage));
    storage = NULL;
    config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    config.block_size = (bsize == STORAGE_BLOCK_SIZE) ? 532 : STORAGE_BLOCK_SIZE;
    ASSERT_ERR(storage_new(&config, &storage), STATUS_E_INVAL);

    teardown_sandbox();
}

TEST(storage_block_size_532) {
    // The Lisa ProFile geometry: 512 data + 20 inline tag.
    run_block_size_roundtrip(532);
}

TEST(storage_block_size_other) {
    // A non-512, non-532 size proves the engine is not special-cased to either.
    run_block_size_roundtrip(1024);
}

TEST(storage_block_size_validation) {
    setup_sandbox();
    create_base_image_bs(BASE_FILE, 4, 512, 0x00);
    storage_t *storage = NULL;

    // Too small, too large, or not a multiple of 4 are all rejected.
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, 4);
    config.block_size = 256; // < 512
    ASSERT_ERR(storage_new(&config, &storage), STATUS_E_INVAL);
    config.block_size = STORAGE_MAX_BLOCK_SIZE + 4; // > max
    ASSERT_ERR(storage_new(&config, &storage), STATUS_E_INVAL);
    config.block_size = 530; // not a multiple of 4
    ASSERT_ERR(storage_new(&config, &storage), STATUS_E_INVAL);

    teardown_sandbox();
}

// ============================================================================
// storage_save_state run coalescing
// ============================================================================
//
// storage_save_state batches contiguous same-source blocks into one read
// instead of doing a seek+read per block.  storage_read_block still walks a
// block at a time and is untouched by that change, so it serves as an
// independent oracle: the streamed bytes must equal the per-block reads
// concatenated, for every arrangement of base/delta/zero runs.

// Stream `storage` to STATE_FILE, then assert the result is byte-identical to
// block-by-block storage_read_block output.  Also asserts the stream is
// emitted as one record per block, which the checkpoint format requires.
static uint64_t g_stream_records;

static int counting_write_cb(void *ctx, const void *data, size_t size) {
    g_stream_records++;
    return file_write_cb(ctx, data, size);
}

static void assert_stream_matches_per_block(storage_t *storage, uint64_t blocks, uint32_t bsize) {
    FILE *state = fopen(STATE_FILE, "wb");
    ASSERT_TRUE(state != NULL);
    g_stream_records = 0;
    ASSERT_OK(storage_save_state(storage, state, counting_write_cb));
    fclose(state);

    // One callback per block: storage_load_state reads the checkpoint stream a
    // block at a time and its reader asserts each record's exact size.
    ASSERT_EQ_INT((int)blocks, (int)g_stream_records);

    state = fopen(STATE_FILE, "rb");
    ASSERT_TRUE(state != NULL);
    uint8_t *want = malloc(bsize);
    uint8_t *got = malloc(bsize);
    ASSERT_TRUE(want != NULL && got != NULL);
    for (uint64_t lba = 0; lba < blocks; lba++) {
        ASSERT_OK(storage_read_block(storage, (size_t)lba * bsize, want));
        ASSERT_TRUE(fread(got, 1, bsize, state) == bsize);
        ASSERT_TRUE(memcmp(want, got, bsize) == 0);
    }
    // Nothing beyond the last block.
    ASSERT_TRUE(fread(got, 1, 1, state) == 0);
    free(want);
    free(got);
    fclose(state);
}

// Write a spread of blocks chosen to exercise every run shape: a leading
// unmodified run, isolated modified blocks, a modified run longer than one
// staging chunk, an alternating stretch, and a modified final block.
static void write_run_pattern(storage_t *storage, uint64_t blocks, uint32_t bsize) {
    uint8_t *buf = malloc(bsize);
    ASSERT_TRUE(buf != NULL);

    // Isolated singles surrounded by base-sourced blocks.
    const uint64_t singles[] = {1, 7, 100, 4095, 4096, 8191, 8192, 8193};
    for (size_t i = 0; i < sizeof(singles) / sizeof(singles[0]); i++) {
        if (singles[i] >= blocks)
            continue;
        fill_block_bs((size_t)singles[i], bsize, 0x30, buf);
        ASSERT_OK(storage_write_block(storage, (size_t)singles[i] * bsize, buf));
    }

    // A modified run longer than one staging chunk (4 MB / bsize blocks), so
    // the run must be split across chunks and rejoined without a gap.
    uint64_t run_start = 9000;
    uint64_t run_end = run_start + 10000;
    if (run_end > blocks)
        run_end = blocks;
    for (uint64_t lba = run_start; lba < run_end; lba++) {
        fill_block_bs((size_t)lba, bsize, 0x40, buf);
        ASSERT_OK(storage_write_block(storage, (size_t)lba * bsize, buf));
    }

    // Alternating modified/unmodified — every run is length 1.
    for (uint64_t lba = 200; lba < 400 && lba < blocks; lba += 2) {
        fill_block_bs((size_t)lba, bsize, 0x50, buf);
        ASSERT_OK(storage_write_block(storage, (size_t)lba * bsize, buf));
    }

    // First and last block modified — the boundaries of the walk.
    fill_block_bs(0, bsize, 0x60, buf);
    ASSERT_OK(storage_write_block(storage, 0, buf));
    fill_block_bs((size_t)(blocks - 1), bsize, 0x60, buf);
    ASSERT_OK(storage_write_block(storage, (size_t)(blocks - 1) * bsize, buf));

    free(buf);
}

TEST(storage_save_state_run_patterns) {
    setup_sandbox();
    // 20000 blocks x 512 B is ~10 MB, spanning several 4 MB staging chunks.
    const uint64_t blocks = 20000;
    create_base_image_bs(BASE_FILE, blocks, STORAGE_BLOCK_SIZE, 0x11);

    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));

    // Fully unmodified: one enormous base-sourced run.
    assert_stream_matches_per_block(storage, blocks, STORAGE_BLOCK_SIZE);

    write_run_pattern(storage, blocks, STORAGE_BLOCK_SIZE);
    assert_stream_matches_per_block(storage, blocks, STORAGE_BLOCK_SIZE);

    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

TEST(storage_save_state_runs_532) {
    // 532 does not divide the staging chunk evenly, so the chunk holds a
    // partial-block remainder that must never be streamed.
    setup_sandbox();
    const uint64_t blocks = 20000;
    create_base_image_bs(BASE_FILE, blocks, 532, 0x22);

    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    config.block_size = 532;
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));

    write_run_pattern(storage, blocks, 532);
    assert_stream_matches_per_block(storage, blocks, 532);

    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

TEST(storage_save_state_no_base) {
    // No base file: unmodified blocks are the zero source, so runs alternate
    // between zeros and the delta with no file behind the zeros.
    setup_sandbox();
    const uint64_t blocks = 12000;
    storage_config_t config = make_config(NULL, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));

    write_run_pattern(storage, blocks, STORAGE_BLOCK_SIZE);
    assert_stream_matches_per_block(storage, blocks, STORAGE_BLOCK_SIZE);

    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

TEST(storage_save_state_short_base) {
    // A base shorter than the declared geometry, ending mid-block.  Blocks
    // past EOF read as zeros, and the trailing partial block must read as all
    // zeros too rather than leaking the bytes that are present.
    setup_sandbox();
    const uint64_t blocks = 12000;
    const uint64_t base_blocks = 5000;
    create_base_image_bs(BASE_FILE, base_blocks, STORAGE_BLOCK_SIZE, 0x33);
    // Chop the last block in half so the base ends mid-block.
    ASSERT_TRUE(truncate(BASE_FILE, (off_t)((base_blocks - 1) * STORAGE_BLOCK_SIZE + 200)) == 0);

    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));

    assert_stream_matches_per_block(storage, blocks, STORAGE_BLOCK_SIZE);
    write_run_pattern(storage, blocks, STORAGE_BLOCK_SIZE);
    assert_stream_matches_per_block(storage, blocks, STORAGE_BLOCK_SIZE);

    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// A consolidated restore writes the delta a run at a time.  Into a storage
// whose delta already holds clusters in scattered slots (the last cluster
// given the first slot), the target positions jump backwards and forwards,
// and the disk spans several staging chunks: every block must still land
// where it belongs.
TEST(storage_load_state_runs) {
    setup_sandbox();
    const uint64_t blocks = 20000;
    create_base_image_bs(BASE_FILE, blocks, STORAGE_BLOCK_SIZE, 0x11);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    write_run_pattern(storage, blocks, STORAGE_BLOCK_SIZE);
    FILE *state = fopen(STATE_FILE, "wb");
    ASSERT_TRUE(state != NULL);
    ASSERT_OK(storage_save_state(storage, state, file_write_cb));
    fclose(state);

    create_base_image_bs(BASE2_FILE, blocks, STORAGE_BLOCK_SIZE, 0x77);
    storage_config_t config2 = make_config(BASE2_FILE, DELTA2_FILE, JOURNAL2_FILE, blocks);
    storage_t *reloaded = NULL;
    ASSERT_OK(storage_new(&config2, &reloaded));
    uint8_t buf[STORAGE_BLOCK_SIZE];
    const uint64_t scattered[] = {blocks - 1, 5000, 12345, 3};
    for (size_t i = 0; i < sizeof(scattered) / sizeof(scattered[0]); i++) {
        fill_block_bs((size_t)scattered[i], STORAGE_BLOCK_SIZE, 0x99, buf);
        ASSERT_OK(storage_write_block(reloaded, (size_t)scattered[i] * STORAGE_BLOCK_SIZE, buf));
    }
    state = fopen(STATE_FILE, "rb");
    ASSERT_TRUE(state != NULL);
    ASSERT_OK(storage_load_state(reloaded, state, file_read_cb));
    fclose(state);

    uint8_t want[STORAGE_BLOCK_SIZE];
    for (uint64_t lba = 0; lba < blocks; lba++) {
        ASSERT_OK(storage_read_block(storage, (size_t)lba * STORAGE_BLOCK_SIZE, want));
        ASSERT_OK(storage_read_block(reloaded, (size_t)lba * STORAGE_BLOCK_SIZE, buf));
        ASSERT_TRUE(memcmp(want, buf, STORAGE_BLOCK_SIZE) == 0);
    }

    ASSERT_OK(storage_delete(storage));
    ASSERT_OK(storage_delete(reloaded));
    teardown_sandbox();
}

// A consolidated restore onto the base the state was saved from writes only
// the blocks that differ from it: the delta stays the size of the changes,
// not of the disk (restoring a Save State of a machine with a large disk
// must not cost the whole disk in the browser's storage).
TEST(storage_load_state_writes_only_changes) {
    setup_sandbox();
    const uint64_t blocks = 20000;
    create_base_image_bs(BASE_FILE, blocks, STORAGE_BLOCK_SIZE, 0x11);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    uint8_t buf[STORAGE_BLOCK_SIZE];
    const uint64_t changed[] = {0, 2, 3, 9999, blocks - 1};
    for (size_t i = 0; i < sizeof(changed) / sizeof(changed[0]); i++) {
        fill_block_bs((size_t)changed[i], STORAGE_BLOCK_SIZE, 0x5A, buf);
        ASSERT_OK(storage_write_block(storage, (size_t)changed[i] * STORAGE_BLOCK_SIZE, buf));
    }
    FILE *state = fopen(STATE_FILE, "wb");
    ASSERT_TRUE(state != NULL);
    ASSERT_OK(storage_save_state(storage, state, file_write_cb));
    fclose(state);

    // Restore onto the same base, into a fresh delta.
    storage_config_t config2 = make_config(BASE_FILE, DELTA2_FILE, JOURNAL2_FILE, blocks);
    storage_t *reloaded = NULL;
    ASSERT_OK(storage_new(&config2, &reloaded));
    state = fopen(STATE_FILE, "rb");
    ASSERT_TRUE(state != NULL);
    ASSERT_OK(storage_load_state(reloaded, state, file_read_cb));
    fclose(state);

    uint8_t want[STORAGE_BLOCK_SIZE];
    for (uint64_t lba = 0; lba < blocks; lba++) {
        ASSERT_OK(storage_read_block(storage, (size_t)lba * STORAGE_BLOCK_SIZE, want));
        ASSERT_OK(storage_read_block(reloaded, (size_t)lba * STORAGE_BLOCK_SIZE, buf));
        ASSERT_TRUE(memcmp(want, buf, STORAGE_BLOCK_SIZE) == 0);
    }
    ASSERT_OK(storage_delete(reloaded));

    // A tenth of the disk is generous for five changed blocks (their
    // clusters plus the header and tables).
    struct stat st;
    ASSERT_TRUE(stat(DELTA2_FILE, &st) == 0);
    ASSERT_TRUE((uint64_t)st.st_size < blocks * STORAGE_BLOCK_SIZE / 10);

    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// ---- 64-bit offsets and the journal ---------------------------------------

// A block past 2 GiB of the delta is written and read back where it
// belongs.  On wasm32 -- the shipping build -- the (long) seek wrapped at
// 2 GiB and the block landed elsewhere with no error; natively long is 64
// bits and this passes either way, so the wasm32 tier is what tests it.
TEST(storage_block_past_2gib) {
    setup_sandbox();
    const uint64_t blocks = 6u * 1024u * 1024u; // 3 GiB, blank: no base file
    storage_config_t config = make_config(NULL, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));

    const size_t far = 5u * 1000u * 1000u; // 2.56 GB in: past 2^31, inside 2^32
    uint8_t block[STORAGE_BLOCK_SIZE], verify[STORAGE_BLOCK_SIZE];
    fill_block(far, 0x5A, block);
    ASSERT_OK(storage_write_block(storage, far * STORAGE_BLOCK_SIZE, block));
    fill_block(0, 0x33, block);
    ASSERT_OK(storage_write_block(storage, 0, block));

    ASSERT_OK(storage_read_block(storage, far * STORAGE_BLOCK_SIZE, verify));
    expect_block(far, 0x5A, verify);
    ASSERT_OK(storage_read_block(storage, 0, verify));
    expect_block(0, 0x33, verify);

    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

static long file_size(const char *path) {
    struct stat st;
    ASSERT_TRUE(stat(path, &st) == 0);
    return (long)st.st_size;
}

// A version-2 delta as earlier builds wrote it: no log mark, tables rewritten
// in place, preimages in the journal.  Two 64-block clusters.  At commit
// `gen` blocks 0..7 (slot 1) held salt 0x10 and block 3 has been overwritten
// since; the commit after it, whose data (blocks 8..15 with salt 0x20, and
// blocks 70..79 in slot 2) is all in the file, was cut short with its first
// `cut` metadata writes done: the current bitmap, the committed bitmap, the
// current table, the committed table, the header.
static void write_legacy_delta(int cut) {
    const size_t bm = TEST_BLOCKS / 8, data = 512;
    uint8_t *f = calloc(1, data + 2 * 32768);
    ASSERT_TRUE(f != NULL);
    memcpy(f, "GSDL\2", 5);
    f[8] = TEST_BLOCKS;
    f[17] = 2; // 512
    f[20] = 64;
    f[24] = 2; // clusters
    f[32] = f[48] = 1; // slots
    f[56] = 7; // generation
    uint8_t *bits[2] = {f + 64, f + 64 + bm};
    uint32_t *table[2] = {(uint32_t *)(void *)(f + 64 + 2 * bm), (uint32_t *)(void *)(f + 64 + 2 * bm + 8)};
    for (int i = 0; i < 2; i++) {
        bits[i][0] = 0xFF;
        table[i][0] = 1;
    }
    for (size_t lba = 0; lba < 16; lba++)
        fill_block(lba, lba == 3 || lba >= 8 ? 0x20 : 0x10, f + data + lba * STORAGE_BLOCK_SIZE);
    for (size_t lba = 70; lba < 80; lba++)
        fill_block(lba, 0x20, f + data + 32768 + (lba - 64) * STORAGE_BLOCK_SIZE);
    for (int i = 0; i < 2; i++) {
        if (cut > i)
            bits[i][1] = 0xFF, bits[i][8] = 0xC0, bits[i][9] = 0xFF;
        if (cut > 2 + i)
            table[i][1] = 2;
    }
    if (cut > 4) {
        f[32] = f[48] = 2;
        f[56] = 8;
    }
    FILE *d = fopen(DELTA_FILE, "wb");
    ASSERT_TRUE(d != NULL && fwrite(f, data + 32768 + 16 * STORAGE_BLOCK_SIZE, 1, d) == 1);
    fclose(d);
    free(f);
    uint8_t entry[4 + STORAGE_BLOCK_SIZE] = {3};
    fill_block(3, 0x10, entry + 4);
    FILE *j = fopen(JOURNAL_FILE, "wb");
    ASSERT_TRUE(j != NULL);
    ASSERT_TRUE(cut > 4 || fwrite(entry, sizeof entry, 1, j) == 1);
    fclose(j);
}

// Open the legacy delta twice and check it is at the old commit or the new.
static void expect_legacy(bool new_state) {
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, TEST_BLOCKS);
    uint8_t v[STORAGE_BLOCK_SIZE];
    for (int round = 0; round < 2; round++) {
        storage_t *storage = NULL;
        ASSERT_OK(storage_new(&config, &storage));
        ASSERT_EQ_INT(new_state ? 8 : 7, (int)storage_generation(storage));
        ASSERT_EQ_INT(0, file_size(JOURNAL_FILE));
        for (size_t lba = 0; lba < TEST_BLOCKS; lba++) {
            ASSERT_OK(storage_read_block(storage, lba * STORAGE_BLOCK_SIZE, v));
            bool now = new_state && (lba == 3 || (lba >= 8 && lba < 16) || (lba >= 70 && lba < 80));
            expect_block(lba, now ? 0x20 : lba < 8 ? 0x10 : 0xBB, v);
        }
        ASSERT_OK(storage_delete(storage));
    }
}

// An earlier build's delta opens at its last commit, the blocks overwritten
// since put back from the journal's preimages; one whose commit was cut short
// opens too: at the new commit when the current tables were already written,
// whose data is all there.  (With the committed bitmap written and the
// current table not, only blocks in clusters the old commit had no slot for
// can be told from the old commit's.)
TEST(storage_legacy_delta_recovers) {
    setup_sandbox();
    create_base_image(BASE_FILE, TEST_BLOCKS, 0xBB);
    static const struct {
        int cut;
        bool new_state;
    } cases[] = {
        {0, false},
        {1, false},
        {3, true },
        {4, true },
        {5, true }
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        write_legacy_delta(cases[i].cut);
        expect_legacy(cases[i].new_state);
    }
    // The committed bitmap alone: opens, the old commit's blocks right
    write_legacy_delta(2);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, TEST_BLOCKS);
    storage_t *storage = NULL;
    uint8_t v[STORAGE_BLOCK_SIZE];
    ASSERT_OK(storage_new(&config, &storage));
    for (size_t lba = 0; lba < 80; lba += lba == 7 ? 63 : 1) {
        ASSERT_OK(storage_read_block(storage, lba * STORAGE_BLOCK_SIZE, v));
        expect_block(lba, lba < 8 ? 0x10 : 0xBB, v);
    }
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// A journal entry naming a block the device does not have, or cut off
// mid-entry, ends an earlier build's journal: the entries before it still
// roll back.
TEST(storage_legacy_journal_damaged_tail_is_dropped) {
    setup_sandbox();
    create_base_image(BASE_FILE, TEST_BLOCKS, 0xBB);
    for (int partial = 0; partial < 2; partial++) {
        write_legacy_delta(0);
        long delta_before = file_size(DELTA_FILE);
        FILE *j = fopen(JOURNAL_FILE, "ab");
        ASSERT_TRUE(j != NULL);
        uint8_t entry[4 + STORAGE_BLOCK_SIZE] = {partial ? 5 : 0, partial ? 0 : 4};
        ASSERT_TRUE(fwrite(entry, partial ? 10 : sizeof entry, 1, j) == 1);
        fclose(j);
        expect_legacy(false);
        ASSERT_TRUE(file_size(DELTA_FILE) <= delta_before);
    }
    teardown_sandbox();
}

// ---- Delta v2: cluster-indexed, compact ------------------------------------

// The browser charges a file's logical length, so the delta must grow with
// what was written, not with the highest block written: the last sector of
// a 2 GiB disk costs the metadata plus one 32 KB slot.
TEST(storage_v2_last_block_is_one_slot) {
    setup_sandbox();
    const uint64_t blocks = 4u * 1024u * 1024u; // 2 GiB of 512 B
    storage_config_t config = make_config(NULL, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    long meta = file_size(DELTA_FILE);
    // Header + two 512 KiB bitmaps + two 256 KiB tables, sector-rounded.
    ASSERT_TRUE(meta < 2 * 1024 * 1024);

    uint8_t block[STORAGE_BLOCK_SIZE], verify[STORAGE_BLOCK_SIZE];
    fill_block(blocks - 2, 0x71, block);
    ASSERT_OK(storage_write_block(storage, (size_t)(blocks - 2) * STORAGE_BLOCK_SIZE, block));
    ASSERT_OK(storage_clear_rollback(storage));
    ASSERT_TRUE(file_size(DELTA_FILE) <= meta + 32 * 1024);
    ASSERT_OK(storage_read_block(storage, (size_t)(blocks - 2) * STORAGE_BLOCK_SIZE, verify));
    expect_block(blocks - 2, 0x71, verify);
    // A neighbour in the same cluster was never written: it still reads as
    // the (absent) base, not as whatever the slot holds.
    ASSERT_OK(storage_read_block(storage, (size_t)(blocks - 3) * STORAGE_BLOCK_SIZE, verify));
    for (size_t i = 0; i < STORAGE_BLOCK_SIZE; i++)
        ASSERT_TRUE(verify[i] == 0);
    ASSERT_OK(storage_delete(storage));

    // Reopened, it is still there.
    storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    ASSERT_OK(storage_read_block(storage, (size_t)(blocks - 2) * STORAGE_BLOCK_SIZE, verify));
    expect_block(blocks - 2, 0x71, verify);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// Slots allocated after the last commit are discarded wholesale by a
// rollback: the file is truncated back, and those blocks read the base again.
TEST(storage_v2_rollback_truncates_new_slots) {
    setup_sandbox();
    const uint64_t blocks = 64 * 1024;
    create_base_image(BASE_FILE, blocks, 0x21);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    uint8_t block[STORAGE_BLOCK_SIZE], verify[STORAGE_BLOCK_SIZE];
    fill_block(10, 0x10, block);
    ASSERT_OK(storage_write_block(storage, 10 * STORAGE_BLOCK_SIZE, block));
    ASSERT_OK(storage_clear_rollback(storage));
    long committed = file_size(DELTA_FILE);

    // Post-commit: a new cluster far away, and an overwrite of block 10.
    for (uint64_t lba = 50000; lba < 50200; lba++) {
        fill_block(lba, 0x55, block);
        ASSERT_OK(storage_write_block(storage, lba * STORAGE_BLOCK_SIZE, block));
    }
    fill_block(10, 0x66, block);
    ASSERT_OK(storage_write_block(storage, 10 * STORAGE_BLOCK_SIZE, block));
    long grown = file_size(DELTA_FILE);
    ASSERT_TRUE(grown > committed + 32 * 1024);

    // Cut back to the end of the committed slot (the committed file may end
    // inside it, where its last written block ends).
    ASSERT_OK(storage_apply_rollback(storage));
    ASSERT_TRUE(file_size(DELTA_FILE) <= committed + 32 * 1024);
    ASSERT_TRUE(file_size(DELTA_FILE) < grown);
    ASSERT_OK(storage_read_block(storage, 10 * STORAGE_BLOCK_SIZE, verify));
    expect_block(10, 0x10, verify); // the committed slot was not written
    ASSERT_OK(storage_read_block(storage, 50100 * STORAGE_BLOCK_SIZE, verify));
    expect_block(50100, 0x21, verify); // the base again

    // Writing after the rollback reuses the freed slot space.
    fill_block(50100, 0x77, block);
    ASSERT_OK(storage_write_block(storage, 50100 * STORAGE_BLOCK_SIZE, block));
    ASSERT_OK(storage_read_block(storage, 50100 * STORAGE_BLOCK_SIZE, verify));
    expect_block(50100, 0x77, verify);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// A crash (no rollback, no commit) reopens at the last commit: the slots
// allocated after it are cut away, as a rollback would cut them.
TEST(storage_v2_reopen_after_crash_is_committed_state) {
    setup_sandbox();
    const uint64_t blocks = 64 * 1024;
    create_base_image(BASE_FILE, blocks, 0x31);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    uint8_t block[STORAGE_BLOCK_SIZE], verify[STORAGE_BLOCK_SIZE];
    fill_block(3, 0x10, block);
    ASSERT_OK(storage_write_block(storage, 3 * STORAGE_BLOCK_SIZE, block));
    ASSERT_OK(storage_clear_rollback(storage));
    long committed = file_size(DELTA_FILE);
    fill_block(40000, 0x44, block);
    ASSERT_OK(storage_write_block(storage, 40000 * STORAGE_BLOCK_SIZE, block));
    ASSERT_OK(storage_delete(storage)); // no commit: the crash

    storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    ASSERT_TRUE(file_size(DELTA_FILE) <= committed + 32 * 1024);
    ASSERT_OK(storage_read_block(storage, 3 * STORAGE_BLOCK_SIZE, verify));
    expect_block(3, 0x10, verify);
    ASSERT_OK(storage_read_block(storage, 40000 * STORAGE_BLOCK_SIZE, verify));
    expect_block(40000, 0x31, verify);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// A clean close keeps the current state: a resuming reopen reads the
// writes made since the last commit, a rollback after it still returns to
// that commit, and a plain reopen of a cleanly closed delta is at the commit.
TEST(storage_v2_clean_close_resumes_current_state) {
    setup_sandbox();
    const uint64_t blocks = 64 * 1024;
    create_base_image(BASE_FILE, blocks, 0x51);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    ASSERT_TRUE(!storage_has_blocks(storage));
    uint8_t block[STORAGE_BLOCK_SIZE], verify[STORAGE_BLOCK_SIZE];
    fill_block(3, 0x10, block);
    ASSERT_OK(storage_write_block(storage, 3 * STORAGE_BLOCK_SIZE, block));
    ASSERT_OK(storage_clear_rollback(storage));
    fill_block(3, 0x11, block);
    ASSERT_OK(storage_write_block(storage, 3 * STORAGE_BLOCK_SIZE, block));
    fill_block(40001, 0x44, block);
    ASSERT_OK(storage_write_block(storage, 40001 * STORAGE_BLOCK_SIZE, block));
    ASSERT_TRUE(storage_has_blocks(storage));
    ASSERT_OK(storage_close_clean(storage));

    // Resumed: the current state, twice (the mark is cleared, and set again)
    config.resume = true;
    for (int round = 0; round < 2; round++) {
        storage = NULL;
        ASSERT_OK(storage_new(&config, &storage));
        ASSERT_OK(storage_read_block(storage, 3 * STORAGE_BLOCK_SIZE, verify));
        expect_block(3, 0x11, verify);
        ASSERT_OK(storage_read_block(storage, 40001 * STORAGE_BLOCK_SIZE, verify));
        expect_block(40001, 0x44, verify);
        ASSERT_OK(storage_close_clean(storage));
    }

    // A rollback after a resume returns to the commit
    storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    ASSERT_OK(storage_apply_rollback(storage));
    ASSERT_OK(storage_read_block(storage, 3 * STORAGE_BLOCK_SIZE, verify));
    expect_block(3, 0x10, verify);
    ASSERT_OK(storage_read_block(storage, 40001 * STORAGE_BLOCK_SIZE, verify));
    expect_block(40001, 0x51, verify);
    fill_block(40001, 0x45, block);
    ASSERT_OK(storage_write_block(storage, 40001 * STORAGE_BLOCK_SIZE, block));
    ASSERT_OK(storage_close_clean(storage));

    // Not asked to resume: the last commit, and the mark is gone, so a
    // resume after it is at the commit too
    config.resume = false;
    storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    ASSERT_OK(storage_read_block(storage, 40001 * STORAGE_BLOCK_SIZE, verify));
    expect_block(40001, 0x51, verify);
    ASSERT_OK(storage_delete(storage));
    config.resume = true;
    storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    ASSERT_OK(storage_read_block(storage, 40001 * STORAGE_BLOCK_SIZE, verify));
    expect_block(40001, 0x51, verify);
    ASSERT_OK(storage_read_block(storage, 3 * STORAGE_BLOCK_SIZE, verify));
    expect_block(3, 0x10, verify);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// A version-1 delta (LBA-positioned, written by earlier builds) still opens,
// reads and takes writes.
TEST(storage_v1_delta_still_opens) {
    setup_sandbox();
    const uint64_t blocks = TEST_BLOCKS;
    create_base_image(BASE_FILE, blocks, 0x41);
    // Hand-build a v1 delta: 24-byte header, two bitmaps, block area.
    size_t bm = (size_t)((blocks + 7) / 8);
    FILE *f = fopen(DELTA_FILE, "wb");
    ASSERT_TRUE(f != NULL);
    uint8_t hdr[24] = {'G', 'S', 'D', 'L', 1, 0, 0, 0};
    uint64_t bc = blocks;
    uint32_t bs = STORAGE_BLOCK_SIZE;
    memcpy(hdr + 8, &bc, 8);
    memcpy(hdr + 16, &bs, 4);
    ASSERT_TRUE(fwrite(hdr, sizeof(hdr), 1, f) == 1);
    uint8_t *bits = calloc(1, bm);
    bits[9 / 8] |= 1u << (9 % 8);
    ASSERT_TRUE(fwrite(bits, bm, 1, f) == 1);
    ASSERT_TRUE(fwrite(bits, bm, 1, f) == 1);
    free(bits);
    uint8_t block[STORAGE_BLOCK_SIZE], verify[STORAGE_BLOCK_SIZE];
    fill_block(9, 0x99, block);
    ASSERT_TRUE(fseek(f, (long)(24 + 2 * bm + 9 * STORAGE_BLOCK_SIZE), SEEK_SET) == 0);
    ASSERT_TRUE(fwrite(block, sizeof(block), 1, f) == 1);
    fclose(f);

    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    ASSERT_OK(storage_read_block(storage, 9 * STORAGE_BLOCK_SIZE, verify));
    expect_block(9, 0x99, verify);
    ASSERT_OK(storage_read_block(storage, 8 * STORAGE_BLOCK_SIZE, verify));
    expect_block(8, 0x41, verify);
    fill_block(9, 0x12, block); // committed: then rolled back
    ASSERT_OK(storage_write_block(storage, 9 * STORAGE_BLOCK_SIZE, block));
    fill_block(100, 0x13, block);
    ASSERT_OK(storage_write_block(storage, 100 * STORAGE_BLOCK_SIZE, block));
    ASSERT_OK(storage_read_block(storage, 100 * STORAGE_BLOCK_SIZE, verify));
    expect_block(100, 0x13, verify);
    ASSERT_OK(storage_apply_rollback(storage));
    ASSERT_OK(storage_read_block(storage, 9 * STORAGE_BLOCK_SIZE, verify));
    expect_block(9, 0x99, verify);
    ASSERT_OK(storage_read_block(storage, 100 * STORAGE_BLOCK_SIZE, verify));
    expect_block(100, 0x41, verify);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// A source that passes reads through to its parent and counts them.
static int g_base_reads;
static int64_t counting_base_read(source_t *s, uint64_t off, void *buf, size_t len) {
    g_base_reads++;
    return source_read(s->ctx, off, buf, len);
}
static uint64_t counting_base_size(source_t *s) {
    return source_size(s->ctx);
}
static const char *counting_base_key(source_t *s) {
    return source_key(s->ctx);
}
static source_tier_t counting_base_tier(source_t *s) {
    return source_tier(s->ctx);
}
static void counting_base_close(source_t *s) {
    (void)s; // the parent reference is the source's own
}
static const source_ops_t counting_base_ops = {counting_base_read, counting_base_size, counting_base_key,
                                               counting_base_tier, counting_base_close};

// storage_read_blocks over the whole disk, and over windows that start and
// end inside modified and unmodified runs, returns what storage_read_block
// returns block by block.
static void assert_read_blocks_matches_per_block(storage_t *storage, uint64_t blocks) {
    size_t size = (size_t)blocks * STORAGE_BLOCK_SIZE;
    uint8_t *want = malloc(size), *got = malloc(size);
    ASSERT_TRUE(want != NULL && got != NULL);
    for (uint64_t lba = 0; lba < blocks; lba++)
        ASSERT_OK(storage_read_block(storage, (size_t)lba * STORAGE_BLOCK_SIZE, want + lba * STORAGE_BLOCK_SIZE));
    ASSERT_OK(storage_read_blocks(storage, 0, got, (size_t)blocks));
    ASSERT_TRUE(memcmp(want, got, size) == 0);
    static const uint64_t starts[] = {0, 1, 6, 199, 250, 4095, 8190, 8999, 18999};
    for (size_t i = 0; i < sizeof(starts) / sizeof(starts[0]); i++) {
        if (starts[i] >= blocks)
            continue;
        uint64_t n = blocks - starts[i] < 300 ? blocks - starts[i] : 300;
        memset(got, 0xEE, size);
        ASSERT_OK(storage_read_blocks(storage, (size_t)starts[i] * STORAGE_BLOCK_SIZE, got, (size_t)n));
        ASSERT_TRUE(memcmp(want + starts[i] * STORAGE_BLOCK_SIZE, got, (size_t)n * STORAGE_BLOCK_SIZE) == 0);
    }
    // Past the end is refused, as storage_read_block refuses it.
    ASSERT_ERR(storage_read_blocks(storage, (size_t)(blocks - 1) * STORAGE_BLOCK_SIZE, got, 2), STATUS_E_RANGE);
    free(want);
    free(got);
}

TEST(storage_read_blocks_matches_per_block) {
    const uint64_t blocks = 20000;
    // A full base, modified in runs, singles and alternating blocks.
    setup_sandbox();
    create_base_image_bs(BASE_FILE, blocks, STORAGE_BLOCK_SIZE, 0x11);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    assert_read_blocks_matches_per_block(storage, blocks);
    write_run_pattern(storage, blocks, STORAGE_BLOCK_SIZE);
    assert_read_blocks_matches_per_block(storage, blocks);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();

    // A base that ends mid-block: the partial block and everything past it
    // read as zeros.
    setup_sandbox();
    create_base_image_bs(BASE_FILE, 5000, STORAGE_BLOCK_SIZE, 0x33);
    ASSERT_TRUE(truncate(BASE_FILE, (off_t)(4999 * STORAGE_BLOCK_SIZE + 200)) == 0);
    config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    ASSERT_OK(storage_new(&config, &storage));
    assert_read_blocks_matches_per_block(storage, blocks);
    write_run_pattern(storage, blocks, STORAGE_BLOCK_SIZE);
    assert_read_blocks_matches_per_block(storage, blocks);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();

    // No base at all.
    setup_sandbox();
    config = make_config(NULL, DELTA_FILE, JOURNAL_FILE, blocks);
    ASSERT_OK(storage_new(&config, &storage));
    write_run_pattern(storage, blocks, STORAGE_BLOCK_SIZE);
    assert_read_blocks_matches_per_block(storage, blocks);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// An unmodified run is one read of the base, however many blocks it spans
// (a disk image converted or exported reads its file in large pieces).
TEST(storage_read_blocks_one_base_read_per_run) {
    setup_sandbox();
    const uint64_t blocks = 2048;
    create_base_image_bs(BASE_FILE, blocks, STORAGE_BLOCK_SIZE, 0x21);
    source_t *host = source_host(BASE_FILE, NULL);
    ASSERT_TRUE(host != NULL);
    storage_config_t config = make_config(NULL, DELTA_FILE, JOURNAL_FILE, blocks);
    config.base = peel_source_new(&counting_base_ops, host, host);
    source_release(host);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    source_release(config.base); // storage holds its own reference
    uint8_t *buf = malloc(blocks * STORAGE_BLOCK_SIZE);
    ASSERT_TRUE(buf != NULL);
    g_base_reads = 0;
    ASSERT_OK(storage_read_blocks(storage, 0, buf, (size_t)blocks));
    ASSERT_EQ_INT(1, g_base_reads);
    expect_block(1000, 0x21, buf + 1000 * STORAGE_BLOCK_SIZE);
    // One modified block in the middle splits the run in two.
    fill_block(1000, 0x55, buf);
    ASSERT_OK(storage_write_block(storage, 1000 * STORAGE_BLOCK_SIZE, buf));
    g_base_reads = 0;
    ASSERT_OK(storage_read_blocks(storage, 0, buf, (size_t)blocks));
    ASSERT_EQ_INT(2, g_base_reads);
    expect_block(1000, 0x55, buf + 1000 * STORAGE_BLOCK_SIZE);
    expect_block(1001, 0x21, buf + 1001 * STORAGE_BLOCK_SIZE);
    free(buf);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// A consolidated restore compares each incoming block with the base a run at
// a time: one base read per staging chunk, not one per block.  Under
// WasmFS/OPFS each read is a call to the browser's storage thread, and a
// read per block made loading a saved checkpoint of a 10 MB disk take most
// of a minute.
TEST(storage_load_state_one_base_read_per_run) {
    setup_sandbox();
    const uint64_t blocks = 2048;
    create_base_image_bs(BASE_FILE, blocks, STORAGE_BLOCK_SIZE, 0x21);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    write_run_pattern(storage, blocks, STORAGE_BLOCK_SIZE);
    FILE *state = fopen(STATE_FILE, "wb");
    ASSERT_TRUE(state != NULL);
    ASSERT_OK(storage_save_state(storage, state, file_write_cb));
    fclose(state);

    source_t *host = source_host(BASE_FILE, NULL);
    ASSERT_TRUE(host != NULL);
    storage_config_t config2 = make_config(NULL, DELTA2_FILE, JOURNAL2_FILE, blocks);
    config2.base = peel_source_new(&counting_base_ops, host, host);
    source_release(host);
    storage_t *reloaded = NULL;
    ASSERT_OK(storage_new(&config2, &reloaded));
    source_release(config2.base); // storage holds its own reference
    state = fopen(STATE_FILE, "rb");
    ASSERT_TRUE(state != NULL);
    g_base_reads = 0;
    ASSERT_OK(storage_load_state(reloaded, state, file_read_cb));
    fclose(state);
    ASSERT_EQ_INT(1, g_base_reads); // 1 MB of disk: one staging chunk

    uint8_t want[STORAGE_BLOCK_SIZE], got[STORAGE_BLOCK_SIZE];
    for (uint64_t lba = 0; lba < blocks; lba++) {
        ASSERT_OK(storage_read_block(storage, (size_t)lba * STORAGE_BLOCK_SIZE, want));
        ASSERT_OK(storage_read_block(reloaded, (size_t)lba * STORAGE_BLOCK_SIZE, got));
        ASSERT_TRUE(memcmp(want, got, STORAGE_BLOCK_SIZE) == 0);
    }
    ASSERT_OK(storage_delete(storage));
    ASSERT_OK(storage_delete(reloaded));
    teardown_sandbox();
}

// The same restore onto a base shorter than the disk that ends mid-block,
// over several staging chunks: past the base, and in its partial last block,
// the base compares as zeros, as storage_read_block reads it there.
TEST(storage_load_state_short_base) {
    setup_sandbox();
    const uint64_t blocks = 20000;
    const uint64_t base_blocks = 9000;
    create_base_image_bs(BASE_FILE, base_blocks, STORAGE_BLOCK_SIZE, 0x33);
    ASSERT_TRUE(truncate(BASE_FILE, (off_t)((base_blocks - 1) * STORAGE_BLOCK_SIZE + 200)) == 0);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    write_run_pattern(storage, blocks, STORAGE_BLOCK_SIZE);
    FILE *state = fopen(STATE_FILE, "wb");
    ASSERT_TRUE(state != NULL);
    ASSERT_OK(storage_save_state(storage, state, file_write_cb));
    fclose(state);

    storage_config_t config2 = make_config(BASE_FILE, DELTA2_FILE, JOURNAL2_FILE, blocks);
    storage_t *reloaded = NULL;
    ASSERT_OK(storage_new(&config2, &reloaded));
    state = fopen(STATE_FILE, "rb");
    ASSERT_TRUE(state != NULL);
    ASSERT_OK(storage_load_state(reloaded, state, file_read_cb));
    fclose(state);

    uint8_t want[STORAGE_BLOCK_SIZE], got[STORAGE_BLOCK_SIZE];
    for (uint64_t lba = 0; lba < blocks; lba++) {
        ASSERT_OK(storage_read_block(storage, (size_t)lba * STORAGE_BLOCK_SIZE, want));
        ASSERT_OK(storage_read_block(reloaded, (size_t)lba * STORAGE_BLOCK_SIZE, got));
        ASSERT_TRUE(memcmp(want, got, STORAGE_BLOCK_SIZE) == 0);
    }
    ASSERT_OK(storage_delete(storage));
    ASSERT_OK(storage_delete(reloaded));
    teardown_sandbox();
}

// A base that fails every read touching blocks [g_bad_lo, g_bad_hi) with
// -EIO, as a corrupt compressed chunk or a host I/O error fails it, and
// serves the parent's bytes everywhere else.
static uint64_t g_bad_lo, g_bad_hi;
static int64_t failing_base_read(source_t *s, uint64_t off, void *buf, size_t len) {
    uint64_t lo = g_bad_lo * STORAGE_BLOCK_SIZE, hi = g_bad_hi * STORAGE_BLOCK_SIZE;
    if (len && off < hi && off + len > lo)
        return -EIO;
    return source_read(s->ctx, off, buf, len);
}
static const source_ops_t failing_base_ops = {failing_base_read, counting_base_size, counting_base_key,
                                              counting_base_tier, counting_base_close};

static storage_t *open_failing_base(uint64_t blocks, uint64_t bad_lo, uint64_t bad_hi) {
    create_base_image_bs(BASE_FILE, blocks, STORAGE_BLOCK_SIZE, 0x29);
    source_t *host = source_host(BASE_FILE, NULL);
    ASSERT_TRUE(host != NULL);
    storage_config_t config = make_config(NULL, DELTA_FILE, JOURNAL_FILE, blocks);
    config.base = peel_source_new(&failing_base_ops, host, host);
    source_release(host);
    g_bad_lo = bad_lo;
    g_bad_hi = bad_hi;
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    source_release(config.base); // storage holds its own reference
    return storage;
}

static int null_write_cb(void *ctx, const void *data, size_t size) {
    (void)data;
    *(size_t *)ctx += size;
    return 0;
}

// A block the base holds and cannot read is an error on every read path --
// never zeros -- and its neighbours still read.
TEST(storage_unreadable_base_block_is_an_error) {
    setup_sandbox();
    const uint64_t blocks = 64;
    storage_t *storage = open_failing_base(blocks, 20, 22);
    uint8_t buf[STORAGE_BLOCK_SIZE];
    ASSERT_OK(storage_read_block(storage, 19 * STORAGE_BLOCK_SIZE, buf));
    expect_block(19, 0x29, buf);
    ASSERT_ERR(storage_read_block(storage, 20 * STORAGE_BLOCK_SIZE, buf), STATUS_E_IO);
    ASSERT_ERR(storage_read_block(storage, 21 * STORAGE_BLOCK_SIZE, buf), STATUS_E_IO);
    ASSERT_OK(storage_read_block(storage, 22 * STORAGE_BLOCK_SIZE, buf));
    expect_block(22, 0x29, buf);

    // A run read across the bad blocks fails; one beside them does not.
    uint8_t *run = malloc(blocks * STORAGE_BLOCK_SIZE);
    ASSERT_TRUE(run != NULL);
    ASSERT_ERR(storage_read_blocks(storage, 0, run, (size_t)blocks), STATUS_E_IO);
    ASSERT_OK(storage_read_blocks(storage, 0, run, 20));
    ASSERT_OK(storage_read_blocks(storage, 22 * STORAGE_BLOCK_SIZE, run, (size_t)blocks - 22));
    expect_block(30, 0x29, run + 8 * STORAGE_BLOCK_SIZE);

    // A block the guest rewrote reads from the delta, base or no base.
    fill_block(20, 0x77, buf);
    ASSERT_OK(storage_write_block(storage, 20 * STORAGE_BLOCK_SIZE, buf));
    ASSERT_OK(storage_read_block(storage, 20 * STORAGE_BLOCK_SIZE, buf));
    expect_block(20, 0x77, buf);
    ASSERT_ERR(storage_read_block(storage, 21 * STORAGE_BLOCK_SIZE, buf), STATUS_E_IO);
    free(run);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// The export / consolidated-checkpoint stream fails on an unreadable base
// block rather than embedding zeros for it, and stops there.  Once every bad
// block is covered by the delta, the stream completes.
TEST(storage_save_state_unreadable_base_fails) {
    setup_sandbox();
    const uint64_t blocks = 64;
    storage_t *storage = open_failing_base(blocks, 40, 41);
    size_t streamed = 0;
    ASSERT_ERR(storage_save_state(storage, &streamed, null_write_cb), STATUS_E_IO);
    ASSERT_TRUE(streamed <= 40 * STORAGE_BLOCK_SIZE);

    uint8_t buf[STORAGE_BLOCK_SIZE];
    fill_block(40, 0x66, buf);
    ASSERT_OK(storage_write_block(storage, 40 * STORAGE_BLOCK_SIZE, buf));
    streamed = 0;
    ASSERT_OK(storage_save_state(storage, &streamed, null_write_cb));
    ASSERT_EQ_INT((long long)(blocks * STORAGE_BLOCK_SIZE), (long long)streamed);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// Guest writes reach the delta in runs (held while the next write may join
// them): whatever is held reads back, a non-adjacent write and every barrier
// write it out, and a commit, a rollback and a reopen see the same disk as
// with every write made at once.
TEST(storage_write_runs_read_back) {
    setup_sandbox();
    const uint64_t blocks = 64 * 1024;
    create_base_image(BASE_FILE, blocks, 0x52);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    uint8_t block[STORAGE_BLOCK_SIZE], verify[STORAGE_BLOCK_SIZE];
    // A long sequential run (more than one run's worth), read back as it goes
    for (size_t lba = 100; lba < 1300; lba++) {
        fill_block(lba, 0x11, block);
        ASSERT_OK(storage_write_block(storage, lba * STORAGE_BLOCK_SIZE, block));
        if (lba % 97 == 0) {
            ASSERT_OK(storage_read_block(storage, (lba - 3) * STORAGE_BLOCK_SIZE, verify));
            expect_block(lba - 3, 0x11, verify);
        }
    }
    // Scattered writes, and one in the middle of the earlier run
    fill_block(50000, 0x22, block);
    ASSERT_OK(storage_write_block(storage, 50000 * STORAGE_BLOCK_SIZE, block));
    fill_block(700, 0x33, block);
    ASSERT_OK(storage_write_block(storage, 700 * STORAGE_BLOCK_SIZE, block));
    ASSERT_OK(storage_read_blocks(storage, 690 * STORAGE_BLOCK_SIZE, verify, 1));
    expect_block(690, 0x11, verify);
    ASSERT_OK(storage_clear_rollback(storage)); // commit

    // Uncommitted rewrites of committed blocks, then a rollback
    for (size_t lba = 200; lba < 260; lba++) {
        fill_block(lba, 0x44, block);
        ASSERT_OK(storage_write_block(storage, lba * STORAGE_BLOCK_SIZE, block));
    }
    ASSERT_OK(storage_apply_rollback(storage));
    ASSERT_OK(storage_read_block(storage, 230 * STORAGE_BLOCK_SIZE, verify));
    expect_block(230, 0x11, verify);

    // Held writes, then a save state: the stream has them
    fill_block(9000, 0x55, block);
    ASSERT_OK(storage_write_block(storage, 9000 * STORAGE_BLOCK_SIZE, block));
    FILE *f = fopen(STATE_FILE, "wb");
    ASSERT_TRUE(f != NULL);
    ASSERT_OK(storage_save_state(storage, f, file_write_cb));
    fclose(f);
    ASSERT_OK(storage_clear_rollback(storage));
    ASSERT_OK(storage_delete(storage));

    // Reopened: every write is there
    storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    const size_t probe[] = {100, 230, 699, 700, 701, 1299, 9000, 50000, 1300};
    const uint8_t salt[] = {0x11, 0x11, 0x11, 0x33, 0x11, 0x11, 0x55, 0x22, 0x52};
    for (size_t i = 0; i < sizeof(probe) / sizeof(probe[0]); i++) {
        ASSERT_OK(storage_read_block(storage, probe[i] * STORAGE_BLOCK_SIZE, verify));
        if (salt[i] == 0x52) {
            uint8_t want[STORAGE_BLOCK_SIZE];
            FILE *b = fopen(BASE_FILE, "rb");
            ASSERT_TRUE(b && fseek(b, (long)(probe[i] * STORAGE_BLOCK_SIZE), SEEK_SET) == 0);
            ASSERT_TRUE(fread(want, sizeof(want), 1, b) == 1);
            fclose(b);
            ASSERT_TRUE(memcmp(want, verify, sizeof(want)) == 0);
        } else {
            expect_block(probe[i], salt[i], verify);
        }
    }
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

#if defined(RLIMIT_FSIZE) && !defined(__EMSCRIPTEN__)
// A held run the delta will not take (here: the file may not grow) is an
// error where it is written out -- a commit -- never silent
// data loss: the run stays held, and once the file can grow it is written.
TEST(storage_write_run_failure_is_reported_and_kept) {
    setup_sandbox();
    const uint64_t blocks = 64 * 1024;
    create_base_image(BASE_FILE, blocks, 0x61);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    uint8_t block[STORAGE_BLOCK_SIZE], verify[STORAGE_BLOCK_SIZE];
    fill_block(3, 0x10, block);
    ASSERT_OK(storage_write_block(storage, 3 * STORAGE_BLOCK_SIZE, block));
    ASSERT_OK(storage_clear_rollback(storage));

    struct rlimit old;
    ASSERT_TRUE(getrlimit(RLIMIT_FSIZE, &old) == 0);
    void (*prev)(int) = signal(SIGXFSZ, SIG_IGN);
    struct rlimit lim = old;
    lim.rlim_cur = (rlim_t)file_size(DELTA_FILE);
    ASSERT_TRUE(setrlimit(RLIMIT_FSIZE, &lim) == 0);
    for (size_t lba = 40000; lba < 40008; lba++) { // a new slot, past the file's end
        fill_block(lba, 0x77, block);
        ASSERT_OK(storage_write_block(storage, lba * STORAGE_BLOCK_SIZE, block)); // (held)
    }
    // A read is served from the held run, without writing it out.
    ASSERT_OK(storage_read_block(storage, 40002 * STORAGE_BLOCK_SIZE, verify));
    expect_block(40002, 0x77, verify);
    ASSERT_TRUE(storage_clear_rollback(storage) != STATUS_OK);
    ASSERT_TRUE(setrlimit(RLIMIT_FSIZE, &old) == 0);
    signal(SIGXFSZ, prev);

    ASSERT_OK(storage_read_block(storage, 40002 * STORAGE_BLOCK_SIZE, verify));
    expect_block(40002, 0x77, verify);
    ASSERT_OK(storage_clear_rollback(storage));
    ASSERT_OK(storage_delete(storage));
    storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    ASSERT_OK(storage_read_block(storage, 40007 * STORAGE_BLOCK_SIZE, verify));
    expect_block(40007, 0x77, verify);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}
#endif

#if !defined(__EMSCRIPTEN__)
#include <sys/wait.h>
#include <time.h>
// A process rewrites committed blocks until it is SIGKILLed at a random
// moment.  Whatever reached the files, reopening gives the committed image
// back, byte for byte.
TEST(storage_kill_during_rewrite_rolls_back_to_the_commit) {
    const uint64_t blocks = 256;
    srand((unsigned)time(NULL));
    for (int iter = 0; iter < 200; iter++) {
        setup_sandbox();
        int fds[2];
        ASSERT_TRUE(pipe(fds) == 0);
        pid_t pid = fork();
        ASSERT_TRUE(pid >= 0);
        if (pid == 0) {
            close(fds[0]);
            storage_config_t config = make_config(NULL, DELTA_FILE, JOURNAL_FILE, blocks);
            storage_t *st = NULL;
            if (storage_new(&config, &st) != STATUS_OK)
                _exit(2);
            uint8_t b[STORAGE_BLOCK_SIZE];
            for (uint64_t lba = 0; lba < blocks; lba++) {
                fill_block(lba, 0x50, b);
                if (storage_write_block(st, lba * STORAGE_BLOCK_SIZE, b) != STATUS_OK)
                    _exit(2);
            }
            if (storage_clear_rollback(st) != STATUS_OK)
                _exit(2);
            if (write(fds[1], "c", 1) != 1)
                _exit(2);
            for (unsigned n = 0;; n++) {
                uint64_t lba = (uint64_t)rand() % blocks;
                fill_block(lba, (uint8_t)(0x60 + n), b);
                (void)storage_write_block(st, lba * STORAGE_BLOCK_SIZE, b);
                if (n % 7 == 0)
                    (void)storage_read_block(st, ((uint64_t)rand() % blocks) * STORAGE_BLOCK_SIZE, b);
            }
        }
        close(fds[1]);
        char c;
        ASSERT_TRUE(read(fds[0], &c, 1) == 1);
        close(fds[0]);
        usleep((useconds_t)(rand() % 3000));
        kill(pid, SIGKILL);
        int status = 0;
        waitpid(pid, &status, 0);
        ASSERT_TRUE(WIFSIGNALED(status));

        storage_config_t config = make_config(NULL, DELTA_FILE, JOURNAL_FILE, blocks);
        storage_t *st = NULL;
        ASSERT_OK(storage_new(&config, &st));
        ASSERT_EQ_INT(1, (int)storage_generation(st));
        uint8_t v[STORAGE_BLOCK_SIZE];
        for (uint64_t lba = 0; lba < blocks; lba++) {
            ASSERT_OK(storage_read_block(st, lba * STORAGE_BLOCK_SIZE, v));
            expect_block(lba, 0x50, v);
        }
        ASSERT_OK(storage_delete(st));
        teardown_sandbox();
    }
}
#endif
// A read view (what a browser of an attached disk reads) holds the disk as
// it was when taken -- base and delta, the write still held in memory
// included -- without locking the guest out: writes go on, and bump the
// change count that tells the image layer to take a new view.  A block first
// written after the view reads from the base through it.
TEST(storage_read_view_sees_the_delta_without_locking) {
    setup_sandbox();
    create_base_image(BASE_FILE, TEST_BLOCKS, 0x55);
    storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, TEST_BLOCKS);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    uint8_t buffer[STORAGE_BLOCK_SIZE];
    uint64_t c0 = storage_changes(storage);
    fill_block(3, 0x11, buffer);
    ASSERT_OK(storage_write_block(storage, 3 * STORAGE_BLOCK_SIZE, buffer));
    ASSERT_TRUE(storage_changes(storage) != c0);

    storage_export_view_t *v = storage_read_view_begin(storage);
    ASSERT_TRUE(v != NULL);
    ASSERT_EQ_INT(TEST_BLOCKS, (int)storage_view_block_count(v));
    uint64_t c1 = storage_changes(storage);
    fill_block(7, 0x22, buffer);
    ASSERT_OK(storage_write_block(storage, 7 * STORAGE_BLOCK_SIZE, buffer)); // not locked
    ASSERT_TRUE(storage_changes(storage) != c1);

    uint8_t run[8 * STORAGE_BLOCK_SIZE];
    ASSERT_OK(storage_view_read_blocks(v, 2, run, 8));
    expect_block(2, 0x55, run);
    expect_block(3, 0x11, run + STORAGE_BLOCK_SIZE); // the delta
    expect_block(7, 0x55, run + 5 * STORAGE_BLOCK_SIZE); // written since: the base
    ASSERT_ERR(storage_view_read_blocks(v, TEST_BLOCKS - 1, run, 2), STATUS_E_RANGE);
    storage_export_view_end(v);

    ASSERT_OK(storage_read_block(storage, 7 * STORAGE_BLOCK_SIZE, buffer));
    expect_block(7, 0x22, buffer);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

// A read view follows its blocks while the guest rewrites them and their old
// slots are used for others: it reads each block as it is now, never another.
TEST(storage_read_view_follows_moved_blocks) {
    setup_sandbox();
    const uint32_t blocks = 64 * 16;
    storage_config_t config = make_config(NULL, DELTA_FILE, JOURNAL_FILE, blocks);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    uint8_t b[STORAGE_BLOCK_SIZE];
    for (uint32_t lba = 0; lba < blocks; lba += 8) {
        fill_block(lba, 0x11, b);
        ASSERT_OK(storage_write_block(storage, (uint64_t)lba * STORAGE_BLOCK_SIZE, b));
    }
    ASSERT_OK(storage_clear_rollback(storage));
    storage_published(storage);
    storage_export_view_t *v = storage_read_view_begin(storage);
    ASSERT_TRUE(v != NULL);
    for (uint8_t salt = 0x12; salt < 0x20; salt++) {
        for (uint32_t c = salt % 3; c < 16; c += 3) { // other clusters each time
            fill_block(c * 64, salt, b);
            ASSERT_OK(storage_write_block(storage, (uint64_t)c * 64 * STORAGE_BLOCK_SIZE, b));
        }
        for (int committed = 0; committed < 2; committed++) {
            for (uint32_t lba = 0; lba < blocks; lba += 8) {
                ASSERT_OK(storage_view_read_blocks(v, lba, b, 1));
                // As written now, or -- held, not yet in the file -- before
                uint8_t is = (uint8_t)(b[0] - lba);
                expect_block(lba, is, b);
                ASSERT_TRUE(is >= 0x11 && is <= salt && (lba % 64 == 0 || is == 0x11));
                if (committed && lba % 64 == 0 && (lba / 64) % 3 == salt % 3)
                    ASSERT_EQ_INT(salt, is);
            }
            ASSERT_OK(storage_clear_rollback(storage));
        }
        storage_published(storage);
    }
    ASSERT_TRUE(file_size(DELTA_FILE) < 1024 * 1024 + 16 * 32768); // the old slots were used
    ASSERT_OK(storage_delete(storage));
    storage_export_view_end(v); // the view outlives the storage
    teardown_sandbox();
}

// An export's reader that writes to the disk as it goes.
typedef struct {
    storage_t *storage;
    uint32_t blocks, next;
} live_export_t;

// Check a streamed block, then rewrite, commit or roll back behind the export.
static int live_export_cb(void *ctx, const void *data, size_t size) {
    live_export_t *x = ctx;
    ASSERT_EQ_INT(STORAGE_BLOCK_SIZE, (int)size);
    uint32_t lba = x->next++;
    expect_block(lba, lba % 2 ? 0x55 : 0x11, data);
    uint8_t b[STORAGE_BLOCK_SIZE];
    for (uint32_t k = 0; k < 3; k++) {
        uint32_t at = (lba * 37 + k * 211) % x->blocks;
        fill_block(at, (uint8_t)(0x80 + lba % 64), b);
        ASSERT_OK(storage_write_block(x->storage, (uint64_t)at * STORAGE_BLOCK_SIZE, b));
    }
    if (lba % 50 == 49) {
        ASSERT_OK(lba % 100 == 99 ? storage_apply_rollback(x->storage) : storage_clear_rollback(x->storage));
        storage_published(x->storage);
    }
    return 0;
}

// An export is of the moment it began, while the guest writes, commits and
// rolls back; the guest's own disk is right afterwards.
TEST(storage_export_view_is_one_moment_of_a_disk_in_use) {
    for (int committed = 0; committed < 2; committed++) {
        setup_sandbox();
        const uint32_t blocks = 64 * 16;
        create_base_image(BASE_FILE, blocks, 0x55);
        storage_config_t config = make_config(BASE_FILE, DELTA_FILE, JOURNAL_FILE, blocks);
        storage_t *storage = NULL;
        ASSERT_OK(storage_new(&config, &storage));
        uint8_t b[STORAGE_BLOCK_SIZE];
        for (uint32_t lba = 0; lba < blocks; lba += 2) {
            fill_block(lba, 0x11, b);
            ASSERT_OK(storage_write_block(storage, (uint64_t)lba * STORAGE_BLOCK_SIZE, b));
        }
        if (committed)
            ASSERT_OK(storage_clear_rollback(storage));
        storage_export_view_t *v = storage_export_view_begin(storage);
        ASSERT_TRUE(v != NULL);
        live_export_t x = {storage, blocks, 0};
        ASSERT_EQ_INT(STATUS_OK, storage_export_view_write(v, &x, live_export_cb, NULL, NULL));
        ASSERT_EQ_INT((int)blocks, (int)x.next);
        storage_export_view_end(v);
        for (uint32_t lba = 0; lba < blocks; lba++) {
            fill_block(lba, 0x33, b);
            ASSERT_OK(storage_write_block(storage, (uint64_t)lba * STORAGE_BLOCK_SIZE, b));
        }
        for (uint32_t lba = 0; lba < blocks; lba++) {
            ASSERT_OK(storage_read_block(storage, (uint64_t)lba * STORAGE_BLOCK_SIZE, b));
            expect_block(lba, 0x33, b);
        }
        ASSERT_OK(storage_delete(storage));
        teardown_sandbox();
    }
}

// An export outlives its storage, but not the reopening of its files.
TEST(storage_export_view_fails_once_the_files_are_reopened) {
    setup_sandbox();
    storage_config_t config = make_config(NULL, DELTA_FILE, JOURNAL_FILE, TEST_BLOCKS);
    storage_t *storage = NULL;
    ASSERT_OK(storage_new(&config, &storage));
    storage_export_view_t *v = storage_export_view_begin(storage);
    ASSERT_TRUE(v != NULL);
    ASSERT_OK(storage_delete(storage));
    size_t got = 0;
    ASSERT_EQ_INT(STATUS_OK, storage_export_view_write(v, &got, null_write_cb, NULL, NULL));
    ASSERT_OK(storage_new(&config, &storage));
    ASSERT_EQ_INT(STATUS_E_IO, storage_export_view_write(v, &got, null_write_cb, NULL, NULL));
    storage_export_view_end(v);
    ASSERT_OK(storage_delete(storage));
    teardown_sandbox();
}

int main(void) {
    RUN(storage_invalid_arguments);
    RUN(storage_basic_read_write);
    RUN(storage_state_roundtrip);
    RUN(storage_delta_persistence);
    RUN(storage_rollback);
    RUN(storage_rewrites_reuse_slots);
    RUN(storage_rollback_to_a_kept_commit);
    RUN(storage_block_size_532);
    RUN(storage_block_size_other);
    RUN(storage_block_size_validation);
    RUN(storage_save_state_run_patterns);
    RUN(storage_save_state_runs_532);
    RUN(storage_save_state_no_base);
    RUN(storage_save_state_short_base);
    RUN(storage_load_state_runs);
    RUN(storage_load_state_writes_only_changes);
    RUN(storage_block_past_2gib);
    RUN(storage_legacy_delta_recovers);
    RUN(storage_legacy_journal_damaged_tail_is_dropped);
    RUN(storage_v2_last_block_is_one_slot);
    RUN(storage_v2_rollback_truncates_new_slots);
    RUN(storage_v2_reopen_after_crash_is_committed_state);
    RUN(storage_v2_clean_close_resumes_current_state);
    RUN(storage_v1_delta_still_opens);
    RUN(storage_read_blocks_matches_per_block);
    RUN(storage_read_blocks_one_base_read_per_run);
    RUN(storage_load_state_one_base_read_per_run);
    RUN(storage_load_state_short_base);
    RUN(storage_unreadable_base_block_is_an_error);
    RUN(storage_save_state_unreadable_base_fails);
    RUN(storage_write_runs_read_back);
    RUN(storage_read_view_sees_the_delta_without_locking);
    RUN(storage_read_view_follows_moved_blocks);
    RUN(storage_export_view_is_one_moment_of_a_disk_in_use);
    RUN(storage_export_view_fails_once_the_files_are_reopened);
#if defined(RLIMIT_FSIZE) && !defined(__EMSCRIPTEN__)
    RUN(storage_write_run_failure_is_reported_and_kept);
#endif
#if !defined(__EMSCRIPTEN__)
    RUN(storage_kill_during_rewrite_rolls_back_to_the_commit);
#endif
    return 0;
}
