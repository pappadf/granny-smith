// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint.c
// Checkpoint file I/O: open/close, block read/write, file serialization.
// Extracted from system.c to support multi-machine checkpoint handling.
//
// Two on-disk formats, told apart by the version byte after the "GSCHKPT"
// magic:
//   v2 (GSCHKPT2) — per-block RLE with file/line metadata; used for consolidated checkpoints
//   v3 (GSCHKPT3) — one raw (uncompressed) payload, no per-block metadata; used for quick checkpoints

#include "checkpoint.h"
#include "codec.h"
#include "out.h"

#include "build_id.h"
#include "system.h"
#include "debug/log.h"
#include "io/io_worker.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// A checkpoint file starts with an 8-byte signature: the magic "GSCHKPT"
// and one ASCII version digit.  A new format is a new digit, not a new
// magic (the web app recognises a checkpoint by the magic alone).
static const char CHECKPOINT_MAGIC[] = "GSCHKPT";
#define CHECKPOINT_MAGIC_BYTES 7
#define CHECKPOINT_VERSION_V2  '2' // consolidated (full export)
#define CHECKPOINT_VERSION_V3  '3' // quick (background auto-save)

// The whole signature: magic + version
#define CHECKPOINT_MAGIC_LEN (CHECKPOINT_MAGIC_BYTES + 1)

// Write the signature for `version` into sig[CHECKPOINT_MAGIC_LEN].
static void checkpoint_signature(char *sig, char version) {
    memcpy(sig, CHECKPOINT_MAGIC, CHECKPOINT_MAGIC_BYTES);
    sig[CHECKPOINT_MAGIC_BYTES] = version;
}

// The version digit of a signature, or 0 when it is not a checkpoint's
// (or names a version this build does not read).
static char checkpoint_signature_version(const char *sig) {
    if (memcmp(sig, CHECKPOINT_MAGIC, CHECKPOINT_MAGIC_BYTES) != 0)
        return 0;
    char v = sig[CHECKPOINT_MAGIC_BYTES];
    return (v == CHECKPOINT_VERSION_V2 || v == CHECKPOINT_VERSION_V3) ? v : 0;
}

LOG_USE_CATEGORY_NAME("ckpt");

// Blocks >= this size use RLE compression (v2 only).  A compressed block
// costs a 9-byte flag + size header and 5-6 bytes per chunk, so below a few
// dozen bytes RLE cannot win and only adds a second pass; most small v2
// blocks are scalar device fields of a handful of bytes.  64 sits safely
// above that break-even; it is not tuned beyond it.
#define RLE_THRESHOLD 64

// Pre-allocated buffer capacity for quick checkpoint accumulation (~8 MB)
// Must exceed 4 MB RAM + ROM content + peripheral state + per-block headers.
#define QUICK_BUF_CAPACITY (8 * 1024 * 1024)

// Past this size the quick buffer grows by a fraction, not by doubling
// (buf_append).
#define QUICK_BUF_LINEAR_GROWTH ((size_t)64 * 1024 * 1024)

// A v2 block is RLE-encoded, and decoded, this many raw bytes at a time, so
// a large RAM block costs one piece buffer rather than a second copy of RAM,
// and the busy heartbeat is bumped between pieces.
#define RLE_PIECE_BYTES ((size_t)4 * 1024 * 1024)

// Upper bound on a single read-path malloc driven by an on-disk size field
// (the v3 quick buffer; v2 blocks decode in place, see rle_decode_stream).
// Real checkpoints are bounded by RAM — 768 MiB on the largest supported
// machine (the G3), plus well under a sixteenth of that in device state.
// A corrupt header claiming more is rejected rather than driving an OOM
// on 32-bit (WASM) builds.
#define CHECKPOINT_MAX_ALLOC ((size_t)1024 * 1024 * 1024)

// Persistent write buffer for quick checkpoints (allocated once, reused,
// freed by checkpoint_delete).  A quick write borrows it at open and hands
// it back -- grown, if buf_append had to -- at close, so its capacity is
// what the largest save so far needed: a machine larger than 8 MB pays one
// regrow on its first save, not on every save.
static uint8_t *g_quick_write_buf = NULL;
static size_t g_quick_write_cap = 0;

// stdio buffer for a checkpoint FILE.  A consolidated (v2) checkpoint is a
// stream of small records -- a disk is one per 512-byte block -- and with
// stdio's default ~1 KB buffer every couple of records was a filesystem
// call.  Under WasmFS/OPFS each of those is a synchronous access-handle
// round trip, which made saving or opening a Save State of a machine with
// a hard disk take minutes.  The buffer is allocated with the handle (the
// flexible tail of struct checkpoint), so every path that frees the handle
// after fclose frees it too.
#define CHECKPOINT_STDIO_BUFFER_BYTES (1u * 1024 * 1024)

// The quick save's header, laid down at the front of the buffer at close
// so the whole file is one buffer the I/O worker can write and publish.
#define QUICK_HDR_LEN (CHECKPOINT_MAGIC_LEN + BUILD_ID_LEN + 8 + 8)

// The publish the next quick save will end with (checkpoint_publish_next),
// and the one in flight on the worker: while it is, the buffer is the
// worker's and a save that comes due is skipped and counted.
static char g_publish_final[1024];
static char g_publish_tmp[1024];
static bool g_quick_in_flight = false;
static uint32_t g_quick_skipped = 0;

// === RLE Compression ===
// The codec library's CODEC_GSRLE (src/codec/lib/gsrle.c): chunks of
//   LIT: marker=0x00, uint32_t count, <count raw bytes>
//   RUN: marker=0x01, uint32_t count, uint8_t value

// The compressed bytes of a v2 block, pulled from the file for the decoder:
// at most `left` more.
typedef struct {
    FILE *f;
    uint64_t left;
} rle_pull_t;

static int64_t rle_pull(void *ctx, uint8_t *buf, size_t cap) {
    rle_pull_t *p = ctx;
    size_t n = p->left < cap ? (size_t)p->left : cap;
    if (n == 0)
        return 0;
    size_t got = fread(buf, 1, n, p->f);
    if (got == 0)
        return CODEC_ERR_TRUNCATED;
    p->left -= got;
    return (int64_t)got;
}

// RLE-decode `comp_size` bytes read from `f` straight into `out`, without a
// compressed copy in memory.  Bytes left over once `out` is full are
// skipped, so the stream stays aligned on the next block.  Returns true on
// success.
static bool rle_decode_stream(FILE *f, uint64_t comp_size, uint8_t *out, size_t out_size) {
    rle_pull_t p = {f, comp_size};
    codec_dec_opts_t o = {.in.pull = rle_pull, .in.ctx = &p, .out_len = out_size};
    codec_dec_t *d = codec_dec_new(CODEC_GSRLE, &o, NULL);
    if (!d)
        return false;
    size_t op = 0;
    int rc = 0;
    while (rc == 0) {
        // A large block takes seconds to read: keep proving we are alive
        size_t step = out_size - op < RLE_PIECE_BYTES ? out_size - op : RLE_PIECE_BYTES, n = 0;
        rc = codec_dec_run(d, out + op, step, &n);
        op += n;
        checkpoint_busy_heartbeat();
    }
    codec_dec_free(d);
    if (rc != 1 || op != out_size)
        return false;
    // Skip trailing compressed bytes in bounded steps (fseek takes a long)
    while (p.left > 0) {
        long step = p.left > (uint64_t)RLE_PIECE_BYTES ? (long)RLE_PIECE_BYTES : (long)p.left;
        if (fseek(f, step, SEEK_CUR) != 0)
            return false;
        p.left -= (uint64_t)step;
    }
    return true;
}

// Internal checkpoint handle definition (opaque in headers via common.h)
struct checkpoint {
    FILE *file;
    bool is_writing;
    bool error;
    checkpoint_kind_t kind;
    // Buffered I/O for v3 quick format
    uint8_t *buf; // write-accumulation or decompressed-read buffer
    size_t buf_cap; // allocated capacity
    size_t buf_used; // bytes stored (write) or total decompressed size (read)
    size_t buf_pos; // read cursor position (read only)
    bool buf_owned; // true when buf was malloc'd and must be freed
    // Consolidated write: the file is written as `tmp_path` and renamed
    // over `final_path` at a clean close (removed otherwise), so a failed
    // save never leaves a truncated file where a good one was.
    char *final_path;
    char *tmp_path;
    // stdio buffer for `file` (CHECKPOINT_STDIO_BUFFER_BYTES; present only
    // when the handle was allocated with a FILE to stream)
    char stdio_buf[];
};

// === v3 buffer helpers ===

// Append raw bytes to the accumulation buffer, return true on success
static bool buf_append(checkpoint_t *cp, const void *data, size_t len) {
    if (cp->buf_used + len > cp->buf_cap) {
        // Grow the buffer to fit: double while small, and past
        // QUICK_BUF_LINEAR_GROWTH leave a sixteenth of headroom instead.
        // Doubling there is what made every save of a 768 MB machine fail:
        // the RAM block alone sizes the buffer to ~805 MB, the next small
        // block asked for 1.6 GB more, and the wasm heap is 2 GB.  The
        // headroom absorbs the ROM and device blocks that follow RAM.
        size_t needed = cp->buf_used + len;
        size_t new_cap = cp->buf_cap * 2;
        if (needed >= QUICK_BUF_LINEAR_GROWTH)
            new_cap = needed + needed / 16;
        if (new_cap < needed)
            new_cap = needed;
        uint8_t *new_buf = (uint8_t *)realloc(cp->buf, new_cap);
        if (!new_buf) {
            LOG(0, "Error: Quick checkpoint buffer realloc failed (%zu bytes)", new_cap);
            cp->error = true;
            return false;
        }
        cp->buf = new_buf;
        cp->buf_cap = new_cap;
        // A borrowed quick buffer (not buf_owned) is handed back, grown, at
        // checkpoint_close.
    }
    memcpy(cp->buf + cp->buf_used, data, len);
    cp->buf_used += len;
    return true;
}

// Read raw bytes from the decompressed buffer, return true on success
static bool buf_read(checkpoint_t *cp, void *data, size_t len) {
    if (cp->buf_pos + len > cp->buf_used) {
        LOG(0, "Error: Quick checkpoint buffer underflow (%zu + %zu > %zu)", cp->buf_pos, len, cp->buf_used);
        cp->error = true;
        return false;
    }
    memcpy(data, cp->buf + cp->buf_pos, len);
    cp->buf_pos += len;
    return true;
}

// === Bounded reads from an untrusted stream =================================
//
// Every length in a checkpoint comes off disk, and a checkpoint is a file the
// user supplies.  The helpers here exist so that adding the next
// variable-length field cannot reintroduce the same three bugs: an unbounded
// allocation driven by an on-disk count, a string used without a terminator
// the writer merely promised, and a loop bound taken from the file.  Read a
// count through checkpoint_read_count(), a string
// through checkpoint_read_string(), and both are correct by construction.

// Longest diagnostic filename a block header may claim.  These are __FILE__
// strings naming the save site; nothing in the tree is close, and the cap is
// what stops a crafted 4 GB request on the 32-bit wasm heap.
#define CP_MAX_FNAME 4096u

// Longest path a restore may claim for an image or its delta directory.
#define CP_MAX_PATH 4096u

// Read the v2 block header's `uint32 length + bytes` filename directly from
// the FILE, below the system_read_checkpoint_data layer.  Returns NULL both
// for "absent" (length 0) and for "refused"; the caller distinguishes by
// checking checkpoint->error, which is set only in the second case.  The
// result is always NUL-terminated.
static char *cp_read_block_fname(checkpoint_t *checkpoint) {
    uint32_t fname_len = 0;
    size_t got = fread(&fname_len, 1, sizeof(fname_len), checkpoint->file);
    if (got != sizeof(fname_len)) {
        LOG(0, "Error: Failed to read filename length from checkpoint (got %zu)", got);
        checkpoint->error = true;
        return NULL;
    }
    if (fname_len == 0)
        return NULL;
    if (fname_len > CP_MAX_FNAME) {
        LOG(0, "Error: checkpoint block claims a %u-byte filename (cap %u); refusing", fname_len, CP_MAX_FNAME);
        checkpoint->error = true;
        return NULL;
    }
    char *saved_file = (char *)malloc((size_t)fname_len + 1);
    if (!saved_file) {
        LOG(0, "Error: Out of memory reading checkpoint filename");
        checkpoint->error = true;
        return NULL;
    }
    got = fread(saved_file, 1, fname_len, checkpoint->file);
    if (got != fname_len) {
        LOG(0, "Error: Failed to read filename from checkpoint (got %zu, expected %u)", got, fname_len);
        free(saved_file);
        checkpoint->error = true;
        return NULL;
    }
    saved_file[fname_len] = '\0';
    return saved_file;
}

// FNV-1a over the block name.  The hash only has to separate the names a
// single machine uses, and a collision costs a missed diagnostic rather than
// wrong behaviour -- the size check still stands behind it.
static uint32_t cp_tag_hash(const char *name) {
    uint32_t h = fnv1a32_str(FNV1A32_INIT, name);
    return h ? h : 1u; // 0 is reserved for "unchecked"
}

// Compare a stored tag against what the caller expects.  0 on either side
// means "unchecked", so a block can gain a name on the write and read paths
// independently.  Returns false and flags the checkpoint on a real mismatch.
static bool cp_tag_ok(checkpoint_t *checkpoint, uint32_t stored, const char *tag, const char *file, int line) {
    if (!tag || stored == 0)
        return true;
    uint32_t want = cp_tag_hash(tag);
    if (stored == want)
        return true;
    LOG(0,
        "Error: checkpoint block order diverges -- reading '%s' at %s:%d, but the stream holds a different block "
        "here (tag %08x, expected %08x). The save and restore orders disagree.",
        tag, file ? file : "(unknown)", line, stored, want);
    checkpoint_set_error(checkpoint);
    return false;
}

bool checkpoint_read_count(checkpoint_t *checkpoint, uint32_t *out, uint32_t max, const char *what) {
    *out = 0;
    uint32_t v = 0;
    system_read_checkpoint_data(checkpoint, &v, sizeof(v));
    if (checkpoint_has_error(checkpoint))
        return false;
    if (v > max) {
        LOG(0, "Error: checkpoint claims %u %s (cap %u); refusing the restore", v, what ? what : "items", max);
        checkpoint_set_error(checkpoint);
        return false;
    }
    *out = v;
    return true;
}

void checkpoint_write_string(checkpoint_t *checkpoint, const char *s) {
    uint32_t len = (s && *s) ? (uint32_t)strlen(s) + 1 : 0;
    system_write_checkpoint_data(checkpoint, &len, sizeof(len));
    if (len)
        system_write_checkpoint_data(checkpoint, s, len);
}

char *checkpoint_read_string(checkpoint_t *checkpoint, uint32_t max, const char *what) {
    uint32_t len = 0;
    if (!checkpoint_read_count(checkpoint, &len, max, what))
        return NULL;
    if (len == 0)
        return NULL;
    // One byte more than claimed, and terminate unconditionally: the writer
    // includes its own NUL in `len`, but a hostile file need not, and the
    // result is handed to access(), fopen() and out_printf("%s").
    char *buf = (char *)malloc((size_t)len + 1);
    if (!buf) {
        LOG(0, "Error: out of memory reading a %u-byte %s from checkpoint", len, what ? what : "string");
        checkpoint_set_error(checkpoint);
        return NULL;
    }
    system_read_checkpoint_data(checkpoint, buf, len);
    if (checkpoint_has_error(checkpoint)) {
        free(buf);
        return NULL;
    }
    buf[len] = '\0';
    return buf;
}

void checkpoint_write_blob(checkpoint_t *checkpoint, const void *data, uint32_t len, const char *tag) {
    // No bytes to write means an empty blob, whatever the caller claimed
    if (!data)
        len = 0;
    system_write_checkpoint_data(checkpoint, &len, sizeof(len), tag);
    if (len)
        system_write_checkpoint_data(checkpoint, data, len, tag);
}

uint8_t *checkpoint_read_blob(checkpoint_t *checkpoint, uint32_t max, uint32_t *len, const char *what) {
    uint32_t n = 0;
    *len = 0;
    // The length carries the blob's tag too, so it is checked like the bytes
    system_read_checkpoint_data(checkpoint, &n, sizeof(n), what);
    if (checkpoint_has_error(checkpoint) || n == 0)
        return NULL;
    if (n > max) {
        LOG(0, "Error: checkpoint claims a %u-byte %s (cap %u); refusing the restore", n, what ? what : "blob", max);
        checkpoint_set_error(checkpoint);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc(n);
    if (!buf) {
        // The bytes stay unread, so the stream is out of step: fail it here
        LOG(0, "Error: out of memory reading a %u-byte %s from checkpoint", n, what ? what : "blob");
        checkpoint_set_error(checkpoint);
        return NULL;
    }
    system_read_checkpoint_data(checkpoint, buf, n, what);
    if (checkpoint_has_error(checkpoint)) {
        free(buf);
        return NULL;
    }
    *len = n;
    return buf;
}

// True when the `page` bytes at `pg` are all zero
static bool cp_page_is_zero(const uint8_t *pg, uint32_t page) {
    for (uint32_t b = 0; b < page; b++)
        if (pg[b])
            return false;
    return true;
}

void checkpoint_write_sparse(checkpoint_t *checkpoint, const uint8_t *buf, size_t size, uint32_t page) {
    uint32_t pages = (uint32_t)(size / page), live = 0;
    // The count goes first, so the reader can bound it before the pages
    for (uint32_t i = 0; i < pages; i++)
        if (!cp_page_is_zero(buf + (size_t)i * page, page))
            live++;
    system_write_checkpoint_data(checkpoint, &live, sizeof(live));
    for (uint32_t i = 0; i < pages; i++) {
        const uint8_t *pg = buf + (size_t)i * page;
        if (cp_page_is_zero(pg, page))
            continue;
        system_write_checkpoint_data(checkpoint, &i, sizeof(i));
        system_write_checkpoint_data(checkpoint, pg, page);
    }
}

void checkpoint_read_sparse(checkpoint_t *checkpoint, uint8_t *buf, size_t size, uint32_t page) {
    memset(buf, 0, size); // pages absent from the stream are zero by definition
    uint32_t pages = (uint32_t)(size / page), live = 0;
    if (!checkpoint_read_count(checkpoint, &live, pages, "sparse pages"))
        return;
    for (uint32_t n = 0; n < live; n++) {
        uint32_t i = 0;
        system_read_checkpoint_data(checkpoint, &i, sizeof(i));
        if (checkpoint_has_error(checkpoint))
            return;
        // An index past the buffer is a corrupt stream, not a page to skip
        if (i >= pages) {
            LOG(0, "Error: checkpoint names sparse page %u of %u; refusing the restore", i, pages);
            checkpoint_set_error(checkpoint);
            return;
        }
        system_read_checkpoint_data(checkpoint, buf + (size_t)i * page, page);
    }
}

// === Block I/O ===

// Read a data block with size validation, source metadata, and RLE decompression
static void read_checkpoint_block(checkpoint_t *checkpoint, void *data, size_t size, const char *tag, const char *file,
                                  int line) {
    if (checkpoint && checkpoint->error && !checkpoint->is_writing) {
        // The stream has already failed and said why; the rest of the
        // restore reads zeros, quietly, rather than one error per field.
        memset(data, 0, size);
        return;
    }
    if (!checkpoint || checkpoint->is_writing) {
        LOG(0, "Error: Invalid checkpoint handle for reading");
        if (checkpoint)
            checkpoint->error = true;
        return;
    }

    // v3 buffered read: pull size header + raw data from decompressed buffer
    if (checkpoint->buf) {
        uint32_t stored_size = 0;
        if (!buf_read(checkpoint, &stored_size, sizeof(stored_size)))
            return;
        uint32_t stored_tag = 0;
        if (!buf_read(checkpoint, &stored_tag, sizeof(stored_tag)))
            return;
        if (!cp_tag_ok(checkpoint, stored_tag, tag, file, line))
            return;
        if ((size_t)stored_size != size) {
            LOG(0, "Error: v3 checkpoint size mismatch: expected %zu but got %u at %s:%d", size, stored_size,
                file ? file : "(unknown)", line);
            checkpoint->error = true;
            return;
        }
        if (!buf_read(checkpoint, data, size))
            return;
        return;
    }

    // v2 per-block read path with file/line metadata

    // Read size header
    uint64_t stored_size = 0;
    size_t got = fread(&stored_size, 1, sizeof(stored_size), checkpoint->file);
    if (got != sizeof(stored_size)) {
        LOG(0, "Error: Failed to read size header from checkpoint (got %zu)", got);
        checkpoint->error = true;
        return;
    }

    uint32_t stored_tag = 0;
    got = fread(&stored_tag, 1, sizeof(stored_tag), checkpoint->file);
    if (got != sizeof(stored_tag)) {
        LOG(0, "Error: Failed to read block tag from checkpoint (got %zu)", got);
        checkpoint->error = true;
        return;
    }
    // Checked before the size, so a divergence is reported by NAME rather than
    // as the size mismatch that only sometimes follows it.
    if (!cp_tag_ok(checkpoint, stored_tag, tag, file, line))
        return;

    // Read filename length and filename (for diagnostics)
    char *saved_file = cp_read_block_fname(checkpoint);
    if (checkpoint->error)
        return;

    int32_t saved_line = 0;
    got = fread(&saved_line, 1, sizeof(saved_line), checkpoint->file);
    if (got != sizeof(saved_line)) {
        LOG(0, "Error: Failed to read saved line from checkpoint (got %zu)", got);
        if (saved_file)
            free(saved_file);
        checkpoint->error = true;
        return;
    }

    // Reject sizes that can't fit in size_t before comparing — otherwise a
    // 32-bit size_t may silently truncate a 5 GB stored_size and pretend
    // it matches a 1 GB `size` request.
    if (stored_size > (uint64_t)SIZE_MAX || (uint64_t)size != stored_size) {
        LOG(0, "Error: Checkpoint size mismatch: expected %zu at %s:%d but file contains %llu at %s:%d", size,
            file ? file : "(unknown)", line, (unsigned long long)stored_size, saved_file ? saved_file : "(unknown)",
            saved_line);
        if (saved_file)
            free(saved_file);
        checkpoint->error = true;
        return;
    }

    // Read compression flag
    uint8_t flag = 0;
    got = fread(&flag, 1, 1, checkpoint->file);
    if (got != 1) {
        LOG(0, "Error: Failed to read compression flag from checkpoint");
        if (saved_file)
            free(saved_file);
        checkpoint->error = true;
        return;
    }

    if (flag == 0x00) {
        // Raw data: read directly
        size_t nread = fread(data, 1, size, checkpoint->file);
        if (nread != size) {
            LOG(0, "Error: Failed to read %zu bytes from checkpoint (got %zu)", size, nread);
            checkpoint->error = true;
        }
    } else if (flag == 0x01) {
        // RLE-compressed: read compressed size then compressed data, decode
        uint64_t comp_size = 0;
        got = fread(&comp_size, 1, sizeof(comp_size), checkpoint->file);
        if (got != sizeof(comp_size)) {
            LOG(0, "Error: Failed to read RLE compressed size from checkpoint");
            if (saved_file)
                free(saved_file);
            checkpoint->error = true;
            return;
        }
        // The encoder's worst case is 12 bytes per 5 (a 1-byte literal and
        // a 4-byte run, repeated); anything claiming more is corrupt.
        if (comp_size > (uint64_t)size * 3 + 16) {
            LOG(0, "Error: v2 RLE compressed size %llu is impossible for a %zu-byte block",
                (unsigned long long)comp_size, size);
            if (saved_file)
                free(saved_file);
            checkpoint->error = true;
            return;
        }
        // Decode straight from the stream into the output buffer: no
        // compressed copy, which for a large machine's RAM block would be a
        // second RAM-sized allocation on the 2 GB wasm heap
        if (!rle_decode_stream(checkpoint->file, comp_size, (uint8_t *)data, size)) {
            LOG(0, "Error: RLE decompression failed for %zu-byte block at %s:%d", size, file ? file : "(unknown)",
                line);
            if (saved_file)
                free(saved_file);
            checkpoint->error = true;
            return;
        }
    } else {
        LOG(0, "Error: Unknown compression flag 0x%02x in checkpoint", flag);
        if (saved_file)
            free(saved_file);
        checkpoint->error = true;
        return;
    }

    if (saved_file)
        free(saved_file);
}

// A failed read leaves `data` zeroed, never untouched.  Callers read into a
// local, test a magic or a field, and apply it: on the early returns above
// the local used to keep whatever the stack held, so a failed or mismatched
// block could be applied as garbage -- the AppleTalk restore, whose state is
// process-wide and so survives into the machine that keeps running when the
// load fails, did exactly that.  One zero-fill here covers every caller.
__attribute__((weak)) void checkpoint_busy_heartbeat(void) {}

void system_read_checkpoint_data_loc(checkpoint_t *checkpoint, void *data, size_t size, const char *tag,
                                     const char *file, int line) {
    checkpoint_busy_heartbeat();
    read_checkpoint_block(checkpoint, data, size, tag, file, line);
    if ((!checkpoint || checkpoint->error) && data && size)
        memset(data, 0, size);
}

// Write a data block with size header, source metadata, and optional RLE compression
void system_write_checkpoint_data_loc(checkpoint_t *checkpoint, const void *data, size_t size, const char *tag,
                                      const char *file, int line) {
    checkpoint_busy_heartbeat();
    if (!checkpoint || checkpoint->error || !checkpoint->is_writing) {
        LOG(0, "Error: Invalid checkpoint handle for writing");
        if (checkpoint)
            checkpoint->error = true;
        return;
    }

    // v3 buffered write: append size + tag + raw data to accumulation buffer
    if (checkpoint->buf) {
        uint32_t sz = (uint32_t)size;
        uint32_t tg = tag ? cp_tag_hash(tag) : 0u;
        buf_append(checkpoint, &sz, sizeof(sz));
        buf_append(checkpoint, &tg, sizeof(tg));
        buf_append(checkpoint, data, size);
        return;
    }

    // v2 per-block write path with file/line metadata and per-block RLE

    // Write 64-bit uncompressed size header for validation on read
    uint64_t store_size = (uint64_t)size;
    size_t w = fwrite(&store_size, 1, sizeof(store_size), checkpoint->file);
    if (w != sizeof(store_size)) {
        LOG(0, "Error: Failed to write size header to checkpoint (wrote %zu)", w);
        checkpoint->error = true;
        return;
    }

    // Block tag: 0 when the caller did not name this block.  Always written,
    // so the layout never depends on whether a block happens to be named.
    uint32_t store_tag = tag ? cp_tag_hash(tag) : 0u;
    w = fwrite(&store_tag, 1, sizeof(store_tag), checkpoint->file);
    if (w != sizeof(store_tag)) {
        LOG(0, "Error: Failed to write block tag to checkpoint (wrote %zu)", w);
        checkpoint->error = true;
        return;
    }

    // Write filename length and filename bytes, then the line number
    uint32_t fname_len = file ? (uint32_t)strlen(file) : 0;
    w = fwrite(&fname_len, 1, sizeof(fname_len), checkpoint->file);
    if (w != sizeof(fname_len)) {
        LOG(0, "Error: Failed to write filename length to checkpoint (wrote %zu)", w);
        checkpoint->error = true;
        return;
    }
    if (fname_len > 0) {
        w = fwrite(file, 1, fname_len, checkpoint->file);
        if (w != fname_len) {
            LOG(0, "Error: Failed to write filename to checkpoint (wrote %zu)", w);
            checkpoint->error = true;
            return;
        }
    }

    int32_t iline = (int32_t)line;
    w = fwrite(&iline, 1, sizeof(iline), checkpoint->file);
    if (w != sizeof(iline)) {
        LOG(0, "Error: Failed to write line number to checkpoint (wrote %zu)", w);
        checkpoint->error = true;
        return;
    }

    // Choose raw vs RLE based on block size
    if (size < RLE_THRESHOLD) {
        // Small block: flag=0 then raw data
        uint8_t flag = 0x00;
        w = fwrite(&flag, 1, 1, checkpoint->file);
        if (w != 1) {
            checkpoint->error = true;
            return;
        }
        size_t written = fwrite(data, 1, size, checkpoint->file);
        if (written != size) {
            LOG(0, "Error: Failed to write %zu bytes to checkpoint (wrote %zu)", size, written);
            checkpoint->error = true;
        }
    } else {
        // Large block: flag=1 then RLE-compressed data, encoded one
        // RLE_PIECE_BYTES piece at a time.  No chunk crosses a piece
        // boundary, so the pieces concatenate into one valid stream.
        const uint8_t *in = (const uint8_t *)data;
        int cerr = 0;
        codec_enc_t *enc = codec_enc_new(CODEC_GSRLE, RLE_PIECE_BYTES, -1, &cerr);
        size_t piece_max = codec_enc_bound(CODEC_GSRLE, size < RLE_PIECE_BYTES ? size : RLE_PIECE_BYTES);
        uint8_t *comp_buf = enc ? (uint8_t *)malloc(piece_max) : NULL;
        if (!comp_buf) {
            LOG(0, "Error: Out of memory for RLE compression (%zu bytes)", piece_max);
            codec_enc_free(enc);
            checkpoint->error = true;
            return;
        }
        // First pass: the exact compressed size, which the header states
        // before the data
        uint64_t comp_size = 0;
        for (size_t off = 0; off < size; off += RLE_PIECE_BYTES) {
            size_t n = size - off < RLE_PIECE_BYTES ? size - off : RLE_PIECE_BYTES;
            int64_t c = codec_enc_run(enc, in + off, n, comp_buf, piece_max);
            if (c < 0) {
                LOG(0, "Error: RLE compression failed: %s", codec_strerror(c));
                free(comp_buf);
                codec_enc_free(enc);
                checkpoint->error = true;
                return;
            }
            comp_size += (uint64_t)c;
            checkpoint_busy_heartbeat(); // a 768 MB RAM block takes seconds
        }

        // Write flag + compressed size, then each piece's compressed data
        uint8_t flag = 0x01;
        w = fwrite(&flag, 1, 1, checkpoint->file);
        if (w != 1) {
            free(comp_buf);
            codec_enc_free(enc);
            checkpoint->error = true;
            return;
        }
        w = fwrite(&comp_size, 1, sizeof(comp_size), checkpoint->file);
        if (w != sizeof(comp_size)) {
            free(comp_buf);
            codec_enc_free(enc);
            checkpoint->error = true;
            return;
        }
        for (size_t off = 0; off < size; off += RLE_PIECE_BYTES) {
            size_t n = size - off < RLE_PIECE_BYTES ? size - off : RLE_PIECE_BYTES;
            size_t c = (size_t)codec_enc_run(enc, in + off, n, comp_buf, piece_max);
            w = fwrite(comp_buf, 1, c, checkpoint->file);
            if (w != c) {
                LOG(0, "Error: Failed to write %zu RLE bytes to checkpoint (wrote %zu)", c, w);
                free(comp_buf);
                codec_enc_free(enc);
                checkpoint->error = true;
                return;
            }
            checkpoint_busy_heartbeat();
        }
        codec_enc_free(enc);
        free(comp_buf);
    }
}

// === Handle Management ===

// Open a checkpoint file for reading (auto-detects v2 or v3 format)
// Read a checkpoint's header -- the signature, then the build ID that
// follows it in both formats -- and check the ID against this build.  *version
// receives the format version (0 when the signature is not one).  `loud`
// selects checkpoint_open_read's diagnostics (level 0, both IDs on a
// mismatch) over checkpoint_check_build_id's quieter ones (level 1).
static checkpoint_build_t read_header(FILE *f, const char *filename, bool loud, char *version) {
    char magic[CHECKPOINT_MAGIC_LEN];
    char file_build_id[BUILD_ID_LEN + 1];
    *version = 0;
    if (fread(magic, 1, CHECKPOINT_MAGIC_LEN, f) != CHECKPOINT_MAGIC_LEN) {
        if (loud)
            LOG(0, "Error: %s is not a valid checkpoint (too short)", filename);
        else
            LOG(1, "%s: too short to be a checkpoint", filename);
        return CHECKPOINT_BUILD_UNREADABLE;
    }
    *version = checkpoint_signature_version(magic);
    if (loud && *version != CHECKPOINT_VERSION_V3 && *version != CHECKPOINT_VERSION_V2) {
        LOG(0, "Error: %s is not a valid Granny Smith checkpoint (bad signature)", filename);
        return CHECKPOINT_BUILD_UNREADABLE;
    }
    if (fread(file_build_id, 1, BUILD_ID_LEN, f) != BUILD_ID_LEN) {
        if (loud)
            LOG(0, "Error: Failed to read build ID from %s", filename);
        else
            LOG(1, "%s: too short to be a checkpoint", filename);
        return CHECKPOINT_BUILD_UNREADABLE;
    }
    file_build_id[BUILD_ID_LEN] = '\0';
    if (!*version) {
        LOG(1, "%s: not a checkpoint this build reads (bad signature)", filename);
        return CHECKPOINT_BUILD_UNREADABLE;
    }
    // Validate the build ID against the running application
    if (memcmp(file_build_id, build_id_get(), BUILD_ID_LEN) != 0) {
        if (loud) {
            LOG(0, "Error: Checkpoint build ID mismatch in %s", filename);
            LOG(0, "  checkpoint: %s", file_build_id);
            LOG(0, "  current:    %s", build_id_get());
        } else {
            LOG(1, "%s: saved by another build", filename);
        }
        return CHECKPOINT_BUILD_MISMATCH;
    }
    return CHECKPOINT_BUILD_MATCH;
}

// Read a v3 (quick) payload -- sizes, then the compressed bytes -- into cp->buf
static bool read_quick_payload(checkpoint_t *cp, const char *filename) {
    uint64_t uncompressed_size = 0, compressed_size = 0;
    if (fread(&uncompressed_size, 1, sizeof(uncompressed_size), cp->file) != sizeof(uncompressed_size)) {
        LOG(0, "Error: Failed to read v3 uncompressed size from %s", filename);
        return false;
    }
    if (fread(&compressed_size, 1, sizeof(compressed_size), cp->file) != sizeof(compressed_size)) {
        LOG(0, "Error: Failed to read v3 compressed size from %s", filename);
        return false;
    }
    if (compressed_size > CHECKPOINT_MAX_ALLOC || uncompressed_size > CHECKPOINT_MAX_ALLOC) {
        LOG(0, "Error: v3 size header (%llu / %llu) exceeds CHECKPOINT_MAX_ALLOC (%zu)",
            (unsigned long long)uncompressed_size, (unsigned long long)compressed_size, (size_t)CHECKPOINT_MAX_ALLOC);
        return false;
    }
    // Allocate and read compressed data
    uint8_t *comp_buf = (uint8_t *)malloc((size_t)compressed_size);
    if (!comp_buf) {
        LOG(0, "Error: Out of memory for v3 decompression (%llu bytes)", (unsigned long long)compressed_size);
        return false;
    }
    if (fread(comp_buf, 1, (size_t)compressed_size, cp->file) != (size_t)compressed_size) {
        LOG(0, "Error: Failed to read v3 compressed data from %s", filename);
        free(comp_buf);
        return false;
    }
    // Allocate decompressed buffer and decode
    cp->buf = (uint8_t *)malloc((size_t)uncompressed_size);
    if (!cp->buf) {
        LOG(0, "Error: Out of memory for v3 decompressed data (%llu bytes)", (unsigned long long)uncompressed_size);
        free(comp_buf);
        return false;
    }
    // If compressed_size == uncompressed_size, data is uncompressed (RLE disabled)
    if (compressed_size == uncompressed_size) {
        memcpy(cp->buf, comp_buf, (size_t)uncompressed_size);
    } else if (codec_decode(CODEC_GSRLE, comp_buf, (size_t)compressed_size, cp->buf, (size_t)uncompressed_size) !=
               (int64_t)uncompressed_size) {
        // RLE-compressed data that does not decode to its claimed size
        LOG(0, "Error: v3 RLE decompression failed for %s", filename);
        free(comp_buf);
        free(cp->buf);
        cp->buf = NULL;
        return false;
    }
    free(comp_buf);
    cp->buf_cap = (size_t)uncompressed_size;
    cp->buf_used = (size_t)uncompressed_size;
    cp->buf_pos = 0;
    cp->buf_owned = true;
    return true;
}

checkpoint_t *checkpoint_open_read(const char *filename) {
    // A restore builds a machine beside the running one; on a large machine
    // the idle quick-save buffer (RAM-sized) is what would not fit beside
    // both on the 2 GB wasm heap.  Give it back; the next save regrows it.
    if (!g_quick_in_flight && g_quick_write_cap > QUICK_BUF_CAPACITY) {
        free(g_quick_write_buf);
        g_quick_write_buf = NULL;
        g_quick_write_cap = 0;
    }
    checkpoint_t *cp = (checkpoint_t *)malloc(sizeof(struct checkpoint) + CHECKPOINT_STDIO_BUFFER_BYTES);
    if (!cp)
        return NULL;

    cp->file = fopen(filename, "rb");
    if (!cp->file) {
        free(cp);
        return NULL;
    }
    setvbuf(cp->file, cp->stdio_buf, _IOFBF, CHECKPOINT_STDIO_BUFFER_BYTES);

    // Initialize buffer fields
    cp->buf = NULL;
    cp->buf_cap = 0;
    cp->buf_used = 0;
    cp->buf_pos = 0;
    cp->buf_owned = false;
    cp->final_path = NULL;
    cp->tmp_path = NULL;

    // The signature and the build ID, the same for both formats
    char version = 0;
    if (read_header(cp->file, filename, true, &version) != CHECKPOINT_BUILD_MATCH)
        goto fail;
    if (version == CHECKPOINT_VERSION_V3) {
        // v3 quick format: the whole payload is decompressed into the buffer
        if (!read_quick_payload(cp, filename))
            goto fail;
        // Close the file early; all data is in the buffer
        fclose(cp->file);
        cp->file = NULL;
        cp->kind = CHECKPOINT_KIND_QUICK;
    } else {
        // v2 consolidated format: per-block streaming from the file
        cp->kind = CHECKPOINT_KIND_CONSOLIDATED;
    }

    cp->is_writing = false;
    cp->error = false;
    return cp;

fail:
    fclose(cp->file);
    free(cp);
    return NULL;
}

// Open a checkpoint file for writing
checkpoint_t *checkpoint_open_write(const char *filename, checkpoint_kind_t kind) {
    // A quick save is written by the I/O worker at close (or inline by the
    // same code); only the consolidated kind streams to a FILE here, so only
    // it carries a stdio buffer.
    size_t stdio_bytes = kind != CHECKPOINT_KIND_QUICK ? CHECKPOINT_STDIO_BUFFER_BYTES : 0;
    checkpoint_t *cp = (checkpoint_t *)malloc(sizeof(struct checkpoint) + stdio_bytes);
    if (!cp)
        return NULL;

    cp->file = NULL;
    cp->final_path = NULL;
    cp->tmp_path = NULL;
    if (kind != CHECKPOINT_KIND_QUICK) {
        size_t n = strlen(filename);
        cp->final_path = malloc(n + 1);
        cp->tmp_path = malloc(n + 5);
        if (cp->final_path && cp->tmp_path) {
            memcpy(cp->final_path, filename, n + 1);
            memcpy(cp->tmp_path, filename, n);
            memcpy(cp->tmp_path + n, ".tmp", 5);
            cp->file = fopen(cp->tmp_path, "wb");
        }
        if (!cp->file) {
            free(cp->final_path);
            free(cp->tmp_path);
            free(cp);
            return NULL;
        }
        setvbuf(cp->file, cp->stdio_buf, _IOFBF, stdio_bytes);
    } else {
        snprintf(g_publish_tmp, sizeof g_publish_tmp, "%s", filename);
    }

    cp->is_writing = true;
    cp->error = false;
    cp->kind = kind;

    // Initialize buffer fields
    cp->buf = NULL;
    cp->buf_cap = 0;
    cp->buf_used = 0;
    cp->buf_pos = 0;
    cp->buf_owned = false;

    if (kind == CHECKPOINT_KIND_QUICK) {
        // v3 quick: accumulate data into pre-allocated buffer, write at close
        if (!g_quick_write_buf) {
            g_quick_write_buf = (uint8_t *)malloc(QUICK_BUF_CAPACITY);
            if (!g_quick_write_buf) {
                LOG(0, "Error: Failed to allocate quick checkpoint buffer (%d bytes)", QUICK_BUF_CAPACITY);
                free(cp);
                return NULL;
            }
            g_quick_write_cap = QUICK_BUF_CAPACITY;
        }
        cp->buf = g_quick_write_buf;
        cp->buf_cap = g_quick_write_cap;
        cp->buf_used = QUICK_HDR_LEN; // the header is filled in at close
        cp->buf_owned = false; // static buffer, not freed on close
    } else {
        // v2 consolidated: write magic + build ID immediately, data streamed per-block
        char sig[CHECKPOINT_MAGIC_LEN];
        checkpoint_signature(sig, CHECKPOINT_VERSION_V2);
        if (fwrite(sig, 1, CHECKPOINT_MAGIC_LEN, cp->file) != CHECKPOINT_MAGIC_LEN ||
            fwrite(build_id_get(), 1, BUILD_ID_LEN, cp->file) != BUILD_ID_LEN) {
            LOG(0, "Error: Failed to write checkpoint header to %s", filename);
            fclose(cp->file);
            remove(cp->tmp_path);
            free(cp->final_path);
            free(cp->tmp_path);
            free(cp);
            return NULL;
        }
    }

    return cp;
}

// Get the checkpoint kind (consolidated vs quick)
checkpoint_kind_t checkpoint_get_kind(checkpoint_t *checkpoint) {
    if (!checkpoint)
        return CHECKPOINT_KIND_CONSOLIDATED;
    return checkpoint->kind;
}

// The system layer's report of a finished publish (system.c); a build
// without it (a unit suite) hears nothing.
__attribute__((weak)) void system_quick_checkpoint_written(bool ok, double ms, const char *error) {
    (void)ok;
    (void)ms;
    (void)error;
}

// The quick save's publish ended (emulator thread): the buffer is ours
// again; the system layer hears about it.
static void quick_written(bool ok, double ms, const char *error, void *ud) {
    (void)ud;
    g_quick_in_flight = false;
    system_quick_checkpoint_written(ok, ms, error);
}

void checkpoint_publish_next(const char *final_path) {
    snprintf(g_publish_final, sizeof g_publish_final, "%s", final_path ? final_path : "");
}

bool checkpoint_quick_in_flight(void) {
    return g_quick_in_flight;
}

void checkpoint_quick_wait(void) {
    while (g_quick_in_flight)
        io_worker_wait_idle();
}

uint32_t checkpoint_quick_skipped(void) {
    return g_quick_skipped;
}

void checkpoint_quick_note_skipped(void) {
    g_quick_skipped++;
}

// Close a checkpoint and free its resources
bool checkpoint_close(checkpoint_t *checkpoint) {
    if (!checkpoint)
        return false;

    // v3 quick write: write buffer directly.  v3 deliberately skips RLE —
    // the quick-save buffer is dominated by uncompressible RAM state, so the
    // pass was never paying for itself.  Set compressed_size == uncompressed_size
    // on disk to mark the payload as raw.  v2 still RLE-encodes per block.
    if (checkpoint->is_writing && checkpoint->buf && !checkpoint->error) {
        size_t raw_size = checkpoint->buf_used - QUICK_HDR_LEN;
        // The v3 header, at the front of the buffer: magic + build ID +
        // uncompressed_size + compressed_size ("compressed" = raw: v3 skips
        // RLE, the buffer being mostly uncompressible RAM).
        uint8_t *h = checkpoint->buf;
        checkpoint_signature((char *)h, CHECKPOINT_VERSION_V3);
        h += CHECKPOINT_MAGIC_LEN;
        memcpy(h, build_id_get(), BUILD_ID_LEN);
        h += BUILD_ID_LEN;
        uint64_t uc = (uint64_t)raw_size, cs = (uint64_t)raw_size;
        memcpy(h, &uc, sizeof uc);
        h += sizeof uc;
        memcpy(h, &cs, sizeof cs);
        // Publish: the whole buffer to the tmp path, renamed over the final
        // one -- on the I/O worker when there is one (the buffer is its
        // until the completion lands), else here.
        const char *final = g_publish_final[0] ? g_publish_final : g_publish_tmp;
        if (g_publish_final[0] &&
            io_submit_publish(checkpoint->buf, checkpoint->buf_used, g_publish_tmp, final, quick_written, NULL)) {
            g_quick_in_flight = true;
        } else {
            char err[160];
            double t0 = host_time_ms();
            int rc = io_write_publish(checkpoint->buf, checkpoint->buf_used, g_publish_tmp, final, err, sizeof err);
            if (rc != 0) {
                LOG(0, "Error: quick checkpoint write failed: %s", err);
                checkpoint->error = true;
            }
            quick_written(rc == 0, host_time_ms() - t0, rc == 0 ? NULL : err, NULL);
        }
        g_publish_final[0] = '\0';
    }

    // Free owned buffer (v3 read mode allocates its own buffer); hand a
    // borrowed quick buffer back, with whatever capacity it grew to.
    if (checkpoint->buf_owned && checkpoint->buf) {
        free(checkpoint->buf);
    } else if (checkpoint->is_writing && checkpoint->buf) {
        g_quick_write_buf = checkpoint->buf;
        g_quick_write_cap = checkpoint->buf_cap;
    }

    bool ok = !checkpoint->error;
    if (checkpoint->file) {
        bool closed = fclose(checkpoint->file) == 0;
        ok = ok && closed;
        if (checkpoint->tmp_path) {
            // Consolidated: publish the finished file, or drop the partial one.
            if (ok && rename(checkpoint->tmp_path, checkpoint->final_path) != 0) {
                LOG(0, "Error: cannot rename %s over %s", checkpoint->tmp_path, checkpoint->final_path);
                ok = false;
            }
            if (!ok)
                remove(checkpoint->tmp_path);
        }
    }
    free(checkpoint->final_path);
    free(checkpoint->tmp_path);
    free(checkpoint);
    return ok;
}

// Check if a checkpoint encountered an error during read/write
bool checkpoint_has_error(checkpoint_t *checkpoint) {
    return checkpoint ? checkpoint->error : true;
}

// Flag the checkpoint as having encountered an error
void checkpoint_set_error(checkpoint_t *checkpoint) {
    if (checkpoint)
        checkpoint->error = true;
}

// === File Serialization ===

// Write a file to the checkpoint.  A quick (v3) checkpoint references a file
// under /opfs/ and embeds anything else; a consolidated (v2) one always embeds.
void checkpoint_write_file_loc(checkpoint_t *checkpoint, const char *path, const char *file, int line) {
    if (!checkpoint || checkpoint->error || !checkpoint->is_writing) {
        LOG(0, "Error: Invalid checkpoint handle for writing (file block)");
        if (checkpoint)
            checkpoint->error = true;
        return;
    }

    // v3 buffered write: ref-only for persistent files, embed content for volatile files
    if (checkpoint->buf) {
        uint32_t name_len = (path && path[0]) ? (uint32_t)strlen(path) : 0;
        buf_append(checkpoint, &name_len, sizeof(name_len));
        if (name_len) {
            buf_append(checkpoint, path, name_len);
        }
        // Paths under /opfs/ are persistent (OPFS-backed). Everything else
        // (including /tmp/) is volatile.
        bool persistent = (path && strncmp(path, "/opfs/", 6) == 0);
        uint8_t has_content = (!persistent && path && path[0]) ? 1 : 0;
        buf_append(checkpoint, &has_content, 1);
        if (has_content) {
            // Read file content into the buffer (ROM is ~128-256 KB, negligible)
            uint64_t content_size = 0;
            FILE *f = fopen(path, "rb");
            if (f) {
                fseek(f, 0, SEEK_END);
                long sz = ftell(f);
                if (sz > 0)
                    content_size = (uint64_t)sz;
                fseek(f, 0, SEEK_SET);
            }
            buf_append(checkpoint, &content_size, sizeof(content_size));
            if (f && content_size > 0) {
                uint8_t fbuf[8192];
                size_t r;
                while ((r = fread(fbuf, 1, sizeof(fbuf), f)) > 0) {
                    buf_append(checkpoint, fbuf, r);
                }
                fclose(f);
            } else if (f) {
                fclose(f);
            }
        }
        return;
    }

    // v2 per-block write: a consolidated checkpoint is self-contained, so the
    // file's contents are always embedded.
    uint64_t content_size = 0;
    uint32_t name_len = (path && path[0]) ? (uint32_t)strlen(path) : 0;
    if (path && path[0]) {
        FILE *f = fopen(path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            if (sz > 0)
                content_size = (uint64_t)sz;
            fclose(f);
        }
    }
    uint64_t payload_size = 4 + name_len + 1 + 8 + content_size;

    // Write outer header
    size_t w;
    w = fwrite(&payload_size, 1, sizeof(payload_size), checkpoint->file);
    if (w != sizeof(payload_size)) {
        checkpoint->error = true;
        return;
    }
    uint32_t fname_len = file ? (uint32_t)strlen(file) : 0;
    w = fwrite(&fname_len, 1, sizeof(fname_len), checkpoint->file);
    if (w != sizeof(fname_len)) {
        checkpoint->error = true;
        return;
    }
    if (fname_len) {
        w = fwrite(file, 1, fname_len, checkpoint->file);
        if (w != fname_len) {
            checkpoint->error = true;
            return;
        }
    }
    int32_t iline = (int32_t)line;
    w = fwrite(&iline, 1, sizeof(iline), checkpoint->file);
    if (w != sizeof(iline)) {
        checkpoint->error = true;
        return;
    }

    // Write payload: name length and name bytes
    w = fwrite(&name_len, 1, sizeof(name_len), checkpoint->file);
    if (w != sizeof(name_len)) {
        checkpoint->error = true;
        return;
    }
    if (name_len) {
        w = fwrite(path, 1, name_len, checkpoint->file);
        if (w != name_len) {
            checkpoint->error = true;
            return;
        }
    }
    // Content flag (always set in a consolidated checkpoint)
    uint8_t has_content = 1;
    w = fwrite(&has_content, 1, 1, checkpoint->file);
    if (w != 1) {
        checkpoint->error = true;
        return;
    }
    w = fwrite(&content_size, 1, sizeof(content_size), checkpoint->file);
    if (w != sizeof(content_size)) {
        checkpoint->error = true;
        return;
    }
    if (content_size > 0) {
        FILE *f = fopen(path, "rb");
        if (!f) {
            // The source file went away between probe and write — there's
            // no honest payload to emit, and zero-padding the slot would
            // silently corrupt restore. Fail the checkpoint so
            // the user sees the error rather than a half-written file.
            LOG(0, "Error: cannot read '%s' for checkpoint write: source file missing", path);
            checkpoint->error = true;
            return;
        } else {
            uint8_t buf[8192];
            size_t r;
            while ((r = fread(buf, 1, sizeof(buf), f)) > 0) {
                size_t wr = fwrite(buf, 1, r, checkpoint->file);
                if (wr != r) {
                    fclose(f);
                    checkpoint->error = true;
                    return;
                }
            }
            fclose(f);
        }
    }
}

// Read a file block from the checkpoint into a buffer
size_t checkpoint_read_file_loc(checkpoint_t *checkpoint, uint8_t *dest, size_t capacity, char **out_path,
                                const char *file, int line) {
    if (out_path)
        *out_path = NULL;
    if (checkpoint && checkpoint->error && !checkpoint->is_writing)
        return 0; // the stream has already failed and said why
    if (!checkpoint || checkpoint->is_writing) {
        LOG(0, "Error: Invalid checkpoint handle for reading (file block)");
        if (checkpoint)
            checkpoint->error = true;
        return 0;
    }

    // v3 buffered read: path + optional content from decompressed buffer
    if (checkpoint->buf) {
        uint32_t name_len = 0;
        if (!buf_read(checkpoint, &name_len, sizeof(name_len)))
            return 0;
        // A path is bounded like a block's file name: an unbounded on-disk
        // length would drive an allocation of up to 4 GB.
        if (name_len > CP_MAX_FNAME) {
            LOG(0, "Error: checkpoint file block claims a %u-byte path (cap %u); refusing", name_len, CP_MAX_FNAME);
            checkpoint->error = true;
            return 0;
        }
        char *name = NULL;
        if (name_len) {
            name = (char *)malloc(name_len + 1);
            if (!name) {
                checkpoint->error = true;
                return 0;
            }
            if (!buf_read(checkpoint, name, name_len)) {
                free(name);
                return 0;
            }
            name[name_len] = '\0';
        }
        if (out_path)
            *out_path = name;
        else if (name)
            free(name);

        // Has embedded content? (volatile files are embedded, persistent are ref-only)
        uint8_t has_content = 0;
        if (!buf_read(checkpoint, &has_content, 1))
            return 0;

        size_t loaded = 0;
        if (has_content) {
            // Read embedded content from the buffer
            uint64_t content_size = 0;
            if (!buf_read(checkpoint, &content_size, sizeof(content_size)))
                return 0;
            if (content_size > 0 && dest && capacity > 0) {
                size_t to_copy = ((size_t)content_size > capacity) ? capacity : (size_t)content_size;
                if (!buf_read(checkpoint, dest, to_copy))
                    return loaded;
                loaded = to_copy;
                // Skip any excess content beyond dest capacity
                size_t excess = (size_t)content_size - to_copy;
                if (excess > checkpoint->buf_used - checkpoint->buf_pos) {
                    LOG(0, "Error: checkpoint file block overruns the buffer");
                    checkpoint->error = true;
                    return loaded;
                }
                checkpoint->buf_pos += excess;
            } else if (content_size > 0) {
                // Skip content we can't store (no dest buffer)
                if (content_size > checkpoint->buf_used - checkpoint->buf_pos) {
                    LOG(0, "Error: checkpoint file block overruns the buffer");
                    checkpoint->error = true;
                    return 0;
                }
                checkpoint->buf_pos += (size_t)content_size;
            }
        } else {
            // Reference-only: read content from the file on disk
            if (out_path && *out_path && **out_path && dest && capacity > 0) {
                FILE *f = fopen(*out_path, "rb");
                if (f) {
                    loaded = fread(dest, 1, capacity, f);
                    fclose(f);
                } else {
                    // The referenced file is gone (user wiped /opfs/images,
                    // or the source image was deleted post-checkpoint).
                    // Surface this rather than silently returning loaded=0,
                    // which a caller can't distinguish from "zero-byte file".
                    LOG(0, "Warning: checkpoint references missing file '%s'", *out_path);
                    checkpoint->error = true;
                }
            }
        }
        return loaded;
    }

    // v2 per-block read path
    (void)file;
    (void)line;

    // Read outer header
    uint64_t stored_size = 0;
    size_t got = fread(&stored_size, 1, sizeof(stored_size), checkpoint->file);
    if (got != sizeof(stored_size)) {
        checkpoint->error = true;
        return 0;
    }
    // Same bounded read as the v2 path; the name is read for stream alignment
    // and discarded, but an unbounded length here drove a 4 GB malloc too.
    char *skipped = cp_read_block_fname(checkpoint);
    if (checkpoint->error)
        return 0;
    free(skipped);
    int32_t saved_line = 0;
    got = fread(&saved_line, 1, sizeof(saved_line), checkpoint->file);
    if (got != sizeof(saved_line)) {
        checkpoint->error = true;
        return 0;
    }

    // Read payload (reference always first)
    uint32_t name_len2 = 0;
    got = fread(&name_len2, 1, sizeof(name_len2), checkpoint->file);
    if (got != sizeof(name_len2)) {
        checkpoint->error = true;
        return 0;
    }
    // Bounded as above: the path length is an on-disk value.
    if (name_len2 > CP_MAX_FNAME) {
        LOG(0, "Error: checkpoint file block claims a %u-byte path (cap %u); refusing", name_len2, CP_MAX_FNAME);
        checkpoint->error = true;
        return 0;
    }
    char *name = NULL;
    if (name_len2) {
        name = (char *)malloc(name_len2 + 1);
        if (!name) {
            checkpoint->error = true;
            return 0;
        }
        got = fread(name, 1, name_len2, checkpoint->file);
        if (got != name_len2) {
            free(name);
            checkpoint->error = true;
            return 0;
        }
        name[name_len2] = '\0';
    }
    if (out_path)
        *out_path = name;
    else if (name)
        free(name);

    // Has content?
    uint8_t has_content = 0;
    got = fread(&has_content, 1, 1, checkpoint->file);
    if (got != 1) {
        checkpoint->error = true;
        return 0;
    }

    size_t loaded = 0;
    if (has_content) {
        uint64_t content_size = 0;
        got = fread(&content_size, 1, sizeof(content_size), checkpoint->file);
        if (got != sizeof(content_size)) {
            checkpoint->error = true;
            return 0;
        }
        uint64_t remaining = content_size;
        uint8_t buf[8192];
        while (remaining > 0) {
            size_t to_read = (remaining > sizeof(buf)) ? sizeof(buf) : (size_t)remaining;
            size_t r = fread(buf, 1, to_read, checkpoint->file);
            if (r != to_read) {
                checkpoint->error = true;
                return loaded;
            }
            if (dest && loaded < capacity) {
                size_t can_copy = capacity - loaded;
                if (can_copy > r)
                    can_copy = r;
                memcpy(dest + loaded, buf, can_copy);
                loaded += can_copy;
            }
            remaining -= r;
        }
    } else {
        // This build's consolidated writer always embeds, and build-ID gating
        // refuses every file an older build wrote: a reference here is corrupt.
        LOG(0, "Error: consolidated checkpoint file block for '%s' carries no content",
            (out_path && *out_path) ? *out_path : "(unnamed)");
        checkpoint->error = true;
    }
    return loaded;
}

checkpoint_build_t checkpoint_check_build_id(const char *filename) {
    FILE *f = fopen(filename, "rb");
    if (!f)
        return CHECKPOINT_BUILD_UNREADABLE;
    char version = 0;
    checkpoint_build_t r = read_header(f, filename, false, &version);
    fclose(f);
    return r;
}

bool checkpoint_validate_build_id(const char *filename) {
    return checkpoint_check_build_id(filename) == CHECKPOINT_BUILD_MATCH;
}
