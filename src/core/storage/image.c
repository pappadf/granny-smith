// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image.c
// Disk image handling: open, read/write, and format detection for floppy and hard disk images.
//
// Each image is backed by a delta-file storage engine.  The original image file
// is opened read-only as the "base"; all modifications go to a .delta file.
// A .journal file records its commits (storage.h).

#include "image.h"
#include "common.h"
#include "out.h"

#include "checkpoint.h"
#include "format_registry.h"
#include "gcr.h"
#include "gs_assert.h"
#include "host_file.h"
#include "image_dc42.h"
#include "image_internal.h"
#include "image_moof.h"
#include "image_ndif.h"
#include "image_udif.h"
#include "image_wrap.h"
#include "log.h"
#include "platform.h"
#include "source.h"
#include "status.h"
#include "udif_writer.h"
#include "value_format.h"
#include "vbuf.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(_WIN32)
#include <direct.h>
#endif

LOG_CLASS(image, .role = "image");

// ============================================================================
// Image lifecycle
// ============================================================================

void image_add_notice(image_t *image, const char *text) {
    char *all = image->notice ? str_printf("%s %s", image->notice, text) : gs_strdup(text);
    if (!all)
        return;
    free(image->notice);
    image->notice = all;
}

const char *image_get_notice(const image_t *image) {
    return image && image->notice ? image->notice : "";
}

uint64_t disk_size(image_t *disk) {
    if (!disk)
        return 0;
    return disk->raw_size;
}

uint32_t disk_block_size(image_t *disk) {
    return disk ? disk->block_size : 0;
}

// ============================================================================
// Open writable images
// ============================================================================

// Every image opened writable and not yet closed, keyed on the canonical
// path its caller named and on its source's key.  image_vfs asks at the
// point of use rather than being told on attach and detach, so there is no
// notification for an attach or detach site to forget.
static image_t *s_open_writable;

// Resolve `path` through realpath() so every spelling of the same file — the
// relative one a script passes to files.identify, the absolute one the VFS
// resolves, a symlink — reduces to one string.  Falls back to the input
// when realpath cannot resolve it (a path through an image, or a file just
// deleted).
static void image_canonicalise(const char *path, char *out, size_t cap) {
    // Let realpath() allocate, so a host path limit above the build-time
    // PATH_MAX does not get silently truncated.
    char *resolved = realpath(path, NULL);
    snprintf(out, cap, "%s", resolved ? resolved : path);
    free(resolved);
}

// Record a writable image under the path its caller named and the key of
// the source it opened.  An image that cannot be recorded still works; the
// VFS just cannot see that it is open.
static void writable_register(image_t *image, const char *base_path) {
    char canon[PATH_MAX];
    image_canonicalise(base_path, canon, sizeof(canon));
    image->source_canon = gs_strdup(canon);
    if (!image->source_canon)
        return;
    image->next_writable = s_open_writable;
    s_open_writable = image;
}

static void writable_unregister(image_t *image) {
    for (image_t **pp = &s_open_writable; *pp; pp = &(*pp)->next_writable) {
        if (*pp == image) {
            *pp = image->next_writable;
            break;
        }
    }
    free(image->source_canon);
}

bool image_path_is_open_writable(const char *path) {
    if (!path)
        return false;
    char canon[PATH_MAX];
    image_canonicalise(path, canon, sizeof(canon));
    for (const image_t *im = s_open_writable; im; im = im->next_writable)
        if (strcmp(im->source_canon, canon) == 0 || strcmp(im->source_canon, path) == 0)
            return true;
    return false;
}

// Whether `p` is `dir` or lies under it.
static bool path_within(const char *p, const char *dir) {
    if (!p || !dir)
        return false;
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/')
        n--;
    return strncmp(p, dir, n) == 0 && (p[n] == '\0' || p[n] == '/' || (n == 1 && dir[0] == '/'));
}

bool image_path_holds_open_files(const char *path) {
    if (!path || !*path)
        return false;
    char canon[PATH_MAX];
    image_canonicalise(path, canon, sizeof(canon));
    // The delta and journal only: losing them loses the guest's writes.  The
    // base is held open (a host file descriptor), so the image keeps reading
    // it wherever it is moved, or after it is removed, natively -- and OPFS
    // refuses to move or remove an open file itself.  Removing an attached
    // base is how a test shows a consolidated checkpoint restores without it.
    for (const image_t *im = s_open_writable; im; im = im->next_writable) {
        const char *files[] = {im->delta_path, im->journal_path};
        for (size_t i = 0; i < GS_ARRAY_LEN(files); i++)
            if (path_within(files[i], canon) || path_within(files[i], path))
                return true;
    }
    return false;
}

bool image_key_is_open_writable(const char *key) {
    if (!key || !*key)
        return false;
    for (const image_t *im = s_open_writable; im; im = im->next_writable)
        if (im->source_key && source_key_within(key, im->source_key))
            return true;
    return false;
}

// ============================================================================
// The live view: an attached disk read while the guest uses it
// ============================================================================

// The disk's data bytes as the guest has them now, through a read view of
// its storage (storage_read_view_begin): 512 data bytes per block, a tagged
// image's tags left out, no wrapper prefix -- the file's own disk, as a
// mount of the file shows it.  Reads are serialised (the view's delta handle
// is one FILE).
typedef struct {
    storage_export_view_t *view;
    uint32_t block_size; // stored bytes per block
    uint32_t tag_bytes; // leading tag bytes of each block, skipped
    uint64_t blocks;
    char *key;
    pthread_mutex_t mu;
} live_src_t;

// Blocks a live read moves at a time.
#define LIVE_READ_BLOCKS 64u

static int64_t live_read(source_t *s, uint64_t off, void *buf, size_t len) {
    live_src_t *m = s->ctx;
    uint64_t size = m->blocks * STORAGE_BLOCK_SIZE;
    if (off >= size)
        return 0;
    if (len > size - off)
        len = (size_t)(size - off);
    uint8_t *tmp = malloc((size_t)LIVE_READ_BLOCKS * m->block_size);
    if (!tmp)
        return -ENOMEM;
    pthread_mutex_lock(&m->mu);
    size_t done = 0;
    int64_t rc = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint64_t first = pos / STORAGE_BLOCK_SIZE;
        uint32_t within = (uint32_t)(pos % STORAGE_BLOCK_SIZE);
        // Blocks the rest of the request touches, capped at the buffer.
        uint64_t want = (within + (len - done) + STORAGE_BLOCK_SIZE - 1) / STORAGE_BLOCK_SIZE;
        size_t count = want < LIVE_READ_BLOCKS ? (size_t)want : LIVE_READ_BLOCKS;
        if (storage_view_read_blocks(m->view, first, tmp, count) != STATUS_OK) {
            rc = -EIO;
            break;
        }
        for (size_t i = 0; i < count && done < len; i++) {
            const uint8_t *data = tmp + i * m->block_size + m->tag_bytes; // the block's data half
            size_t n = STORAGE_BLOCK_SIZE - within;
            if (n > len - done)
                n = len - done;
            memcpy((uint8_t *)buf + done, data + within, n);
            done += n;
            within = 0;
        }
    }
    pthread_mutex_unlock(&m->mu);
    free(tmp);
    return done ? (int64_t)done : rc;
}

static uint64_t live_size(source_t *s) {
    live_src_t *m = s->ctx;
    return m->blocks * STORAGE_BLOCK_SIZE;
}

static const char *live_key(source_t *s) {
    return ((live_src_t *)s->ctx)->key;
}

static source_tier_t live_tier(source_t *s) {
    (void)s;
    return GS_TIER_RANDOM;
}

static void live_close(source_t *s) {
    live_src_t *m = s->ctx;
    if (m) {
        storage_export_view_end(m->view); // a read view: no lock to lift
        pthread_mutex_destroy(&m->mu);
        free(m->key);
        free(m);
    }
}

static const source_ops_t live_ops = {live_read, live_size, live_key, live_tier, live_close, NULL};

// Never reused, so every view has its own key and no cache keyed on one
// serves another's bytes.
static uint64_t s_live_serial;

// A new live view of `image`.  NULL when the snapshot cannot be taken.
static source_t *live_view_new(image_t *image) {
    live_src_t *m = calloc(1, sizeof *m);
    if (!m)
        return NULL;
    m->view = storage_read_view_begin(image->storage);
    m->block_size = image->block_size;
    m->tag_bytes = image->tag_bytes;
    m->blocks = storage_view_block_count(m->view);
    // Not "<source key>..." on purpose: what is inside this view is not
    // inside the writable image as far as image_key_is_open_writable knows.
    m->key = str_printf("live:%llu:%s", (unsigned long long)++s_live_serial, image->source_key);
    if (!m->view || !m->key || m->block_size < STORAGE_BLOCK_SIZE + m->tag_bytes) {
        storage_export_view_end(m->view);
        free(m->key);
        free(m);
        return NULL;
    }
    pthread_mutex_init(&m->mu, NULL);
    return source_new(&live_ops, m, NULL); // closes `m` itself when it fails
}

source_t *image_live_source(const char *key, int *err) {
    image_t *im = NULL;
    for (image_t *p = s_open_writable; p && key; p = p->next_writable)
        if (p->source_key && strcmp(p->source_key, key) == 0) {
            im = p;
            break;
        }
    if (!im || !im->storage) {
        if (err)
            *err = -ENOENT;
        return NULL;
    }
    // One view while the disk is unchanged; a new one once the guest wrote.
    uint64_t changes = storage_changes(im->storage);
    if (!im->live_src || im->live_changes != changes) {
        source_t *v = live_view_new(im);
        if (!v) {
            if (err)
                *err = -EIO;
            return NULL;
        }
        source_release(im->live_src);
        im->live_src = v;
        im->live_changes = changes;
    }
    return source_retain(im->live_src);
}

void image_close_clean(image_t *image) {
    if (!image)
        return;
    image->scratch_instance = false; // closed to be reopened: its files stay
    if (image->storage) {
        storage_close_clean(image->storage);
        image->storage = NULL;
    }
    image_close(image);
}

bool image_has_blocks(const image_t *image) {
    return image && storage_has_blocks(image->storage);
}

void image_close(image_t *image) {
    if (!image)
        return;
    if (image->writable)
        writable_unregister(image);
    source_release(image->live_src); // a mount still reading it keeps its own reference
    if (image->storage)
        storage_delete(image->storage);
    free(image->wrap_prefix);
    free(image->notice);
    source_release(image->capture_src);
    image_capture_release(image->capture);
    // Ghost (read-only) instances, and writable ones created in the scratch
    // root (no machine directory named one: nothing records the random id,
    // so no later process could reopen them), go with the image rather
    // than pile up as orphans.  A clean close (image_close_clean, which
    // keeps an instance to reopen) leaves them.
    if (image->ghost_instance || image->scratch_instance) {
        if (image->delta_path)
            unlink(image->delta_path);
        if (image->journal_path)
            unlink(image->journal_path);
    }
    free(image->filename);
    free(image->source_key);
    free(image->format);
    free(image->instance_path);
    free(image->delta_path);
    free(image->journal_path);
    free(image);
}

// Mint a 16-hex-char opaque id (8 random bytes).  Used both for image
// instance ids and as scratch-name salt.  `out` holds 16 chars + NUL; the
// [static 17] lets the compiler reject a smaller buffer at the call site.
static void mint_random_hex_id(char out[static 17]) {
    uint8_t bytes[8];
    random_bytes(bytes, sizeof bytes);
    hex_encode(out, bytes, sizeof bytes, false);
}

// Give `image` ghost sidecars: a delta and a journal under a fresh id in the
// scratch root, removed on close, so they never land beside the media or in
// a user directory.  0, or -ENOMEM (either path may be left NULL).
static int ghost_paths(image_t *image) {
    mkdir_p(image_scratch_dir());
    char id[17];
    mint_random_hex_id(id);
    image->ghost_instance = true;
    image->delta_path = str_printf("%s/%s.delta", image_scratch_dir(), id);
    image->journal_path = str_printf("%s/%s.journal", image_scratch_dir(), id);
    return image->delta_path && image->journal_path ? 0 : -ENOMEM;
}

// The message and code of an export whose writer stopped with `rc` (a
// negative errno; a storage status is one): cancelled, an unreadable disk
// image (`unreadable`: the view's own read failed), or a failed write to
// `dest`.  Which of the last two is the caller's record, not the number:
// both are -EIO.  The words are user-visible.
static int export_fail(int rc, bool unreadable, const char *dest, char *err, size_t err_cap) {
    if (rc == -ECANCELED) {
        if (err)
            snprintf(err, err_cap, "cancelled");
        return -ECANCELED;
    }
    if (err)
        snprintf(err, err_cap,
                 unreadable ? "the disk image could not be read; '%s' not written" : "write to '%s' failed", dest);
    return -EIO;
}

// Keep a DiskCopy 4.2 header's disk name and format byte for a DiskCopy
// export, so an unchanged disk exports back to the same bytes; and say where
// its tag section is and how many bytes per sector it holds (0: none).
// `dc42` is the DiskCopy file itself (dc42_identity).
static uint32_t image_load_diskcopy_identity(image_t *image, source_t *dc42, uint64_t *tags_at) {
    return dc42_identity(dc42, image->dc42_name, &image->dc42_format_byte, tags_at);
}

// A base of 512-byte sectors seen as whole blocks, tag first: each block is
// its sector's `t` tag bytes -- from a tag section (a DiskCopy file's) when
// there is one, else zeros -- then its 512 data bytes.  What gives a
// 400K/800K GCR floppy from a raw, UDIF or DiskCopy file its in-band tags.
typedef struct {
    source_t *data; // the sectors
    source_t *tags; // the tag section's file, or NULL for zero tags
    uint64_t tags_at; // where the section starts in it
    uint32_t t; // tag bytes per sector
    uint64_t sectors;
    char *key;
} tagged_src_t;

static int64_t tagged_read(source_t *s, uint64_t off, void *buf, size_t len) {
    tagged_src_t *m = s->ctx;
    uint32_t unit = STORAGE_BLOCK_SIZE + m->t;
    uint64_t size = m->sectors * unit;
    if (off >= size)
        return 0;
    if (len > size - off)
        len = (size_t)(size - off);
    // The sectors the request touches, their data and their tags read a run
    // at a time (one read of each, not two per sector), then interleaved.
    enum { RUN = 64 };
    uint8_t *data = malloc((size_t)RUN * STORAGE_BLOCK_SIZE);
    uint8_t *tags = malloc((size_t)RUN * (m->t ? m->t : 1));
    if (!data || !tags) {
        free(data);
        free(tags);
        return -ENOMEM;
    }
    size_t done = 0;
    int rc = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint64_t first = pos / unit;
        uint64_t last = (off + len - 1) / unit;
        uint64_t n = last - first + 1;
        if (n > RUN)
            n = RUN;
        memset(tags, 0, (size_t)n * m->t);
        rc = m->tags ? source_read_exact(m->tags, m->tags_at + first * m->t, tags, (size_t)n * m->t) : 0;
        if (!rc)
            rc = source_read_exact(m->data, first * STORAGE_BLOCK_SIZE, data, (size_t)n * STORAGE_BLOCK_SIZE);
        if (rc)
            break;
        for (uint64_t i = 0; i < n && done < len; i++) {
            uint64_t sector = first + i;
            uint32_t within = (uint32_t)((off + done) - sector * unit);
            while (within < unit && done < len) {
                // The tag, then the data.
                size_t k;
                const uint8_t *from;
                if (within < m->t) {
                    from = tags + i * m->t + within;
                    k = m->t - within;
                } else {
                    from = data + i * STORAGE_BLOCK_SIZE + (within - m->t);
                    k = unit - within;
                }
                if (k > len - done)
                    k = len - done;
                memcpy((uint8_t *)buf + done, from, k);
                done += k;
                within += (uint32_t)k;
            }
        }
    }
    free(data);
    free(tags);
    if (rc)
        return done ? (int64_t)done : rc;
    return (int64_t)done;
}

static uint64_t tagged_size(source_t *s) {
    tagged_src_t *m = s->ctx;
    return m->sectors * (STORAGE_BLOCK_SIZE + m->t);
}

static const char *tagged_key(source_t *s) {
    return ((tagged_src_t *)s->ctx)->key;
}

static source_tier_t tagged_tier(source_t *s) {
    return source_tier(((tagged_src_t *)s->ctx)->data); // arithmetic over the sectors
}

static void tagged_close(source_t *s) {
    tagged_src_t *m = s->ctx;
    if (m) {
        source_release(m->tags);
        free(m->key);
        free(m);
    }
}

static const source_ops_t tagged_ops = {tagged_read, tagged_size, tagged_key, tagged_tier, tagged_close, NULL};

// The tagged view over `data` (`sectors` sectors), its tags from `tags` at
// `tags_at` or zeros.  NULL when out of memory.
static source_t *tagged_view(source_t *data, source_t *tags, uint64_t tags_at, uint32_t t, uint64_t sectors) {
    tagged_src_t *m = calloc(1, sizeof *m);
    if (!m)
        return NULL;
    m->data = data;
    m->tags = tags ? source_retain(tags) : NULL;
    m->tags_at = tags_at;
    m->t = t;
    m->sectors = sectors;
    m->key = str_printf("%s#tags%u", source_key(data), (unsigned)t);
    if (!m->key) {
        source_release(m->tags);
        free(m);
        return NULL;
    }
    return source_new(&tagged_ops, m, data); // closes `m` itself when it fails
}

void image_set_diskcopy_identity(image_t *image, const char *name, uint8_t format_byte) {
    if (!image || image->from_diskcopy)
        return; // a DiskCopy source keeps the label it came with
    dc42_name_field(image->dc42_name, name);
    image->dc42_format_byte = format_byte;
}

// Note a read the backing image could not serve: the guest sees a read error
// (the short count each device turns into its own).  The first is logged.
static void note_read_error(image_t *disk, uint64_t offset, size_t size) {
    if (disk->read_errors++ == 0)
        LOG(0,
            "%s: unreadable at offset %llu (%zu bytes): the backing image failed the read; the guest sees a read error",
            disk->filename ? disk->filename : "image", (unsigned long long)offset, size);
    else
        LOG(1, "%s: unreadable at offset %llu (%zu bytes), read error %llu", disk->filename ? disk->filename : "image",
            (unsigned long long)offset, size, (unsigned long long)disk->read_errors);
}

// Sectors of a tagged image (tags in-band).
static uint64_t tagged_sectors(const image_t *disk) {
    return disk->raw_size / STORAGE_BLOCK_SIZE;
}

size_t disk_read_tag(image_t *disk, size_t sector, uint8_t *buf, size_t size) {
    if (!disk || !disk->tag_bytes || !buf || sector >= tagged_sectors(disk))
        return 0;
    uint8_t block[STORAGE_MAX_BLOCK_SIZE];
    if (storage_read_block(disk->storage, (uint64_t)sector * disk->block_size, block) != STATUS_OK) {
        note_read_error(disk, (uint64_t)sector * STORAGE_BLOCK_SIZE, disk->tag_bytes);
        return 0;
    }
    size_t n = size < disk->tag_bytes ? size : disk->tag_bytes;
    memcpy(buf, block, n); // the tag leads its block
    return n;
}

// Persist a sector's tag (pagelabel).  The Lisa Sony controller writes the
// 512-byte data sector *and* its tag together; modelling only the data drops
// the FS pagelabel updates the OS makes on every write.  The tag is part of
// its sector's block, so it lands in the delta with the data; the base file
// is untouched.
size_t disk_write_tag(image_t *disk, size_t sector, const uint8_t *buf, size_t size) {
    if (!disk || !disk->tag_bytes || !disk->writable || !buf || sector >= tagged_sectors(disk))
        return 0;
    uint8_t block[STORAGE_MAX_BLOCK_SIZE];
    uint64_t at = (uint64_t)sector * disk->block_size;
    if (storage_read_block(disk->storage, at, block) != STATUS_OK)
        return 0;
    size_t n = size < disk->tag_bytes ? size : disk->tag_bytes;
    memcpy(block, buf, n);
    if (storage_write_block(disk->storage, at, block) != STATUS_OK)
        return 0;
    disk->writes++;
    return n;
}

size_t disk_read_units(image_t *disk, uint64_t first, uint8_t *buf, size_t count) {
    if (!disk || !disk->storage || !buf || count == 0)
        return 0;
    disk->reads++;
    uint64_t blocks = disk->raw_size / STORAGE_BLOCK_SIZE;
    if (first >= blocks || count > blocks - first)
        return 0;
    if (storage_read_blocks(disk->storage, first * disk->block_size, buf, count) != STATUS_OK) {
        note_read_error(disk, first * STORAGE_BLOCK_SIZE, count * disk->block_size);
        return 0;
    }
    return count * disk->block_size;
}

size_t disk_write_units(image_t *disk, uint64_t first, const uint8_t *buf, size_t count) {
    if (!disk || !disk->storage || !buf || count == 0 || !disk->writable)
        return 0;
    disk->writes++;
    uint64_t blocks = disk->raw_size / STORAGE_BLOCK_SIZE;
    if (first >= blocks || count > blocks - first)
        return 0;
    for (size_t i = 0; i < count; i++)
        if (storage_write_block(disk->storage, (first + i) * disk->block_size, buf + i * disk->block_size) != STATUS_OK)
            return i * disk->block_size;
    return count * disk->block_size;
}

// Sectors a tagged read or write moves per storage call.
#define TAGGED_RUN_SECTORS 64

// The data plane of a tagged image: whole 512-byte sectors at `offset`,
// each the data half of its block.  A read past the end is blank media.
// The blocks are read a run at a time and split in memory.
static size_t tagged_read_data(image_t *disk, uint64_t offset, uint8_t *buf, size_t size) {
    uint64_t sectors = tagged_sectors(disk);
    uint8_t *run = malloc((size_t)TAGGED_RUN_SECTORS * disk->block_size);
    if (!run)
        return 0;
    size_t done = 0;
    while (done < size) {
        uint64_t sector = (offset + done) / STORAGE_BLOCK_SIZE;
        if (sector >= sectors) {
            memset(buf + done, 0, size - done);
            break;
        }
        uint64_t n = (size - done) / STORAGE_BLOCK_SIZE;
        if (n > TAGGED_RUN_SECTORS)
            n = TAGGED_RUN_SECTORS;
        if (n > sectors - sector)
            n = sectors - sector;
        if (n == 0)
            break; // (callers move whole sectors)
        if (storage_read_blocks(disk->storage, sector * disk->block_size, run, (size_t)n) != STATUS_OK) {
            note_read_error(disk, offset + done, (size_t)n * STORAGE_BLOCK_SIZE);
            free(run);
            return 0;
        }
        for (uint64_t i = 0; i < n; i++)
            memcpy(buf + done + i * STORAGE_BLOCK_SIZE, run + i * disk->block_size + disk->tag_bytes,
                   STORAGE_BLOCK_SIZE);
        done += (size_t)n * STORAGE_BLOCK_SIZE;
    }
    free(run);
    return size;
}

// ...and its writes: each sector's data replaces the data half of its block,
// whose tag stays as it was.  A write past the end is dropped.  The blocks
// are read a run at a time, patched, and written back.
static size_t tagged_write_data(image_t *disk, uint64_t offset, const uint8_t *buf, size_t size) {
    uint64_t sectors = tagged_sectors(disk);
    uint8_t *run = malloc((size_t)TAGGED_RUN_SECTORS * disk->block_size);
    if (!run)
        return 0;
    size_t done = 0;
    while (done < size) {
        uint64_t sector = (offset + done) / STORAGE_BLOCK_SIZE;
        if (sector >= sectors)
            break;
        uint64_t n = (size - done) / STORAGE_BLOCK_SIZE;
        if (n > TAGGED_RUN_SECTORS)
            n = TAGGED_RUN_SECTORS;
        if (n > sectors - sector)
            n = sectors - sector;
        if (n == 0)
            break; // (callers move whole sectors)
        if (storage_read_blocks(disk->storage, sector * disk->block_size, run, (size_t)n) != STATUS_OK)
            break;
        uint64_t i = 0;
        for (; i < n; i++) {
            uint8_t *block = run + i * disk->block_size;
            memcpy(block + disk->tag_bytes, buf + done + i * STORAGE_BLOCK_SIZE, STORAGE_BLOCK_SIZE);
            if (storage_write_block(disk->storage, (sector + i) * disk->block_size, block) != STATUS_OK)
                break;
        }
        done += (size_t)i * STORAGE_BLOCK_SIZE;
        if (i < n)
            break;
    }
    free(run);
    return done < size && (offset + done) / STORAGE_BLOCK_SIZE < sectors ? done : size;
}

// Scratch sidecars -- read-only deltas and blank-image deltas -- live under
// image_scratch_dir() (source.h), which honours GS_STORAGE_CACHE;
// so does a writable mount whose caller names no delta directory.  Decoded images are
// never written anywhere: an NDIF, UDIF or archived image is a source the
// storage reads through (source.h, format_registry.h).

// ============================================================================
// Opening
// ============================================================================
//
// Every opener comes down to image_open_source: the caller's forks go
// through the format registry's wrapper loop (UDIF, NDIF, QCOW2, DiskCopy 4.2,
// MacBinary, BinHex, gzip -- any depth), and the innermost source is the
// storage's base.  The path openers first open the path's forks through the
// installed path opener, so a path may continue through an image or an
// archive (outer.img/partition1/inner.img, roms.zip/disk.img.gz).

// image_wrap_read_fn over a source.
static bool source_read_cb(void *ctx, uint64_t offset, uint8_t *buf, size_t size) {
    return source_read_exact((source_t *)ctx, offset, buf, size) == 0;
}

// How an image is opened.
typedef enum { OPEN_READONLY, OPEN_CREATE, OPEN_REOPEN, OPEN_RESUME } open_mode_t;

// Why this thread's last open of a container image failed (image_open_error).
static _Thread_local char t_open_error[256];

const char *image_open_error(void) {
    return t_open_error;
}

// Build an image over (`data`, `rsrc`), named `name`.  For OPEN_CREATE the
// delta goes in `dir` (a fresh instance); for OPEN_REOPEN `dir` is the
// instance stem.  NULL (with errno set) on failure.
static image_t *image_open_source(const char *name, source_t *data, source_t *rsrc, image_geometry_t geom,
                                  open_mode_t mode, const char *dir) {
    format_unwrapped_t u;
    t_open_error[0] = '\0';
    format_unwrap_opts(data, rsrc, &(format_unwrap_opts_t){.no_recovery = geom.as_is || geom.tag_bytes != 0}, &u);
    // A UDIF, NDIF or QCOW2 image that would not open is no disk: read raw
    // it is its container, which no guest should see.  Nor is a MOOF that
    // does not decode -- its magic is unambiguous.  (DiskCopy 4.2 and
    // peeler's wrappers detect from content that a raw disk can also carry,
    // so their failure leaves the bytes as they are.)
    const char *why = u.failed && u.failed->why ? u.failed->why(u.failed_rc) : NULL;
    if (!why && u.failed)
        why = strerror(-u.failed_rc);
    if (u.failed && (u.failed->flags & GS_FMT_IS_CAPTURE)) {
        snprintf(t_open_error, sizeof t_open_error, "a %s image that cannot be decoded (%s)", u.failed->label, why);
        out_printf("image: '%s' is %s\n", name, t_open_error);
        int frc = u.failed_rc;
        format_unwrapped_free(&u);
        errno = frc == -ENOTSUP ? ENOTSUP : EINVAL;
        return NULL;
    }
    if (u.failed && (u.failed->flags & GS_FMT_FAILURE_IS_FATAL)) {
        snprintf(t_open_error, sizeof t_open_error, "a %s image that cannot be read in place (%s)", u.failed->label,
                 why);
        out_printf("image: '%s' is %s\n", name, t_open_error);
        int frc = u.failed_rc;
        format_unwrapped_free(&u);
        errno = frc == -ENOTSUP ? ENOTSUP : EINVAL;
        return NULL;
    }
    uint64_t raw = source_size(u.data);
    // The tags its sectors carry: a kind's fixed ones, which its files hold
    // in-band (a ProFile's 532-byte blocks), or a GCR floppy's 12.
    uint32_t t = geom.tag_bytes;
    bool units_in_file = t != 0;
    if (geom.gcr_tags) {
        image_layout_t l = image_layout_of_size(raw);
        if (l == IMAGE_LAYOUT_GCR400 || l == IMAGE_LAYOUT_GCR800)
            t = IMAGE_GCR_TAG_BYTES;
    }
    uint32_t block_size = STORAGE_BLOCK_SIZE + t;
    uint32_t file_block = units_in_file ? block_size : STORAGE_BLOCK_SIZE;
    // As it is, a file that ends inside a sector still converts: to whole
    // sectors, the rest of the last one zeros.
    if (geom.as_is && raw % file_block) {
        uint64_t whole = (raw / file_block + 1) * file_block;
        source_t *filled = source_pad(u.data, whole, 0, NULL, 0);
        if (filled) {
            source_release(u.data);
            u.data = filled;
            raw = whole;
        }
    }
    if (raw == 0 || (raw % file_block) != 0) {
        format_unwrapped_free(&u);
        errno = EINVAL;
        return NULL;
    }

    image_t *image = (image_t *)calloc(1, sizeof(image_t));
    if (!image) {
        format_unwrapped_free(&u);
        errno = ENOMEM;
        return NULL;
    }
    image->laid_format = -1; // nothing laid down yet: the size says what it carries
    // A volume trimmed short of its own header's claim is opened at that
    // claim (image_wrap.h): the storage's base becomes the file followed by
    // zeros, with a copy of the volume's header where its alternate belongs
    // (the second-last block; Disk First Aid rejects a volume without it).
    // Guest writes to the tail land in the delta like any others.
    source_t *padded = NULL;
    if (t == 0) {
        uint64_t start = 0;
        uint64_t blocks = image_wrap_extended_blocks(source_read_cb, u.data, raw / block_size, &start);
        uint8_t hdr[STORAGE_BLOCK_SIZE];
        if (blocks * block_size > raw && source_read_exact(u.data, (start + 2) * block_size, hdr, sizeof(hdr)) == 0) {
            uint64_t alt = (blocks - 2) * block_size;
            padded = source_pad(u.data, blocks * block_size, alt, hdr, alt >= raw ? sizeof(hdr) : 0);
        }
        if (padded) {
            LOG(1, "'%s': its volume claims %llu blocks but the file holds %llu; the missing tail reads as zeros", name,
                (unsigned long long)blocks, (unsigned long long)(raw / block_size));
            raw = blocks * block_size;
        }
    }

    // A capture that records its own write protection (the original disk's
    // tab) opens read-only unless the caller asked for writable explicitly.
    if (mode == OPEN_CREATE && geom.honour_media_lock && u.capture && moof_source_write_protected(u.capture)) {
        LOG(1, "'%s': the capture records the disk as write-protected; opening it read-only", name);
        mode = OPEN_READONLY;
    }

    image->filename = gs_strdup(name);
    image->source_key = gs_strdup(source_key(data));
    // The capture behind the sector view, kept for the GCR read path.
    image->capture_src = source_retain(u.capture);
    image->format = gs_strdup(u.chain[0] ? u.chain : "raw");
    if (u.note[0])
        image_add_notice(image, u.note);
    image->raw_size = raw / file_block * STORAGE_BLOCK_SIZE; // the data bytes
    image->block_size = block_size;
    image->tag_bytes = t;
    image->units_in_file = units_in_file;
    // The kind is the opening device's (image_open_kind); an image opened here
    // and nowhere else is held by no device (IMAGE_KIND_NONE, from calloc).
    image->writable = mode != OPEN_READONLY;
    image->from_diskcopy = u.dc42 != NULL;

    if (mode == OPEN_REOPEN || mode == OPEN_RESUME) {
        image->instance_path = gs_strdup(dir);
    } else if (mode == OPEN_CREATE) {
        char id[17];
        mint_random_hex_id(id);
        image->instance_path = str_printf("%s/%s", dir, id);
        image->scratch_instance = strcmp(dir, image_scratch_dir()) == 0;
    } else {
        // A read-only mount's delta+journal are ghosts in the scratch root,
        // so they never land beside the media (a NULL path is caught below),
        // and lazy: nothing writes to a read-only image (disk_write_data
        // refuses), so a probe or a mount never creates them.
        ghost_paths(image);
    }
    if (image->instance_path) {
        image->delta_path = str_printf("%s.delta", image->instance_path);
        image->journal_path = str_printf("%s.journal", image->instance_path);
    }
    if (!image->filename || !image->source_key || !image->format || !image->delta_path || !image->journal_path) {
        source_release(padded);
        format_unwrapped_free(&u);
        image_close(image);
        errno = ENOMEM;
        return NULL;
    }

    // A sector base that carries tags is seen through the tagged view: the
    // DiskCopy file's tag section when it has one per sector, else zeros.
    uint64_t sectors = image->raw_size / STORAGE_BLOCK_SIZE;
    uint64_t tags_at = 0;
    uint32_t dc42_t = u.dc42 ? image_load_diskcopy_identity(image, u.dc42, &tags_at) : 0;
    image->file_tag_bytes = units_in_file ? t : dc42_t;
    source_t *view = NULL;
    if (t && !units_in_file) {
        view = tagged_view(padded ? padded : u.data, dc42_t == t ? u.dc42 : NULL, tags_at, t, sectors);
        if (!view) {
            source_release(padded);
            format_unwrapped_free(&u);
            image_close(image);
            errno = ENOMEM;
            return NULL;
        }
    }
    // The disk's bytes, read through the image cache (source.h): one cache
    // over the whole chain, its units the chunk map's own where there is one
    source_t *cached = source_cached(view ? view : padded ? padded : u.data);
    if (!cached) {
        source_release(view);
        source_release(padded);
        format_unwrapped_free(&u);
        image_close(image);
        errno = ENOMEM;
        return NULL;
    }
    storage_config_t config = {0};
    config.base = cached;
    config.delta_path = image->delta_path;
    config.journal_path = image->journal_path;
    config.block_count = sectors;
    config.block_size = image->block_size;
    config.lazy = image->ghost_instance;
    config.transient = image->ghost_instance || image->scratch_instance;
    config.resume = mode == OPEN_RESUME;
    status_t rc = storage_new(&config, &image->storage);
    source_release(cached);
    source_release(view);
    source_release(padded);
    format_unwrapped_free(&u);
    if (rc != STATUS_OK) {
        out_printf("image: storage engine failed for %s (error %d)\n", name, rc);
        image_close(image);
        errno = EIO;
        return NULL;
    }
    if (image->writable)
        writable_register(image, name);
    LOG(2, "opened '%s' (%s, %llu bytes%s)", name, image->format, (unsigned long long)image->raw_size,
        image->writable ? ", writable" : "");
    return image;
}

// Open the forks of `path` and build the image.  The resource fork is
// optional (an NDIF image needs it; nothing else does).
static image_t *image_open_path(const char *path, image_geometry_t geom, open_mode_t mode, const char *dir) {
    if (!path || !*path) {
        errno = EINVAL;
        return NULL;
    }
    int err = 0;
    source_t *data = source_open_path(path, GS_FORK_DATA, &err);
    if (!data) {
        errno = err ? -err : ENOENT;
        return NULL;
    }
    source_t *rsrc = source_open_path(path, GS_FORK_RSRC, NULL);
    image_t *img = image_open_source(path, data, rsrc, geom, mode, dir);
    int saved = errno;
    source_release(data);
    source_release(rsrc);
    errno = saved;
    return img;
}

image_t *image_open_readonly(const char *base_path) {
    return image_open_readonly_with_geometry(base_path, (image_geometry_t){0});
}

image_t *image_open_readonly_with_geometry(const char *base_path, image_geometry_t geom) {
    return image_open_path(base_path, geom, OPEN_READONLY, NULL);
}

image_t *image_open_readonly_source(const char *name, source_t *data, source_t *rsrc) {
    if (!data) {
        errno = EINVAL;
        return NULL;
    }
    return image_open_source(name, data, rsrc, (image_geometry_t){.as_is = true}, OPEN_READONLY, NULL);
}

image_t *image_create(const char *base_path, const char *delta_dir) {
    return image_create_with_geometry(base_path, delta_dir, (image_geometry_t){0});
}

image_t *image_create_with_geometry(const char *base_path, const char *delta_dir, image_geometry_t geom) {
    if (!base_path || !*base_path)
        return NULL;
    // No write-access probe: only the delta needs to be writable, and the
    // base can legitimately live on a read-only FS (some tests, distribution
    // mounts) -- or inside an image or an archive.
    //
    // Default delta_dir: the scratch root (image_scratch_dir: GS_STORAGE_CACHE
    // when set).  Never the base's own directory: a delta is per-instance, so
    // one left beside the base is an orphan the moment the process exits, and
    // shared media (tests/data) would collect them.  Headless callers with no
    // machine directory pass NULL.
    if (!delta_dir || !*delta_dir)
        delta_dir = image_scratch_dir();
    if (mkdir_p(delta_dir) != 0) {
        out_printf("image_create: cannot create delta directory: %s\n", delta_dir);
        return NULL;
    }
    return image_open_path(base_path, geom, OPEN_CREATE, delta_dir);
}

image_t *image_open(const char *base_path, const char *instance_path) {
    return image_open_with_geometry(base_path, instance_path, (image_geometry_t){0});
}

image_t *image_open_with_geometry(const char *base_path, const char *instance_path, image_geometry_t geom) {
    if (!base_path || !*base_path || !instance_path || !*instance_path)
        return NULL;
    return image_open_path(base_path, geom, OPEN_REOPEN, instance_path);
}

image_t *image_resume_with_geometry(const char *base_path, const char *instance_path, image_geometry_t geom) {
    if (!base_path || !*base_path || !instance_path || !*instance_path)
        return NULL;
    return image_open_path(base_path, geom, OPEN_RESUME, instance_path);
}

image_t *image_create_blank(uint64_t block_count, image_geometry_t geom, const char *delta_dir, const char *instance,
                            bool resume) {
    uint32_t block_size = STORAGE_BLOCK_SIZE + geom.tag_bytes;
    if (block_count == 0)
        return NULL;
    if (!instance || !*instance) {
        if (!delta_dir || !*delta_dir)
            delta_dir = image_scratch_dir();
        if (mkdir_p(delta_dir) != 0) {
            out_printf("image_create_blank: cannot create delta directory: %s\n", delta_dir);
            return NULL;
        }
    }

    image_t *image = (image_t *)calloc(1, sizeof(image_t));
    if (!image)
        return NULL;
    image->laid_format = -1; // nothing laid down yet
    image->filename = NULL; // no backing base file: unwritten blocks read as zeros
    image->raw_size = block_count * STORAGE_BLOCK_SIZE; // the data bytes
    image->block_size = block_size;
    image->tag_bytes = geom.tag_bytes;
    image->units_in_file = geom.tag_bytes != 0;
    image->writable = true;
    image->from_diskcopy = false;
    // A writable instance like any other (its delta lives with the machine,
    // so a checkpoint can name it and a restore reopen it), with no base
    // behind it: the existing `instance`, or a fresh one in `delta_dir`.
    if (instance && *instance) {
        image->instance_path = gs_strdup(instance);
    } else {
        char id[17];
        mint_random_hex_id(id);
        image->instance_path = str_printf("%s/%s", delta_dir, id);
        image->scratch_instance = strcmp(delta_dir, image_scratch_dir()) == 0;
    }
    image->delta_path = image->instance_path ? str_printf("%s.delta", image->instance_path) : NULL;
    image->journal_path = image->instance_path ? str_printf("%s.journal", image->instance_path) : NULL;
    if (!image->delta_path || !image->journal_path) {
        image->writable = false; // never registered
        image_close(image);
        return NULL;
    }

    storage_config_t config = {0};
    config.delta_path = image->delta_path;
    config.journal_path = image->journal_path;
    config.block_count = block_count;
    config.block_size = block_size;
    config.resume = resume;
    config.transient = image->scratch_instance;
    status_t err = storage_new(&config, &image->storage);
    if (err != STATUS_OK) {
        out_printf("image_create_blank: storage engine failed (%llu x %u, error %d)\n", (unsigned long long)block_count,
                   block_size, err);
        image->writable = false;
        image_close(image);
        return NULL;
    }
    return image;
}

bool image_block_in_delta(image_t *image, uint64_t block) {
    return image && image->storage && !image->wrap_prefix && storage_block_in_delta(image->storage, block);
}

const char *image_path(const image_t *image) {
    if (!image || !image->writable)
        return NULL;
    return image->instance_path;
}

// ============================================================================
// Image I/O
// ============================================================================

// Bytes of synthesised wrapper prefix in front of the storage (0 unless
// the image was wrapped — image_wrap.h).
static uint64_t wrap_bytes(const image_t *disk) {
    return (uint64_t)disk->wrap_blocks * disk->block_size;
}

// Bytes of the volume behind the prefix (the whole disk without one).  A
// wrapped CD's disk may be a little longer: it is whole 2048-byte blocks.
static uint64_t volume_bytes(const image_t *disk) {
    return disk->wrap_prefix ? disk->wrap_params.volume_blocks * disk->block_size : disk->raw_size;
}

static size_t storage_read_range(image_t *disk, uint64_t offset, uint8_t *buf, size_t size);
static size_t storage_write_range(image_t *disk, uint64_t offset, uint8_t *buf, size_t size);

size_t disk_read_data(image_t *disk, uint64_t offset, uint8_t *buf, size_t size) {
    if (!disk || !disk->storage || !buf || size == 0)
        return 0;
    disk->reads++; // the activity light's only cost on this path
    if (disk->tag_bytes) {
        GS_ASSERT((offset % STORAGE_BLOCK_SIZE) == 0 && (size % STORAGE_BLOCK_SIZE) == 0);
        return tagged_read_data(disk, offset, buf, size);
    }
    GS_ASSERT((offset % disk->block_size) == 0);
    GS_ASSERT((size % disk->block_size) == 0);
    uint64_t pre = wrap_bytes(disk);
    if (offset < pre) {
        // The wrapper's prefix is served from memory; the rest of the
        // request continues on the volume's storage.
        size_t n = pre - offset < size ? (size_t)(pre - offset) : size;
        memcpy(buf, disk->wrap_prefix + offset, n);
        if (n == size)
            return size;
        return n + storage_read_range(disk, 0, buf + n, size - n);
    }
    return storage_read_range(disk, offset - pre, buf, size);
}

// Read whole blocks at `offset` of the image's volume (past any wrapper
// prefix; wrap_base bytes into the storage).  Returns `size`, or 0 on a backing failure.
static size_t storage_read_range(image_t *disk, uint64_t offset, uint8_t *buf, size_t size) {
    uint64_t vol_size = volume_bytes(disk);
    // An undersized / truncated image (a host file shorter than the media it
    // backs) can be read past its end — e.g. the Finder reading high tracks
    // while ejecting a 400K/800K-geometry floppy backed by a too-small file.
    // Serve the unbacked tail as blank media (zeroes) rather than asserting,
    // so the guest sees readable-but-empty sectors and the operation can
    // finish.  `backed` is the in-bounds, whole-block byte count.
    uint64_t avail = (offset < vol_size) ? (vol_size - offset) : 0;
    size_t backed = avail < size ? (size_t)avail : size;
    backed -= backed % disk->block_size;
    if (backed < size) {
        memset(buf + backed, 0, size - backed);
        LOG(1,
            "disk_read_data: %zu-byte read at offset %llu runs past image end (raw_size=%llu); zero-filled %zu-byte "
            "tail",
            size, (unsigned long long)offset, (unsigned long long)disk->raw_size, size - backed);
    }
    if (backed) {
        status_t rc = storage_read_blocks(disk->storage, disk->wrap_base + offset, buf, backed / disk->block_size);
        // E_INVAL / E_RANGE would be this function's own arithmetic gone
        // wrong (the range is clamped to the volume above).  E_IO is the
        // medium: a base the image cannot read where it should hold data.
        // That is the guest's error to see, as an unreadable sector on a
        // real disk is -- never a halt, never silent zeros: the short count
        // makes each device model report its own read error.
        GS_ASSERTF(rc == STATUS_OK || rc == STATUS_E_IO, "storage_read_blocks failed (%d)", rc);
        if (rc != STATUS_OK) {
            note_read_error(disk, offset, backed);
            return 0;
        }
    }
    // Buffer fully populated: real data plus any zero-filled tail past EOF.
    return size;
}

size_t disk_write_data(image_t *disk, uint64_t offset, uint8_t *buf, size_t size) {
    if (!disk || !disk->storage || !buf || size == 0)
        return 0;
    // A read-only image is write-protected: the device tells the guest so,
    // and a write that reaches here anyway is refused, not kept somewhere.
    if (!disk->writable) {
        LOG(1, "disk_write_data: %zu-byte write at %llu to the write-protected %s refused", size,
            (unsigned long long)offset, disk->filename ? disk->filename : "image");
        return 0;
    }
    disk->writes++;
    if (disk->tag_bytes) {
        GS_ASSERT((offset % STORAGE_BLOCK_SIZE) == 0 && (size % STORAGE_BLOCK_SIZE) == 0);
        return tagged_write_data(disk, offset, buf, size);
    }
    GS_ASSERT((offset % disk->block_size) == 0);
    GS_ASSERT((size % disk->block_size) == 0);
    uint64_t pre = wrap_bytes(disk);
    if (offset < pre) {
        // The wrapper's prefix (partition map and driver) is synthesised
        // from the volume and rebuilt on every open, so a write into it (a
        // partitioning tool rewriting the map) could not persist: it is
        // refused, as a write-protected range.  The SCSI layer refuses it
        // with DATA PROTECT before it gets here; this is the backstop.
        LOG(1, "disk_write_data: %zu-byte write into the wrapper prefix at %llu refused", size,
            (unsigned long long)offset);
        return 0;
    }
    return storage_write_range(disk, offset - pre, buf, size);
}

// Write whole blocks at `offset` of the image's volume (past any wrapper
// prefix; wrap_base bytes into the storage).  Returns `size`, or the bytes written before a backing failure.
static size_t storage_write_range(image_t *disk, uint64_t offset, uint8_t *buf, size_t size) {
    uint64_t vol_size = volume_bytes(disk);
    // Symmetric with disk_read_data: a write past the end of an undersized
    // image targets sectors with no backing store.  Drop the unbacked tail
    // (it cannot be stored) rather than asserting, so the guest's volume
    // flush during eject completes; warn so the dropped write is visible.
    uint64_t avail = (offset < vol_size) ? (vol_size - offset) : 0;
    size_t backed = avail < size ? (size_t)avail : size;
    backed -= backed % disk->block_size;
    if (backed < size)
        LOG(1,
            "disk_write_data: %zu-byte write at offset %llu runs past image end (raw_size=%llu); dropped %zu-byte tail",
            size, (unsigned long long)offset, (unsigned long long)disk->raw_size, size - backed);
    size_t transferred = 0;
    while (transferred < backed) {
        status_t rc = storage_write_block(disk->storage, disk->wrap_base + offset + transferred, buf + transferred);
        // A host failure (the delta cannot grow) is the guest's write error
        // to see -- a
        // short count -- never a halt; only this function's own arithmetic
        // can produce the other two.
        GS_ASSERTF(rc != STATUS_E_INVAL && rc != STATUS_E_RANGE, "storage_write_block failed (%d)", rc);
        if (rc != STATUS_OK) {
            if (disk->write_errors++ == 0)
                LOG(0, "%s: write at offset %llu failed (status %d); the guest sees a write error",
                    disk->filename ? disk->filename : "image", (unsigned long long)(offset + transferred), rc);
            return transferred;
        }
        transferred += disk->block_size;
    }
    // Accepted the write; any portion past EOF was intentionally dropped.
    return size;
}

// Read n bytes at byte offset `off` of the image, bouncing through a block
// buffer where the range is not block-aligned
int image_read_bytes(image_t *img, uint64_t off, void *buf, size_t n) {
    // The bounce buffer is one 512-byte block, and disk_read_data reads whole
    // blocks of the image's own size; refuse any other geometry here rather
    // than trip disk_read_data's alignment assert.
    if (disk_block_size(img) != STORAGE_BLOCK_SIZE)
        return -EINVAL;
    uint8_t *dst = buf;
    size_t done = 0;
    uint8_t blk[STORAGE_BLOCK_SIZE];
    while (done < n) {
        uint64_t abs = off + done;
        uint64_t block_off = abs & ~(uint64_t)(STORAGE_BLOCK_SIZE - 1);
        size_t in_block = (size_t)(abs - block_off);
        size_t take = STORAGE_BLOCK_SIZE - in_block;
        if (take > n - done)
            take = n - done;
        if (in_block == 0 && take == STORAGE_BLOCK_SIZE) {
            // Fast path: every whole aligned block from here goes straight
            // into dst in one read, so the storage reads its file in large
            // pieces rather than a block at a time.
            take = (n - done) & ~(size_t)(STORAGE_BLOCK_SIZE - 1);
            if (disk_read_data(img, block_off, dst + done, take) != take)
                return -EIO;
        } else {
            if (disk_read_data(img, block_off, blk, STORAGE_BLOCK_SIZE) != STORAGE_BLOCK_SIZE)
                return -EIO;
            memcpy(dst + done, blk + in_block, take);
        }
        done += take;
    }
    return 0;
}

// --- The image as a source ---

// Bytes of the image through disk_read_data
static int64_t img_src_read(source_t *s, uint64_t off, void *buf, size_t len) {
    image_t *img = s->ctx;
    uint64_t size = disk_size(img);
    if (off >= size)
        return 0;
    if (len > size - off)
        len = (size_t)(size - off);
    int rc = image_read_bytes(img, off, buf, len);
    return rc < 0 ? rc : (int64_t)len;
}

static uint64_t img_src_size(source_t *s) {
    return disk_size(s->ctx);
}

static const char *img_src_key(source_t *s) {
    image_t *img = s->ctx;
    return img->source_key ? img->source_key : (img->filename ? img->filename : "image");
}

static source_tier_t img_src_tier(source_t *s) {
    (void)s;
    return GS_TIER_RANDOM;
}

static void img_src_close(source_t *s) {
    (void)s; // the image is the caller's
}

static const source_ops_t img_src_ops = {img_src_read, img_src_size, img_src_key, img_src_tier, img_src_close};

// An open image as a byte source that does not own the image
source_t *image_source(image_t *img) {
    return img ? source_new(&img_src_ops, img, NULL) : NULL;
}

void image_open_error_text(char *err, size_t cap, const char *path) {
    const char *why = image_open_error();
    if (*why)
        snprintf(err, cap, "'%s' is %s", path, why);
    else
        snprintf(err, cap, "cannot open '%s' as a disk image", path);
}

// The decoded bytes of an image the core can open, for a conversion.  A
// UDIF -- bare or inside any wrapper (gzip, MacBinary, ...) -- is opened
// with chunks bounded only by NDIF_MAX_CHUNK_BYTES, not by the in-place
// read's bound: a conversion passes every chunk once, which is how an image
// with chunks too large to read in place gets re-chunked.  Anything else
// goes through the image layer.
source_t *image_open_decoded(const char *path, image_t **img, char *err, size_t cap) {
    *img = NULL;
    int e = 0;
    source_t *data = source_open_path(path, GS_FORK_DATA, &e);
    if (!data) {
        snprintf(err, cap, "cannot open '%s': %s", path, strerror(e ? -e : ENOENT));
        return NULL;
    }
    format_unwrapped_t u;
    format_unwrap_opts(data, NULL, &(format_unwrap_opts_t){.udif_max_chunk = NDIF_MAX_CHUNK_BYTES, .no_recovery = true},
                       &u);
    source_release(data);
    if (u.failed == &udif_format) {
        snprintf(err, cap, "'%s' is a UDIF image this emulator cannot decode (%s)", path,
                 u.failed_rc == -ENOTSUP ? "unsupported compression" : strerror(-u.failed_rc));
        format_unwrapped_free(&u);
        return NULL;
    }
    if (u.last == &udif_format) {
        // Through the image cache, so a chunk larger than the writer's read
        // is decoded once, not once per read
        source_t *s = source_cached(u.data);
        format_unwrapped_free(&u);
        return s;
    }
    format_unwrapped_free(&u);
    *img = image_open_readonly_with_geometry(path, (image_geometry_t){.as_is = true});
    if (!*img) {
        image_open_error_text(err, cap, path);
        return NULL;
    }
    return image_source(*img);
}

// ============================================================================
// Accessors (image.h)
// ============================================================================

// The accessors below are NULL-safe: a NULL image reads as empty.
image_kind_t image_get_kind(const image_t *image) {
    return image ? image->kind : IMAGE_KIND_NONE;
}
image_layout_t image_layout(const image_t *image) {
    return image ? image_layout_of_size(image->raw_size) : IMAGE_LAYOUT_NONE;
}
bool image_is_writable(const image_t *image) {
    return image && image->writable;
}
int image_laid_format(const image_t *image) {
    return image ? image->laid_format : -1;
}
void image_set_laid_format(image_t *image, int format) {
    if (image)
        image->laid_format = format < 0 ? -1 : format;
}
uint64_t image_get_raw_size(const image_t *image) {
    return image ? image->raw_size : 0;
}
uint64_t image_wrap_prefix_bytes(const image_t *image) {
    return image ? (uint64_t)image->wrap_blocks * image->block_size : 0;
}
const char *image_get_format(const image_t *image) {
    return image ? image->format : NULL;
}
const char *image_get_source_key(const image_t *image) {
    return image ? image->source_key : NULL;
}
const char *image_get_delta_path(const image_t *image) {
    return image ? image->delta_path : NULL;
}
const char *image_get_journal_path(const image_t *image) {
    return image ? image->journal_path : NULL;
}
storage_t *image_get_storage(const image_t *image) {
    return image ? image->storage : NULL;
}
uint64_t image_get_reads(const image_t *image) {
    return image ? image->reads : 0;
}
uint64_t image_get_writes(const image_t *image) {
    return image ? image->writes : 0;
}

uint64_t image_get_read_errors(const image_t *image) {
    return image ? image->read_errors : 0;
}

uint32_t image_get_tag_bytes(const image_t *image) {
    return image ? image->tag_bytes : 0;
}

// ============================================================================
// The bit-level capture behind an image (image_moof.h)
// ============================================================================

// True when the image was opened from a capture that has not failed to parse
bool image_has_capture(const image_t *img) {
    return img && img->capture_src && !img->capture_failed;
}

// The image's capture store, built on first use
image_capture_t *image_capture(image_t *img) {
    if (!image_has_capture(img))
        return NULL;
    if (!img->capture) {
        img->capture = image_capture_build(img->capture_src);
        if (!img->capture)
            img->capture_failed = true; // tried once; a plain sector image from here on
    }
    return img->capture;
}

// What the capture held for a block of the image
image_sector_status_t image_sector_status(image_t *img, uint64_t block) {
    return image_capture_sector_status(image_capture(img), block);
}

// ============================================================================
// Image save / export
// ============================================================================

static int file_write_cb(void *ctx, const void *data, size_t size) {
    FILE *f = (FILE *)ctx;
    size_t wrote = fwrite(data, 1, size, f);
    return (wrote == size) ? 0 : -1;
}

// storage_save_state emits a block at a time, so the destination stream sees
// one small fwrite per block.  With stdio's default ~1 KB buffer that is still
// a filesystem call every two blocks; a large buffer turns the whole export
// into a handful of big writes.  Returns the buffer, which the caller must
// keep alive until fclose and then free (NULL is harmless — the stream just
// keeps its default buffering).
#define IMAGE_EXPORT_BUFFER_BYTES (4u * 1024 * 1024)

static char *stream_set_large_buffer(FILE *f) {
    char *buf = malloc(IMAGE_EXPORT_BUFFER_BYTES);
    if (buf && setvbuf(f, buf, _IOFBF, IMAGE_EXPORT_BUFFER_BYTES) != 0) {
        free(buf);
        return NULL;
    }
    return buf;
}

// Create `path` for writing, refusing a file that exists: the check and the
// create are one open(O_CREAT | O_EXCL), so a file that appears between a
// caller's check and the write is never truncated.  NULL with errno set
// (EEXIST for an existing file).
static FILE *create_exclusive(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0)
        return NULL;
    FILE *f = fdopen(fd, "wb");
    if (!f) {
        int e = errno;
        close(fd);
        remove(path);
        errno = e;
    }
    return f;
}

// The format an export writes, picked from the destination's name.
typedef enum { EXPORT_RAW, EXPORT_UDIF, EXPORT_DC42, EXPORT_MOOF } export_format_t;

struct image_export {
    storage_export_view_t *view;
    char *dest;
    char *name; // the image's own name, recorded in a UDIF export
    uint32_t block_size;
    export_format_t format;
    udif_codec_t udif_codec; // what a UDIF export compresses with
    // A sector image's tags are in-band: each block streams as its tag then
    // its data, and the export splits them -- the data on to the format, the
    // tags (the view's moment, like the data) collected here for a DiskCopy
    // 4.2 or MOOF file.  A ProFile's raw file keeps whole blocks: no split.
    bool split; // strip the tags off each block
    uint8_t *tags; // tag_count * tag_bytes collected, or NULL for an untagged disk
    uint32_t tag_bytes;
    uint32_t tag_count;
    uint32_t tags_seen; // blocks split so far
    uint8_t dc42_name[DC42_NAME_FIELD]; // the header's name field
    uint8_t disk_format;
    uint8_t format_byte;
    bool unreadable; // the view could not read the disk (export_view_write)
    progress_fn progress; // told as the view streams; stops it (NULL: never)
    void *progress_ctx;
    // A .moof export of an image with a capture: the store (a reference,
    // read on the I/O worker), and which sectors were in the delta when the
    // view was taken (a bit per sector) -- with the snapshot's sectors, what
    // decides which tracks are copied through unchanged.
    image_capture_t *capture;
    uint8_t *in_delta;
};

// A split stream: one block per call (the view's record shape), its tag kept
// and its data passed on.
typedef struct {
    image_export_t *e;
    void *ctx;
    storage_write_callback_t write_cb;
} split_stream_t;

static int split_write_cb(void *ctx, const void *data, size_t size) {
    split_stream_t *sp = (split_stream_t *)ctx;
    image_export_t *e = sp->e;
    if (size != (size_t)e->block_size)
        return -EINVAL; // not a block: the view streams one per call
    const uint8_t *block = (const uint8_t *)data;
    if (e->tags && e->tags_seen < e->tag_count)
        memcpy(e->tags + (size_t)e->tags_seen * e->tag_bytes, block, e->tag_bytes);
    e->tags_seen++;
    return sp->write_cb(sp->ctx, block + e->tag_bytes, size - e->tag_bytes);
}

// Stream the view through `write_cb` -- the data alone when the export
// splits -- noting whether a failure was the disk's (STATUS_E_IO: the view's
// reads) rather than the writer's (STATUS_ERROR) or a cancel.  The status
// passes through.
static int export_view_write(image_export_t *e, void *ctx, storage_write_callback_t write_cb) {
    split_stream_t sp = {e, ctx, write_cb};
    e->tags_seen = 0;
    int rc = e->split ? storage_export_view_write(e->view, &sp, split_write_cb, e->progress, e->progress_ctx)
                      : storage_export_view_write(e->view, ctx, write_cb, e->progress, e->progress_ctx);
    e->unreadable = rc == STATUS_E_IO;
    return rc;
}

// Fill in the DiskCopy half of an export: room for the tags the stream
// splits off and the header's label.  False on a medium DiskCopy 4.2 cannot
// hold, or out of memory.
static bool export_prepare_dc42(image_export_t *e, const image_t *image, char *err, size_t err_cap) {
    int fmt = dc42_disk_format(image->raw_size);
    if (fmt < 0 || image->units_in_file || image->wrap_prefix) {
        if (err)
            snprintf(err, err_cap, "DiskCopy 4.2 holds 400K, 800K, 720K and 1440K floppies only");
        return false;
    }
    e->disk_format = (uint8_t)fmt;
    // The source's (or a machine's) format byte, else the header default.
    e->format_byte = image->dc42_format_byte ? image->dc42_format_byte : dc42_default_format_byte((uint8_t)fmt, false);
    if (image->dc42_name[0]) {
        memcpy(e->dc42_name, image->dc42_name, DC42_NAME_FIELD);
    } else {
        // No label of its own: the source file's name, without directory or
        // extension.
        const char *full = image->filename ? image->filename : "";
        const char *base = strrchr(full, '/') ? strrchr(full, '/') + 1 : full;
        const char *dot = strrchr(base, '.');
        char *stem = str_printf("%.*s", (int)(dot && dot != base ? dot - base : (ptrdiff_t)strlen(base)), base);
        if (!stem) {
            if (err)
                snprintf(err, err_cap, "out of memory");
            return false;
        }
        dc42_name_field(e->dc42_name, stem);
        free(stem);
    }
    if (image->tag_bytes) {
        e->tag_count = (uint32_t)(image->raw_size / STORAGE_BLOCK_SIZE);
        e->tags = (uint8_t *)calloc(e->tag_count, image->tag_bytes);
        if (!e->tags) {
            if (err)
                snprintf(err, err_cap, "out of memory");
            return false;
        }
    }
    return true;
}

// Whether `name` ends in one of `exts` (NULL-terminated).
static bool name_has_ext(const char *name, const char *const *exts) {
    for (; *exts; exts++)
        if (path_has_ext(name, *exts))
            return true;
    return false;
}

void image_export_name(const image_t *image, char *out, size_t cap) {
    static const char *const flat[] = {".img", ".dsk", ".hda", ".hfv", ".iso", ".toast", ".cdr", ".raw", ".dmg", NULL};
    static const char *const diskcopy[] = {".dc42", ".diskcopy", ".image", NULL};
    static const char *const wrappers[] = {".gz",  ".bin",   ".hqx",  ".sit",      ".sea",  ".zip",
                                           ".smi", ".qcow2", ".dc42", ".diskcopy", ".moof", NULL};
    out[0] = '\0';
    if (!image)
        return;
    const char *path = image->filename ? image->filename : "";
    const char *slash = strrchr(path, '/');
    snprintf(out, cap, "%s", slash ? slash + 1 : path);
    if (!*out)
        snprintf(out, cap, "disk");
    image_layout_t layout = image->units_in_file ? IMAGE_LAYOUT_NONE : image_layout_of_size(image->raw_size);
    bool gcr = layout == IMAGE_LAYOUT_GCR400 || layout == IMAGE_LAYOUT_GCR800;
    if (layout != IMAGE_LAYOUT_NONE && (name_has_ext(out, diskcopy) || (gcr && path_has_ext(out, ".moof"))))
        return;
    bool tagged = layout != IMAGE_LAYOUT_NONE && image->file_tag_bytes;
    while (name_has_ext(out, wrappers) && strrchr(out, '.') != out)
        *strrchr(out, '.') = '\0';
    bool named = name_has_ext(out, flat) || path_has_ext(out, ".image");
    if (named && !tagged && !(image->units_in_file && path_has_ext(out, ".dmg")))
        return;
    if (named && strrchr(out, '.') != out)
        *strrchr(out, '.') = '\0';
    const char *ext = tagged ? ".dc42" : layout != IMAGE_LAYOUT_NONE || image->units_in_file ? ".img" : ".dmg";
    size_t len = strlen(out);
    snprintf(out + len, cap - len, "%s", ext);
}

image_export_t *image_export_begin(image_t *image, const char *dest_path, char *err, size_t err_cap) {
    if (err && err_cap)
        err[0] = '\0';
    if (!image || !image->storage || !dest_path || !*dest_path) {
        if (err)
            snprintf(err, err_cap, "no medium, or no destination");
        return NULL;
    }
    // Refuse to overwrite existing files
    FILE *exist = fopen(dest_path, "rb");
    if (exist) {
        fclose(exist);
        if (err)
            snprintf(err, err_cap, "'%s' exists (refuses to overwrite)", dest_path);
        return NULL;
    }
    image_export_t *e = calloc(1, sizeof *e);
    if (!e)
        return NULL;
    e->dest = strdup(dest_path);
    e->block_size = image->block_size;
    e->tag_bytes = image->tag_bytes;
    // A sector image streams its data alone; a ProFile's raw file is whole
    // blocks, tags in-band, as the file it came from.
    e->split = image->tag_bytes && !image->units_in_file;
    if (image->filename) {
        const char *slash = strrchr(image->filename, '/');
        e->name = strdup(slash ? slash + 1 : image->filename);
    }
    // The destination's name picks the format (image.h, image_export_to).
    if (!image->units_in_file && path_has_ext(dest_path, ".dmg"))
        e->format = EXPORT_UDIF;
    else if (path_has_ext(dest_path, ".dc42") || path_has_ext(dest_path, ".diskcopy") ||
             (path_has_ext(dest_path, ".image") && image_layout_of_size(image->raw_size) != IMAGE_LAYOUT_NONE))
        e->format = EXPORT_DC42;
    else if (path_has_ext(dest_path, ".moof")) {
        e->format = EXPORT_MOOF;
        image_layout_t layout = image_layout_of_size(image->raw_size);
        if (layout != IMAGE_LAYOUT_GCR400 && layout != IMAGE_LAYOUT_GCR800) {
            if (err)
                snprintf(err, err_cap, "MOOF holds 400K and 800K GCR floppies only");
            image_export_end(e);
            return NULL;
        }
    }
    if ((e->format == EXPORT_DC42 || e->format == EXPORT_MOOF) && !export_prepare_dc42(e, image, err, err_cap)) {
        image_export_end(e);
        return NULL;
    }
    e->view = storage_export_view_begin(image->storage);
    // The capture, read here on the emulator thread: a .moof export copies
    // its unchanged tracks through; any other notes what it writes as zeros.
    image_capture_t *cap = e->view ? image_capture(image) : NULL;
    if (cap) {
        uint64_t sectors = image->raw_size / STORAGE_BLOCK_SIZE;
        if (e->format == EXPORT_MOOF) {
            e->capture = image_capture_retain(cap);
            e->in_delta = calloc((size_t)(sectors + 7) / 8, 1);
            if (!e->in_delta) {
                if (err)
                    snprintf(err, err_cap, "out of memory");
                image_export_end(e);
                return NULL;
            }
            for (uint64_t b = 0; b < sectors; b++)
                if (storage_block_in_delta(image->storage, b))
                    e->in_delta[b >> 3] |= (uint8_t)(1u << (b & 7));
        } else {
            uint64_t zeros = 0;
            for (uint64_t b = 0; b < sectors; b++)
                if (image_capture_sector_status(cap, b) != IMAGE_SECTOR_OK &&
                    !storage_block_in_delta(image->storage, b))
                    zeros++;
            if (zeros)
                LOG(0, "export of '%s': %llu sector(s) its capture could not read are written as zeros",
                    e->name ? e->name : "", (unsigned long long)zeros);
        }
    }
    if (!e->dest || !e->view) {
        if (err)
            snprintf(err, err_cap, "cannot snapshot the disk for export");
        image_export_end(e);
        return NULL;
    }
    return e;
}

// A destination named .dmg gets a UDIF (udif_writer.h): zero runs cost
// nothing and the rest is deflated, so a modified 2 GB disk exports at its
// content's size.
static int udif_write_cb(void *ctx, const void *data, size_t size) {
    return udif_writer_append((udif_writer_t *)ctx, data, size) == 0 ? 0 : -1;
}

static int image_export_run_udif(image_export_t *e, char *err, size_t err_cap) {
    udif_writer_opts_t o = {.codec = e->udif_codec, .level = -1, .source_name = e->name};
    udif_writer_t *w = udif_writer_open(e->dest, &o, err, err_cap);
    if (!w)
        return -EIO;
    int rc = export_view_write(e, w, udif_write_cb);
    if (rc != STATUS_OK) {
        udif_writer_abort(w); // removes the partial file
        return export_fail(rc, e->unreadable, e->dest, err, err_cap);
    }
    rc = udif_writer_finish(w, NULL);
    if (rc != 0 && err)
        snprintf(err, err_cap, "write to '%s' failed: %s", e->dest, strerror(-rc));
    return rc;
}

// A DiskCopy 4.2 file (dc42_write): the data section streamed from the
// view, then the tags the stream split off.  The view's status passes
// through as it is, so an unreadable base block (STATUS_E_IO) fails the
// export as the raw one does.
static int export_dc42_data(void *ctx, void *sink, int (*write_cb)(void *sink, const void *data, size_t size)) {
    return export_view_write((image_export_t *)ctx, sink, write_cb);
}

static int image_export_run_dc42(image_export_t *e, FILE *f) {
    return dc42_write(f, e->dc42_name, e->disk_format, e->format_byte, e->tags, e->tags ? e->tag_bytes : 0,
                      e->tag_count, export_dc42_data, e);
}

// The data section collects here, for a MOOF export to encode whole.
typedef struct {
    uint8_t *buf;
    size_t len, cap;
} mem_stream_t;

static int mem_write_cb(void *ctx, const void *data, size_t size) {
    mem_stream_t *m = (mem_stream_t *)ctx;
    if (m->len + size > m->cap)
        return -EINVAL; // more than a GCR floppy holds
    memcpy(m->buf + m->len, data, size);
    m->len += size;
    return 0;
}

// A MOOF file (moof_write): the disk's sectors and tags laid down as GCR
// bitstreams -- except, for an image with a capture, every track whose
// sectors are unchanged, which keeps its captured bits.  The view's status
// passes through as in the DiskCopy export.
static int image_export_run_moof(image_export_t *e, FILE *f) {
    mem_stream_t m = {.cap = 1600u * STORAGE_BLOCK_SIZE};
    m.buf = (uint8_t *)malloc(m.cap);
    if (!m.buf)
        return -ENOMEM;
    int rc = export_view_write(e, &m, mem_write_cb);
    uint32_t sectors = (uint32_t)(m.len / STORAGE_BLOCK_SIZE);
    // The tags, when the image has one per sector (else zeros).
    const uint8_t *tags = e->tags && e->tag_bytes == MOOF_TAG_BYTES && e->tag_count >= sectors ? e->tags : NULL;
    if (rc == STATUS_OK)
        rc = moof_write(f, m.buf, sectors, tags, e->format_byte, e->capture, e->in_delta);
    free(m.buf);
    return rc;
}

int image_export_run(image_export_t *e, char *err, size_t err_cap) {
    if (!e || !e->view)
        return -EINVAL;
    mkdir_parents(e->dest);
    if (e->format == EXPORT_UDIF)
        return image_export_run_udif(e, err, err_cap);
    // Exclusively: begin refused an existing file, and one that has appeared
    // since is refused here rather than truncated.
    FILE *f = create_exclusive(e->dest);
    if (!f) {
        int rc = errno ? errno : EIO;
        if (err)
            snprintf(err, err_cap, "cannot create '%s': %s", e->dest, strerror(rc));
        return -rc;
    }
    char *iobuf = stream_set_large_buffer(f);
    int rc = e->format == EXPORT_DC42   ? image_export_run_dc42(e, f)
             : e->format == EXPORT_MOOF ? image_export_run_moof(e, f)
                                        : export_view_write(e, f, file_write_cb);
    bool closed = fclose(f) == 0;
    free(iobuf);
    if (rc != STATUS_OK || !closed) {
        remove(e->dest);
        return export_fail(rc, e->unreadable, e->dest, err, err_cap);
    }
    return 0;
}

void image_export_end(image_export_t *e) {
    if (!e)
        return;
    storage_export_view_end(e->view);
    image_capture_release(e->capture);
    free(e->in_delta);
    free(e->dest);
    free(e->name);
    free(e->tags);
    free(e);
}

void image_export_set_progress(image_export_t *e, progress_fn progress, void *ctx) {
    if (!e)
        return;
    e->progress = progress;
    e->progress_ctx = ctx;
}

int image_export_set_codec(image_export_t *e, const char *codec, char *err, size_t err_cap) {
    udif_codec_t c;
    if (udif_codec_parse(codec, &c) != 0) {
        if (err)
            snprintf(err, err_cap, "codec '%s' is neither zlib nor xz", codec);
        return -EINVAL;
    }
    if (c != UDIF_CODEC_ZLIB && e->format != EXPORT_UDIF) {
        if (err)
            snprintf(err, err_cap, "codec %s applies to a .dmg (UDIF) export only", codec);
        return -EINVAL;
    }
    e->udif_codec = c;
    return 0;
}

// Export the full disk content (base + delta) to a new file at dest_path,
// here and now.
int image_export_to_codec(image_t *image, const char *dest_path, const char *codec) {
    image_export_t *e = image_export_begin(image, dest_path, NULL, 0);
    if (!e)
        return -EINVAL;
    int rc = image_export_set_codec(e, codec, NULL, 0) == 0 ? image_export_run(e, NULL, 0) : -EINVAL;
    image_export_end(e);
    return rc < 0 ? rc : 0;
}

int image_export_to(image_t *image, const char *dest_path) {
    return image_export_to_codec(image, dest_path, NULL);
}

// ============================================================================
// Image creation
// ============================================================================

int image_create_empty_udif(const char *filename, uint64_t size) {
    if (!filename || !*filename || size == 0)
        return -EINVAL;
    mkdir_parents(filename);
    return udif_create_empty(filename, size) == 0 ? 0 : -1;
}

int image_create_zeros(const char *filename, uint64_t bytes) {
    if (!filename || !*filename || bytes == 0)
        return -EINVAL;
    mkdir_parents(filename);
    FILE *f = create_exclusive(filename);
    if (!f)
        return errno == EEXIST ? IMAGE_CREATE_EXISTS : -1;
    // ftruncate leaves the new bytes reading as zero, without writing them.
    int fd = fileno(f);
    if (fd < 0 || ftruncate(fd, (off_t)bytes) != 0) {
        fclose(f);
        remove(filename);
        return -EIO;
    }
    fclose(f);
    return 0;
}

// ============================================================================
// Identity
// ============================================================================

const char *image_get_filename(const image_t *image) {
    return image ? image->filename : NULL;
}

// ============================================================================
// The medium's parameters
// ============================================================================

void image_medium_clear(image_medium_t *m) {
    if (!m)
        return;
    free(m->name);
    free(m->key);
    free(m->instance);
    memset(m, 0, sizeof *m);
    m->laid_format = -1;
}

// strdup of a string that may be NULL; *ok goes false when it cannot be.
static char *dup_or_null(const char *s, bool *ok) {
    if (!s)
        return NULL;
    char *d = gs_strdup(s);
    if (!d)
        *ok = false;
    return d;
}

bool image_medium_of(const image_t *image, image_medium_t *out) {
    memset(out, 0, sizeof *out);
    out->laid_format = -1;
    if (!image)
        return false;
    bool ok = true;
    out->name = dup_or_null(image->filename, &ok);
    // The base's source: a restore that reuses it checks it is still the
    // same bytes.  A blank has none; one a consolidated restore rebuilt
    // without its file keeps the key of the source it continues, its delta
    // the whole disk.
    out->key = dup_or_null(image->source_key, &ok);
    out->whole = image->whole_in_delta;
    out->base_crc = image->base_crc;
    out->kind = (uint8_t)image->kind;
    out->writable = image->writable;
    // The geometry: the storage's own (a wrapper's prefix is not stored), so
    // the image can be built again with no base at all.
    out->sectors = (image->wrap_prefix ? image->wrap_storage_size : image->raw_size) / STORAGE_BLOCK_SIZE;
    out->tag_bytes = image->tag_bytes;
    out->units_in_file = image->units_in_file;
    // The wrapper as the attach built it: a restore wraps the disk the same
    // way without sniffing it (the prefix is never in the file).
    if (image->wrap_prefix)
        out->wrap = image->wrap_params;
    // The instance, so a restore reopens the same delta files: a writable
    // image's, or a read-only one's that is the disk itself (rebuilt with no
    // base); none for a read-only base's ghost scratch.
    if (image->instance_path && !image->ghost_instance)
        out->instance = dup_or_null(image->instance_path, &ok);
    out->generation = storage_generation(image->storage);
    // Two captures can share a size and a time stamp; a quick restore's probe
    // refuses another one before anything is torn down.
    out->capture_crc = image_capture_crc(image_capture((image_t *)image));
    out->laid_format = image->laid_format;
    if (!ok)
        image_medium_clear(out);
    return ok;
}

void image_checkpoint_storage(const image_t *image, checkpoint_t *checkpoint) {
    if (!image || !checkpoint)
        return;
    if (image->storage) {
        status_t rc = storage_checkpoint(image->storage, checkpoint);
        if (rc != STATUS_OK) {
            // A checkpoint missing this disk's blocks (or carrying a short
            // stream of them) must not replace a good one: failing the stream
            // is what keeps the consolidated .tmp from being renamed over it.
            LOG(0, "image_checkpoint: storage_checkpoint failed for %s (%d)",
                image->filename ? image->filename : "<unknown>", rc);
            checkpoint_set_error(checkpoint);
        }
    }
}

// The parameters, as one JSON blob, half of image_checkpoint
void image_checkpoint_header(const image_t *image, checkpoint_t *checkpoint) {
    if (!image || !checkpoint)
        return;
    image_medium_t m;
    value_t v = image_medium_of(image, &m) ? image_medium_value(&m) : val_none();
    image_medium_clear(&m);
    vbuf_t b = {0};
    if (v.kind == VK_MAP)
        value_format(&v, VFMT_JSON, &b);
    value_free(&v);
    if (!b.len || b.oom || b.len > UINT32_MAX) {
        vbuf_free(&b);
        checkpoint_set_error(checkpoint);
        return;
    }
    checkpoint_write_blob(checkpoint, b.p, (uint32_t)b.len, "image_medium");
    vbuf_free(&b);
}

// An image's parameters, then its storage
void image_checkpoint(const image_t *image, checkpoint_t *checkpoint) {
    // A quick checkpoint commits first, so the parameters name the commit
    // the storage's own record does.
    if (image && image_is_writable(image) && checkpoint && checkpoint_get_kind(checkpoint) == CHECKPOINT_KIND_QUICK &&
        storage_clear_rollback(image_get_storage(image)) != STATUS_OK)
        checkpoint_set_error(checkpoint);
    image_checkpoint_header(image, checkpoint);
    image_checkpoint_storage(image, checkpoint);
}
