// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint.c
// Checkpoint file I/O: open/close, parts, block read/write, file blocks.
//
// One format for both kinds of checkpoint (docs/internals/core/checkpointing.md):
//
//   header        signature "GSCHKPT4", build id, kind, and the offset and
//                 size of each section below
//   description   the machine's description: what to build (system.c)
//   files         files the checkpoint carries, by content id (a ROM)
//   blocks        the parts' blocks, each part one contiguous run
//   index         one entry per part: name, offset, size, flags
//
// A part is found by its name through the index, not by its position, so
// the order a machine is built in and the order it was saved in need not
// agree.  The index is written last, as a trailer the header points at, so
// both writers stream: a quick checkpoint into one memory buffer the I/O
// worker publishes, a consolidated one into a file.  Quick and consolidated
// differ only in settings: a consolidated checkpoint may RLE-encode a block
// (a per-block flag); a quick one writes every block raw.  Which files each
// carries is the writer's choice (system.c).

#include "checkpoint.h"
#include "codec.h"
#include "host_file.h" // host_file_sync
#include "out.h"

#include "build_id.h"
#include "platform.h" // host_time_ms
#include "vbuf.h"
#include "debug/log.h"
#include "io/io_worker.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

LOG_CLASS(checkpoint);

// A checkpoint file starts with an 8-byte signature: the magic "GSCHKPT"
// and one ASCII version digit.  A new format is a new digit, not a new
// magic (the web app recognises a checkpoint by the magic alone).
static const char CHECKPOINT_MAGIC[] = "GSCHKPT";
#define CHECKPOINT_MAGIC_BYTES 7
#define CHECKPOINT_VERSION     '4'
#define CHECKPOINT_MAGIC_LEN   (CHECKPOINT_MAGIC_BYTES + 1)

// The fixed header: signature, build id, kind (u8), flags (u8) and two
// reserved bytes, the description and files sections (offset, size: u64 each), the
// index (offset u64, entry count u32) and the CRC-32 of everything after the
// header (consolidated; 0 in a quick checkpoint, which leaves this browser
// only through a build that wrote it and is saved every few seconds).
#define CP_HDR_KIND_OFF (CHECKPOINT_MAGIC_LEN + BUILD_ID_LEN)
#define CP_HDR_LEN      (CP_HDR_KIND_OFF + 4 + 5 * 8 + 4 + 4)

// The flag byte.  The machine was running when it was saved: the saver's
// annotation for whoever loads the file, not machine state.
#define CP_FLAG_RUNNING 0x01u
// The machine had switched itself off (system_power_off): its load leaves it off.
#define CP_FLAG_POWERED_OFF 0x02u

// An index entry: the part's name (NUL-padded), its offset and size in the
// file, flags (none defined yet; a reader refuses any it does not know).
#define CP_PART_NAME_MAX   CHECKPOINT_PART_NAME_MAX
#define CP_INDEX_ENTRY_LEN (CP_PART_NAME_MAX + 8 + 8 + 4 + 4)

// Most parts a checkpoint may index.  A machine has well under two hundred
// (a part per device, per slot card, per drive); the cap stops an on-disk
// count from driving the index allocation.
#define CP_MAX_PARTS 4096u

// A block's encoding byte: raw bytes or RLE-encoded bytes.
#define CP_ENC_RAW 0x00
#define CP_ENC_RLE 0x01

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

// Persistent write buffer for quick checkpoints (allocated once, reused;
// given back by checkpoint_open_read when it has grown past the default).  A quick write borrows it at open and hands
// it back -- grown, if buf_append had to -- at close, so its capacity is
// what the largest save so far needed: a machine larger than 8 MB pays one
// regrow on its first save, not on every save.
static uint8_t *s_quick_write_buf = NULL;
static size_t s_quick_write_cap = 0;

// stdio buffer for a checkpoint FILE.  A checkpoint is a stream of small
// records -- a disk is one per 512-byte block -- and with stdio's default
// ~1 KB buffer every couple of records was a filesystem call.  Under
// WasmFS/OPFS each of those is a synchronous access-handle round trip, which
// made saving or opening a Save State of a machine with a hard disk take
// minutes.  The buffer is allocated with the handle (the flexible tail of
// struct checkpoint), so every path that frees the handle after fclose
// frees it too.
#define CHECKPOINT_STDIO_BUFFER_BYTES (1u * 1024 * 1024)

// The quick save in flight on the worker: while it is, the buffer is the
// worker's and a save that comes due is skipped.  Its completion goes to
// the callback its handle named (checkpoint_set_publish).
static bool s_quick_in_flight = false;
static checkpoint_published_fn s_quick_published;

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
    // The caller's annotation, not machine state: whether the machine was
    // running when the checkpoint was saved (the header's flag byte).
    bool was_running;
    bool powered_off; // the machine was switched off (the same byte)
    // Write side, quick: the accumulation buffer (borrowed from
    // s_quick_write_buf; the header is laid down at its front at close).
    uint8_t *buf;
    size_t buf_cap;
    size_t buf_used;
    // Write side: the offset the next byte lands at.  Read side: the
    // offset the next byte comes from, and the end of what may be read --
    // the open part's end, or the end of the blocks section.
    uint64_t pos;
    uint64_t end;
    // Read side: where the FILE really stands.  A seek only moves `pos`;
    // the FILE follows at the next read (cp_sync), so a seek no read
    // follows costs nothing and a short forward one stays in the stdio
    // buffer.
    uint64_t fpos;
    // The description and files sections: where each starts and its size
    // (both sides; the writer fills them in as it writes them)
    uint64_t desc_off, desc_size;
    uint64_t files_off, files_size;
    // Write side: the description or files section is still open for writing
    // (no part has begun), and the number of files written
    bool sections_closed;
    uint32_t n_files;
    // A file of the files section being written as a stream of blocks
    // (checkpoint_embedded_begin): where its size field is, to be patched at
    // its end.  On the read side, a file's stream open for reading
    // (checkpoint_embedded_open) and where the reader was before it.
    bool in_file;
    uint64_t file_size_at;
    uint64_t file_ret_pos, file_ret_end;
    // Where the blocks section starts and ends (read side)
    uint64_t blocks_off;
    uint64_t blocks_end;
    // Consolidated: the CRC-32 of the bytes after the header, as written so
    // far or as the header says (checkpoint_contents_ok), and the file's size
    uint32_t crc;
    uint64_t file_end;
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
    // Quick: the file is written as tmp_path (the name it was opened on) and,
    // when checkpoint_set_publish named one, renamed over final_path; the
    // callback hears how the write ended.
    checkpoint_published_fn published;
    // A quick checkpoint written straight to `file` (checkpoint_open_write_streamed),
    // and when it was opened (the publish callback's time)
    bool streamed;
    double opened_ms;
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
        // lint-ok: grow: doubling turns linear past QUICK_BUF_LINEAR_GROWTH (the wasm heap)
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
    if (cp->kind == CHECKPOINT_KIND_CONSOLIDATED && cp->pos >= CP_HDR_LEN)
        cp->crc = codec_crc32(cp->crc, data, len);
    cp->pos += len;
    return true;
}

// Grow the parts list by one entry named `name`, at the write position.
static bool cp_parts_push(checkpoint_t *cp, const char *name) {
    if (cp->n_parts == cp->cap_parts) {
        cp_part_t *p = gs_grow(cp->parts, &cp->cap_parts, (size_t)cp->n_parts + 1, sizeof(*p), 64);
        if (!p) {
            LOG(0, "Error: out of memory indexing checkpoint part '%s'", name);
            cp->error = true;
            return false;
        }
        cp->parts = p;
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

// What cp_find_part returns when no part has the name.
#define CP_PART_NONE (-1)

// The index of the part named `name`, or CP_PART_NONE
static int cp_find_part(const checkpoint_t *cp, const char *name) {
    for (uint32_t i = 0; i < cp->n_parts; i++)
        if (strncmp(cp->parts[i].name, name, CP_PART_NAME_MAX) == 0)
            return (int)i;
    return CP_PART_NONE;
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
    cp->sections_closed = true;
    cp_parts_push(cp, name);
}

// A block written before any part was opened goes to an unnamed part (the
// unit suites write bare streams).
static void cp_ensure_write_part(checkpoint_t *cp) {
    if (cp->in_file)
        return; // a file's stream (checkpoint_embedded_begin)
    cp->sections_closed = true;
    if (cp->cur_part < 0)
        cp_parts_push(cp, "");
}

// === Reading ===

// A forward seek of at most this many bytes is read through the stdio buffer
// rather than sought.  musl's fseek (the wasm build's) drops the read buffer,
// so the read after every seek refills all CHECKPOINT_STDIO_BUFFER_BYTES of
// it from the file; a walk over a disk's records -- one per 512-byte block
// -- sought once per record and so read the megabyte after each one.
#define CP_SEEK_READ_MAX ((uint64_t)CHECKPOINT_STDIO_BUFFER_BYTES)

// How many times a reader moved its FILE with a seek (process-wide; see
// checkpoint_read_seek_count).
static uint64_t s_read_seeks = 0;

uint64_t checkpoint_read_seek_count(void) {
    return s_read_seeks;
}

// Bring the FILE to the read position.
static bool cp_sync(checkpoint_t *cp) {
    if (cp->fpos == cp->pos)
        return true;
    if (cp->pos > cp->fpos && cp->pos - cp->fpos <= CP_SEEK_READ_MAX) {
        uint8_t scratch[4096];
        while (cp->fpos < cp->pos) {
            size_t n = cp->pos - cp->fpos < sizeof scratch ? (size_t)(cp->pos - cp->fpos) : sizeof scratch;
            size_t got = fread(scratch, 1, n, cp->file);
            cp->fpos += got;
            if (got != n)
                break; // past the file's end: the read that follows fails
        }
        if (cp->fpos == cp->pos)
            return true;
    }
    s_read_seeks++;
    if (fseeko(cp->file, (off_t)cp->pos, SEEK_SET) != 0) {
        LOG(0, "Error: cannot seek to offset %llu in checkpoint", (unsigned long long)cp->pos);
        cp->error = true;
        return false;
    }
    cp->fpos = cp->pos;
    return true;
}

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
    if (len == 0)
        return true;
    if (!cp_sync(cp))
        return false;
    size_t got = fread(data, 1, len, cp->file);
    cp->fpos += got;
    if (got != len) {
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
    cp->pos += len;
    return true;
}

// Move the read position to `off`, reading up to `end`
static bool cp_seek(checkpoint_t *cp, uint64_t off, uint64_t end) {
    if (off > (uint64_t)INT64_MAX) {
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

bool checkpoint_part_peek(checkpoint_t *cp, const char *name) {
    if (!cp || cp->is_writing || cp->error)
        return false;
    int i = cp_find_part(cp, name);
    if (i < 0)
        return false;
    cp->cur_part = i;
    cp->block_no = 0;
    return cp_seek(cp, cp->parts[i].off, cp->parts[i].off + cp->parts[i].size);
}

bool checkpoint_peek_record_size(checkpoint_t *cp, uint64_t *size) {
    if (!cp || cp->is_writing || cp->error || cp->end - cp->pos < sizeof *size)
        return false;
    uint64_t pos = cp->pos, end = cp->end;
    bool ok = cp_in(cp, size, sizeof *size);
    return cp_seek(cp, pos, end) && ok;
}

bool checkpoint_check_record_sizes(checkpoint_t *cp, const char *path, const uint64_t *sizes, int n) {
    for (int i = 0; i < n; i++) {
        uint64_t size = 0, comp = 0;
        uint32_t tag = 0;
        uint8_t enc = 0;
        if (!cp || cp->is_writing || cp->error || cp->end - cp->pos < sizeof size || !cp_in(cp, &size, sizeof size) ||
            !cp_in(cp, &tag, sizeof tag) || !cp_in(cp, &enc, 1)) {
            LOG(0, "Error: the checkpoint's block '%s' ends at record %d of %d", path, i, n);
            return false;
        }
        if (sizes[i] && size != sizes[i]) {
            LOG(0, "Error: record %d of the checkpoint's block '%s' is %llu bytes; the machine it describes has %llu",
                i, path, (unsigned long long)size, (unsigned long long)sizes[i]);
            return false;
        }
        if (enc == CP_ENC_RAW)
            cp_skip(cp, size);
        else if (enc == CP_ENC_RLE && cp_in(cp, &comp, sizeof comp))
            cp_skip(cp, comp);
        else
            return false;
        if (cp->error)
            return false;
    }
    return true;
}

// Whether a consolidated checkpoint's contents are the ones that were saved:
// it leaves the browser as a file, and damage inside a block breaks nothing
// the framing can show.
static bool contents_ok(checkpoint_t *cp) {
    if (cp->kind != CHECKPOINT_KIND_CONSOLIDATED)
        return true;
    if (!cp_seek(cp, CP_HDR_LEN, cp->file_end))
        return false;
    uint8_t buf[65536];
    uint32_t crc = 0;
    while (cp->pos < cp->end) {
        size_t n = cp->end - cp->pos < sizeof buf ? (size_t)(cp->end - cp->pos) : sizeof buf;
        if (!cp_in(cp, buf, n))
            return false;
        crc = codec_crc32(crc, buf, n);
        checkpoint_busy_heartbeat();
    }
    if (crc == cp->crc)
        return true;
    LOG(0, "Error: the checkpoint is damaged: its contents are not the ones that were saved");
    cp->error = true;
    return false;
}

bool checkpoint_validate_records(checkpoint_t *cp) {
    if (!cp || cp->is_writing || cp->error)
        return false;
    for (uint32_t i = 0; i < cp->n_parts && !cp->error; i++) {
        cp->cur_part = (int)i;
        cp->block_no = 0;
        if (!cp_seek(cp, cp->parts[i].off, cp->parts[i].off + cp->parts[i].size))
            break;
        while (cp->pos < cp->end && !cp->error) {
            uint64_t size = 0, comp = 0;
            uint32_t tag = 0;
            uint8_t enc = 0;
            if (!cp_in(cp, &size, sizeof size) || !cp_in(cp, &tag, sizeof tag) || !cp_in(cp, &enc, 1))
                break;
            if (enc == CP_ENC_RAW) {
                cp_skip(cp, size);
            } else if (enc == CP_ENC_RLE && cp_in(cp, &comp, sizeof comp)) {
                if (comp > size * 3 + 16 || size > (uint64_t)SIZE_MAX) {
                    LOG(0, "Error: block %u of checkpoint part '%s' claims an impossible RLE size", cp->block_no,
                        cp_part_name(cp));
                    cp->error = true;
                    break;
                }
                cp_skip(cp, comp);
            } else if (!cp->error) {
                LOG(0, "Error: block %u of checkpoint part '%s' has unknown encoding 0x%02x", cp->block_no,
                    cp_part_name(cp), enc);
                cp->error = true;
            }
            cp->block_no++;
            // a disk is a record per block: tens of thousands of them
            if ((cp->block_no & 0xfff) == 0)
                checkpoint_busy_heartbeat();
        }
    }
    cp->cur_part = -1;
    // Last, so that damage to the framing is named by its block
    bool ok = !cp->error && contents_ok(cp);
    if (ok)
        cp_seek(cp, cp->blocks_off, cp->blocks_end);
    return ok && !cp->error;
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

uint32_t checkpoint_part_count(checkpoint_t *cp) {
    return cp && !cp->is_writing ? cp->n_parts : 0;
}

const char *checkpoint_part_name(checkpoint_t *cp, uint32_t i) {
    return cp && !cp->is_writing && i < cp->n_parts ? cp->parts[i].name : NULL;
}

// === Description and files ===
//
// Written once each, in that order, before the first part: the description
// is the machine's (what to build), the files the bytes a build may need
// that the checkpoint carries (a ROM).  A file is [id length u32][id]
// [size u64][bytes], found by its content id.

// Longest content id a file entry may carry
#define CP_MAX_FILE_ID 256u

// Largest description a reader accepts (one machine's facts are a few KB)
#define CP_MAX_DESCRIPTION ((uint64_t)1024 * 1024)

void checkpoint_write_description(checkpoint_t *cp, const void *data, size_t len) {
    if (!cp || cp->error || !cp->is_writing)
        return;
    if (cp->sections_closed || cp->desc_size || cp->n_files) {
        LOG(0, "Error: a checkpoint's description is written once, before its files and parts");
        cp->error = true;
        return;
    }
    cp->desc_off = cp->pos;
    if (cp_out(cp, data, len))
        cp->desc_size = len;
    cp->files_off = cp->pos;
}

void checkpoint_write_embedded(checkpoint_t *cp, const char *id, const void *data, size_t len) {
    if (!cp || cp->error || !cp->is_writing)
        return;
    size_t id_len = id ? strlen(id) : 0;
    if (cp->sections_closed || id_len == 0 || id_len > CP_MAX_FILE_ID) {
        LOG(0, "Error: a checkpoint file (id '%s') is written before the first part, under a short id", id ? id : "");
        cp->error = true;
        return;
    }
    uint32_t il = (uint32_t)id_len;
    uint64_t sz = (uint64_t)len;
    if (cp_out(cp, &il, sizeof il) && cp_out(cp, id, id_len) && cp_out(cp, &sz, sizeof sz) && cp_out(cp, data, len)) {
        cp->n_files++;
        cp->files_size = cp->pos - cp->files_off;
    }
}

void checkpoint_embedded_begin(checkpoint_t *cp, const char *id) {
    if (!cp || cp->error || !cp->is_writing)
        return;
    size_t id_len = id ? strlen(id) : 0;
    if (cp->sections_closed || cp->in_file || id_len == 0 || id_len > CP_MAX_FILE_ID) {
        LOG(0, "Error: a checkpoint file stream (id '%s') begins after the first part, inside another or unnamed",
            id ? id : "");
        cp->error = true;
        return;
    }
    uint32_t il = (uint32_t)id_len;
    uint64_t sz = 0; // patched at checkpoint_embedded_end
    if (cp_out(cp, &il, sizeof il) && cp_out(cp, id, id_len)) {
        cp->file_size_at = cp->pos;
        if (cp_out(cp, &sz, sizeof sz))
            cp->in_file = true;
    }
}

// How many times a writer went back to patch its FILE (process-wide; see
// checkpoint_write_patch_count).
static uint64_t s_write_patches = 0;

uint64_t checkpoint_write_patch_count(void) {
    return s_write_patches;
}

// Overwrite `len` bytes at offset `at`, already written as `old`
static void cp_patch(checkpoint_t *cp, uint64_t at, const void *old, const void *data, size_t len) {
    if (cp->buf) {
        memcpy(cp->buf + at, data, len);
        return;
    }
    s_write_patches++;
    off_t here = ftello(cp->file);
    if (here < 0 || fseeko(cp->file, (off_t)at, SEEK_SET) != 0 || fwrite(data, 1, len, cp->file) != len ||
        fseeko(cp->file, here, SEEK_SET) != 0) {
        LOG(0, "Error: cannot patch the checkpoint at offset %llu", (unsigned long long)at);
        cp->error = true;
    }
    // A CRC is linear: the change of these bytes, carried over the ones
    // written after them, is the change of the whole
    uint64_t after = cp->pos - at - len;
    cp->crc ^= codec_crc32_zeros(codec_crc32(0, old, len), after) ^ codec_crc32_zeros(codec_crc32(0, data, len), after);
}

void checkpoint_embedded_end(checkpoint_t *cp) {
    if (!cp || !cp->is_writing || !cp->in_file)
        return;
    cp->in_file = false;
    if (cp->error)
        return;
    uint64_t sz = cp->pos - (cp->file_size_at + sizeof sz);
    const uint64_t begun = 0; // as checkpoint_embedded_begin wrote it
    cp_patch(cp, cp->file_size_at, &begun, &sz, sizeof sz);
    cp->n_files++;
    cp->files_size = cp->pos - cp->files_off;
}

// Position the reader in the description or files section, remembering
// where it was (cp_section_return puts it back).
static bool cp_section_seek(checkpoint_t *cp, uint64_t off, uint64_t size, uint64_t *saved_pos, uint64_t *saved_end) {
    *saved_pos = cp->pos;
    *saved_end = cp->end;
    return cp_seek(cp, off, off + size);
}

// Put the read position back after a section read
static void cp_section_return(checkpoint_t *cp, uint64_t pos, uint64_t end) {
    bool had_error = cp->error;
    cp_seek(cp, pos, end);
    cp->error = had_error || cp->error;
}

void *checkpoint_read_description(checkpoint_t *cp, size_t *len) {
    *len = 0;
    if (!cp || cp->is_writing || cp->error || cp->desc_size == 0)
        return NULL;
    if (cp->desc_size > CP_MAX_DESCRIPTION) {
        LOG(0, "Error: checkpoint description of %llu bytes is larger than any machine's",
            (unsigned long long)cp->desc_size);
        cp->error = true;
        return NULL;
    }
    void *buf = malloc((size_t)cp->desc_size);
    if (!buf) {
        cp->error = true;
        return NULL;
    }
    uint64_t pos, end;
    bool ok = cp_section_seek(cp, cp->desc_off, cp->desc_size, &pos, &end) && cp_in(cp, buf, (size_t)cp->desc_size);
    cp_section_return(cp, pos, end);
    if (!ok) {
        free(buf);
        return NULL;
    }
    *len = (size_t)cp->desc_size;
    return buf;
}

// Scan the files section (the reader positioned at its start) for the entry
// `id`: true with the reader at its bytes and *size their length.  With
// `want` other than UINT64_MAX an entry of that id with another length is
// passed over.  An entry that runs past the section flags the checkpoint.
static bool cp_find_file(checkpoint_t *cp, const char *id, uint64_t want, uint64_t *size) {
    char name[CP_MAX_FILE_ID + 1];
    while (!cp->error && cp->pos < cp->end) {
        uint32_t il = 0;
        uint64_t sz = 0;
        if (!cp_in(cp, &il, sizeof il))
            break;
        if (il == 0 || il > CP_MAX_FILE_ID) {
            LOG(0, "Error: checkpoint file entry claims a %u-byte id (cap %u)", il, CP_MAX_FILE_ID);
            cp->error = true;
            break;
        }
        if (!cp_in(cp, name, il) || !cp_in(cp, &sz, sizeof sz))
            break;
        name[il] = '\0';
        if (sz > cp->end - cp->pos) {
            LOG(0, "Error: checkpoint file '%s' runs past its section", name);
            cp->error = true;
            break;
        }
        if (strcmp(name, id) == 0 && (want == UINT64_MAX || sz == want)) {
            *size = sz;
            return true;
        }
        if (!cp_skip(cp, sz))
            break;
    }
    return false;
}

bool checkpoint_embedded_open(checkpoint_t *cp, const char *id) {
    if (!cp || cp->is_writing || cp->error || !id || cp->in_file)
        return false;
    uint64_t pos, end, sz = 0;
    if (!cp_section_seek(cp, cp->files_off, cp->files_size, &pos, &end))
        return false;
    if (cp_find_file(cp, id, UINT64_MAX, &sz)) {
        cp->file_ret_pos = pos;
        cp->file_ret_end = end;
        cp->in_file = true;
        cp->cur_part = -1;
        cp->block_no = 0;
        cp->end = cp->pos + sz; // the reads see the file's stream and nothing past it
        return true;
    }
    cp_section_return(cp, pos, end);
    return false;
}

bool checkpoint_embedded_close(checkpoint_t *cp) {
    if (!cp || cp->is_writing || !cp->in_file)
        return !checkpoint_has_error(cp);
    cp->in_file = false;
    if (!cp->error && cp->pos != cp->end) {
        LOG(0, "Error: a checkpoint file stream was read with %llu bytes left: its save and restore disagree",
            (unsigned long long)(cp->end - cp->pos));
        cp->error = true;
    }
    cp_section_return(cp, cp->file_ret_pos, cp->file_ret_end);
    return !cp->error;
}

bool checkpoint_read_embedded(checkpoint_t *cp, const char *id, void *dest, size_t len) {
    if (!cp || cp->is_writing || cp->error || !id)
        return false;
    uint64_t pos, end, sz = 0;
    if (!cp_section_seek(cp, cp->files_off, cp->files_size, &pos, &end))
        return false;
    bool found = cp_find_file(cp, id, (uint64_t)len, &sz) && cp_in(cp, dest, len);
    cp_section_return(cp, pos, end);
    return found;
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
    if (!cp_sync(cp))
        return false;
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
    cp->fpos = cp->pos;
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

// True when the `page` bytes at `pg` are all zero: the first byte is zero
// and every byte equals the one before it (one memcmp, not a byte loop).
static bool cp_page_is_zero(const uint8_t *pg, uint32_t page) {
    return page == 0 || (pg[0] == 0 && memcmp(pg, pg + 1, page - 1) == 0);
}

void checkpoint_write_sparse(checkpoint_t *checkpoint, const uint8_t *buf, size_t size, uint32_t page) {
    uint32_t pages = (uint32_t)(size / page), live = 0;
    // One scan builds the map of live pages; the count goes first, so the
    // reader can bound it before the pages.
    uint8_t *map = calloc((pages + 7) / 8 + 1, 1);
    if (!map) {
        LOG(0, "Error: out of memory writing a sparse checkpoint block (%u pages)", pages);
        if (checkpoint)
            checkpoint->error = true;
        return;
    }
    for (uint32_t i = 0; i < pages; i++)
        if (!cp_page_is_zero(buf + (size_t)i * page, page)) {
            map[i >> 3] |= (uint8_t)(1u << (i & 7));
            live++;
        }
    system_write_checkpoint_data(checkpoint, &live, sizeof(live));
    for (uint32_t i = 0; i < pages; i++) {
        if (!(map[i >> 3] & (1u << (i & 7))))
            continue;
        system_write_checkpoint_data(checkpoint, &i, sizeof(i));
        system_write_checkpoint_data(checkpoint, buf + (size_t)i * page, page);
    }
    free(map);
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
// so a part can be walked without knowing what wrote it.  The payload is the
// block's `size` bytes raw, or (RLE) [compressed size u64] and the
// compressed bytes.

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
// the local would otherwise keep whatever the stack held, so a failed or
// mismatched block could be applied as garbage (the AppleTalk restore's
// state is process-wide and survives into the machine that keeps running
// when the load fails).  One zero-fill here covers every caller.
__attribute__((weak)) void checkpoint_busy_heartbeat(void) {}

void system_read_checkpoint_data_loc(checkpoint_t *checkpoint, void *data, size_t size, const char *tag,
                                     const char *file, int line) {
    checkpoint_busy_heartbeat();
    read_checkpoint_block(checkpoint, data, size, tag, file, line);
    if ((!checkpoint || checkpoint->error) && data && size)
        memset(data, 0, size);
}

// Encode one piece of `n` bytes into `out`: its compressed size, or the
// codec's (negative) error with the checkpoint flagged.
static int64_t rle_piece(checkpoint_t *cp, codec_enc_t *enc, const uint8_t *in, size_t n, uint8_t *out, size_t max) {
    int64_t c = codec_enc_run(enc, in, n, out, max);
    checkpoint_busy_heartbeat(); // a 768 MB RAM block takes seconds
    if (c >= 0)
        return c;
    LOG(0, "Error: RLE compression failed: %s", codec_strerror(c));
    cp->error = true;
    return c;
}

// Write `size` bytes RLE-encoded, one RLE_PIECE_BYTES piece at a time.  No
// chunk crosses a piece boundary, so the pieces concatenate into one valid
// stream.  The compressed size precedes the data, so the first piece is
// encoded before the size is written: a block of one piece (every disk
// record) goes out in order, and only a longer one has its size patched in
// after the last piece.  A patch of a file seeks twice and writes out the
// stdio buffer each time, which a disk's thousands of records cannot afford
// where a host call is a round trip to another thread (the browser).
static void write_rle(checkpoint_t *checkpoint, const uint8_t *in, size_t size) {
    int cerr = 0;
    codec_enc_t *enc = codec_enc_new(CODEC_GSRLE, RLE_PIECE_BYTES, -1, &cerr);
    size_t first = size < RLE_PIECE_BYTES ? size : RLE_PIECE_BYTES;
    size_t piece_max = codec_enc_bound(CODEC_GSRLE, first);
    uint8_t *comp_buf = enc ? (uint8_t *)malloc(piece_max) : NULL;
    if (!comp_buf) {
        LOG(0, "Error: Out of memory for RLE compression (%zu bytes)", piece_max);
        codec_enc_free(enc);
        checkpoint->error = true;
        return;
    }
    int64_t c = rle_piece(checkpoint, enc, in, first, comp_buf, piece_max);
    uint8_t flag = CP_ENC_RLE;
    if (c >= 0 && cp_out(checkpoint, &flag, 1)) {
        uint64_t size_at = checkpoint->pos;
        uint64_t comp_size = (uint64_t)c;
        const uint64_t first_size = comp_size;
        cp_out(checkpoint, &comp_size, sizeof comp_size);
        cp_out(checkpoint, comp_buf, (size_t)c);
        for (size_t off = first; off < size && !checkpoint->error; off += RLE_PIECE_BYTES) {
            size_t n = size - off < RLE_PIECE_BYTES ? size - off : RLE_PIECE_BYTES;
            c = rle_piece(checkpoint, enc, in + off, n, comp_buf, piece_max);
            if (c >= 0 && cp_out(checkpoint, comp_buf, (size_t)c))
                comp_size += (uint64_t)c;
        }
        if (size > first && !checkpoint->error)
            cp_patch(checkpoint, size_at, &first_size, &comp_size, sizeof comp_size);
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
    if (checkpoint && checkpoint->error)
        return; // the stream has already failed, and said so once
    if (!checkpoint || !checkpoint->is_writing) {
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

// The header's sections, in file order
typedef struct {
    uint8_t kind;
    uint8_t flags; // CP_FLAG_*
    uint64_t desc_off, desc_size;
    uint64_t files_off, files_size;
    uint64_t index_off;
    uint32_t index_count;
    uint32_t crc;
} cp_header_t;

// Lay the header down in `h` (CP_HDR_LEN bytes)
static void header_encode(uint8_t *h, const cp_header_t *hd) {
    memset(h, 0, CP_HDR_LEN);
    memcpy(h, CHECKPOINT_MAGIC, CHECKPOINT_MAGIC_BYTES);
    h[CHECKPOINT_MAGIC_BYTES] = CHECKPOINT_VERSION;
    memcpy(h + CHECKPOINT_MAGIC_LEN, build_id_get(), BUILD_ID_LEN);
    uint8_t *p = h + CP_HDR_KIND_OFF;
    p[0] = hd->kind;
    p[1] = hd->flags;
    p += 4;
    WR_LE64(p, hd->desc_off), p += 8;
    WR_LE64(p, hd->desc_size), p += 8;
    WR_LE64(p, hd->files_off), p += 8;
    WR_LE64(p, hd->files_size), p += 8;
    WR_LE64(p, hd->index_off), p += 8;
    WR_LE32(p, hd->index_count), p += 4;
    WR_LE32(p, hd->crc);
}

// Read the header after the signature and build ID
static void header_decode(const uint8_t *h, cp_header_t *hd) {
    const uint8_t *p = h + CP_HDR_KIND_OFF;
    hd->kind = p[0];
    hd->flags = p[1];
    p += 4;
    hd->desc_off = RD_LE64(p), p += 8;
    hd->desc_size = RD_LE64(p), p += 8;
    hd->files_off = RD_LE64(p), p += 8;
    hd->files_size = RD_LE64(p), p += 8;
    hd->index_off = RD_LE64(p), p += 8;
    hd->index_count = RD_LE32(p), p += 4;
    hd->crc = RD_LE32(p);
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
    if (hd.kind > CHECKPOINT_KIND_CONSOLIDATED || (hd.flags & ~(CP_FLAG_RUNNING | CP_FLAG_POWERED_OFF)) ||
        hd.desc_off < CP_HDR_LEN || hd.desc_size > size - hd.desc_off || hd.files_off < hd.desc_off + hd.desc_size ||
        hd.files_off > size || hd.files_size > size - hd.files_off || hd.index_off < hd.files_off + hd.files_size ||
        hd.index_off > size || hd.index_count > CP_MAX_PARTS ||
        (uint64_t)hd.index_count * CP_INDEX_ENTRY_LEN != size - hd.index_off) {
        LOG(0, "Error: %s has a corrupt checkpoint header (sections out of order or outside the file)", filename);
        return false;
    }
    cp->kind = hd.kind == 0 ? CHECKPOINT_KIND_QUICK : CHECKPOINT_KIND_CONSOLIDATED;
    cp->was_running = (hd.flags & CP_FLAG_RUNNING) != 0;
    cp->powered_off = (hd.flags & CP_FLAG_POWERED_OFF) != 0;
    cp->crc = hd.crc;
    cp->file_end = size;
    cp->desc_off = hd.desc_off;
    cp->desc_size = hd.desc_size;
    cp->files_off = hd.files_off;
    cp->files_size = hd.files_size;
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
        pt->off = RD_LE64(e + CP_PART_NAME_MAX);
        pt->size = RD_LE64(e + CP_PART_NAME_MAX + 8);
        uint32_t flags = RD_LE32(e + CP_PART_NAME_MAX + 16);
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
    cp->pos = cp->fpos = cp->blocks_off;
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
    // The idle quick-save buffer is RAM-sized on a large machine, and the
    // restore is about to build one more machine's worth of memory on the
    // 2 GB wasm heap.  Give it back; the next save regrows it.
    if (!s_quick_in_flight && s_quick_write_cap > QUICK_BUF_CAPACITY) {
        free(s_quick_write_buf);
        s_quick_write_buf = NULL;
        s_quick_write_cap = 0;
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

size_t checkpoint_quick_buffer_capacity(void) {
    return s_quick_write_cap;
}

// Open a checkpoint for writing: into the quick buffer, or streamed to a
// FILE (the consolidated kind always, a quick one when `stream`).
static checkpoint_t *open_write(const char *filename, checkpoint_kind_t kind, bool stream) {
    // A buffered quick save is written by the I/O worker at close (or inline
    // by the same code); only a FILE written here carries a stdio buffer.
    bool to_file = stream || kind != CHECKPOINT_KIND_QUICK;
    size_t stdio_bytes = to_file ? CHECKPOINT_STDIO_BUFFER_BYTES : 0;
    checkpoint_t *cp = cp_alloc(stdio_bytes);
    if (!cp)
        return NULL;
    cp->is_writing = true;
    cp->kind = kind;
    cp->streamed = stream && kind == CHECKPOINT_KIND_QUICK;
    cp->opened_ms = host_time_ms();
    // Both sections start empty just after the header
    cp->desc_off = cp->files_off = CP_HDR_LEN;
    if (to_file) {
        size_t n = strlen(filename);
        if (cp->streamed) {
            // Written as `filename` (the caller's .tmp), renamed over the
            // file checkpoint_set_publish names at close
            cp->tmp_path = strdup(filename);
        } else {
            cp->final_path = malloc(n + 1);
            cp->tmp_path = malloc(n + 5);
            if (cp->final_path && cp->tmp_path) {
                memcpy(cp->final_path, filename, n + 1);
                memcpy(cp->tmp_path, filename, n);
                memcpy(cp->tmp_path + n, ".tmp", 5);
            }
        }
        if (cp->tmp_path && (cp->streamed || cp->final_path))
            cp->file = fopen(cp->tmp_path, "wb");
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
        cp->tmp_path = strdup(filename);
        if (!cp->tmp_path) {
            free(cp);
            return NULL;
        }
        // Accumulate into the persistent buffer, behind a header-sized gap
        // filled in at close
        if (!s_quick_write_buf) {
            s_quick_write_buf = (uint8_t *)malloc(QUICK_BUF_CAPACITY);
            if (!s_quick_write_buf) {
                LOG(0, "Error: Failed to allocate quick checkpoint buffer (%d bytes)", QUICK_BUF_CAPACITY);
                free(cp->tmp_path);
                free(cp);
                return NULL;
            }
            s_quick_write_cap = QUICK_BUF_CAPACITY;
        }
        cp->buf = s_quick_write_buf;
        cp->buf_cap = s_quick_write_cap;
        cp->buf_used = CP_HDR_LEN;
        cp->pos = CP_HDR_LEN;
    }
    return cp;
}

// Open a checkpoint file for writing
checkpoint_t *checkpoint_open_write(const char *filename, checkpoint_kind_t kind) {
    return open_write(filename, kind, false);
}

checkpoint_t *checkpoint_open_write_streamed(const char *filename) {
    return open_write(filename, CHECKPOINT_KIND_QUICK, true);
}

void checkpoint_set_was_running(checkpoint_t *checkpoint, bool running) {
    if (checkpoint)
        checkpoint->was_running = running;
}

bool checkpoint_was_running(const checkpoint_t *checkpoint) {
    return checkpoint && checkpoint->was_running;
}

void checkpoint_set_powered_off(checkpoint_t *checkpoint, bool off) {
    if (checkpoint)
        checkpoint->powered_off = off;
}

bool checkpoint_powered_off(const checkpoint_t *checkpoint) {
    return checkpoint && checkpoint->powered_off;
}

// Get the checkpoint kind (consolidated vs quick)
checkpoint_kind_t checkpoint_get_kind(checkpoint_t *checkpoint) {
    if (!checkpoint)
        return CHECKPOINT_KIND_CONSOLIDATED;
    return checkpoint->kind;
}

// The system layer's report of a finished publish (system.c); a build
// without it (a unit suite) hears nothing.
// The quick save's publish ended (emulator thread): the buffer is ours
// again; the caller that named the publish hears about it.
static void quick_written(bool ok, double ms, const char *error, void *ud) {
    (void)ud;
    s_quick_in_flight = false;
    checkpoint_published_fn done = s_quick_published;
    s_quick_published = NULL;
    if (done)
        done(ok, ms, error);
}

void checkpoint_set_publish(checkpoint_t *cp, const char *final_path, checkpoint_published_fn done) {
    if (!cp || !cp->is_writing || cp->kind != CHECKPOINT_KIND_QUICK)
        return;
    free(cp->final_path);
    cp->final_path = final_path && *final_path ? strdup(final_path) : NULL;
    cp->published = done;
}

bool checkpoint_quick_in_flight(void) {
    return s_quick_in_flight;
}

void checkpoint_quick_wait(void) {
    while (s_quick_in_flight)
        io_worker_wait_idle();
}

// Finish a written checkpoint: the index as a trailer, then the header that
// points at it.  The quick kind's header goes at the front of its buffer;
// the consolidated kind's over the placeholder at the front of its file.
static void finish_write(checkpoint_t *cp) {
    cp_part_finish(cp);
    cp_header_t hd = {
        .kind = cp->kind == CHECKPOINT_KIND_QUICK ? 0 : 1,
        .flags = (uint8_t)((cp->was_running ? CP_FLAG_RUNNING : 0) | (cp->powered_off ? CP_FLAG_POWERED_OFF : 0)),
        .desc_off = cp->desc_off,
        .desc_size = cp->desc_size,
        .files_off = cp->files_off,
        .files_size = cp->files_size,
        .index_off = cp->pos,
        .index_count = cp->n_parts,
    };
    for (uint32_t i = 0; i < cp->n_parts && !cp->error; i++) {
        uint8_t e[CP_INDEX_ENTRY_LEN] = {0};
        memcpy(e, cp->parts[i].name, CP_PART_NAME_MAX);
        WR_LE64(e + CP_PART_NAME_MAX, cp->parts[i].off);
        WR_LE64(e + CP_PART_NAME_MAX + 8, cp->parts[i].size);
        cp_out(cp, e, sizeof e);
    }
    if (cp->error)
        return;
    hd.crc = cp->crc;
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
    const char *final = cp->final_path ? cp->final_path : cp->tmp_path;
    s_quick_published = cp->published;
    if (cp->final_path && io_submit_publish(cp->buf, cp->buf_used, cp->tmp_path, final, quick_written, NULL)) {
        s_quick_in_flight = true;
    } else {
        char err[160];
        double t0 = host_time_ms();
        int rc = io_write_publish(cp->buf, cp->buf_used, cp->tmp_path, final, err, sizeof err);
        if (rc != 0)
            cp->error = true; // the published callback reports it, once
        quick_written(rc == 0, host_time_ms() - t0, rc == 0 ? NULL : err, NULL);
    }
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
        s_quick_write_buf = checkpoint->buf;
        s_quick_write_cap = checkpoint->buf_cap;
    }

    bool ok = !checkpoint->error;
    if (checkpoint->file) {
        // On the disk before the rename below can be, so that a power cut
        // leaves the old file or the whole new one
        if (ok && checkpoint->tmp_path &&
            (fflush(checkpoint->file) != 0 || host_file_sync(fileno(checkpoint->file)) != 0)) {
            LOG(0, "Error: cannot sync %s", checkpoint->tmp_path);
            ok = false;
        }
        bool closed = fclose(checkpoint->file) == 0;
        ok = ok && closed;
        if (checkpoint->tmp_path) {
            // Publish the finished file, or drop the partial one.  A
            // streamed quick one with no publish named stays where it is.
            if (ok && checkpoint->final_path && rename(checkpoint->tmp_path, checkpoint->final_path) != 0) {
                LOG(0, "Error: cannot rename %s over %s", checkpoint->tmp_path, checkpoint->final_path);
                ok = false;
            }
            if (!ok)
                remove(checkpoint->tmp_path);
            else if (checkpoint->final_path && host_file_sync_parent(checkpoint->final_path) != 0)
                ok = false;
        }
        // A streamed quick save's publish has ended: tell whoever named it,
        // as a buffered one's completion would
        if (checkpoint->streamed && checkpoint->published)
            checkpoint->published(ok, host_time_ms() - checkpoint->opened_ms,
                                  ok ? NULL : "the file could not be written");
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
