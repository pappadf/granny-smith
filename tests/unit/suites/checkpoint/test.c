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
//   checkpoint_read_count's cap             bounded_count_refuses_over_cap
//   checkpoint_read_string's terminator     bounded_string_terminates_...
//   size-header short read                  NONE -- see truncated_stream_...
//   rle_decode's subtraction form           NONE -- 64-bit host, see below
//
// The last two rows are the honest part.  Each of those guards is backed by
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
// Linking the checkpoint module alone drags in system.c's checkpoint entry
// points, because the typed methods call them; they are ordinary typed
// functions.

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
bool system_checkpoint_loaded_was_running(void) {
    return false;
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

// The file's layout, as checkpoint.c writes it: a header of signature (8),
// build id, kind and three reserved bytes, five u64 section fields
// (description offset and size, files offset and size, index offset), the
// index entry count (u32) and four reserved bytes; the index is the file's
// tail, one entry per part: name (64), offset u64, size u64, flags u32 and
// four reserved bytes.
#define HDR_INDEX_OFF   (8 + BUILD_ID_LEN + 4 + 4 * 8)
#define HDR_INDEX_COUNT (HDR_INDEX_OFF + 8)
#define INDEX_NAME_LEN  CHECKPOINT_PART_NAME_MAX
#define INDEX_ENTRY_LEN (INDEX_NAME_LEN + 8 + 8 + 4 + 4)

// Read `len` bytes at `off`
static void peek(const char *path, long off, void *data, size_t len) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return;
    fseek(f, off, SEEK_SET);
    size_t got = fread(data, 1, len, f);
    (void)got;
    fclose(f);
}

// The file offset of index entry `i`
static long index_entry_at(const char *path, uint32_t i) {
    uint64_t off = 0;
    peek(path, HDR_INDEX_OFF, &off, sizeof off);
    return (long)off + (long)i * INDEX_ENTRY_LEN;
}

// Shrink part `i`'s size in the index by `by` bytes: the file stays
// consistent, but the part claims fewer bytes than its blocks hold.
static void shrink_part(const char *path, uint32_t i, uint64_t by) {
    long at = index_entry_at(path, i) + INDEX_NAME_LEN + 8;
    uint64_t size = 0;
    peek(path, at, &size, sizeof size);
    size -= by;
    poke(path, at, &size, sizeof size);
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
    // A file cut short loses its index, which is its tail: the reader refuses
    // it at open, before any part is read.
    truncate_to(CP_PATH, full - 6);
    ASSERT_TRUE(checkpoint_open_read(CP_PATH) == NULL);

    // A part whose blocks run past its end: the index is intact, but the part
    // claims six bytes fewer than its last block holds.
    write_valid(CHECKPOINT_KIND_CONSOLIDATED);
    shrink_part(CP_PATH, 0, 6);
    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    ASSERT_TRUE(checkpoint_part_open(cp, ""));
    uint32_t a = 0;
    uint64_t b = 0;
    uint16_t c = 0xFFFF;
    system_read_checkpoint_data(cp, &a, sizeof(a));
    system_read_checkpoint_data(cp, &b, sizeof(b));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    system_read_checkpoint_data(cp, &c, sizeof(c));
    // The contract that matters: a short part is an ERROR, not a silent
    // half-restore, and the failed read leaves zeros.  (Which guard fires --
    // the header's short read or the data's -- is an implementation detail.)
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    ASSERT_TRUE(c == 0);
    checkpoint_close(cp);
    cp_unlink();
}

// === Block-order divergence =================================================
//
// Within a part the stream is positional: order is checked by size and by
// the per-block tags.  Ordering integrity rests on a part's save and restore
// staying in sync, and they have not always -- the IIfx saved ASC/ADB/floppy
// and restored ASC/floppy/ADB, which broke checkpoint.load on that machine
// outright.  A size mismatch is caught; the per-block tags (Block identity,
// below) catch the SAME-sized case too.

TEST(block_size_divergence_is_caught) {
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
// it.  The reader zero-fills on any failure -- the block it was asked for, and
// every later read from a stream already in error -- so a failed or
// mismatched block never leaves the local holding whatever the stack held.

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

    // And the fixed form still accepts everything legitimate, so the guard
    // cannot pass by rejecting all input.
    ASSERT_EQ_INT(guard_fixed_32(16, 48, 64), 0); // exactly fills
    ASSERT_EQ_INT(guard_fixed_32(16, 49, 64), 1); // one past
    ASSERT_EQ_INT(guard_fixed_32(0, 64, 64), 0);
    ASSERT_EQ_INT(guard_fixed_32(64, 1, 64), 1); // no room left
}

// A corrupt quick checkpoint must be refused rather than read into whatever
// its damaged blocks happen to hold.  This runs the actual read path of the
// format the browser writes every 15 seconds.
TEST(corrupt_quick_payload_is_refused) {
    write_valid(CHECKPOINT_KIND_QUICK);
    long sz = file_size(CP_PATH);
    ASSERT_TRUE(sz > 0);
    // Scribble over the tail of the blocks, just before the index.  Whatever
    // the reader makes of it, it must not report success.
    uint8_t junk[16];
    memset(junk, 0xFF, sizeof(junk));
    poke(CP_PATH, index_entry_at(CP_PATH, 0) - (long)sizeof(junk), junk, sizeof(junk));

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

// A block larger than one RLE piece (4 MB) is encoded piece by piece and
// decoded straight from the file (a 768 MB machine's RAM block costs no
// second RAM-sized buffer either way).  The content mixes literals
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

// What a streamed quick save's publish reported (checkpoint_set_publish).
static int s_published_calls;
static bool s_published_ok;
static void note_published(bool ok, double ms, const char *error) {
    (void)ms;
    (void)error;
    s_published_calls++;
    s_published_ok = ok;
}

// A large machine's quick checkpoint streams to its file -- the RAM
// block never goes through the quick buffer, so a 768 MB machine needs no
// second RAM-sized allocation -- and is renamed over the file its publish
// names, reporting through the same callback a buffered one does.
TEST(streamed_quick_checkpoint_skips_the_buffer) {
    cp_unlink();
    const char *tmp = CP_PATH ".tmp";
    remove(tmp);
    size_t cap_before = checkpoint_quick_buffer_capacity();
    size_t n = (size_t)24 * 1024 * 1024; // three times the buffer's start size
    uint8_t *big = (uint8_t *)malloc(n);
    uint8_t *back = (uint8_t *)malloc(n);
    ASSERT_TRUE(big && back);
    for (size_t i = 0; i < n; i++)
        big[i] = (uint8_t)(i * 2654435761u >> 24);
    checkpoint_t *cp = checkpoint_open_write_streamed(tmp);
    ASSERT_TRUE(cp != NULL);
    s_published_calls = 0;
    checkpoint_set_publish(cp, CP_PATH, note_published);
    uint32_t after = BLOCK_A;
    system_write_checkpoint_data(cp, big, n);
    system_write_checkpoint_data(cp, &after, sizeof(after));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    ASSERT_TRUE(checkpoint_close(cp));
    // Published inline, through the callback, and never in flight
    ASSERT_EQ_INT(s_published_calls, 1);
    ASSERT_TRUE(s_published_ok);
    ASSERT_TRUE(!checkpoint_quick_in_flight());
    ASSERT_TRUE(checkpoint_quick_buffer_capacity() == cap_before);
    FILE *gone = fopen(tmp, "rb");
    ASSERT_TRUE(gone == NULL);

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    ASSERT_EQ_INT((int)checkpoint_get_kind(cp), (int)CHECKPOINT_KIND_QUICK);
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
    // The part claims 1000 bytes fewer than the compressed block holds
    shrink_part(CP_PATH, 0, 1000);

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    ASSERT_TRUE(checkpoint_part_open(cp, ""));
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
// (media.c's restore loop and its two path strings) need a config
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

// The index is read before any part, and every field of it is a value off
// disk: the entry count drives an allocation and a loop, the offsets drive
// seeks.  Each corruption below must be refused at open.
TEST(corrupt_index_is_refused_at_open) {
    // count: one more entry than the file holds
    write_valid(CHECKPOINT_KIND_CONSOLIDATED);
    uint32_t count = 0;
    peek(CP_PATH, HDR_INDEX_COUNT, &count, sizeof count);
    ASSERT_EQ_INT((int)count, 1);
    uint32_t more = count + 1, huge = 0xFFFFFFF0u;
    poke(CP_PATH, HDR_INDEX_COUNT, &more, sizeof more);
    ASSERT_TRUE(checkpoint_open_read(CP_PATH) == NULL);
    poke(CP_PATH, HDR_INDEX_COUNT, &huge, sizeof huge);
    ASSERT_TRUE(checkpoint_open_read(CP_PATH) == NULL);

    // a part whose size runs past the blocks section into the index
    write_valid(CHECKPOINT_KIND_CONSOLIDATED);
    shrink_part(CP_PATH, 0, (uint64_t)-8); // grows it by eight
    ASSERT_TRUE(checkpoint_open_read(CP_PATH) == NULL);

    // a part offset inside the header
    write_valid(CHECKPOINT_KIND_QUICK);
    uint64_t zero = 0;
    poke(CP_PATH, index_entry_at(CP_PATH, 0) + INDEX_NAME_LEN, &zero, sizeof zero);
    ASSERT_TRUE(checkpoint_open_read(CP_PATH) == NULL);

    // a name with no terminator, and a flag this build does not know
    write_valid(CHECKPOINT_KIND_CONSOLIDATED);
    long e = index_entry_at(CP_PATH, 0);
    poke(CP_PATH, e, "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", INDEX_NAME_LEN);
    ASSERT_TRUE(checkpoint_open_read(CP_PATH) == NULL);
    write_valid(CHECKPOINT_KIND_CONSOLIDATED);
    uint32_t flag = 1;
    poke(CP_PATH, index_entry_at(CP_PATH, 0) + INDEX_NAME_LEN + 16, &flag, sizeof flag);
    ASSERT_TRUE(checkpoint_open_read(CP_PATH) == NULL);

    // two parts of one name
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    checkpoint_part_begin(cp, "a");
    system_write_checkpoint_data(cp, &count, sizeof count);
    checkpoint_part_begin(cp, "b");
    system_write_checkpoint_data(cp, &count, sizeof count);
    ASSERT_TRUE(checkpoint_close(cp));
    poke(CP_PATH, index_entry_at(CP_PATH, 1), "a", 2);
    ASSERT_TRUE(checkpoint_open_read(CP_PATH) == NULL);
    cp_unlink();
}

// === Parts ==================================================================
//
// A part is found by its name, so a restore may open parts in any order --
// the order a machine is built in need not be the order it was saved in.
// What it may not do is read past a part, leave part of one unread, open one
// the file does not have or one twice, or leave one of the file's parts
// unopened.

// Two parts, "a" (two blocks) and "b" (one)
static void write_two_parts(checkpoint_kind_t kind) {
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, kind);
    ASSERT_TRUE(cp != NULL);
    uint32_t a = BLOCK_A;
    uint64_t b = BLOCK_B;
    uint16_t c = BLOCK_C;
    checkpoint_part_begin(cp, "a");
    system_write_checkpoint_data(cp, &a, sizeof a, "a");
    system_write_checkpoint_data(cp, &b, sizeof b, "b");
    checkpoint_part_begin(cp, "b");
    system_write_checkpoint_data(cp, &c, sizeof c, "c");
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    ASSERT_TRUE(checkpoint_close(cp));
}

TEST(parts_are_found_by_name_in_any_order) {
    checkpoint_kind_t kinds[] = {CHECKPOINT_KIND_CONSOLIDATED, CHECKPOINT_KIND_QUICK};
    for (int k = 0; k < 2; k++) {
        write_two_parts(kinds[k]);
        checkpoint_t *cp = checkpoint_open_read(CP_PATH);
        ASSERT_TRUE(cp != NULL);
        ASSERT_EQ_INT((int)checkpoint_get_kind(cp), (int)kinds[k]);
        ASSERT_TRUE(checkpoint_has_part(cp, "a") && checkpoint_has_part(cp, "b"));
        ASSERT_TRUE(!checkpoint_has_part(cp, "c"));
        ASSERT_TRUE(checkpoint_unread_part(cp) != NULL);
        uint32_t a = 0;
        uint64_t b = 0;
        uint16_t c = 0;
        ASSERT_TRUE(checkpoint_part_open(cp, "b"));
        system_read_checkpoint_data(cp, &c, sizeof c, "c");
        ASSERT_TRUE(checkpoint_part_end(cp));
        ASSERT_TRUE(checkpoint_part_open(cp, "a"));
        system_read_checkpoint_data(cp, &a, sizeof a, "a");
        system_read_checkpoint_data(cp, &b, sizeof b, "b");
        ASSERT_TRUE(checkpoint_part_end(cp));
        ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
        ASSERT_TRUE(a == BLOCK_A && b == BLOCK_B && c == BLOCK_C);
        ASSERT_TRUE(checkpoint_unread_part(cp) == NULL);
        checkpoint_close(cp);
    }
    cp_unlink();
}

TEST(a_part_bounds_its_reads) {
    write_two_parts(CHECKPOINT_KIND_CONSOLIDATED);
    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    ASSERT_TRUE(checkpoint_part_open(cp, "b"));
    uint16_t c = 0;
    uint32_t more = 0xFFFFFFFFu;
    system_read_checkpoint_data(cp, &c, sizeof c, "c");
    // One read past the part's last block: it is not "a"'s first block
    system_read_checkpoint_data(cp, &more, sizeof more);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    ASSERT_TRUE(more == 0);
    checkpoint_close(cp);
    cp_unlink();
}

TEST(a_part_left_partly_unread_is_an_error) {
    write_two_parts(CHECKPOINT_KIND_QUICK);
    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    ASSERT_TRUE(checkpoint_part_open(cp, "a"));
    uint32_t a = 0;
    system_read_checkpoint_data(cp, &a, sizeof a, "a");
    ASSERT_TRUE(!checkpoint_part_end(cp));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);
    cp_unlink();
}

TEST(a_missing_or_repeated_part_is_an_error) {
    write_two_parts(CHECKPOINT_KIND_CONSOLIDATED);
    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    ASSERT_TRUE(!checkpoint_part_open(cp, "scc"));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint16_t c = 0;
    ASSERT_TRUE(checkpoint_part_open(cp, "b"));
    system_read_checkpoint_data(cp, &c, sizeof c, "c");
    ASSERT_TRUE(checkpoint_part_end(cp));
    ASSERT_TRUE(!checkpoint_part_open(cp, "b"));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);

    // The writer refuses a second part of one name, and a name too long for
    // the index
    cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    checkpoint_part_begin(cp, "a");
    checkpoint_part_begin(cp, "a");
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    ASSERT_TRUE(!checkpoint_close(cp));
    cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_QUICK);
    ASSERT_TRUE(cp != NULL);
    char too_long[CHECKPOINT_PART_NAME_MAX + 1];
    memset(too_long, 'x', CHECKPOINT_PART_NAME_MAX);
    too_long[CHECKPOINT_PART_NAME_MAX] = '\0'; // one byte more than the index holds with its NUL
    checkpoint_part_begin(cp, too_long);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);
    cp_unlink();
}

// The description and the files come before the first part, are found by
// the header and by content id, and are bounded like everything else off
// disk.
// === A saved file's contents ===================================================
//
// The header's CRC covers everything after it, the sizes the writer patches in
// behind itself included: an embedded stream's, and a block's encoded in
// several pieces.
TEST(damaged_contents_are_refused) {
    enum { BIG = 5 * 1024 * 1024 };
    uint8_t *big = calloc(1, BIG);
    ASSERT_TRUE(big != NULL);
    for (int i = 0; i < BIG; i += 4096)
        big[i] = (uint8_t)(i >> 12);
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    checkpoint_embedded_begin(cp, "medium");
    uint32_t a = BLOCK_A;
    system_write_checkpoint_data(cp, &a, sizeof a);
    checkpoint_embedded_end(cp);
    uint64_t patches = checkpoint_write_patch_count();
    checkpoint_part_begin(cp, "ram");
    system_write_checkpoint_data(cp, big, BIG, "ram");
    system_write_checkpoint_data(cp, &a, sizeof a, "a");
    ASSERT_TRUE(checkpoint_write_patch_count() > patches);
    ASSERT_TRUE(checkpoint_close(cp));

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    ASSERT_TRUE(checkpoint_validate_records(cp));
    checkpoint_close(cp);

    // One bit in the last block's payload, ahead of the index's one entry:
    // the framing is whole
    FILE *f = fopen(CP_PATH, "r+b");
    ASSERT_TRUE(f != NULL);
    ASSERT_EQ_INT(fseek(f, -(64 + 8 + 8 + 4 + 4) - 1, SEEK_END), 0);
    int c = fgetc(f);
    ASSERT_EQ_INT(fseek(f, -1, SEEK_CUR), 0);
    fputc(c ^ 0x10, f);
    fclose(f);
    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    ASSERT_TRUE(!checkpoint_validate_records(cp));
    checkpoint_close(cp);
    cp_unlink();
    free(big);
}

// === Seeks, reading and writing ===============================================
//
// A consolidated checkpoint carries a disk as one record per 512-byte block,
// and the load walks every record twice (checkpoint_validate_records, then
// the restore).  musl (the wasm build's libc) drops the 1 MiB stdio buffer on
// every fseeko, so a seek over each record's payload would cost a megabyte
// refilled from OPFS per record.  glibc keeps the buffer, so here only the
// seek count can show it: it must not grow with the number of records.
// The writer likewise must not go back to a record it has written: each
// patch writes out the stdio buffer twice.

static unsigned g_heartbeats;

// Counts the bumps; the default (weak) one in checkpoint.c does nothing
void checkpoint_busy_heartbeat(void) {
    g_heartbeats++;
}

TEST(record_walk_does_not_seek_per_record) {
    enum { RECORDS = 20000, BLOCK = 512 };
    cp_unlink();
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    uint8_t blk[BLOCK];
    uint32_t x = 777u;
    uint64_t patches = checkpoint_write_patch_count();
    checkpoint_part_begin(cp, "ram");
    uint32_t a = BLOCK_A;
    system_write_checkpoint_data(cp, &a, sizeof a, "a");
    checkpoint_part_begin(cp, "disk");
    for (int r = 0; r < RECORDS; r++) {
        // mostly literals, with a short run, so every record is RLE-encoded
        for (int i = 0; i < BLOCK; i++) {
            x = x * 1103515245u + 12345u;
            blk[i] = (uint8_t)(x >> 24);
        }
        memset(blk, (uint8_t)r, 16);
        system_write_checkpoint_data(cp, blk, sizeof blk);
    }
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    // every record went out in order: no size was patched in behind it
    ASSERT_EQ_INT((int)(checkpoint_write_patch_count() - patches), 0);
    ASSERT_TRUE(checkpoint_close(cp));

    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint64_t seeks = checkpoint_read_seek_count();
    unsigned beats = g_heartbeats;
    // The validation pass: framing of every record, the payloads skipped
    ASSERT_TRUE(checkpoint_validate_records(cp));
    // a handful of part and section moves, not one per record
    ASSERT_TRUE(checkpoint_read_seek_count() - seeks < 16);
    // and the walk proves it is alive while it runs
    ASSERT_TRUE(g_heartbeats - beats >= RECORDS / 4096);

    // The restore: the parts in the opposite order, every record read
    seeks = checkpoint_read_seek_count();
    ASSERT_TRUE(checkpoint_part_open(cp, "disk"));
    for (int r = 0; r < RECORDS; r++) {
        system_read_checkpoint_data(cp, blk, sizeof blk);
        ASSERT_TRUE(blk[0] == (uint8_t)r && blk[15] == (uint8_t)r);
    }
    ASSERT_TRUE(checkpoint_part_end(cp));
    uint32_t got = 0;
    ASSERT_TRUE(checkpoint_part_open(cp, "ram"));
    system_read_checkpoint_data(cp, &got, sizeof got, "a");
    ASSERT_TRUE(checkpoint_part_end(cp));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    ASSERT_TRUE(got == BLOCK_A);
    ASSERT_TRUE(checkpoint_read_seek_count() - seeks < 16);
    checkpoint_close(cp);
    cp_unlink();
}

TEST(description_and_files_round_trip_and_are_bounded) {
    static const char desc[] = "a machine";
    static const uint8_t rom[] = {1, 2, 3, 4, 5, 6, 7, 8};
    checkpoint_kind_t kinds[] = {CHECKPOINT_KIND_CONSOLIDATED, CHECKPOINT_KIND_QUICK};
    for (int k = 0; k < 2; k++) {
        cp_unlink();
        checkpoint_t *cp = checkpoint_open_write(CP_PATH, kinds[k]);
        ASSERT_TRUE(cp != NULL);
        checkpoint_write_description(cp, desc, sizeof desc);
        checkpoint_write_embedded(cp, "rom-8-x", rom, sizeof rom);
        checkpoint_part_begin(cp, "a");
        uint32_t a = BLOCK_A;
        system_write_checkpoint_data(cp, &a, sizeof a);
        ASSERT_TRUE(checkpoint_close(cp));

        cp = checkpoint_open_read(CP_PATH);
        ASSERT_TRUE(cp != NULL);
        size_t len = 0;
        char *d = checkpoint_read_description(cp, &len);
        ASSERT_TRUE(d != NULL && len == sizeof desc && memcmp(d, desc, len) == 0);
        free(d);
        uint8_t got[8] = {0};
        ASSERT_TRUE(!checkpoint_read_embedded(cp, "rom-8-y", got, sizeof got)); // another id
        ASSERT_TRUE(!checkpoint_read_embedded(cp, "rom-8-x", got, 4)); // another size
        ASSERT_TRUE(checkpoint_read_embedded(cp, "rom-8-x", got, sizeof got));
        ASSERT_TRUE(memcmp(got, rom, sizeof rom) == 0);
        // The sections were read without moving the parts' reader
        uint32_t ra = 0;
        ASSERT_TRUE(checkpoint_part_open(cp, "a"));
        system_read_checkpoint_data(cp, &ra, sizeof ra);
        ASSERT_TRUE(ra == BLOCK_A && checkpoint_part_end(cp));
        ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
        checkpoint_close(cp);
    }

    // A file entry's id length is bounded
    long id_at = 0;
    {
        // The files section follows the description; its first entry's
        // length is the u32 at its start
        uint64_t files_off = 0;
        peek(CP_PATH, 8 + BUILD_ID_LEN + 4 + 2 * 8, &files_off, sizeof files_off);
        id_at = (long)files_off;
    }
    uint32_t huge = 0xFFFFFFF0u;
    poke(CP_PATH, id_at, &huge, sizeof huge);
    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    uint8_t got[8];
    ASSERT_TRUE(!checkpoint_read_embedded(cp, "rom-8-x", got, sizeof got));
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);

    // Written in the wrong place: after a part, or the description twice
    cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    checkpoint_part_begin(cp, "a");
    checkpoint_write_embedded(cp, "late", rom, sizeof rom);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    ASSERT_TRUE(!checkpoint_close(cp));
    cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_QUICK);
    checkpoint_write_description(cp, desc, sizeof desc);
    checkpoint_write_description(cp, desc, sizeof desc);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 1);
    checkpoint_close(cp);
    cp_unlink();
}

// === Block identity =========================================================
//
// Within a part the stream is positional, and a size alone cannot tell two
// same-sized blocks in the wrong order apart: they cross-load in silence.  The IIfx did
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
// different lines.  The reader's __FILE__/__LINE__ names a failing read in
// the diagnostic; nothing of the writer's is stored.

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
    RUN(streamed_quick_checkpoint_skips_the_buffer);
    RUN(foreign_build_id_is_refused);
    RUN(load_method_says_a_foreign_build_saved_it);
    RUN(truncated_stream_sets_error_not_garbage);
    RUN(block_size_divergence_is_caught);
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
    RUN(corrupt_index_is_refused_at_open);
    RUN(parts_are_found_by_name_in_any_order);
    RUN(a_part_bounds_its_reads);
    RUN(a_part_left_partly_unread_is_an_error);
    RUN(a_missing_or_repeated_part_is_an_error);
    RUN(damaged_contents_are_refused);
    RUN(record_walk_does_not_seek_per_record);
    RUN(description_and_files_round_trip_and_are_bounded);
    RUN(matching_tags_round_trip);
    RUN(swapped_same_sized_blocks_fail_by_name);
    RUN(swapped_blocks_fail_by_name_in_quick_format_too);
    RUN(tagged_and_untagged_sides_interoperate);
    cp_unlink();
    return 0;
}
