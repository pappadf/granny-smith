// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// afp_meta.c
// AppleDouble sidecar metadata for the AFP server (see afp_meta.h).

#include "afp_meta.h"
#include "afp_limits.h"
#include "common.h"

#include "afp_catalog.h"
#include "appledouble.h"
#include "log.h"
#include "storage_util.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Ceiling on a sidecar we are willing to read whole.  The fork itself is
// streamed by afp_fork.c; this bound only guards the metadata reader.
#define AFP_META_SIDECAR_MAX (64u * 1024u * 1024u)

// --- time conversions ------------------------------------------------------

// Host (Unix) seconds -> AFP time: signed seconds from 2000-01-01 GMT,
// clamped into the 32-bit wire field.  The bottom value is the "never"
// sentinel, so a real date stops one above it.
uint32_t afp_meta_time_from_unix(int64_t unix_secs) {
    int64_t v = unix_secs - AFP_EPOCH_UNIX_OFFSET;
    if (v <= INT32_MIN)
        v = (int64_t)INT32_MIN + 1;
    if (v > INT32_MAX)
        v = INT32_MAX;
    return (uint32_t)(int32_t)v;
}

// AFP time -> host (Unix) seconds.  AFP_DATE_NEVER maps to 0 so a caller can
// pass it straight to utimes() without inventing a date in 1931.
int64_t afp_meta_time_to_unix(uint32_t afp_secs) {
    if (afp_secs == AFP_DATE_NEVER)
        return 0;
    return (int64_t)(int32_t)afp_secs + AFP_EPOCH_UNIX_OFFSET;
}

// AFP time -> AppleDouble DATES entry.  Both count signed seconds from 2000,
// and AFP's "never" ($80000000) is AppleDouble's "unknown" (INT32_MIN): the
// same bits.
static int32_t ad_date_from_afp(uint32_t afp_secs) {
    return (int32_t)afp_secs;
}

// AppleDouble DATES entry -> AFP time.
static uint32_t afp_date_from_ad(int32_t ad_secs) {
    return (uint32_t)ad_secs;
}

// --- sidecar path ----------------------------------------------------------

bool afp_meta_sidecar_path(const char *host_path, char *out, size_t cap) {
    if (!host_path || !out || cap == 0)
        return false;
    const char *slash = strrchr(host_path, '/');
    const char *base = slash ? slash + 1 : host_path;
    if (!*base)
        return false;
    int n = slash ? snprintf(out, cap, "%.*s._%s", (int)(slash - host_path + 1), host_path, base)
                  : snprintf(out, cap, "._%s", base);
    return n > 0 && (size_t)n < cap;
}

bool afp_meta_control_path(const char *root, const char *leaf, char *out, size_t cap) {
    char dir[PATH_MAX];
    if (!afp_host_join(root, AFP_CONTROL_DIR, dir, sizeof(dir)))
        return false;
    mkdir_p(dir); // idempotent; a failure only costs persistence
    return (size_t)snprintf(out, cap, "%s/%s", dir, leaf) < cap;
}

bool afp_meta_is_hidden(const char *name) {
    if (!name)
        return false;
    size_t n = strlen(name);
    if (n >= 2 && name[0] == '.' && name[1] == '_')
        return true;
    if (strcmp(name, AFP_CONTROL_DIR) == 0)
        return true;
    return false;
}

// --- whole-file read -------------------------------------------------------

static uint32_t read_entry_table(const char *sidecar, uint8_t *hdr, size_t hdr_cap, size_t *out_got);
static uint32_t read_entry_table_from(FILE *f, uint8_t *hdr, size_t hdr_cap, size_t *out_got);
static bool find_entry_extent(const uint8_t *hdr, uint32_t n_entries, uint32_t id, uint32_t *out_off,
                              uint32_t *out_len);

// Load a file's metadata without ever reading its resource fork.  The four
// metadata entries are small and written ahead of the fork, so each is read
// by seeking to its own extent — an enumeration of a directory full of
// multi-megabyte forks costs a few hundred bytes per file, not megabytes.
// The sidecar is opened once, and the fork's length comes from the same
// entry table.
bool afp_meta_load(const char *host_path, afp_meta_t *out) {
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    char sc[PATH_MAX];
    if (!host_path || !afp_meta_sidecar_path(host_path, sc, sizeof(sc)))
        return false;
    FILE *f = fopen(sc, "rb");
    if (!f)
        return false;
    uint8_t hdr[26 + AD_MAX_ENTRIES * 12];
    uint32_t n = read_entry_table_from(f, hdr, sizeof(hdr), NULL);
    if (!n) {
        fclose(f);
        return false;
    }

    uint32_t off = 0, len = 0;
    if (find_entry_extent(hdr, n, AD_ENTRY_RSRC, NULL, &len))
        out->rsrc_len = len;
    uint8_t buf[AFP_META_COMMENT_MAX + 1];

    if (find_entry_extent(hdr, n, AD_ENTRY_DATES, &off, &len) && len >= 16 && fseeko(f, (off_t)off, SEEK_SET) == 0 &&
        fread(buf, 1, 16, f) == 16) {
        out->create_date = afp_date_from_ad((int32_t)RD_BE32(buf + 0));
        out->modify_date = afp_date_from_ad((int32_t)RD_BE32(buf + 4));
        out->backup_date = afp_date_from_ad((int32_t)RD_BE32(buf + 8));
        out->access_date = afp_date_from_ad((int32_t)RD_BE32(buf + 12));
        out->has_dates = true;
    }
    if (find_entry_extent(hdr, n, AD_ENTRY_FINDER, &off, &len) && len >= AFP_META_FINDER_SIZE &&
        fseeko(f, (off_t)off, SEEK_SET) == 0 &&
        fread(out->finder, 1, AFP_META_FINDER_SIZE, f) == AFP_META_FINDER_SIZE) {
        out->has_finder = true;
    }
    if (find_entry_extent(hdr, n, AD_ENTRY_MACINFO, &off, &len) && len >= 4 && fseeko(f, (off_t)off, SEEK_SET) == 0 &&
        fread(buf, 1, 4, f) == 4) {
        // Entry 10's leading two bytes carry our AFP attribute word; the
        // trailing byte keeps the classic "protected" flag for foreign readers.
        out->attrs = RD_BE16(buf);
        out->has_attrs = true;
    }
    if (find_entry_extent(hdr, n, AD_ENTRY_COMMENT, &off, &len) && fseeko(f, (off_t)off, SEEK_SET) == 0) {
        size_t want = len > AFP_META_COMMENT_MAX ? AFP_META_COMMENT_MAX : len;
        size_t got = want ? fread(out->comment, 1, want, f) : 0;
        out->comment[got] = '\0';
        out->comment_len = (uint8_t)got;
        out->has_comment = true;
    }
    fclose(f);
    return true;
}

// Read a sidecar's fixed header plus its entry table, without touching the
// payloads.  ad_detect() cannot be used here: it validates that every entry
// lies inside the buffer, which is false by construction for a header-only
// read of a sidecar carrying a multi-megabyte fork.  Returns the entry count,
// or 0 when the file is not a usable AppleDouble header.
static uint32_t read_entry_table(const char *sidecar, uint8_t *hdr, size_t hdr_cap, size_t *out_got) {
    FILE *f = fopen(sidecar, "rb");
    if (!f)
        return 0;
    uint32_t n = read_entry_table_from(f, hdr, hdr_cap, out_got);
    fclose(f);
    return n;
}

// The same, from an open sidecar positioned at its start.
static uint32_t read_entry_table_from(FILE *f, uint8_t *hdr, size_t hdr_cap, size_t *out_got) {
    size_t got = fread(hdr, 1, hdr_cap, f);
    if (out_got)
        *out_got = got;
    if (got < 26)
        return 0;
    if (RD_BE32(hdr) != APPLEDOUBLE_MAGIC && RD_BE32(hdr) != APPLESINGLE_MAGIC)
        return 0;
    if (RD_BE32(hdr + 4) != APPLE_FORK_VERSION)
        return 0;
    uint32_t n = (uint32_t)RD_BE16(hdr + 24);
    if (n > AD_MAX_ENTRIES)
        return 0;
    if (26 + (size_t)n * 12 > got)
        return 0;
    return n;
}

// Offset and length of one entry, or false when it is absent.
static bool find_entry_extent(const uint8_t *hdr, uint32_t n_entries, uint32_t id, uint32_t *out_off,
                              uint32_t *out_len) {
    for (uint32_t i = 0; i < n_entries; i++) {
        const uint8_t *d = hdr + 26 + (size_t)i * 12;
        if (RD_BE32(d) != id)
            continue;
        if (out_off)
            *out_off = RD_BE32(d + 4);
        if (out_len)
            *out_len = RD_BE32(d + 8);
        return true;
    }
    return false;
}

uint32_t afp_meta_rsrc_len(const char *host_path) {
    char sc[PATH_MAX];
    if (!host_path || !afp_meta_sidecar_path(host_path, sc, sizeof(sc)))
        return 0;
    uint8_t hdr[26 + AD_MAX_ENTRIES * 12];
    uint32_t n = read_entry_table(sc, hdr, sizeof(hdr), NULL);
    uint32_t len = 0;
    if (n && find_entry_extent(hdr, n, AD_ENTRY_RSRC, NULL, &len))
        return len;
    return 0;
}

// --- store -----------------------------------------------------------------

// True when `meta` holds nothing worth persisting.
static bool meta_is_empty(const afp_meta_t *m) {
    if (!m)
        return true;
    if (m->has_dates || m->has_comment)
        return false;
    if (m->has_attrs && (m->attrs & AFP_ATTR_PERSISTED))
        return false;
    if (m->has_finder) {
        for (int i = 0; i < AFP_META_FINDER_SIZE; i++)
            if (m->finder[i])
                return false;
    }
    return true;
}

// Assemble the metadata entry table (everything except the resource fork)
// shared by the buffered and streaming store paths.  Returns the entry count.
static size_t build_meta_entries(const afp_meta_t *meta, ad_entry_t *entries, size_t cap, uint8_t dates[16],
                                 uint8_t macinfo[4]) {
    size_t n = 0;
    if (!meta)
        return 0;
    // Metadata first, forks last, per the AppleSingle/AppleDouble note.
    if (meta->has_comment && meta->comment_len && n < cap) {
        entries[n].id = AD_ENTRY_COMMENT;
        entries[n].bytes = (const uint8_t *)meta->comment;
        entries[n].len = meta->comment_len;
        n++;
    }
    if (meta->has_dates && n < cap) {
        WR_BE32(dates + 0, (uint32_t)ad_date_from_afp(meta->create_date));
        WR_BE32(dates + 4, (uint32_t)ad_date_from_afp(meta->modify_date));
        WR_BE32(dates + 8, (uint32_t)ad_date_from_afp(meta->backup_date));
        WR_BE32(dates + 12, (uint32_t)ad_date_from_afp(meta->access_date));
        entries[n].id = AD_ENTRY_DATES;
        entries[n].bytes = dates;
        entries[n].len = 16;
        n++;
    }
    if (meta->has_finder && n < cap) {
        entries[n].id = AD_ENTRY_FINDER;
        entries[n].bytes = meta->finder;
        entries[n].len = AFP_META_FINDER_SIZE;
        n++;
    }
    if (meta->has_attrs && (meta->attrs & AFP_ATTR_PERSISTED) && n < cap) {
        macinfo[0] = (uint8_t)(meta->attrs >> 8);
        macinfo[1] = (uint8_t)meta->attrs;
        macinfo[2] = 0;
        // Low byte bit 1 is the classic "protected" flag foreign readers use.
        macinfo[3] = (meta->attrs & AFP_ATTR_WRITEINHIBIT) ? 0x02 : 0x00;
        entries[n].id = AD_ENTRY_MACINFO;
        entries[n].bytes = macinfo;
        entries[n].len = 4;
        n++;
    }
    return n;
}

// Write a sidecar whole or not at all: the AppleDouble header through the
// one writer, the metadata entries, then the resource fork
// from memory (`rsrc`) or streamed from `rsrc_src` in fixed-size chunks, so
// its size never bounds memory.  Both public writers are this one; the
// in-memory one used to truncate the sidecar in place, so a crash mid-write
// lost every piece of metadata it held.
static int meta_write(const char *host_path, const afp_meta_t *meta, const uint8_t *rsrc, FILE *rsrc_src,
                      size_t rsrc_len) {
    char sc[PATH_MAX];
    if (!host_path || !afp_meta_sidecar_path(host_path, sc, sizeof(sc)))
        return -EINVAL;
    if (!rsrc && !rsrc_src)
        rsrc_len = 0;
    if (rsrc_len == 0 && meta_is_empty(meta)) {
        remove(sc); // keep metadata-free files a clean stream
        return 0;
    }

    ad_entry_t entries[5];
    uint8_t dates[16];
    uint8_t macinfo[4];
    size_t n_meta = build_meta_entries(meta, entries, 4, dates, macinfo);
    size_t n = n_meta;
    if (rsrc_len) {
        entries[n].id = AD_ENTRY_RSRC;
        entries[n].bytes = NULL; // written below
        entries[n].len = rsrc_len;
        n++;
    }
    uint8_t hdr[26 + 5 * 12];
    long hl = ad_build_header(false, entries, n, hdr, sizeof(hdr));
    if (hl < 0)
        return (int)hl;

    // ".gstmp", not ".tmp": "._x.tmp" is the sidecar of a file named "x.tmp".
    file_replace_t out;
    FILE *f = file_replace_open(&out, sc, ".gstmp");
    if (!f)
        return errno ? -errno : -EIO;
    bool ok = fwrite(hdr, 1, (size_t)hl, f) == (size_t)hl;
    for (size_t i = 0; ok && i < n_meta; i++)
        ok = entries[i].len == 0 || fwrite(entries[i].bytes, 1, entries[i].len, f) == entries[i].len;
    if (ok && rsrc) {
        ok = fwrite(rsrc, 1, rsrc_len, f) == rsrc_len;
    } else if (ok && rsrc_len) {
        bool write_failed = false;
        // A source that runs short of the declared length fails the write too
        ok = afp_stream_copy(rsrc_src, f, rsrc_len, &write_failed) == rsrc_len && !write_failed;
    }
    return file_replace_commit(&out, ok);
}

int afp_meta_store(const char *host_path, const afp_meta_t *meta, const uint8_t *rsrc, size_t rsrc_len) {
    return meta_write(host_path, meta, rsrc, NULL, rsrc_len);
}

int afp_meta_store_stream(const char *host_path, const afp_meta_t *meta, FILE *rsrc_src, size_t rsrc_len) {
    return meta_write(host_path, meta, NULL, rsrc_src, rsrc_len);
}

size_t afp_meta_copy_rsrc(const char *host_path, FILE *dst) {
    char sc[PATH_MAX];
    if (!host_path || !dst || !afp_meta_sidecar_path(host_path, sc, sizeof(sc)))
        return 0;
    uint8_t hdr[26 + AD_MAX_ENTRIES * 12];
    uint32_t n = read_entry_table(sc, hdr, sizeof(hdr), NULL);
    uint32_t off = 0, len = 0;
    if (!n || !find_entry_extent(hdr, n, AD_ENTRY_RSRC, &off, &len) || len == 0)
        return 0;
    FILE *f = fopen(sc, "rb");
    if (!f)
        return 0;
    size_t copied = fseeko(f, (off_t)off, SEEK_SET) == 0 ? afp_stream_copy(f, dst, len, NULL) : 0;
    fclose(f);
    return copied;
}

// --- host file copies ---------------------------------------------------------

size_t afp_stream_copy(FILE *in, FILE *out, size_t n, bool *write_failed) {
    if (write_failed)
        *write_failed = false;
    uint8_t chunk[64 * 1024];
    size_t copied = 0;
    while (n == SIZE_MAX || copied < n) {
        size_t left = n - copied;
        size_t want = left < sizeof(chunk) ? left : sizeof(chunk);
        size_t got = fread(chunk, 1, want, in);
        if (!got)
            break;
        if (fwrite(chunk, 1, got, out) != got) {
            if (write_failed)
                *write_failed = true;
            break;
        }
        copied += got;
    }
    return copied;
}

afp_copy_status_t afp_file_copy(const char *src, const char *dst, bool sync) {
    FILE *in = fopen(src, "rb");
    if (!in)
        return AFP_COPY_NO_SOURCE;
    FILE *out = fopen(dst, "wb");
    if (!out) {
        int e = errno;
        fclose(in);
        errno = e;
        return AFP_COPY_NO_DEST;
    }
    bool write_failed = false;
    afp_stream_copy(in, out, SIZE_MAX, &write_failed);
    afp_copy_status_t st = AFP_COPY_OK;
    if (ferror(in))
        st = AFP_COPY_READ_FAILED;
    else if (write_failed)
        st = AFP_COPY_WRITE_FAILED;
    int e = errno;
    fclose(in);
    // A file that cannot be synced (fsync's EINVAL or ENOTSUP: a filesystem
    // with no sync, as some FUSE and special mounts are) is not a failed copy.
    if (st == AFP_COPY_OK &&
        (fflush(out) != 0 || (sync && fsync(fileno(out)) != 0 && errno != EINVAL && errno != ENOTSUP))) {
        st = AFP_COPY_WRITE_FAILED;
        e = errno;
    }
    if (fclose(out) != 0 && st == AFP_COPY_OK) {
        st = AFP_COPY_WRITE_FAILED;
        e = errno;
    }
    errno = e;
    return st;
}

// Patch the metadata entries of an existing sidecar where they stand, when
// the new metadata has exactly the entries the sidecar holds, each at its
// present length (dates 16 bytes, Finder Info 32, attributes 4) and an
// unchanged comment, if any.  The resource fork is never touched, so a torn write can
// damage at most the entry being written -- not lose the sidecar, which is
// what the whole-file rewrite guards against.  False when it does not apply
// or fails part-way; the caller then rewrites the sidecar whole.
static bool meta_patch_in_place(const char *host_path, const afp_meta_t *meta) {
    char sc[PATH_MAX];
    if (meta_is_empty(meta) || !afp_meta_sidecar_path(host_path, sc, sizeof(sc)))
        return false;
    ad_entry_t entries[4];
    uint8_t dates[16];
    uint8_t macinfo[4];
    size_t n_meta = build_meta_entries(meta, entries, 4, dates, macinfo);
    FILE *f = fopen(sc, "r+b");
    if (!f)
        return false;
    uint8_t hdr[26 + AD_MAX_ENTRIES * 12];
    uint32_t n = read_entry_table_from(f, hdr, sizeof(hdr), NULL);
    uint32_t rsrc_len = 0;
    bool has_rsrc = n && find_entry_extent(hdr, n, AD_ENTRY_RSRC, NULL, &rsrc_len);
    // The same entries, no more: one the new metadata lacks would be dropped
    // by a rewrite, so it is not ours to keep by patching around it.
    bool ok = n && n == n_meta + (has_rsrc ? 1u : 0u);
    uint32_t offs[4] = {0};
    for (size_t i = 0; ok && i < n_meta; i++) {
        uint32_t len = 0;
        ok = find_entry_extent(hdr, n, entries[i].id, &offs[i], &len) && len == entries[i].len;
        // A comment is not a fixed-size field: one that changes is rewritten
        // whole; an unchanged one is left where it is.
        if (ok && entries[i].id == AD_ENTRY_COMMENT) {
            char old[AFP_META_COMMENT_MAX];
            ok = len <= sizeof(old) && fseeko(f, (off_t)offs[i], SEEK_SET) == 0 && fread(old, 1, len, f) == len &&
                 memcmp(old, entries[i].bytes, len) == 0;
            entries[i].len = 0; // nothing to write
        }
    }
    for (size_t i = 0; ok && i < n_meta; i++)
        ok = entries[i].len == 0 || (fseeko(f, (off_t)offs[i], SEEK_SET) == 0 &&
                                     fwrite(entries[i].bytes, 1, entries[i].len, f) == entries[i].len);
    if (fflush(f) != 0)
        ok = false;
    fclose(f);
    return ok;
}

int afp_meta_update(const char *host_path, const afp_meta_t *meta) {
    if (meta_patch_in_place(host_path, meta))
        return 0;
    uint32_t rsrc_len = afp_meta_rsrc_len(host_path);
    if (rsrc_len == 0)
        return afp_meta_store(host_path, meta, NULL, 0);
    // Park the existing fork in a temp file and stream it back, so a metadata
    // edit never has to hold a multi-megabyte fork in memory.
    FILE *tmp = tmpfile();
    if (!tmp)
        return -EIO;
    size_t copied = afp_meta_copy_rsrc(host_path, tmp);
    rewind(tmp);
    int rc = afp_meta_store_stream(host_path, meta, tmp, copied);
    fclose(tmp);
    return rc;
}
