// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// The checkpoint stream reader, tested as an untrusted parser.
//
// There was no core checkpoint suite: scsi_checkpoint and scc_checkpoint each
// cover one device's blocks, and nothing exercised checkpoint.c's own read
// path.  That absence is how on-disk counts validated only by GS_ASSERT, and
// length checks that overflow on the 32-bit wasm heap, came to be written and
// to survive.
//
// What a checkpoint actually is: a file the user supplies.  `checkpoint --load
// <path>`, a drag-and-drop into the browser, or the quick checkpoint the
// browser writes to OPFS every 15 seconds and reads back after a reload.  The
// reader must therefore treat every length, count and string in the stream as
// hostile, and the tests below corrupt real files by hand rather than calling
// internal helpers with crafted arguments.
//
// Structure of each test: build a VALID stream through the public writer, then
// damage exactly one field, then assert the reader refuses it.  The valid
// round-trips come first so that nothing here can pass vacuously -- a reader
// that rejected everything would fail those.
//
// Defect injection, run while writing this suite (it changed one test's
// documented claim):
//
//   guard disabled                          test that failed
//   --------------------------------------  ----------------------------------
//   build-ID comparison                     foreign_build_id_is_refused
//   v3 block size check                     corrupt_quick_payload_is_refused
//   checkpoint_read_count's cap             bounded_count_refuses_over_cap
//   checkpoint_read_string's terminator     bounded_string_terminates_...
//   v2 size-header short read               NONE -- see truncated_stream_...
//   CP_MAX_FNAME cap                        NONE -- see block_header_filen...
//   rle_decode's subtraction form           NONE -- 64-bit host, see below
//
// The last three rows are the honest part.  Each of those guards is backed by
// another that reaches the same verdict on THIS host, so disabling one alone
// leaves the suite green; the comment on each test says which guard actually
// caught it and why the one under test still matters on the 32-bit shipping
// target.  A green suite is not evidence those guards are unnecessary.

#include "build_id.h"
#include "checkpoint.h"
#include "gs_assert.h"
#include "object.h"
#include "platform_hooks.h"
#include "status.h"
#include "test_assert.h"
#include "value.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CP_PATH "_checkpoint_test.checkpoint"

// === Stubs for everything past checkpoint.c's module boundary ================
//
// Note what this list is evidence of: linking the checkpoint module alone still
// drags in system.c's checkpoint entry points, because the typed methods call
// them.  They replaced what used to be here -- cmd_load_checkpoint and
// cmd_save_checkpoint, the retired argc/argv handlers the methods reached by
// building a fake argv[] -- so these are now ordinary typed functions
// rather than a command layer wearing a costume.

static char g_build_id[BUILD_ID_LEN + 1] = "unit-test-build-0001";

const char *build_id_get(void) {
    return g_build_id;
}

int system_checkpoint_load(const char *filename) {
    (void)filename;
    return 1;
}
status_t system_checkpoint(const char *filename, checkpoint_kind_t kind) {
    (void)filename;
    (void)kind;
    return STATUS_ERROR;
}
bool system_checkpoint_probe(void) {
    return false;
}
const char *find_valid_checkpoint_path(void) {
    return NULL;
}
int system_background_checkpoint(const char *label) {
    (void)label;
    return -1;
}
bool platform_checkpoint_auto_get(void) {
    return false;
}
int platform_checkpoint_auto_set(bool on) {
    (void)on;
    return -2;
}
int system_checkpoint_clear(void) {
    return 0;
}

// === File helpers ===========================================================

static void cp_unlink(void) {
    remove(CP_PATH);
}

static long file_size(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}

// Truncate the file to `bytes`, simulating a checkpoint cut short by a crash,
// a full disk, or a partial download.
static void truncate_to(const char *path, long bytes) {
    long n = file_size(path);
    if (n < 0 || bytes >= n)
        return;
    uint8_t *buf = (uint8_t *)malloc((size_t)bytes);
    FILE *f = fopen(path, "rb");
    size_t got = fread(buf, 1, (size_t)bytes, f);
    fclose(f);
    f = fopen(path, "wb");
    fwrite(buf, 1, got, f);
    fclose(f);
    free(buf);
}

// Overwrite `len` bytes at `off`.  The tests use this to poison exactly one
// length field, leaving the rest of a valid stream intact.
static void poke(const char *path, long off, const void *data, size_t len) {
    FILE *f = fopen(path, "r+b");
    if (!f)
        return;
    fseek(f, off, SEEK_SET);
    fwrite(data, 1, len, f);
    fclose(f);
}

// Write a small, valid checkpoint of the given kind: three blocks whose
// contents are distinctive enough to detect cross-loading.
static const uint32_t BLOCK_A = 0xA1A2A3A4u;
static const uint64_t BLOCK_B = 0xB1B2B3B4B5B6B7B8ull;
static const uint16_t BLOCK_C = 0xC1C2u;

static void write_valid(checkpoint_kind_t kind) {
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, kind);
    ASSERT_TRUE(cp != NULL);
    uint32_t a = BLOCK_A;
    uint64_t b = BLOCK_B;
    uint16_t c = BLOCK_C;
    system_write_checkpoint_data(cp, &a, sizeof(a));
    system_write_checkpoint_data(cp, &b, sizeof(b));
    system_write_checkpoint_data(cp, &c, sizeof(c));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    checkpoint_close(cp);
}

// === Round trips ============================================================
//
// These exist so the rejection tests below cannot pass vacuously.

TEST(consolidated_round_trip) {
    write_valid(CHECKPOINT_KIND_CONSOLIDATED);
    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint32_t a = 0;
    uint64_t b = 0;
    uint16_t c = 0;
    system_read_checkpoint_data(cp, &a, sizeof(a));
    system_read_checkpoint_data(cp, &b, sizeof(b));
    system_read_checkpoint_data(cp, &c, sizeof(c));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    ASSERT_TRUE(a == BLOCK_A);
    ASSERT_TRUE(b == BLOCK_B);
    ASSERT_TRUE(c == BLOCK_C);
    ASSERT_EQ_INT((int)checkpoint_get_kind(cp), (int)CHECKPOINT_KIND_CONSOLIDATED);
    checkpoint_close(cp);
    cp_unlink();
}

TEST(quick_round_trip) {
    write_valid(CHECKPOINT_KIND_QUICK);
    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint32_t a = 0;
    uint64_t b = 0;
    uint16_t c = 0;
    system_read_checkpoint_data(cp, &a, sizeof(a));
    system_read_checkpoint_data(cp, &b, sizeof(b));
    system_read_checkpoint_data(cp, &c, sizeof(c));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    ASSERT_TRUE(a == BLOCK_A);
    ASSERT_TRUE(b == BLOCK_B);
    ASSERT_TRUE(c == BLOCK_C);
    ASSERT_EQ_INT((int)checkpoint_get_kind(cp), (int)CHECKPOINT_KIND_QUICK);
    checkpoint_close(cp);
    cp_unlink();
}

// === The build-ID gate ======================================================
//
// This is the only compatibility check the format has -- there is no version
// integer anywhere.  It is worth pinning precisely because so much rests on it.

TEST(foreign_build_id_is_refused) {
    write_valid(CHECKPOINT_KIND_CONSOLIDATED);
    // Repoint the stub at a different build, exactly as loading someone else's
    // checkpoint would.
    memcpy(g_build_id, "unit-test-build-0002", BUILD_ID_LEN);
    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp == NULL);
    memcpy(g_build_id, "unit-test-build-0001", BUILD_ID_LEN);
    // ...and the same file loads again once the build matches, so the test is
    // pinning the ID comparison rather than some unrelated rejection.
    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    checkpoint_close(cp);
    cp_unlink();
}

// checkpoint.load names the reason for a file from another build: the page
// showed only "the operation reported failure".
TEST(load_method_says_a_foreign_build_saved_it) {
    write_valid(CHECKPOINT_KIND_CONSOLIDATED);
    checkpoint_init();
    memcpy(g_build_id, "unit-test-build-0002", BUILD_ID_LEN);
    value_t arg = val_str(CP_PATH);
    value_t r = node_call(object_resolve(object_root(), "checkpoint.load"), 1, &arg);
    memcpy(g_build_id, "unit-test-build-0001", BUILD_ID_LEN);
    ASSERT_EQ_INT((int)r.kind, (int)VK_ERROR);
    ASSERT_TRUE(r.err && strstr(r.err, "another version of the emulator") != NULL);
    value_free(&r);
    value_free(&arg);
    checkpoint_delete();
    cp_unlink();
}

// === Truncation =============================================================

TEST(truncated_stream_sets_error_not_garbage) {
    write_valid(CHECKPOINT_KIND_CONSOLIDATED);
    long full = file_size(CP_PATH);
    ASSERT_TRUE(full > 0);
    // Cut the last block in half.  The header and the first blocks survive, so
    // the reader gets far enough to matter.
    truncate_to(CP_PATH, full - 6);

    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint32_t a = 0;
    uint64_t b = 0;
    uint16_t c = 0xFFFF;
    system_read_checkpoint_data(cp, &a, sizeof(a));
    system_read_checkpoint_data(cp, &b, sizeof(b));
    system_read_checkpoint_data(cp, &c, sizeof(c));
    // The contract that matters: a short file is an ERROR, not a silent
    // half-restore.  Three subsystems once restored nothing and reported
    // success; this is the same failure mode one level down.
    //
    // Scope of this test, measured rather than assumed.  The v2 read path has
    // FOUR independent guards, any one of which catches a truncated stream:
    // the size-header short read, the stored_size/size mismatch, the
    // compression-flag short read, and the data short read.  Disabling any one
    // of them -- or the first two together -- leaves this test passing.  So it
    // pins the CONTRACT, not a particular guard, and it is deliberately not
    // claimed as the injection test for any single line.  That is the right
    // shape here: which guard fires is an implementation detail that can
    // move, and a test coupled to one of them would have to be rewritten by
    // the work it is meant to protect.
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);
    cp_unlink();
}

// === Block-order divergence =================================================
//
// The stream is positional: no version, and order is checked only by size
// and by the per-block tags.  Ordering integrity rests on two lists in two
// functions staying in sync, and they have not always -- the IIfx saved
// ASC/ADB/floppy and restored ASC/floppy/ADB, which broke checkpoint.load on
// that machine outright.  In the consolidated format a size mismatch is at
// least caught.  This test pins that much; the per-block tags (Block identity,
// below) catch the SAME-sized case too.

TEST(block_size_divergence_is_caught_in_v2) {
    write_valid(CHECKPOINT_KIND_CONSOLIDATED);
    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    // Read the blocks back in the WRONG order -- a restore path that disagrees
    // with its save path, the IIfx defect reduced to three fields.
    uint64_t b = 0;
    system_read_checkpoint_data(cp, &b, sizeof(b)); // stream holds a 4-byte block
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);
    cp_unlink();
}

// === A failed read zeroes its destination ===================================
//
// Every restore reads a block into a local and then decides whether to apply
// it.  The reader used to return early without touching the destination, so a
// failed or mismatched block left the local holding whatever the stack held:
// the AppleTalk restore tested a magic in such a local and applied the rest,
// strings included.  The reader now zero-fills on any failure -- the block it
// was asked for, and every later read from a stream already in error.

static void failed_reads_zero(checkpoint_kind_t kind) {
    write_valid(kind);
    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint64_t wrong = 0x5A5A5A5A5A5A5A5Aull; // the stream holds a 4-byte block here
    system_read_checkpoint_data(cp, &wrong, sizeof(wrong));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    ASSERT_TRUE(wrong == 0);
    uint16_t later = 0x5A5A; // the stream is already in error
    system_read_checkpoint_data(cp, &later, sizeof(later));
    ASSERT_EQ_INT((int)later, 0);
    checkpoint_close(cp);
    cp_unlink();
}

TEST(failed_read_zeroes_its_destination_consolidated) {
    failed_reads_zero(CHECKPOINT_KIND_CONSOLIDATED);
}

TEST(failed_read_zeroes_its_destination_quick) {
    failed_reads_zero(CHECKPOINT_KIND_QUICK);
}

// === The length arithmetic that only overflows on wasm32 =====================
//
// rle_decode guards its copies with `op + count > out_size` and
// `ip + count > in_size`, where count is a uint32_t read straight from the
// file.  On this 64-bit test host size_t is 64 bits, the sum cannot wrap, and
// the guard is correct -- so a test that feeds the real decoder a huge count
// passes on BOTH the old and the fixed code, and proves nothing.
//
// The shipping target is emcc/WebAssembly, where size_t is 32 bits and the sum
// DOES wrap.  This test therefore reproduces the wasm32 arithmetic explicitly,
// in uint32_t, and asserts the two forms disagree.  It is a test of the
// arithmetic rather than of the function: the honest claim is "the guard as
// written admits a count it must reject on a 32-bit target", not "the decoder
// was observed overflowing here".
//
// The real-decoder coverage is the test below it -- and note that reverting
// rle_decode to the summing form does NOT fail anything here, for exactly the
// reason above.  That is a limit of testing a 32-bit defect on a 64-bit host,
// not evidence the change is unnecessary.

static bool guard_as_written_32(uint32_t op, uint32_t count, uint32_t out_size) {
    return op + count > out_size; // rejects when true
}

static bool guard_fixed_32(uint32_t op, uint32_t count, uint32_t out_size) {
    return count > out_size - op; // rejects when true
}

TEST(rle_length_guard_wraps_on_32bit_targets) {
    const uint32_t out_size = 64;
    const uint32_t op = 16;
    // A count chosen so that op + count wraps past 2^32 and lands inside the
    // buffer: 16 + 0xFFFFFFF8 == 8 (mod 2^32), which is <= 64.
    const uint32_t count = 0xFFFFFFF8u;

    ASSERT_EQ_INT((int)(op + count), 8); // the wrap, stated outright
    ASSERT_EQ_INT(guard_as_written_32(op, count, out_size), 0); // ADMITS it
    ASSERT_EQ_INT(guard_fixed_32(op, count, out_size), 1); // rejects it

    // And the fixed form still accepts everything legitimate, so a fix cannot
    // "fix" this by rejecting all input.
    ASSERT_EQ_INT(guard_fixed_32(16, 48, 64), 0); // exactly fills
    ASSERT_EQ_INT(guard_fixed_32(16, 49, 64), 1); // one past
    ASSERT_EQ_INT(guard_fixed_32(0, 64, 64), 0);
    ASSERT_EQ_INT(guard_fixed_32(64, 1, 64), 1); // no room left
}

// A corrupt compressed payload must be refused by the real decoder rather than
// decoded into whatever it happens to reach.  This runs the actual quick-format
// read path, so unlike the arithmetic test above it exercises rle_decode itself.
TEST(corrupt_quick_payload_is_refused) {
    write_valid(CHECKPOINT_KIND_QUICK);
    long sz = file_size(CP_PATH);
    ASSERT_TRUE(sz > 0);
    // Scribble over the tail of the compressed payload.  Whatever the reader
    // makes of it, it must not report success.
    uint8_t junk[16];
    memset(junk, 0xFF, sizeof(junk));
    poke(CP_PATH, sz - (long)sizeof(junk), junk, sizeof(junk));

    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    if (cp) {
        uint32_t a = 0;
        uint64_t b = 0;
        uint16_t c = 0;
        system_read_checkpoint_data(cp, &a, sizeof(a));
        system_read_checkpoint_data(cp, &b, sizeof(b));
        system_read_checkpoint_data(cp, &c, sizeof(c));
        bool err = checkpoint_has_error(cp);
        bool values_intact = (a == BLOCK_A && b == BLOCK_B && c == BLOCK_C);
        // Either the stream was refused, or the damage fell in slack that does
        // not change the decoded bytes.  What must NOT happen is a clean read
        // of wrong values.
        ASSERT_TRUE(err || values_intact);
        checkpoint_close(cp);
    }
    cp_unlink();
}

// A v2 block larger than one RLE piece (4 MB) is encoded piece by piece and
// decoded straight from the file (S1018-05: a 768 MB machine's RAM block used
// to cost a second RAM-sized buffer each way).  The content mixes literals
// with a run that spans the piece boundary, and a block written after it
// must still be read in step.
TEST(large_block_round_trips_across_rle_pieces) {
    cp_unlink();
    size_t n = (size_t)9 * 1024 * 1024 + 123;
    uint8_t *big = (uint8_t *)malloc(n);
    uint8_t *back = (uint8_t *)malloc(n);
    ASSERT_TRUE(big && back);
    uint32_t x = 12345u;
    for (size_t i = 0; i < n; i++) {
        x = x * 1103515245u + 12345u;
        big[i] = (uint8_t)(x >> 24);
    }
    // a run of 0xAA from 3.5 MB to 4.5 MB: across the first piece boundary
    memset(big + (size_t)7 * 512 * 1024, 0xAA, (size_t)1024 * 1024);
    // short runs and single literals near the end
    for (size_t i = n - 4096; i + 4 <= n; i += 5)
        memset(big + i, 0x55, i % 2 ? 1 : 4);
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    uint32_t after = BLOCK_A;
    system_write_checkpoint_data(cp, big, n);
    system_write_checkpoint_data(cp, &after, sizeof(after));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    ASSERT_TRUE(checkpoint_close(cp));

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint32_t got = 0;
    system_read_checkpoint_data(cp, back, n);
    system_read_checkpoint_data(cp, &got, sizeof(got));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    ASSERT_TRUE(memcmp(big, back, n) == 0);
    ASSERT_TRUE(got == BLOCK_A);
    checkpoint_close(cp);
    free(big);
    free(back);
    cp_unlink();
}

// A truncated large block is refused, not decoded into a partial buffer.
TEST(truncated_large_block_is_refused) {
    cp_unlink();
    size_t n = (size_t)5 * 1024 * 1024;
    uint8_t *big = (uint8_t *)calloc(1, n);
    ASSERT_TRUE(big != NULL);
    for (size_t i = 0; i < n; i += 7)
        big[i] = (uint8_t)i;
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    system_write_checkpoint_data(cp, big, n);
    ASSERT_TRUE(checkpoint_close(cp));
    truncate_to(CP_PATH, file_size(CP_PATH) - 1000);

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    system_read_checkpoint_data(cp, big, n);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);
    free(big);
    cp_unlink();
}

// === Bounded reads ===========================================================
//
// checkpoint_read_count() and checkpoint_read_string() are the shape that
// makes the next variable-length field correct by construction, so they are
// tested directly rather than only through their callers -- the callers
// (checkpoint_images.c's restore loop and its two path strings) need a config
// and an image stack that this suite deliberately does not build.

TEST(bounded_count_accepts_within_cap) {
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    uint32_t n = 7;
    system_write_checkpoint_data(cp, &n, sizeof(n));
    checkpoint_close(cp);

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint32_t got = 0;
    ASSERT_EQ_INT(checkpoint_read_count(cp, &got, 10, "images"), 1);
    ASSERT_EQ_INT((int)got, 7);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    checkpoint_close(cp);
    cp_unlink();
}

TEST(bounded_count_refuses_over_cap) {
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    uint32_t n = 0xFFFFFFFFu; // once a four-billion-iteration loop
    system_write_checkpoint_data(cp, &n, sizeof(n));
    checkpoint_close(cp);

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint32_t got = 12345;
    ASSERT_EQ_INT(checkpoint_read_count(cp, &got, 10, "images"), 0);
    ASSERT_EQ_INT((int)got, 0); // cleared, so a caller that ignores the return still loops zero times
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);
    cp_unlink();
}

// The writer includes its own NUL in the length (image.c writes strlen+1), and
// the old reader trusted that: malloc(len), read len, then hand the buffer to
// access(), image_open_with_geometry() and printf("%s").  A file that omits
// the terminator read off the end of the allocation.  This writes a string
// with NO terminator and requires the reader to supply one.
TEST(bounded_string_terminates_what_the_writer_did_not) {
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    uint32_t len = 5;
    system_write_checkpoint_data(cp, &len, sizeof(len));
    system_write_checkpoint_data(cp, "abcde", 5); // deliberately no '\0'
    checkpoint_close(cp);

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    char *str = checkpoint_read_string(cp, CHECKPOINT_MAX_PATH, "image path");
    ASSERT_TRUE(str != NULL);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    ASSERT_EQ_INT((int)strlen(str), 5); // terminated by the reader, not the file
    ASSERT_EQ_INT(memcmp(str, "abcde", 5), 0);
    free(str);
    checkpoint_close(cp);
    cp_unlink();
}

TEST(bounded_string_refuses_over_cap) {
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    uint32_t len = 0xFFFFFFFFu; // a 4 GB malloc on the 32-bit wasm heap
    system_write_checkpoint_data(cp, &len, sizeof(len));
    checkpoint_close(cp);

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    char *str = checkpoint_read_string(cp, CHECKPOINT_MAX_PATH, "image path");
    ASSERT_TRUE(str == NULL);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);
    cp_unlink();
}

// A blob round-trips, and one over its cap is refused at the length.
TEST(bounded_blob_round_trips_and_refuses_over_cap) {
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    checkpoint_write_blob(cp, "rom!", 4, "rom");
    checkpoint_write_blob(cp, NULL, 9, "none"); // no data: an empty blob
    checkpoint_write_blob(cp, "0123456789", 10, "big");
    checkpoint_close(cp);

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint32_t len = 99;
    uint8_t *b = checkpoint_read_blob(cp, 4, &len, "rom");
    ASSERT_TRUE(b != NULL && len == 4 && memcmp(b, "rom!", 4) == 0);
    free(b);
    b = checkpoint_read_blob(cp, 4, &len, "none");
    ASSERT_TRUE(b == NULL && len == 0);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    b = checkpoint_read_blob(cp, 4, &len, "big"); // 10 bytes against a cap of 4
    ASSERT_TRUE(b == NULL && len == 0);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);
    cp_unlink();
}

// Sparse pages round-trip, and a page index past the buffer fails the stream
// instead of returning quietly (the 8*24 GC copy returned without a word, so
// the next block misread).
TEST(sparse_pages_round_trip_and_refuse_a_bad_index) {
    enum { PAGE = 64, PAGES = 8 };
    static uint8_t buf[PAGE * PAGES], got[PAGE * PAGES];
    memset(buf, 0, sizeof buf);
    buf[PAGE * 2 + 5] = 0x5A;
    buf[PAGE * 7] = 0xA5;
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    checkpoint_write_sparse(cp, buf, sizeof buf, PAGE);
    // A hand-made stream: one page, index 9 of 8
    uint32_t live = 1, idx = 9;
    system_write_checkpoint_data(cp, &live, sizeof live);
    system_write_checkpoint_data(cp, &idx, sizeof idx);
    system_write_checkpoint_data(cp, buf, PAGE);
    checkpoint_close(cp);

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    memset(got, 0xFF, sizeof got);
    checkpoint_read_sparse(cp, got, sizeof got, PAGE);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    ASSERT_EQ_INT(memcmp(got, buf, sizeof buf), 0);
    checkpoint_read_sparse(cp, got, sizeof got, PAGE);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);
    cp_unlink();
}

// A sparse count over the buffer's page count is refused before any page.
TEST(sparse_page_count_is_bounded) {
    enum { PAGE = 64, PAGES = 8 };
    static uint8_t got[PAGE * PAGES];
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    uint32_t live = 0xFFFFFFFFu;
    system_write_checkpoint_data(cp, &live, sizeof live);
    checkpoint_close(cp);
    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    checkpoint_read_sparse(cp, got, sizeof got, PAGE);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);
    cp_unlink();
}

// The filename length in its own right: it is in the v2 BLOCK HEADER, below the
// system_read_checkpoint_data layer the helpers above sit on, so it has its own
// bounded reader and needs its own test.  The block header stores the save
// site's __FILE__, which is this file -- so the stream contains the literal
// path, and the four bytes before it are the length to poison.
TEST(block_header_filename_length_is_bounded) {
    write_valid(CHECKPOINT_KIND_CONSOLIDATED);

    long sz = file_size(CP_PATH);
    ASSERT_TRUE(sz > 0);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    FILE *f = fopen(CP_PATH, "rb");
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);

    // Locate this file's name inside the first block header.  It must be the
    // WHOLE __FILE__ string, not a suffix of it: the layout is
    // [uint64 size][uint32 fname_len][fname bytes][int32 line][uint8 flag],
    // so the length sits four bytes before the START of the path.  Matching a
    // suffix put `at - 4` inside the path text, and the first version of this
    // test poisoned four characters of the filename instead of its length --
    // which the reader tolerated, because the name is diagnostic only.
    const char *needle = __FILE__;
    size_t nlen = strlen(needle);
    long at = -1;
    for (size_t i = 0; i + nlen <= got; i++) {
        if (memcmp(buf + i, needle, nlen) == 0) {
            at = (long)i;
            break;
        }
    }
    free(buf);
    ASSERT_TRUE(at >= 4); // the length sits immediately before the name

    uint32_t huge = 0xFFFFFFFFu;
    poke(CP_PATH, at - 4, &huge, sizeof(huge));

    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint32_t a = 0;
    system_read_checkpoint_data(cp, &a, sizeof(a));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);
    cp_unlink();

    // Scope, measured: removing the CP_MAX_FNAME cap leaves this test passing,
    // because a four-billion-byte malloc fails on this host and the
    // out-of-memory branch flags the checkpoint instead.  So this pins the
    // contract -- an absurd length is refused -- and not the cap specifically.
    //
    // The cap is still the guard that matters, and the reason it cannot be
    // isolated here is the same reason the rle_decode guard cannot be: word
    // size.  On the 32-bit wasm heap a 4 GB request is the entire address
    // space, and the point of the cap is that the allocation is never
    // ATTEMPTED.  A 64-bit host with 100+ GB of address space reaches the same
    // verdict by a route the shipping target does not have.
}

// The path inside a FILE block (a ROM or card-ROM reference) has its own
// on-disk length, read by checkpoint_read_file_loc, which was not bounded:
// an absurd length drove an allocation of up to 4 GB.  Write a valid file
// block, then poison the length that sits four bytes before the path.
TEST(file_block_path_length_is_bounded) {
    static const char *marker = "tmp-checkpoint-file-block-marker.bin";
    FILE *mf = fopen(marker, "wb");
    ASSERT_TRUE(mf != NULL);
    fputs("payload", mf);
    fclose(mf);

    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    checkpoint_write_file(cp, marker);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    checkpoint_close(cp);

    // The round trip first, so the refusal below cannot pass vacuously.
    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint8_t got_bytes[16] = {0};
    char *path = NULL;
    checkpoint_read_file(cp, got_bytes, sizeof got_bytes, &path);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    ASSERT_TRUE(path != NULL && strcmp(path, marker) == 0);
    free(path);
    checkpoint_close(cp);

    long sz = file_size(CP_PATH);
    ASSERT_TRUE(sz > 0);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    FILE *f = fopen(CP_PATH, "rb");
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    size_t nlen = strlen(marker);
    long at = -1;
    for (size_t i = 0; i + nlen <= got; i++) {
        if (memcmp(buf + i, marker, nlen) == 0) {
            at = (long)i;
            break;
        }
    }
    free(buf);
    ASSERT_TRUE(at >= 4);
    uint32_t huge = 0xFFFFFFF0u;
    poke(CP_PATH, at - 4, &huge, sizeof(huge));

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    path = NULL;
    checkpoint_read_file(cp, got_bytes, sizeof got_bytes, &path);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    ASSERT_TRUE(path == NULL);
    checkpoint_close(cp);
    cp_unlink();
    remove(marker);
}

// === Block identity =========================================================
//
// The stream is positional and BOTH formats compare only a size, so two
// same-sized blocks in the wrong order cross-load in silence.  The IIfx did
// exactly that: it saved ASC -> ADB -> floppy and restored ASC -> floppy ->
// ADB.
//
// Every block now carries a 32-bit tag beside its size.  The name is passed as
// an optional fourth argument to the ordinary read/write calls rather than by
// a separate call, so it cannot drift from the block it describes -- and
// because it is passed INSIDE the subsystem, one edit in adb.c protects every
// machine that saves ADB.
//
// A source location cannot serve as the tag: the writer and reader sit at
// different lines, which is why the stored __FILE__/__LINE__ is a diagnostic
// and not a check.

TEST(matching_tags_round_trip) {
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    uint32_t a = BLOCK_A, b32 = 0xBBBBBBBBu;
    system_write_checkpoint_data(cp, &a, sizeof(a), "asc");
    system_write_checkpoint_data(cp, &b32, sizeof(b32), "adb");
    checkpoint_close(cp);

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint32_t ra = 0, rb = 0;
    system_read_checkpoint_data(cp, &ra, sizeof(ra), "asc");
    system_read_checkpoint_data(cp, &rb, sizeof(rb), "adb");
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    ASSERT_TRUE(ra == BLOCK_A);
    ASSERT_TRUE(rb == 0xBBBBBBBBu);
    checkpoint_close(cp);
    cp_unlink();
}

// The IIfx defect in miniature: two SAME-SIZED blocks saved in one order and
// restored in the other.  Without a tag nothing notices -- the sizes agree, so
// the size check passes and each subsystem loads the other's state.
TEST(swapped_same_sized_blocks_fail_by_name) {
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    uint32_t adb_state = 0x0ADB0ADBu, floppy_state = 0x0F10F10Fu;
    system_write_checkpoint_data(cp, &adb_state, sizeof(adb_state), "adb");
    system_write_checkpoint_data(cp, &floppy_state, sizeof(floppy_state), "floppy");
    checkpoint_close(cp);

    // Restore in the opposite order, as iifx_init did.
    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint32_t got = 0;
    system_read_checkpoint_data(cp, &got, sizeof(got), "floppy");
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1); // caught AT the swap
    checkpoint_close(cp);
    cp_unlink();
}

// Same, in the quick format the browser writes every 15 seconds.
TEST(swapped_blocks_fail_by_name_in_quick_format_too) {
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_QUICK);
    ASSERT_TRUE(cp != NULL);
    uint32_t x = 0x11111111u, y = 0x22222222u;
    system_write_checkpoint_data(cp, &x, sizeof(x), "adb");
    system_write_checkpoint_data(cp, &y, sizeof(y), "floppy");
    checkpoint_close(cp);

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint32_t got = 0;
    system_read_checkpoint_data(cp, &got, sizeof(got), "floppy");
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);
    cp_unlink();
}

// Untagged blocks stay readable by tagged callers and vice versa, so a block
// can gain a name on one side before the other without the stream ever
// desynchronising.  If NULL meant "write nothing" instead of "write 0", this
// is the case that would silently shift every subsequent block.
TEST(tagged_and_untagged_sides_interoperate) {
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    uint32_t a = 0xAAAAAAAAu, b32 = 0xBBBBBBBBu;
    system_write_checkpoint_data(cp, &a, sizeof(a)); // writer does not name it
    system_write_checkpoint_data(cp, &b32, sizeof(b32), "adb"); // writer does
    checkpoint_close(cp);

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint32_t ra = 0, rb = 0;
    system_read_checkpoint_data(cp, &ra, sizeof(ra), "asc"); // reader names an untagged block
    system_read_checkpoint_data(cp, &rb, sizeof(rb)); // reader ignores a tagged one
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    ASSERT_TRUE(ra == 0xAAAAAAAAu);
    ASSERT_TRUE(rb == 0xBBBBBBBBu);
    checkpoint_close(cp);
    cp_unlink();
}

int main(void) {
    cp_unlink();
    RUN(consolidated_round_trip);
    RUN(quick_round_trip);
    RUN(foreign_build_id_is_refused);
    RUN(load_method_says_a_foreign_build_saved_it);
    RUN(truncated_stream_sets_error_not_garbage);
    RUN(block_size_divergence_is_caught_in_v2);
    RUN(failed_read_zeroes_its_destination_consolidated);
    RUN(failed_read_zeroes_its_destination_quick);
    RUN(rle_length_guard_wraps_on_32bit_targets);
    RUN(corrupt_quick_payload_is_refused);
    RUN(large_block_round_trips_across_rle_pieces);
    RUN(truncated_large_block_is_refused);
    RUN(bounded_count_accepts_within_cap);
    RUN(bounded_count_refuses_over_cap);
    RUN(bounded_string_terminates_what_the_writer_did_not);
    RUN(bounded_string_refuses_over_cap);
    RUN(bounded_blob_round_trips_and_refuses_over_cap);
    RUN(sparse_pages_round_trip_and_refuse_a_bad_index);
    RUN(sparse_page_count_is_bounded);
    RUN(block_header_filename_length_is_bounded);
    RUN(file_block_path_length_is_bounded);
    RUN(matching_tags_round_trip);
    RUN(swapped_same_sized_blocks_fail_by_name);
    RUN(swapped_blocks_fail_by_name_in_quick_format_too);
    RUN(tagged_and_untagged_sides_interoperate);
    cp_unlink();
    return 0;
}
