// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint.c
// Checkpoint file I/O: open/close, parts, block read/write, file blocks.
//
// One format for both kinds of checkpoint (docs/internals/core/checkpointing.md):
//
//   header        signature "GSCHKPT4", build id, kind, and the offset and
//                 size of each section below
//   description   the machine's description (empty until a writer fills it)
//   files         embedded files (empty until a writer fills it)
//   blocks        the parts' blocks, each part one contiguous run
//   index         one entry per part: name, offset, size, flags
//
// A part is found by its name through the index, not by its position, so
// the order a machine is built in and the order it was saved in need not
// agree.  The index is written last, as a trailer the header points at, so
// both writers stream: a quick checkpoint into one memory buffer the I/O
// worker publishes, a consolidated one into a file.  Quick and consolidated
// differ only in settings: a consolidated checkpoint embeds every file and
// may RLE-encode a block (a per-block flag); a quick one references files
// that persist and writes every block raw.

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
#include <sys/types.h>

LOG_USE_CATEGORY_NAME("ckpt");

// A checkpoint file starts with an 8-byte signature: the magic "GSCHKPT"
// and one ASCII version digit.  A new format is a new digit, not a new
// magic (the web app recognises a checkpoint by the magic alone).
static const char CHECKPOINT_MAGIC[] = "GSCHKPT";
#define CHECKPOINT_MAGIC_BYTES 7
#define CHECKPOINT_VERSION     '4'
#define CHECKPOINT_MAGIC_LEN   (CHECKPOINT_MAGIC_BYTES + 1)

// The fixed header: signature, build id, kind (u8) and three reserved
// bytes, the description and files sections (offset, size: u64 each), the
// index (offset u64, entry count u32) and four reserved bytes.
#define CP_HDR_KIND_OFF (CHECKPOINT_MAGIC_LEN + BUILD_ID_LEN)
#define CP_HDR_LEN      (CP_HDR_KIND_OFF + 4 + 5 * 8 + 4 + 4)

// An index entry: the part's name (NUL-padded), its offset and size in the
// file, flags (none defined yet; a reader refuses any it does not know).
#define CP_PART_NAME_MAX   32
#define CP_INDEX_ENTRY_LEN (CP_PART_NAME_MAX + 8 + 8 + 4 + 4)

// Most parts a checkpoint may index.  A machine has well under two hundred
// (a part per device, per slot card, per drive); the cap stops an on-disk
// count from driving the index allocation.
#define CP_MAX_PARTS 4096u

// A block's encoding byte: raw bytes, RLE-encoded bytes, or a file block.
#define CP_ENC_RAW  0x00
#define CP_ENC_RLE  0x01
#define CP_ENC_FILE 0x02

// Blocks >= this size use RLE compression (consolidated only).  A compressed
// block costs an 8-byte size and 5-6 bytes per chunk, so below a few dozen
// bytes RLE cannot win and only adds a second pass; most small blocks are
// scalar device fields of a handful of bytes.  64 sits safely above that
// break-even; it is not tuned beyond it.
#define RLE_THRESHOLD 64

// Pre-allocated buffer capacity for quick checkpoint accumulation (~8 MB)
// Must exceed 4 MB RAM + ROM content + peripheral state + per-block headers.
#define QUICK_BUF_CAPACITY (8 * 1024 * 1024)

// Past this size the quick buffer grows by a fraction, not by doubling
// (buf_append).
#define QUICK_BUF_LINEAR_GROWTH ((size_t)64 * 1024 * 1024)

// A block is RLE-encoded, and decoded, this many raw bytes at a time, so a
// large RAM block costs one piece buffer rather than a second copy of RAM,
// and the busy heartbeat is bumped between pieces.
#define RLE_PIECE_BYTES ((size_t)4 * 1024 * 1024)

// Persistent write buffer for quick checkpoints (allocated once, reused,
// freed by checkpoint_delete).  A quick write borrows it at open and hands
// it back -- grown, if buf_append had to -- at close, so its capacity is
// what the largest save so far needed: a machine larger than 8 MB pays one
// regrow on its first save, not on every save.
static uint8_t *g_quick_write_buf = NULL;
static size_t g_quick_write_cap = 0;

// stdio buffer for a checkpoint FILE.  A checkpoint is a stream of small
// records -- a disk is one per 512-byte block -- and with stdio's default
// ~1 KB buffer every couple of records was a filesystem call.  Under
// WasmFS/OPFS each of those is a synchronous access-handle round trip, which
// made saving or opening a Save State of a machine with a hard disk take
// minutes.  The buffer is allocated with the handle (the flexible tail of
// struct checkpoint), so every path that frees the handle after fclose
// frees it too.
#define CHECKPOINT_STDIO_BUFFER_BYTES (1u * 1024 * 1024)

// The publish the next quick save will end with (checkpoint_publish_next),
// and the one in flight on the worker: while it is, the buffer is the
// worker's and a save that comes due is skipped and counted.
static char g_publish_final[1024];
static char g_publish_tmp[1024];
static bool g_quick_in_flight = false;
static uint32_t g_quick_skipped = 0;

// One index entry, in memory.
typedef struct {
    char name[CP_PART_NAME_MAX];
    uint64_t off;
    uint64_t size;
    bool opened; // read side: the restore asked for this part
} cp_part_t;

// Internal checkpoint handle definition (opaque in headers via common.h)
struct checkpoint {
    FILE *file;
    bool is_writing;
    bool error;
    checkpoint_kind_t kind;
    // Write side, quick: the accumulation buffer (borrowed from
    // g_quick_write_buf; the header is laid down at its front at close).
    uint8_t *buf;
    size_t buf_cap;
    size_t buf_used;
    // Write side: the offset the next byte lands at.  Read side: the
    // offset the next byte comes from, and the end of what may be read --
    // the open part's end, or the end of the blocks section.
    uint64_t pos;
    uint64_t end;
    // Where the blocks section starts and ends (read side)
    uint64_t blocks_off;
    uint64_t blocks_end;
    // The parts: written so far, or read from the index
    cp_part_t *parts;
    uint32_t n_parts;
    uint32_t cap_parts;
    // The part being written or read (-1 for none), and the ordinal of the
    // next block in it, for diagnostics
    int cur_part;
    uint32_t block_no;
    // Consolidated write: the file is written as `tmp_path` and renamed
    // over `final_path` at a clean close (removed otherwise), so a failed
    // save never leaves a truncated file where a good one was.
    char *final_path;
    char *tmp_path;
    // stdio buffer for `file` (CHECKPOINT_STDIO_BUFFER_BYTES; present only
    // when the handle was allocated with a FILE to stream)
    char stdio_buf[];
};

// The open part's name, for a diagnostic
static const char *cp_part_name(const checkpoint_t *cp) {
    if (cp->cur_part < 0)
        return "(no part)";
    return cp->parts[cp->cur_part].name[0] ? cp->parts[cp->cur_part].name : "(unnamed)";
}

// === Writing ===

// Append raw bytes to the quick accumulation buffer, return true on success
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
        // A borrowed quick buffer is handed back, grown, at checkpoint_close.
    }
    memcpy(cp->buf + cp->buf_used, data, len);
    cp->buf_used += len;
    return true;
}

// Write `len` bytes at the write position: into the quick buffer, or to the
// consolidated file.  Returns true on success (else flags the checkpoint).
static bool cp_out(checkpoint_t *cp, const void *data, size_t len) {
    if (cp->error)
        return false;
    if (len == 0)
        return true;
    if (cp->buf) {
        if (!buf_append(cp, data, len))
            return false;
    } else if (fwrite(data, 1, len, cp->file) != len) {
        LOG(0, "Error: Failed to write %zu bytes to checkpoint", len);
        cp->error = true;
        return false;
    }
    cp->pos += len;
    return true;
}

// Grow the parts list by one entry named `name`, at the write position.
static bool cp_parts_push(checkpoint_t *cp, const char *name) {
    if (cp->n_parts == cp->cap_parts) {
        uint32_t cap = cp->cap_parts ? cp->cap_parts * 2 : 64;
        cp_part_t *p = realloc(cp->parts, (size_t)cap * sizeof(*p));
        if (!p) {
            LOG(0, "Error: out of memory indexing checkpoint part '%s'", name);
            cp->error = true;
            return false;
        }
        cp->parts = p;
        cp->cap_parts = cap;
    }
    cp_part_t *e = &cp->parts[cp->n_parts];
    memset(e, 0, sizeof *e);
    snprintf(e->name, sizeof e->name, "%s", name);
    e->off = cp->pos;
    cp->cur_part = (int)cp->n_parts++;
    cp->block_no = 0;
    return true;
}

// Close the part being written: its size is what was written since it began.
static void cp_part_finish(checkpoint_t *cp) {
    if (cp->is_writing && cp->cur_part >= 0)
        cp->parts[cp->cur_part].size = cp->pos - cp->parts[cp->cur_part].off;
}

// The index of the part named `name`, or -1
static int cp_find_part(const checkpoint_t *cp, const char *name) {
    for (uint32_t i = 0; i < cp->n_parts; i++)
        if (strncmp(cp->parts[i].name, name, CP_PART_NAME_MAX) == 0)
            return (int)i;
    return -1;
}

void checkpoint_part_begin(checkpoint_t *cp, const char *name) {
    if (!cp || cp->error || !cp->is_writing)
        return;
    if (!name || strlen(name) >= CP_PART_NAME_MAX) {
        LOG(0, "Error: checkpoint part name '%s' is empty or too long", name ? name : "(null)");
        cp->error = true;
        return;
    }
    // A name is found by the index, so it has to be unique
    if (cp_find_part(cp, name) >= 0) {
        LOG(0, "Error: checkpoint part '%s' is written twice", name);
        cp->error = true;
        return;
    }
    cp_part_finish(cp);
    cp_parts_push(cp, name);
}

// A block written before any part was opened goes to an unnamed part (the
// unit suites write bare streams).
static void cp_ensure_write_part(checkpoint_t *cp) {
    if (cp->cur_part < 0)
        cp_parts_push(cp, "");
}

// === Reading ===

// Read `len` bytes from the read position, bounded by the region's end.
// Returns true on success (else flags the checkpoint).
static bool cp_in(checkpoint_t *cp, void *data, size_t len) {
    if (cp->error)
        return false;
    if (len > cp->end - cp->pos) {
        LOG(0, "Error: checkpoint part '%s' ends before block %u is complete (%llu bytes left, %zu wanted)",
            cp_part_name(cp), cp->block_no, (unsigned long long)(cp->end - cp->pos), len);
        cp->error = true;
        return false;
    }
    if (len && fread(data, 1, len, cp->file) != len) {
        LOG(0, "Error: checkpoint file is shorter than its index says");
        cp->error = true;
        return false;
    }
    cp->pos += len;
    return true;
}

// Skip `len` bytes, bounded like cp_in
static bool cp_skip(checkpoint_t *cp, uint64_t len) {
    if (cp->error)
        return false;
    if (len > cp->end - cp->pos) {
        LOG(0, "Error: checkpoint block in part '%s' overruns the part", cp_part_name(cp));
        cp->error = true;
        return false;
    }
    while (len > 0) {
        off_t step = len > (uint64_t)RLE_PIECE_BYTES ? (off_t)RLE_PIECE_BYTES : (off_t)len;
        if (fseeko(cp->file, step, SEEK_CUR) != 0) {
            cp->error = true;
            return false;
        }
        len -= (uint64_t)step;
        cp->pos += (uint64_t)step;
    }
    return true;
}

// Seek the read position to `off`, reading up to `end`
static bool cp_seek(checkpoint_t *cp, uint64_t off, uint64_t end) {
    if (off > (uint64_t)INT64_MAX || fseeko(cp->file, (off_t)off, SEEK_SET) != 0) {
        LOG(0, "Error: cannot seek to offset %llu in checkpoint", (unsigned long long)off);
        cp->error = true;
        return false;
    }
    cp->pos = off;
    cp->end = end;
    return true;
}

bool checkpoint_part_open(checkpoint_t *cp, const char *name) {
    if (!cp || cp->is_writing)
        return false;
    if (cp->error)
        return false;
    int i = cp_find_part(cp, name);
    if (i < 0) {
        LOG(0, "Error: checkpoint does not match the machine: it has no part '%s'", name);
        cp->error = true;
        return false;
    }
    if (cp->parts[i].opened) {
        LOG(0, "Error: checkpoint part '%s' is read twice", name);
        cp->error = true;
        return false;
    }
    cp->parts[i].opened = true;
    cp->cur_part = i;
    cp->block_no = 0;
    return cp_seek(cp, cp->parts[i].off, cp->parts[i].off + cp->parts[i].size);
}

bool checkpoint_part_end(checkpoint_t *cp) {
    if (!cp || cp->is_writing || cp->error)
        return !checkpoint_has_error(cp);
    if (cp->cur_part < 0)
        return true;
    // A restore that read less than its part's save wrote disagrees with it
    if (cp->pos != cp->end) {
        LOG(0, "Error: checkpoint part '%s' was restored with %llu bytes unread: its save and restore disagree",
            cp_part_name(cp), (unsigned long long)(cp->end - cp->pos));
        cp->error = true;
        return false;
    }
    cp->cur_part = -1;
    return cp_seek(cp, cp->blocks_end, cp->blocks_end);
}

const char *checkpoint_unread_part(checkpoint_t *cp) {
    if (!cp || cp->is_writing)
        return NULL;
    for (uint32_t i = 0; i < cp->n_parts; i++)
        if (!cp->parts[i].opened)
            return cp->parts[i].name;
    return NULL;
}

bool checkpoint_has_part(checkpoint_t *cp, const char *name) {
    return cp && cp_find_part(cp, name) >= 0;
}

// === RLE Compression ===
// The codec library's CODEC_GSRLE (src/codec/lib/gsrle.c): chunks of
//   LIT: marker=0x00, uint32_t count, <count raw bytes>
//   RUN: marker=0x01, uint32_t count, uint8_t value

// The compressed bytes of a block, pulled from the file for the decoder: at
// most `left` more.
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

// RLE-decode `comp_size` bytes (already bounded by the region) from the read
// position straight into `out`, without a compressed copy in memory.  Bytes
// left over once `out` is full are skipped, so the stream stays aligned on
// the next block.  Returns true on success.
static bool rle_decode_stream(checkpoint_t *cp, uint64_t comp_size, uint8_t *out, size_t out_size) {
    rle_pull_t p = {cp->file, comp_size};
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
    cp->pos += comp_size - p.left;
    if (rc != 1 || op != out_size)
        return false;
    return cp_skip(cp, p.left);
}

// === Block tags ===

// FNV-1a over the block name.  The hash only has to separate the names a
// single part uses, and a collision costs a missed diagnostic rather than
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
        "Error: checkpoint block order diverges -- reading '%s' at %s:%d as block %u of part '%s', but the part "
        "holds a different block there (tag %08x, expected %08x). The part's save and restore disagree.",
        tag, file ? file : "(unknown)", line, checkpoint->block_no, cp_part_name(checkpoint), stored, want);
    checkpoint_set_error(checkpoint);
    return false;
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

// Longest path a file block may claim; the cap is what stops a crafted 4 GB
// request on the 32-bit wasm heap.
#define CP_MAX_FNAME 4096u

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
//
// Every record in a part is [size u64][tag u32][encoding u8] and a payload,
// so a part can be walked without knowing what wrote it.  A data block's
// payload is its `size` bytes raw, or (RLE) [compressed size u64] and the
// compressed bytes.  A file block (below) is the third encoding.

// Read a data block with size and tag validation and RLE decompression
static void read_checkpoint_block(checkpoint_t *checkpoint, void *data, size_t size, const char *tag, const char *file,
                                  int line) {
    if (checkpoint && checkpoint->error && !checkpoint->is_writing)
        return; // the stream has already failed and said why
    if (!checkpoint || checkpoint->is_writing) {
        LOG(0, "Error: Invalid checkpoint handle for reading");
        if (checkpoint)
            checkpoint->error = true;
        return;
    }

    uint64_t stored_size = 0;
    uint32_t stored_tag = 0;
    uint8_t enc = 0;
    if (!cp_in(checkpoint, &stored_size, sizeof stored_size) || !cp_in(checkpoint, &stored_tag, sizeof stored_tag))
        return;
    // Checked before the size, so a divergence is reported by NAME rather than
    // as the size mismatch that only sometimes follows it.
    if (!cp_tag_ok(checkpoint, stored_tag, tag, file, line))
        return;
    // Reject sizes that can't fit in size_t before comparing -- otherwise a
    // 32-bit size_t may silently truncate a 5 GB stored_size and pretend
    // it matches a 1 GB `size` request.
    if (stored_size > (uint64_t)SIZE_MAX || (uint64_t)size != stored_size) {
        LOG(0, "Error: Checkpoint size mismatch: expected %zu at %s:%d but block %u of part '%s' holds %llu", size,
            file ? file : "(unknown)", line, checkpoint->block_no, cp_part_name(checkpoint),
            (unsigned long long)stored_size);
        checkpoint->error = true;
        return;
    }
    if (!cp_in(checkpoint, &enc, 1))
        return;
    if (enc == CP_ENC_RAW) {
        cp_in(checkpoint, data, size);
    } else if (enc == CP_ENC_RLE) {
        uint64_t comp_size = 0;
        if (!cp_in(checkpoint, &comp_size, sizeof comp_size))
            return;
        // The encoder's worst case is 12 bytes per 5 (a 1-byte literal and
        // a 4-byte run, repeated); anything claiming more is corrupt, and
        // nothing may claim more than the part holds.
        if (comp_size > (uint64_t)size * 3 + 16) {
            LOG(0, "Error: RLE compressed size %llu is impossible for a %zu-byte block in part '%s'",
                (unsigned long long)comp_size, size, cp_part_name(checkpoint));
            checkpoint->error = true;
            return;
        }
        if (comp_size > checkpoint->end - checkpoint->pos) {
            LOG(0, "Error: block %u of checkpoint part '%s' runs past the part's end", checkpoint->block_no,
                cp_part_name(checkpoint));
            checkpoint->error = true;
            return;
        }
        // Decode straight from the stream into the output buffer: no
        // compressed copy, which for a large machine's RAM block would be a
        // second RAM-sized allocation on the 2 GB wasm heap
        if (!rle_decode_stream(checkpoint, comp_size, (uint8_t *)data, size)) {
            LOG(0, "Error: RLE decompression failed for %zu-byte block at %s:%d", size, file ? file : "(unknown)",
                line);
            checkpoint->error = true;
            return;
        }
    } else {
        LOG(0, "Error: block %u of checkpoint part '%s' has encoding 0x%02x where %s:%d reads data",
            checkpoint->block_no, cp_part_name(checkpoint), enc, file ? file : "(unknown)", line);
        checkpoint->error = true;
        return;
    }
    checkpoint->block_no++;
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

// Write `size` bytes RLE-encoded, one RLE_PIECE_BYTES piece at a time.  No
// chunk crosses a piece boundary, so the pieces concatenate into one valid
// stream.  A first pass finds the exact compressed size, which precedes the
// data.
static void write_rle(checkpoint_t *checkpoint, const uint8_t *in, size_t size) {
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
    uint64_t comp_size = 0;
    for (size_t off = 0; off < size; off += RLE_PIECE_BYTES) {
        size_t n = size - off < RLE_PIECE_BYTES ? size - off : RLE_PIECE_BYTES;
        int64_t c = codec_enc_run(enc, in + off, n, comp_buf, piece_max);
        if (c < 0) {
            LOG(0, "Error: RLE compression failed: %s", codec_strerror(c));
            checkpoint->error = true;
            break;
        }
        comp_size += (uint64_t)c;
        checkpoint_busy_heartbeat(); // a 768 MB RAM block takes seconds
    }
    uint8_t flag = CP_ENC_RLE;
    if (cp_out(checkpoint, &flag, 1) && cp_out(checkpoint, &comp_size, sizeof comp_size)) {
        for (size_t off = 0; off < size && !checkpoint->error; off += RLE_PIECE_BYTES) {
            size_t n = size - off < RLE_PIECE_BYTES ? size - off : RLE_PIECE_BYTES;
            size_t c = (size_t)codec_enc_run(enc, in + off, n, comp_buf, piece_max);
            cp_out(checkpoint, comp_buf, c);
            checkpoint_busy_heartbeat();
        }
    }
    codec_enc_free(enc);
    free(comp_buf);
}

// Write a data block with size and tag header, RLE-encoded when the kind and
// size call for it
void system_write_checkpoint_data_loc(checkpoint_t *checkpoint, const void *data, size_t size, const char *tag,
                                      const char *file, int line) {
    (void)file;
    (void)line;
    checkpoint_busy_heartbeat();
    if (!checkpoint || checkpoint->error || !checkpoint->is_writing) {
        LOG(0, "Error: Invalid checkpoint handle for writing");
        if (checkpoint)
            checkpoint->error = true;
        return;
    }
    cp_ensure_write_part(checkpoint);
    // Tag 0 when the caller did not name this block.  Always written, so the
    // layout never depends on whether a block happens to be named.
    uint64_t store_size = (uint64_t)size;
    uint32_t store_tag = tag ? cp_tag_hash(tag) : 0u;
    if (!cp_out(checkpoint, &store_size, sizeof store_size) || !cp_out(checkpoint, &store_tag, sizeof store_tag))
        return;
    // A quick checkpoint writes every block raw: it is dominated by
    // uncompressible RAM, and an RLE pass never paid for itself there.
    if (checkpoint->kind == CHECKPOINT_KIND_CONSOLIDATED && size >= RLE_THRESHOLD) {
        write_rle(checkpoint, (const uint8_t *)data, size);
    } else {
        uint8_t flag = CP_ENC_RAW;
        if (cp_out(checkpoint, &flag, 1))
            cp_out(checkpoint, data, size);
    }
    checkpoint->block_no++;
}

// === Header ===

// The version digit of a signature, or 0 when it is not a checkpoint's.
static char checkpoint_signature_version(const char *sig) {
    if (memcmp(sig, CHECKPOINT_MAGIC, CHECKPOINT_MAGIC_BYTES) != 0)
        return 0;
    char v = sig[CHECKPOINT_MAGIC_BYTES];
    return (v >= '1' && v <= '9') ? v : 0;
}

// Read a checkpoint's signature and build ID, and check the ID against this
// build.  A signature of an earlier format is a checkpoint another build
// wrote.  `loud` selects checkpoint_open_read's diagnostics (level 0, both
// IDs on a mismatch) over checkpoint_check_build_id's quieter ones (level 1).
static checkpoint_build_t read_header(FILE *f, const char *filename, bool loud) {
    char magic[CHECKPOINT_MAGIC_LEN];
    char file_build_id[BUILD_ID_LEN + 1];
    if (fread(magic, 1, CHECKPOINT_MAGIC_LEN, f) != CHECKPOINT_MAGIC_LEN ||
        fread(file_build_id, 1, BUILD_ID_LEN, f) != BUILD_ID_LEN) {
        if (loud)
            LOG(0, "Error: %s is not a valid checkpoint (too short)", filename);
        else
            LOG(1, "%s: too short to be a checkpoint", filename);
        return CHECKPOINT_BUILD_UNREADABLE;
    }
    file_build_id[BUILD_ID_LEN] = '\0';
    char version = checkpoint_signature_version(magic);
    if (!version) {
        if (loud)
            LOG(0, "Error: %s is not a valid Granny Smith checkpoint (bad signature)", filename);
        else
            LOG(1, "%s: not a checkpoint (bad signature)", filename);
        return CHECKPOINT_BUILD_UNREADABLE;
    }
    // Validate the build ID against the running application; an earlier
    // format can only come from an earlier build.
    if (version != CHECKPOINT_VERSION || memcmp(file_build_id, build_id_get(), BUILD_ID_LEN) != 0) {
        if (loud) {
            LOG(0, "Error: Checkpoint build ID mismatch in %s", filename);
            LOG(0, "  checkpoint: %s (format %c)", file_build_id, version);
            LOG(0, "  current:    %s (format %c)", build_id_get(), CHECKPOINT_VERSION);
        } else {
            LOG(1, "%s: saved by another build", filename);
        }
        return CHECKPOINT_BUILD_MISMATCH;
    }
    return CHECKPOINT_BUILD_MATCH;
}

// Little-endian field access in a header or index buffer
static void put_u32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}
static void put_u64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}
static uint32_t get_u32(const uint8_t *p) {
    uint32_t v = 0;
    for (int i = 3; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}
static uint64_t get_u64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

// The header's sections, in file order
typedef struct {
    uint8_t kind;
    uint64_t desc_off, desc_size;
    uint64_t files_off, files_size;
    uint64_t index_off;
    uint32_t index_count;
} cp_header_t;

// Lay the header down in `h` (CP_HDR_LEN bytes)
static void header_encode(uint8_t *h, const cp_header_t *hd) {
    memset(h, 0, CP_HDR_LEN);
    memcpy(h, CHECKPOINT_MAGIC, CHECKPOINT_MAGIC_BYTES);
    h[CHECKPOINT_MAGIC_BYTES] = CHECKPOINT_VERSION;
    memcpy(h + CHECKPOINT_MAGIC_LEN, build_id_get(), BUILD_ID_LEN);
    uint8_t *p = h + CP_HDR_KIND_OFF;
    p[0] = hd->kind;
    p += 4;
    put_u64(p, hd->desc_off), p += 8;
    put_u64(p, hd->desc_size), p += 8;
    put_u64(p, hd->files_off), p += 8;
    put_u64(p, hd->files_size), p += 8;
    put_u64(p, hd->index_off), p += 8;
    put_u32(p, hd->index_count);
}

// Read the header after the signature and build ID
static void header_decode(const uint8_t *h, cp_header_t *hd) {
    const uint8_t *p = h + CP_HDR_KIND_OFF;
    hd->kind = p[0];
    p += 4;
    hd->desc_off = get_u64(p), p += 8;
    hd->desc_size = get_u64(p), p += 8;
    hd->files_off = get_u64(p), p += 8;
    hd->files_size = get_u64(p), p += 8;
    hd->index_off = get_u64(p), p += 8;
    hd->index_count = get_u32(p);
}

// Read and check the header's sections and the index against the file's
// size: every section in order and inside the file, every part inside the
// blocks section, named, and named once.
static bool read_index(checkpoint_t *cp, const char *filename) {
    uint8_t h[CP_HDR_LEN];
    if (fseeko(cp->file, 0, SEEK_END) != 0)
        return false;
    off_t fsize = ftello(cp->file);
    if (fsize < (off_t)CP_HDR_LEN || fseeko(cp->file, 0, SEEK_SET) != 0 ||
        fread(h, 1, CP_HDR_LEN, cp->file) != CP_HDR_LEN) {
        LOG(0, "Error: %s is too short for a checkpoint header", filename);
        return false;
    }
    cp_header_t hd;
    header_decode(h, &hd);
    uint64_t size = (uint64_t)fsize;
    if (hd.kind > CHECKPOINT_KIND_CONSOLIDATED || hd.desc_off < CP_HDR_LEN || hd.desc_size > size - hd.desc_off ||
        hd.files_off < hd.desc_off + hd.desc_size || hd.files_off > size || hd.files_size > size - hd.files_off ||
        hd.index_off < hd.files_off + hd.files_size || hd.index_off > size || hd.index_count > CP_MAX_PARTS ||
        (uint64_t)hd.index_count * CP_INDEX_ENTRY_LEN != size - hd.index_off) {
        LOG(0, "Error: %s has a corrupt checkpoint header (sections out of order or outside the file)", filename);
        return false;
    }
    cp->kind = hd.kind == 0 ? CHECKPOINT_KIND_QUICK : CHECKPOINT_KIND_CONSOLIDATED;
    cp->blocks_off = hd.files_off + hd.files_size;
    cp->blocks_end = hd.index_off;
    cp->parts = hd.index_count ? calloc(hd.index_count, sizeof *cp->parts) : NULL;
    if (hd.index_count && !cp->parts)
        return false;
    cp->n_parts = cp->cap_parts = hd.index_count;
    if (fseeko(cp->file, (off_t)hd.index_off, SEEK_SET) != 0)
        return false;
    for (uint32_t i = 0; i < hd.index_count; i++) {
        uint8_t e[CP_INDEX_ENTRY_LEN];
        if (fread(e, 1, sizeof e, cp->file) != sizeof e)
            return false;
        cp_part_t *pt = &cp->parts[i];
        memcpy(pt->name, e, CP_PART_NAME_MAX);
        pt->off = get_u64(e + CP_PART_NAME_MAX);
        pt->size = get_u64(e + CP_PART_NAME_MAX + 8);
        uint32_t flags = get_u32(e + CP_PART_NAME_MAX + 16);
        bool bad = pt->name[CP_PART_NAME_MAX - 1] != '\0' || flags != 0 || pt->off < cp->blocks_off ||
                   pt->off > cp->blocks_end || pt->size > cp->blocks_end - pt->off;
        for (uint32_t j = 0; j < i && !bad; j++)
            bad = strncmp(cp->parts[j].name, pt->name, CP_PART_NAME_MAX) == 0;
        if (bad) {
            LOG(0, "Error: %s has a corrupt checkpoint index (entry %u)", filename, i);
            return false;
        }
    }
    // With no part open, the reader reads the blocks section front to back
    cp->cur_part = -1;
    if (fseeko(cp->file, (off_t)cp->blocks_off, SEEK_SET) != 0)
        return false;
    cp->pos = cp->blocks_off;
    cp->end = cp->blocks_end;
    return true;
}

// === Handle Management ===

// A handle with nothing open
static checkpoint_t *cp_alloc(size_t stdio_bytes) {
    checkpoint_t *cp = (checkpoint_t *)malloc(sizeof(struct checkpoint) + stdio_bytes);
    if (!cp)
        return NULL;
    memset(cp, 0, sizeof *cp);
    cp->cur_part = -1;
    return cp;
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
    checkpoint_t *cp = cp_alloc(CHECKPOINT_STDIO_BUFFER_BYTES);
    if (!cp)
        return NULL;
    cp->file = fopen(filename, "rb");
    if (!cp->file) {
        free(cp);
        return NULL;
    }
    setvbuf(cp->file, cp->stdio_buf, _IOFBF, CHECKPOINT_STDIO_BUFFER_BYTES);
    // Both kinds stream from the file: a part is read straight into place
    if (read_header(cp->file, filename, true) != CHECKPOINT_BUILD_MATCH || !read_index(cp, filename)) {
        fclose(cp->file);
        free(cp->parts);
        free(cp);
        return NULL;
    }
    return cp;
}

// Open a checkpoint file for writing
checkpoint_t *checkpoint_open_write(const char *filename, checkpoint_kind_t kind) {
    // A quick save is written by the I/O worker at close (or inline by the
    // same code); only the consolidated kind streams to a FILE here, so only
    // it carries a stdio buffer.
    size_t stdio_bytes = kind != CHECKPOINT_KIND_QUICK ? CHECKPOINT_STDIO_BUFFER_BYTES : 0;
    checkpoint_t *cp = cp_alloc(stdio_bytes);
    if (!cp)
        return NULL;
    cp->is_writing = true;
    cp->kind = kind;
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
        // The header is a placeholder until close knows the index's offset
        uint8_t h[CP_HDR_LEN] = {0};
        if (!cp_out(cp, h, sizeof h)) {
            LOG(0, "Error: Failed to write checkpoint header to %s", filename);
            fclose(cp->file);
            remove(cp->tmp_path);
            free(cp->final_path);
            free(cp->tmp_path);
            free(cp);
            return NULL;
        }
    } else {
        snprintf(g_publish_tmp, sizeof g_publish_tmp, "%s", filename);
        // Accumulate into the persistent buffer, behind a header-sized gap
        // filled in at close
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
        cp->buf_used = CP_HDR_LEN;
        cp->pos = CP_HDR_LEN;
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

// Finish a written checkpoint: the index as a trailer, then the header that
// points at it.  The quick kind's header goes at the front of its buffer;
// the consolidated kind's over the placeholder at the front of its file.
static void finish_write(checkpoint_t *cp) {
    cp_part_finish(cp);
    cp_header_t hd = {
        .kind = cp->kind == CHECKPOINT_KIND_QUICK ? 0 : 1,
        .desc_off = CP_HDR_LEN,
        .files_off = CP_HDR_LEN,
        .index_off = cp->pos,
        .index_count = cp->n_parts,
    };
    for (uint32_t i = 0; i < cp->n_parts && !cp->error; i++) {
        uint8_t e[CP_INDEX_ENTRY_LEN] = {0};
        memcpy(e, cp->parts[i].name, CP_PART_NAME_MAX);
        put_u64(e + CP_PART_NAME_MAX, cp->parts[i].off);
        put_u64(e + CP_PART_NAME_MAX + 8, cp->parts[i].size);
        cp_out(cp, e, sizeof e);
    }
    if (cp->error)
        return;
    uint8_t h[CP_HDR_LEN];
    header_encode(h, &hd);
    if (cp->buf) {
        memcpy(cp->buf, h, CP_HDR_LEN);
    } else if (fflush(cp->file) != 0 || fseeko(cp->file, 0, SEEK_SET) != 0 ||
               fwrite(h, 1, CP_HDR_LEN, cp->file) != CP_HDR_LEN) {
        LOG(0, "Error: Failed to write checkpoint header");
        cp->error = true;
    }
}

// Publish a finished quick checkpoint: the whole buffer to the tmp path,
// renamed over the final one -- on the I/O worker when there is one (the
// buffer is its until the completion lands), else here.
static void publish_quick(checkpoint_t *cp) {
    const char *final = g_publish_final[0] ? g_publish_final : g_publish_tmp;
    if (g_publish_final[0] && io_submit_publish(cp->buf, cp->buf_used, g_publish_tmp, final, quick_written, NULL)) {
        g_quick_in_flight = true;
    } else {
        char err[160];
        double t0 = host_time_ms();
        int rc = io_write_publish(cp->buf, cp->buf_used, g_publish_tmp, final, err, sizeof err);
        if (rc != 0) {
            LOG(0, "Error: quick checkpoint write failed: %s", err);
            cp->error = true;
        }
        quick_written(rc == 0, host_time_ms() - t0, rc == 0 ? NULL : err, NULL);
    }
    g_publish_final[0] = '\0';
}

// Close a checkpoint and free its resources
bool checkpoint_close(checkpoint_t *checkpoint) {
    if (!checkpoint)
        return false;

    if (checkpoint->is_writing && !checkpoint->error)
        finish_write(checkpoint);
    if (checkpoint->is_writing && checkpoint->buf) {
        if (!checkpoint->error)
            publish_quick(checkpoint);
        // Hand the borrowed quick buffer back, with whatever capacity it grew to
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
    free(checkpoint->parts);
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
//
// A file block is a record (size, tag "file", encoding CP_ENC_FILE) whose
// payload is [path length u32][path][has content u8], then, with content,
// [content size u64][content].  A quick checkpoint references a file
// under /opfs/ (it persists) and embeds anything else; a consolidated one
// always embeds, so it is self-contained.

void checkpoint_write_file_loc(checkpoint_t *checkpoint, const char *path, const char *file, int line) {
    (void)file;
    (void)line;
    if (!checkpoint || checkpoint->error || !checkpoint->is_writing) {
        LOG(0, "Error: Invalid checkpoint handle for writing (file block)");
        if (checkpoint)
            checkpoint->error = true;
        return;
    }
    cp_ensure_write_part(checkpoint);
    uint32_t name_len = (path && path[0]) ? (uint32_t)strlen(path) : 0;
    bool persistent = (path && strncmp(path, "/opfs/", 6) == 0);
    uint8_t has_content = (name_len && (checkpoint->kind == CHECKPOINT_KIND_CONSOLIDATED || !persistent)) ? 1 : 0;
    // The record's size covers the content, so probe the content first
    uint64_t content_size = 0;
    FILE *f = has_content ? fopen(path, "rb") : NULL;
    if (f && fseeko(f, 0, SEEK_END) == 0) {
        off_t sz = ftello(f);
        if (sz > 0)
            content_size = (uint64_t)sz;
        fseeko(f, 0, SEEK_SET);
    }
    uint64_t rec_size = 4 + (uint64_t)name_len + 1 + (has_content ? 8 + content_size : 0);
    uint32_t tag = cp_tag_hash("file");
    uint8_t enc = CP_ENC_FILE;
    bool ok = cp_out(checkpoint, &rec_size, sizeof rec_size) && cp_out(checkpoint, &tag, sizeof tag) &&
              cp_out(checkpoint, &enc, 1) && cp_out(checkpoint, &name_len, sizeof name_len) &&
              cp_out(checkpoint, path, name_len) && cp_out(checkpoint, &has_content, 1) &&
              (!has_content || cp_out(checkpoint, &content_size, sizeof content_size));
    checkpoint->block_no++;
    uint64_t left = ok ? content_size : 0;
    uint8_t buf[8192];
    while (left > 0 && f) {
        size_t r = fread(buf, 1, left < sizeof buf ? (size_t)left : sizeof buf, f);
        if (r == 0)
            break;
        if (!cp_out(checkpoint, buf, r))
            break;
        left -= r;
    }
    if (f)
        fclose(f);
    if (left > 0 && !checkpoint->error) {
        // The file shrank between the probe and the copy: there is no honest
        // payload to emit, and padding the slot would corrupt the restore.
        LOG(0, "Error: cannot read '%s' for checkpoint write", path);
        checkpoint->error = true;
    }
}

// Read a file block from the checkpoint into a buffer
size_t checkpoint_read_file_loc(checkpoint_t *checkpoint, uint8_t *dest, size_t capacity, char **out_path,
                                const char *file, int line) {
    (void)file;
    (void)line;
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

    uint64_t rec_size = 0;
    uint32_t tag = 0;
    uint8_t enc = 0;
    uint32_t name_len = 0;
    if (!cp_in(checkpoint, &rec_size, sizeof rec_size) || !cp_in(checkpoint, &tag, sizeof tag) ||
        !cp_in(checkpoint, &enc, 1))
        return 0;
    if (enc != CP_ENC_FILE || !cp_tag_ok(checkpoint, tag, "file", file, line)) {
        if (!checkpoint->error)
            LOG(0, "Error: block %u of checkpoint part '%s' is not the file block read at %s:%d", checkpoint->block_no,
                cp_part_name(checkpoint), file ? file : "(unknown)", line);
        checkpoint->error = true;
        return 0;
    }
    if (!cp_in(checkpoint, &name_len, sizeof name_len))
        return 0;
    // A path is bounded: an unbounded on-disk length would drive an
    // allocation of up to 4 GB.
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
        if (!cp_in(checkpoint, name, name_len)) {
            free(name);
            return 0;
        }
        name[name_len] = '\0';
    }
    if (out_path)
        *out_path = name;

    uint8_t has_content = 0;
    if (!cp_in(checkpoint, &has_content, 1)) {
        if (!out_path)
            free(name);
        return 0;
    }
    checkpoint->block_no++;

    size_t loaded = 0;
    if (has_content) {
        uint64_t content_size = 0;
        if (cp_in(checkpoint, &content_size, sizeof content_size) &&
            rec_size != 4 + (uint64_t)name_len + 1 + 8 + content_size) {
            LOG(0, "Error: file block in checkpoint part '%s' disagrees with its own size", cp_part_name(checkpoint));
            checkpoint->error = true;
        } else if (!checkpoint->error) {
            size_t to_copy = 0;
            if (dest && capacity > 0)
                to_copy = content_size > (uint64_t)capacity ? capacity : (size_t)content_size;
            if (cp_in(checkpoint, dest, to_copy))
                loaded = to_copy;
            // Skip what does not fit (bounded by the part)
            cp_skip(checkpoint, content_size - to_copy);
        }
    } else if (rec_size != 4 + (uint64_t)name_len + 1) {
        LOG(0, "Error: file block in checkpoint part '%s' disagrees with its own size", cp_part_name(checkpoint));
        checkpoint->error = true;
    } else if (checkpoint->kind == CHECKPOINT_KIND_CONSOLIDATED) {
        // A consolidated writer always embeds: a reference here is corrupt.
        LOG(0, "Error: consolidated checkpoint file block for '%s' carries no content", name ? name : "(unnamed)");
        checkpoint->error = true;
    } else if (name && dest && capacity > 0) {
        // Reference-only: read content from the file on disk
        FILE *f = fopen(name, "rb");
        if (f) {
            loaded = fread(dest, 1, capacity, f);
            fclose(f);
        } else {
            // The referenced file is gone (user wiped /opfs/images, or the
            // source image was deleted post-checkpoint).  Surface this rather
            // than silently returning loaded=0, which a caller can't
            // distinguish from "zero-byte file".
            LOG(0, "Warning: checkpoint references missing file '%s'", name);
            checkpoint->error = true;
        }
    }
    if (!out_path)
        free(name);
    return loaded;
}

checkpoint_build_t checkpoint_check_build_id(const char *filename) {
    FILE *f = fopen(filename, "rb");
    if (!f)
        return CHECKPOINT_BUILD_UNREADABLE;
    checkpoint_build_t r = read_header(f, filename, false);
    fclose(f);
    return r;
}

bool checkpoint_validate_build_id(const char *filename) {
    return checkpoint_check_build_id(filename) == CHECKPOINT_BUILD_MATCH;
}
