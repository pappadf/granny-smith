// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// sit.c — StuffIt (.sit) classic and SIT5 archive peeler.
//
// Format spec: docs/reference/formats/stuffit.md
//
// StuffIt archives come in two structurally incompatible layouts that share
// the .sit extension:
//   - Classic (versions 1.x–4.x): sequential 112-byte entry headers.
//   - SIT5 (version 5.x): linked-list entry headers with 80-byte ASCII magic.
//
// Both layouts are parsed by this file and exposed through a single
// peel_sit() entry point that returns a peel_file_list_t.
//
// Supported compression methods (stuffit.md § 6 "Compression Methods"), each a
// codec of the codec library (src/codec, codec.h):
//   0  = raw copy                    CODEC_COPY        (stuffit.md § 7)
//   1  = RLE90 escape-based RLE      CODEC_RLE90       (stuffit.md § 8)
//   2  = LZW (14-bit max, LE bits)   CODEC_SIT2     (stuffit.md § 9)
//   3  = static Huffman              CODEC_SIT3 (stuffit-method3.md)
//   13 = LZSS+Huffman                CODEC_SIT13       (stuffit.md § 10, stuffit-method13.md)
//   15 = Arsenic/BWT                 CODEC_SIT15 (stuffit.md § 11, stuffit-method15.md)

// Ensure strnlen is declared under strict C99 mode.
#define _POSIX_C_SOURCE 200809L

#include "internal.h"

// ============================================================================
// Constants and Macros
// ============================================================================

// stuffit.md § 4.2 "Main Archive Header" — the classic archive header is 22 bytes.
#define SIT_CLASSIC_HDR_SIZE 22

// stuffit.md § 4.3 "File / Folder Header" — each entry header is 112 bytes.
#define SIT_ENTRY_HDR_SIZE 112

// stuffit.md § 5.2 "Top Header" — minimum SIT5 archive size is 100 bytes.
#define SIT5_MIN_SIZE 100

// stuffit.md § 4.4 "Method Byte Encoding" — folder start/end markers.
#define SIT_FOLDER_START 0x20
#define SIT_FOLDER_END   0x21

// stuffit.md § 4.7 "Classic Iteration Rules" — max folder nesting depth.
#define SIT_MAX_DEPTH 10

// stuffit.md § 5.3 "Entry Header" — SIT5 entry magic value.
#define SIT5_ENTRY_MAGIC 0xA5A5A5A5

// Number of known classic SIT signatures.
#define SIT_NUM_SIGS 9

// Maximum number of files from a single archive (safety limit).
#define SIT_MAX_FILES 65536

// ============================================================================
// Type Definitions (Private)
// ============================================================================

// Per-fork metadata unpacked from an entry header.
// stuffit.md § 4.3 "File / Folder Header"
typedef struct {
    uint32_t raw_len; // Uncompressed length
    uint32_t packed_len; // Compressed length
    uint16_t crc; // CRC-16 from header
    uint8_t method; // Compression method ID (low nibble)
    uint64_t off; // Offset of the compressed bytes in the source
} sit_fork_info_t;

// A single parsed file entry (metadata + fork info + path).
typedef struct {
    char name[512]; // Full path (folders prepended)
    uint32_t mac_type; // Mac file type
    uint32_t mac_creator; // Mac creator code
    uint16_t finder_flags; // Finder flags
    sit_fork_info_t data_fork; // Data fork info
    sit_fork_info_t rsrc_fork; // Resource fork info
    bool has_rsrc; // Resource fork present
    bool is_dir; // A folder (no forks)
} sit_entry_t;

// Growable list of parsed file entries.
typedef struct {
    sit_entry_t *items;
    int count;
    int cap;
} sit_entry_list_t;

// SIT5 directory map entry for path construction.
// stuffit.md § 5.7 "Iteration Rules"
typedef struct {
    uint32_t offset; // Byte offset of the folder header
    char path[512]; // Reconstructed full path
} sit5_dir_entry_t;

// Growable SIT5 directory map: every folder seen so far, so a child's parent
// offset always resolves (a fixed table dropped folders past its size, and
// their files surfaced at the top level).
typedef struct {
    sit5_dir_entry_t *items;
    int count;
    int cap;
} sit5_dir_map_t;

// ============================================================================
// Static Helpers — Entry List
// ============================================================================

// Initialize an empty entry list.
static void entry_list_init(sit_entry_list_t *list) {
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

// Append one entry, growing the backing array if needed.
static sit_entry_t *entry_list_push(sit_entry_list_t *list, peel_err_t **err) {
    if (list->count >= SIT_MAX_FILES) {
        *err = make_err("SIT: too many files in archive (limit %d)", SIT_MAX_FILES);
        return NULL;
    }
    if (list->count == list->cap) {
        // Double the capacity (start at 16)
        int new_cap = list->cap ? list->cap * 2 : 16;
        sit_entry_t *tmp = realloc(list->items, (size_t)new_cap * sizeof(sit_entry_t));
        if (!tmp) {
            *err = make_err("SIT: out of memory growing entry list");
            return NULL;
        }
        list->items = tmp;
        list->cap = new_cap;
    }
    sit_entry_t *e = &list->items[list->count++];
    memset(e, 0, sizeof(*e));
    return e;
}

// Release the entry list backing storage.
static void entry_list_free(sit_entry_list_t *list) {
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

// ============================================================================
// Static Helpers — Path Construction
// ============================================================================

// Both StuffIt layouts store a resource fork and then a data fork end to end,
// starting at archive offset `off` (stuffit.md § 4.5, § 5.5).  Check both extents
// as offsets, wrap-safe, and return where the data fork starts.
//
// This used to form `data_ptr = rsrc_ptr + rclen` from an unvalidated 32-bit
// length and then test `(data_ptr - blob) + dlen > blob_len`.  On a 64-bit
// host a huge resource length pushes that far past the end and the test
// rejects it -- by accident.  On wasm32 the pointer wraps back inside the
// buffer, the test passes, and the resource fork is decoded with a ~4 GiB
// length: a dropped .sit trapped the shipping build with "memory access out
// of bounds".  The resource fork's own extent was never
// checked at all; only its end, as the data fork's start.
static bool sit_forks_fit(uint64_t off, uint32_t rsrc_len, uint32_t data_len, uint64_t total, uint64_t *data_off) {
    if (off > total || rsrc_len > total - off)
        return false;
    uint64_t d = off + rsrc_len; // inside the source, so no wrap
    if (data_len > total - d)
        return false;
    *data_off = d;
    return true;
}

// Build "dir/name" into dst: `dir` is a path this parser already built (so
// already safe), `name` one raw Mac name, appended as a sanitised component
// (peel_append_segment).  Either part may be empty.
// stuffit.md § 5.7 "Iteration Rules" — paths are built by resolving parent_offset.
static void build_path(char *dst, size_t cap, const char *dir, const char *name) {
    if (!cap)
        return;
    size_t p = 0;
    dst[0] = '\0';
    if (dir && dir[0]) {
        p = strnlen(dir, cap - 1);
        memcpy(dst, dir, p);
        dst[p] = '\0';
    }
    peel_append_segment(dst, cap, &p, (const uint8_t *)(name ? name : ""), name ? strlen(name) : 0);
}

// ============================================================================
// Static Helpers — Fork Decompression (a codec decoder per fork)
// ============================================================================

// The codec for a method, or a negative errno (stuffit.md § 12 "Unsupported Methods").
static int sit_method_codec(int method) {
    switch (method) {
    case 0:
        return CODEC_COPY;
    case 1:
        return CODEC_RLE90; // stuffit.md § 8.2 "State" -- last_byte starts at 0
    case 2:
        return CODEC_SIT2;
    case 3:
        return CODEC_SIT3;
    case 13:
        return CODEC_SIT13;
    case 15:
        return CODEC_SIT15;
    default:
        return -EINVAL;
    }
}

// A fork's decoder: its method over the packed bytes of `src` at fi->off,
// pulled as it reads, making exactly the fork's size -- the size wins, as
// it always has: a stream that decodes past it is cut there -- with the
// fork's CRC-16 checked over all of it (stuffit.md § 6.3; method 15's decoder
// checks the CRC-32 in its own stream instead).  NULL + *err when the fork is refused.
static codec_dec_t *sit_fork_decoder(const sit_fork_info_t *fi, peel_source_t *src, peel_err_t **err) {
    // Bound what the header declares before anything is read or allocated.
    if (fi->raw_len > PEEL_MAX_FORK) {
        *err = make_err("SIT: fork declares %u bytes, over the %u MiB limit", fi->raw_len,
                        (unsigned)(PEEL_MAX_FORK >> 20));
        return NULL;
    }
    int id = sit_method_codec(fi->method);
    if (id < 0) {
        *err = make_err("SIT: unsupported compression method %d", fi->method);
        return NULL;
    }
    uint64_t len = fi->packed_len;
    if (id == CODEC_COPY) {
        // stuffit.md § 7 "Method 0: None" -- a copy (a view, when it is whole).
        if (fi->packed_len < fi->raw_len) {
            *err = make_err("SIT: method 0 packed (%u) < raw (%u)", fi->packed_len, fi->raw_len);
            return NULL;
        }
        len = fi->raw_len;
    }
    codec_dec_opts_t o = {.out_len = fi->raw_len, .exact = 1};
    if (fi->method != 15) {
        o.check = CODEC_CHECK_CRC16_ARC;
        o.check_value = fi->crc;
    }
    return peel_fork_decoder(src, fi->off, len, (codec_id_t)id, &o, "SIT", err);
}

// ============================================================================
// Static Helpers — Classic Archive Parsing
// ============================================================================

// The 9 recognized 4-byte signatures for classic StuffIt.
// stuffit.md § 4.1 "Identification"
static const char *classic_sigs[SIT_NUM_SIGS] = {"SIT!", "ST46", "ST50", "ST60", "ST65",
                                                 "STin", "STi2", "STi3", "STi4"};

// What find_classic_magic returns when no archive start was found.
#define SIT_MAGIC_NONE (-1)

// Scan the input for the classic SIT magic (any of 9 signatures + "rLau").
// Returns the byte offset of the archive start, or SIT_MAGIC_NONE if not found.
// stuffit.md § 4.1 "Identification" and § 14.2 "Embedded Archive Detection"
static int64_t find_classic_magic(const uint8_t *src, size_t len) {
    if (len < SIT_CLASSIC_HDR_SIZE)
        return SIT_MAGIC_NONE;
    size_t limit = len - 14;
    for (size_t off = 0; off <= limit; ++off) {
        // Check for "rLau" at offset 10–13 first (fast rejection)
        if (memcmp(src + off + 10, "rLau", 4) != 0)
            continue;
        // Check for any of the 9 known signatures at offset 0–3
        for (int s = 0; s < SIT_NUM_SIGS; ++s) {
            if (memcmp(src + off, classic_sigs[s], 4) == 0)
                return (int64_t)off;
        }
    }
    return SIT_MAGIC_NONE;
}

// Parse all file entries from a classic StuffIt archive, reading only the
// headers through `rd`: each header states its forks' packed lengths, so
// the next header's offset is computable without touching fork data.
// stuffit.md § 4.7 "Classic Iteration Rules" and Appendix B
static bool parse_classic(peel_reader_t *rd, uint64_t archive_off, sit_entry_list_t *entries, peel_err_t **err) {
    uint64_t blob_len = rd->size;
    const uint8_t *top = peel_reader_at(rd, archive_off, SIT_CLASSIC_HDR_SIZE);
    if (!top) {
        *err = make_err("SIT classic: archive too small");
        return false;
    }

    // stuffit.md § 4.2 "Main Archive Header" — file_count at offset 4
    uint16_t file_count = codec_be16(top + 4);
    uint64_t cursor = SIT_CLASSIC_HDR_SIZE;
    uint32_t done = 0;

    // stuffit.md § 4.7 — folder stack of up to 10 nesting levels
    char dirs[SIT_MAX_DEPTH][64];
    int depth = 0;

    while (done < file_count) {
        const uint8_t *hdr = peel_reader_at(rd, archive_off + cursor, SIT_ENTRY_HDR_SIZE);
        // The header's entry count is not trusted to the end (other readers
        // walk to the archive's total size instead): an archive that ends
        // before it lists the entries it holds, not nothing.
        if (!hdr)
            break;
        // stuffit.md § 3.5 — a CRC-16 (ARC) of the header's first 110 bytes is
        // stored at 110: a damaged header would derail the walk to the next.
        if (codec_crc16_arc(0, hdr, 110) != codec_be16(hdr + 110)) {
            *err = make_err("SIT classic: entry header CRC mismatch at offset %llu",
                            (unsigned long long)(archive_off + cursor));
            return false;
        }

        uint8_t rm = hdr[0];
        uint8_t dm = hdr[1];

        // stuffit.md § 4.4 — folder start marker (0x20)
        // stuffit.md § 4.7 — file_count counts top-level entries only; a folder
        // (open through close) is one top-level entry regardless of contents.
        // The structural markers themselves do not increment `done`; the
        // outermost folder-end does (when depth pops back to 0).
        if (rm == SIT_FOLDER_START || dm == SIT_FOLDER_START) {
            // Clamp, never skip: skipping the copy for a name of 64 bytes or
            // more left dirs[depth] as uninitialised stack, which the path
            // builder then read with strlen.
            uint8_t nlen = hdr[2];
            if (nlen > 63)
                nlen = 63;
            if (depth < SIT_MAX_DEPTH) {
                memcpy(dirs[depth], hdr + 3, nlen);
                dirs[depth][nlen] = '\0';
                // The folder itself is an entry of the listing.
                char path[512] = "";
                size_t p = 0;
                for (int d = 0; d <= depth; d++)
                    peel_append_segment(path, sizeof(path), &p, (const uint8_t *)dirs[d], strlen(dirs[d]));
                sit_entry_t *dent = entry_list_push(entries, err);
                if (!dent)
                    return false;
                memset(dent, 0, sizeof(*dent));
                snprintf(dent->name, sizeof(dent->name), "%s", path);
                dent->is_dir = true;
            }
            if (depth < SIT_MAX_DEPTH)
                depth++;
            cursor += SIT_ENTRY_HDR_SIZE;
            continue;
        }

        // stuffit.md § 4.4 — folder end marker (0x21)
        if (rm == SIT_FOLDER_END || dm == SIT_FOLDER_END) {
            if (depth > 0)
                depth--;
            cursor += SIT_ENTRY_HDR_SIZE;
            if (depth == 0)
                done++;
            continue;
        }

        // stuffit.md § 4.4 — skip entries with unknown high bits
        if ((rm & 0xE0) || (dm & 0xE0)) {
            cursor += SIT_ENTRY_HDR_SIZE;
            if (depth == 0)
                done++;
            continue;
        }

        // ---- Regular file entry ----
        // stuffit.md § 4.3 "File / Folder Header (Fixed 112 Bytes)"
        uint8_t nlen = hdr[2];
        char fname[64];
        if (nlen >= sizeof(fname))
            nlen = (uint8_t)(sizeof(fname) - 1);
        memcpy(fname, hdr + 3, nlen);
        fname[nlen] = '\0';

        // Build full path from folder stack, each name a sanitised component
        char path[512] = "";
        size_t p = 0;
        for (int d = 0; d < depth && d < SIT_MAX_DEPTH; d++)
            peel_append_segment(path, sizeof(path), &p, (const uint8_t *)dirs[d], strlen(dirs[d]));
        peel_append_segment(path, sizeof(path), &p, (const uint8_t *)fname, strlen(fname));

        // stuffit.md § 4.3 — type at 66, creator at 70, finder flags at 74
        uint32_t ftype = codec_be32(hdr + 66);
        uint32_t fcreator = codec_be32(hdr + 70);
        uint16_t fflags = codec_be16(hdr + 74);

        // stuffit.md § 4.3 — fork lengths and CRCs
        uint32_t rulen = codec_be32(hdr + 84);
        uint32_t dulen = codec_be32(hdr + 88);
        uint32_t rclen = codec_be32(hdr + 92);
        uint32_t dclen = codec_be32(hdr + 96);
        uint16_t rcrc = codec_be16(hdr + 100);
        uint16_t dcrc = codec_be16(hdr + 102);

        // stuffit.md § 4.5 "Fork Data Layout" — rsrc first, then data
        uint64_t rsrc_off = archive_off + cursor + SIT_ENTRY_HDR_SIZE;
        uint64_t data_off;
        if (!sit_forks_fit(rsrc_off, rclen, dclen, blob_len, &data_off)) {
            *err = make_err("SIT classic: fork data extends past archive end");
            return false;
        }

        // Add entry to the list
        sit_entry_t *ent = entry_list_push(entries, err);
        if (!ent)
            return false;

        snprintf(ent->name, sizeof(ent->name), "%s", path);
        ent->mac_type = ftype;
        ent->mac_creator = fcreator;
        ent->finder_flags = fflags;
        ent->is_dir = false;
        ent->data_fork = (sit_fork_info_t){
            .raw_len = dulen, .packed_len = dclen, .crc = dcrc, .method = (uint8_t)(dm & 0x0F), .off = data_off};
        ent->rsrc_fork = (sit_fork_info_t){
            .raw_len = rulen, .packed_len = rclen, .crc = rcrc, .method = (uint8_t)(rm & 0x0F), .off = rsrc_off};
        ent->has_rsrc = (rulen > 0);

        // Advance past both fork data regions
        cursor = data_off - archive_off + dclen;
        if (depth == 0)
            done++;
    }

    return true;
}

// ============================================================================
// Static Helpers — SIT5 Archive Parsing
// ============================================================================

// Scan the input for the SIT5 magic string.
// Returns the byte offset of the archive start, or SIT_MAGIC_NONE if not found.
// stuffit.md § 5.1 "Identification"
static int64_t find_sit5_magic(const uint8_t *src, size_t len) {
    if (len < 80)
        return SIT_MAGIC_NONE;
    size_t limit = len - 80;
    for (size_t off = 0; off <= limit; ++off) {
        // stuffit.md § 5.1 — check two validated substrings; bytes 16–19 (year)
        // and bytes 78–79 (CR LF) are NOT validated.
        if (memcmp(src + off, "StuffIt (c)1997-", 16) == 0 && memcmp(src + off + 20,
                                                                     " Aladdin Systems, Inc., "
                                                                     "http://www.aladdinsys.com/StuffIt/",
                                                                     58) == 0)
            return (int64_t)off;
    }
    return SIT_MAGIC_NONE;
}

// Record one SIT5 folder in the directory map, growing it as needed.  Folders
// are listing entries too, so SIT_MAX_FILES bounds the map as it does them.
static bool dir_map_push(sit5_dir_map_t *m, uint32_t offset, const char *path, peel_err_t **err) {
    if (m->count == m->cap) {
        int new_cap = m->cap ? m->cap * 2 : 16;
        sit5_dir_entry_t *tmp = realloc(m->items, (size_t)new_cap * sizeof(sit5_dir_entry_t));
        if (!tmp) {
            *err = make_err("SIT5: out of memory growing the folder map");
            return false;
        }
        m->items = tmp;
        m->cap = new_cap;
    }
    m->items[m->count].offset = offset;
    snprintf(m->items[m->count].path, sizeof(m->items[m->count].path), "%s", path);
    m->count++;
    return true;
}

// Parse all file entries from a SIT5 archive through `rd`: a linked list of
// headers with explicit offsets, each read on its own.  `dmap` collects the
// folders for path resolution; the caller frees it.
// stuffit.md § 5.7 "Iteration Rules" and Appendix C
static bool parse_sit5_walk(peel_reader_t *rd, uint64_t archive_off, sit_entry_list_t *entries, sit5_dir_map_t *dmap,
                            peel_err_t **err) {
    uint64_t blob_len = rd->size;
    uint64_t avail = blob_len - archive_off;

    const uint8_t *top = peel_reader_at(rd, archive_off, SIT5_MIN_SIZE);
    if (!top) {
        *err = make_err("SIT5: archive too small (%llu bytes)", (unsigned long long)avail);
        return false;
    }

    // stuffit.md § 5.2 "Top Header" — entry count at offset 92, cursor at 94
    uint16_t entry_count = codec_be16(top + 92);
    uint32_t cursor = codec_be32(top + 94);
    uint32_t remaining = entry_count;

    while (remaining > 0 && cursor != 0 && (uint64_t)cursor + 48 <= avail) {
        const uint8_t *h1 = peel_reader_at(rd, archive_off + cursor, 48);
        if (!h1) {
            *err = make_err("SIT5: cannot read entry header at offset %u", cursor);
            return false;
        }

        // stuffit.md § 5.3 "Entry Header" — validate entry magic
        if (codec_be32(h1) != SIT5_ENTRY_MAGIC) {
            *err = make_err("SIT5: invalid entry magic at offset %u", cursor);
            return false;
        }

        // stuffit.md § 5.3 — only version 1 is supported
        if (h1[4] != 1) {
            *err = make_err("SIT5: unsupported entry version %d", h1[4]);
            return false;
        }

        uint16_t h1_len = codec_be16(h1 + 6);
        uint16_t namelen = codec_be16(h1 + 30);
        if ((uint64_t)cursor + h1_len > avail) {
            *err = make_err("SIT5: header1 extends past archive end");
            return false;
        }
        // stuffit.md § 5.3 — header 1 is 48 fixed bytes, then the name, then an
        // optional comment, and h1_len is its whole extent.  Anything shorter
        // is not a header.  Unchecked, the CRC step below zeroed bytes 32–33
        // of a malloc(h1_len) -- a heap write past the end for h1_len < 34 --
        // and a skip marker with h1_len == 0 left the cursor where it was,
        // forever.  With this bound in place the name read below cannot leave
        // the header either.
        if ((size_t)h1_len < 48 + (size_t)namelen) {
            *err = make_err("SIT5: header1 length %u is shorter than its fixed fields and name", (unsigned)h1_len);
            return false;
        }
        // The whole of header 1 (name and comment included).
        h1 = peel_reader_at(rd, archive_off + cursor, h1_len);
        if (!h1) {
            *err = make_err("SIT5: header1 extends past archive end");
            return false;
        }

        // stuffit.md § 3.5 "Where CRCs Are Used" — verify header 1 CRC
        // (bytes 32–33 zeroed before computation)
        {
            // Chained over the header with its CRC field read as zeros: no copy
            static const uint8_t zero2[2] = {0, 0};
            uint16_t computed = codec_crc16_arc(0, h1, 32);
            computed = codec_crc16_arc(computed, zero2, 2);
            computed = codec_crc16_arc(computed, h1 + 34, (size_t)h1_len - 34);
            uint16_t stored = codec_be16(h1 + 32);
            if (computed != stored) {
                *err = make_err("SIT5: header CRC mismatch at offset %u", cursor);
                return false;
            }
        }

        uint32_t h2_off = cursor + h1_len;
        uint8_t flags = h1[9];
        uint32_t parent_off = codec_be32(h1 + 26);
        uint32_t d_raw_len = codec_be32(h1 + 34);
        uint32_t d_packed_len = codec_be32(h1 + 38);
        uint16_t d_crc = codec_be16(h1 + 42);
        uint16_t child_count = codec_be16(h1 + 46);
        uint8_t d_algo = h1[46];
        uint8_t d_passlen = h1[47];

        // Read entry name (starts at byte 48 of header 1)
        char namebuf[256];
        {
            size_t cl = namelen; // within header 1: h1_len >= 48 + namelen, above
            if (cl > sizeof(namebuf) - 1)
                cl = sizeof(namebuf) - 1;
            memcpy(namebuf, h1 + 48, cl);
            namebuf[cl] = '\0';
        }

        // stuffit.md § 5.6 "Special Markers" — 0xFFFFFFFF entries are skipped
        // before header 2 parsing, since header 2 may not exist.
        if (d_raw_len == 0xFFFFFFFF) {
            // stuffit.md § 5.6 — folder markers: increment remaining by 1
            if (flags & 0x40)
                remaining++;
            cursor = h2_off;
            continue;
        }

        // Parse header 2
        // stuffit.md § 5.4 "Secondary Header (Header 2)"
        const uint8_t *h2 = (uint64_t)h2_off + 32 <= avail ? peel_reader_at(rd, archive_off + h2_off, 32) : NULL;
        if (!h2) {
            *err = make_err("SIT5: header2 extends past archive end");
            return false;
        }
        uint16_t flags2 = codec_be16(h2 + 0);
        uint32_t ftype = codec_be32(h2 + 4);
        uint32_t fcreator = codec_be32(h2 + 8);
        uint16_t fflags = codec_be16(h2 + 12);

        // stuffit.md § 5.4 — the skip past header 2's prefix: 22 bytes in a
        // version 1 header, the only version accepted above
        uint32_t skip_extra = 22;
        bool rsrc_present = (flags2 & 0x01) != 0;
        // Offsets into the source: everything past header 2 is located by
        // lengths the archive supplies (see sit_forks_fit).
        uint64_t after_off = archive_off + h2_off + 14 + skip_extra;
        uint64_t payload_off = after_off;

        // stuffit.md § 5.4 — resource fork fields (conditional)
        uint32_t r_raw_len = 0, r_packed_len = 0;
        uint16_t r_crc = 0;
        uint8_t r_algo = 0;
        if (rsrc_present) {
            const uint8_t *ri = after_off + 14 <= blob_len ? peel_reader_at(rd, after_off, 14) : NULL;
            if (!ri) {
                *err = make_err("SIT5: resource info past archive end");
                return false;
            }
            r_raw_len = codec_be32(ri + 0);
            r_packed_len = codec_be32(ri + 4);
            r_crc = codec_be16(ri + 8);
            r_algo = ri[12];
            payload_off = after_off + 14 + ri[13]; // + the password blob
        }

        // Build the parent path from the directory map
        char ppath[512] = "";
        if (parent_off != 0) {
            for (int i = 0; i < dmap->count; ++i) {
                if (dmap->items[i].offset == parent_off) {
                    memcpy(ppath, dmap->items[i].path, sizeof(ppath)); // same size, NUL-terminated
                    break;
                }
            }
        }

        // stuffit.md § 5.3 — folder entries (flags bit 6)
        if (flags & 0x40) {
            // Record folder in directory map
            char folder_full[512];
            build_path(folder_full, sizeof(folder_full), ppath, namebuf);
            if (!dir_map_push(dmap, cursor, folder_full, err))
                return false;
            // The folder itself is an entry of the listing.
            sit_entry_t *dent = entry_list_push(entries, err);
            if (!dent)
                return false;
            memset(dent, 0, sizeof(*dent));
            snprintf(dent->name, sizeof(dent->name), "%s", folder_full);
            dent->is_dir = true;

            // stuffit.md § 5.7 — add child count, advance into children
            remaining += child_count;
            cursor = (uint32_t)(payload_off - archive_off);
            continue;
        }

        // ---- Regular file entry ----
        // stuffit.md § 5.3 — data method at byte 46, password at byte 47

        // stuffit.md § 13.2 "Decompression Errors" — reject encrypted entries
        if ((flags & 0x20) && d_raw_len && d_passlen) {
            *err = make_err("SIT5: encrypted entries are not supported");
            return false;
        }

        char full_name[512];
        build_path(full_name, sizeof(full_name), ppath, namebuf);

        // stuffit.md § 5.5 "Fork Data Layout" — resource fork first, then data
        uint64_t d_off;
        if (!sit_forks_fit(payload_off, rsrc_present ? r_packed_len : 0, d_packed_len, blob_len, &d_off)) {
            *err = make_err("SIT5: fork data extends past archive end");
            return false;
        }

        // Add entry to the list
        sit_entry_t *ent = entry_list_push(entries, err);
        if (!ent)
            return false;

        snprintf(ent->name, sizeof(ent->name), "%s", full_name);
        ent->mac_type = ftype;
        ent->mac_creator = fcreator;
        ent->finder_flags = fflags;
        ent->is_dir = false;

        ent->data_fork = (sit_fork_info_t){.raw_len = d_raw_len,
                                           .packed_len = d_packed_len,
                                           .crc = d_crc,
                                           .method = (uint8_t)(d_algo & 0x0F),
                                           .off = d_off};
        ent->has_rsrc = rsrc_present && r_raw_len > 0;
        if (ent->has_rsrc) {
            ent->rsrc_fork = (sit_fork_info_t){.raw_len = r_raw_len,
                                               .packed_len = r_packed_len,
                                               .crc = r_crc,
                                               .method = (uint8_t)(r_algo & 0x0F),
                                               .off = payload_off};
        } else {
            memset(&ent->rsrc_fork, 0, sizeof(ent->rsrc_fork));
        }

        // Advance cursor past the fork data
        cursor = (uint32_t)(d_off - archive_off + d_packed_len);
        remaining--;
    }

    return true;
}

// Parse a SIT5 archive: parse_sit5_walk with a directory map it owns.
static bool parse_sit5(peel_reader_t *rd, uint64_t archive_off, sit_entry_list_t *entries, peel_err_t **err) {
    sit5_dir_map_t dmap = {0};
    bool ok = parse_sit5_walk(rd, archive_off, entries, &dmap, err);
    free(dmap.items);
    return ok;
}

// ============================================================================
// Operations (Public API) — Detection
// ============================================================================

// stuffit.md § 2.3 "Detection Strategy" — check for classic or SIT5 magic.
bool sit_detect(const uint8_t *src, size_t len) {
    if (find_classic_magic(src, len) >= 0)
        return true;
    if (find_sit5_magic(src, len) >= 0)
        return true;
    return false;
}

// A StuffIt archive that starts at byte 0, not one embedded further in.
bool sit_detect_at_start(const uint8_t *src, size_t len) {
    return find_classic_magic(src, len < SIT_CLASSIC_HDR_SIZE ? len : SIT_CLASSIC_HDR_SIZE) == 0 ||
           find_sit5_magic(src, len < 80 ? len : 80) == 0;
}

// ============================================================================
// Structure-first access (peeler.h: peel_open)
// ============================================================================
//
// The archive is found in the probe's head (an embedded archive further in
// than the detection budget is not found: partial access cannot scan a
// whole file for it), then walked header by header.  Method-0 forks are
// views of the source; everything else decodes through, a buffer at a time.

typedef struct {
    sit_entry_list_t entries; // one per peel entry, same order
} sit_priv_t;

static bool sit_detect_probe(const peel_probe_t *p) {
    return sit_detect(p->head, p->head_len);
}

// The tier and the packed range a fork reports.
static void sit_fill_fork(const sit_fork_info_t *fi, uint64_t *len, uint64_t *packed, uint64_t *off, uint8_t *method,
                          peel_tier_t *tier) {
    *len = fi->raw_len;
    *packed = fi->packed_len;
    *off = fi->off;
    *method = fi->method;
    // Method 0 is a copy: a view, as long as the packed range holds it.
    // Everything else decodes through: the sink keeps what has been decoded.
    *tier = (fi->method == 0 && fi->packed_len >= fi->raw_len) ? PEEL_TIER_RANDOM : PEEL_TIER_EARNED;
}

static int sit_open(peel_archive_t *a, const peel_probe_t *p, peel_err_t **err) {
    // stuffit.md § 2.3 "Detection Strategy" — prefer the earliest match.
    int64_t classic_off = find_classic_magic(p->head, p->head_len);
    int64_t sit5_off = find_sit5_magic(p->head, p->head_len);

    sit_priv_t *priv = calloc(1, sizeof(*priv));
    if (!priv) {
        *err = make_err("SIT: out of memory");
        return -ENOMEM;
    }
    entry_list_init(&priv->entries);
    a->priv = priv;

    peel_reader_t rd;
    if (peel_reader_init(&rd, a->src) != 0) {
        *err = make_err("SIT: out of memory");
        return -ENOMEM;
    }
    bool ok;
    if (classic_off >= 0 && (sit5_off < 0 || classic_off <= sit5_off)) {
        ok = parse_classic(&rd, (uint64_t)classic_off, &priv->entries, err);
    } else if (sit5_off >= 0) {
        ok = parse_sit5(&rd, (uint64_t)sit5_off, &priv->entries, err);
    } else {
        *err = make_err("SIT: no valid StuffIt signature found");
        ok = false;
    }
    peel_reader_free(&rd);
    if (!ok)
        return -EINVAL;

    for (int i = 0; i < priv->entries.count; i++) {
        const sit_entry_t *se = &priv->entries.items[i];
        peel_entry_t *e = peel_archive_add(a);
        if (!e) {
            *err = make_err("SIT: out of memory");
            return -ENOMEM;
        }
        snprintf(e->path, sizeof(e->path), "%s", se->name);
        e->is_dir = se->is_dir;
        if (se->is_dir)
            continue;
        e->mac_type = se->mac_type;
        e->mac_creator = se->mac_creator;
        e->finder_flags = se->finder_flags;
        sit_fill_fork(&se->data_fork, &e->data_len, &e->data_packed, &e->data_off, &e->data_method, &e->data_tier);
        if (se->has_rsrc)
            sit_fill_fork(&se->rsrc_fork, &e->rsrc_len, &e->rsrc_packed, &e->rsrc_off, &e->rsrc_method, &e->rsrc_tier);
    }
    return 0;
}

// Decode a fork whole: the same decoder, drained.
static peel_buf_t sit_decode_fork(peel_archive_t *a, int i, int fork, peel_err_t **err) {
    sit_priv_t *priv = a->priv;
    const sit_entry_t *se = &priv->entries.items[i];
    const sit_fork_info_t *fi = fork == PEEL_FORK_RSRC ? &se->rsrc_fork : &se->data_fork;
    codec_dec_t *d = sit_fork_decoder(fi, a->src, err);
    return d ? peel_decoder_drain(d, fi->raw_len, "SIT", NULL, NULL, err) : (peel_buf_t){0};
}

static codec_dec_t *sit_decoder(peel_archive_t *a, int i, int fork, peel_err_t **err) {
    sit_priv_t *priv = a->priv;
    const sit_entry_t *se = &priv->entries.items[i];
    return sit_fork_decoder(fork == PEEL_FORK_RSRC ? &se->rsrc_fork : &se->data_fork, a->src, err);
}

static void sit_close(peel_archive_t *a) {
    sit_priv_t *priv = a->priv;
    if (!priv)
        return;
    entry_list_free(&priv->entries);
    free(priv);
}

const peel_fmt_t peel_fmt_sit = {
    .desc = {"sit", false, sit_detect_probe},
    .open = sit_open,
    .decode = sit_decode_fork,
    .decoder = sit_decoder,
    .close = sit_close,
};
