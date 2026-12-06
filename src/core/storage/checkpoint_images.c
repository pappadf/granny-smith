// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint_images.c
// A machine's media in its checkpoint -- see checkpoint_images.h.

#include "checkpoint_images.h"
#include "out.h"

#include "checkpoint.h"
#include "checkpoint_machine.h"
#include "image.h"
#include "image_capture.h"
#include "image_class.h"
#include "image_kind.h"
#include "image_wrap.h"
#include "log.h"
#include "media_ejected.h"
#include "object.h"
#include "source.h"
#include "status.h"
#include "storage.h"
#include "storage_util.h"
#include "system.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The most attached and ejected media a description may list: bounds on
// counts read from the file.
#define ATTACHED_MAX 64
#define EJECTED_MAX  1024

LOG_USE_CATEGORY_NAME("ckpt")

// The longest string a media entry carries (a path, a source key)
#define MEDIA_STRING_MAX CHECKPOINT_MAX_PATH

// === The description's media list ==========================================
//
// After the fixed description, the media section:
//   uint32_t n_images, then per attached image: its entry and the path of the
//            object whose block its storage is (its bay's image node);
//   uint32_t n_ejected, then per ejected medium: its entry.
// An entry: string name, uint8_t flags, uint8_t kind, uint64_t raw_size,
// string instance, string source key, uint32_t capture crc; a string is
// uint32_t length (counting its NUL; 0 for none) and the bytes.

typedef struct {
    uint8_t *data;
    size_t len, cap;
    bool failed;
} growbuf_t;

static void gb_put(growbuf_t *b, const void *p, size_t n) {
    if (b->failed)
        return;
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 1024;
        while (cap < b->len + n)
            cap *= 2;
        uint8_t *d = realloc(b->data, cap);
        if (!d) {
            b->failed = true;
            return;
        }
        b->data = d;
        b->cap = cap;
    }
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

static void gb_u32(growbuf_t *b, uint32_t v) {
    gb_put(b, &v, sizeof v);
}

static void gb_string(growbuf_t *b, const char *s) {
    uint32_t n = (s && *s) ? (uint32_t)strlen(s) + 1 : 0;
    gb_u32(b, n);
    if (n)
        gb_put(b, s, n);
}

static void gb_entry(growbuf_t *b, const image_t *img) {
    image_description_t d;
    image_describe(img, &d);
    gb_string(b, d.filename);
    gb_put(b, &d.flags, sizeof d.flags);
    gb_put(b, &d.kind, sizeof d.kind);
    gb_put(b, &d.raw_size, sizeof d.raw_size);
    gb_string(b, d.instance);
    gb_string(b, d.source_key);
    gb_put(b, &d.capture_crc, sizeof d.capture_crc);
}

// A bounded reader over the media section
typedef struct {
    const uint8_t *p;
    size_t left;
    bool bad;
} reader_t;

static void rd_get(reader_t *r, void *out, size_t n) {
    if (r->bad || n > r->left) {
        r->bad = true;
        memset(out, 0, n);
        return;
    }
    memcpy(out, r->p, n);
    r->p += n;
    r->left -= n;
}

static char *rd_string(reader_t *r) {
    uint32_t n = 0;
    rd_get(r, &n, sizeof n);
    if (r->bad || n == 0)
        return NULL;
    if (n > MEDIA_STRING_MAX || n > r->left) {
        r->bad = true;
        return NULL;
    }
    char *s = malloc(n);
    if (!s) {
        r->bad = true;
        return NULL;
    }
    memcpy(s, r->p, n);
    s[n - 1] = '\0'; // terminated whatever the file says
    r->p += n;
    r->left -= n;
    return s;
}

static void rd_entry(reader_t *r, media_entry_t *e) {
    e->name = rd_string(r);
    rd_get(r, &e->flags, sizeof e->flags);
    rd_get(r, &e->kind, sizeof e->kind);
    if (e->kind >= IMAGE_KIND_COUNT)
        r->bad = true;
    rd_get(r, &e->raw_size, sizeof e->raw_size);
    e->instance = rd_string(r);
    e->key = rd_string(r);
    rd_get(r, &e->capture_crc, sizeof e->capture_crc);
}

static void entry_free(media_entry_t *e) {
    free(e->name);
    free(e->instance);
    free(e->key);
    free(e->block);
    memset(e, 0, sizeof *e);
}

void media_list_free(media_list_t *m) {
    if (!m)
        return;
    for (uint32_t i = 0; i < m->n_images; i++)
        entry_free(&m->images[i]);
    for (uint32_t i = 0; i < m->n_ejected; i++)
        entry_free(&m->ejected[i]);
    free(m->images);
    free(m->ejected);
    free(m);
}

media_list_t *media_list_parse(const uint8_t *data, size_t len) {
    reader_t r = {.p = data, .left = len};
    media_list_t *m = calloc(1, sizeof *m);
    if (!m)
        return NULL;
    uint32_t n = 0;
    rd_get(&r, &n, sizeof n);
    if (!r.bad && n > ATTACHED_MAX)
        r.bad = true;
    if (!r.bad && n) {
        m->images = calloc(n, sizeof *m->images);
        r.bad = !m->images;
    }
    for (uint32_t i = 0; i < n && !r.bad; i++, m->n_images++) {
        rd_entry(&r, &m->images[i]);
        m->images[i].block = rd_string(&r);
        if (!m->images[i].block)
            r.bad = true; // an attached image's storage is some object's block
    }
    n = 0;
    rd_get(&r, &n, sizeof n);
    if (!r.bad && n > EJECTED_MAX)
        r.bad = true;
    if (!r.bad && n) {
        m->ejected = calloc(n, sizeof *m->ejected);
        r.bad = !m->ejected;
    }
    for (uint32_t i = 0; i < n && !r.bad; i++, m->n_ejected++)
        rd_entry(&r, &m->ejected[i]);
    if (r.bad || r.left) {
        media_list_free(m);
        return NULL;
    }
    return m;
}

// === Saving =================================================================

// The attached images, counted or described: each with the path of the image
// node of the bay that holds it, whose block its storage is.
typedef struct {
    growbuf_t *b; // NULL: count only
    uint32_t count;
} attached_walk_t;

static void attached_one(struct object *node, image_t *img, void *ud) {
    attached_walk_t *w = ud;
    w->count++;
    if (!w->b)
        return;
    char key[CHECKPOINT_PART_NAME_MAX];
    object_compute_path(node, key, sizeof key);
    gb_entry(w->b, img);
    gb_string(w->b, key);
}

struct media_save {
    int n_ejected;
    image_t **ejected; // reopened for the save, closed cleanly after it
};

media_save_t *media_save_begin(config_t *cfg, uint8_t **tail, size_t *tail_len) {
    *tail = NULL;
    *tail_len = 0;
    media_save_t *ms = calloc(1, sizeof *ms);
    if (!ms)
        return NULL;
    growbuf_t b = {0};
    // The attached images, in the tree's order, each with the bay that holds
    // it: a restore opens each and hands it to that bay before the blocks
    // load (media_restore_hold).
    attached_walk_t w = {0};
    image_nodes_each(machine_object(), attached_one, &w);
    gb_u32(&b, w.count);
    w = (attached_walk_t){.b = &b};
    image_nodes_each(machine_object(), attached_one, &w);
    // The ejected media, each reopened at its current state to be described
    // and saved as an attached image is (a quick save commits it).
    ms->n_ejected = ejected_count(cfg);
    ms->ejected = ms->n_ejected ? calloc((size_t)ms->n_ejected, sizeof *ms->ejected) : NULL;
    if (ms->n_ejected && !ms->ejected)
        b.failed = true;
    gb_u32(&b, (uint32_t)ms->n_ejected);
    for (int i = 0; i < ms->n_ejected && !b.failed; ++i) {
        ms->ejected[i] = ejected_open(cfg, i);
        if (!ms->ejected[i]) {
            out_printf("Error: the ejected disk %s (%s) will not reopen to be saved\n", ejected_at(cfg, i)->name,
                       ejected_at(cfg, i)->instance);
            b.failed = true;
            break;
        }
        gb_entry(&b, ms->ejected[i]);
    }
    if (b.failed) {
        free(b.data);
        media_save_end(ms, NULL);
        return NULL;
    }
    *tail = b.data;
    *tail_len = b.len;
    return ms;
}

void media_save_end(media_save_t *ms, checkpoint_t *cp) {
    if (!ms)
        return;
    for (int i = 0; i < ms->n_ejected; ++i) {
        if (!ms->ejected[i])
            continue;
        // Each ejected medium's storage is a file of the checkpoint's own
        // (it is no object's block): "ejected.<i>", as the list names them.
        if (cp && !checkpoint_has_error(cp)) {
            char id[32];
            snprintf(id, sizeof id, "ejected.%d", i);
            checkpoint_embedded_begin(cp, id);
            image_checkpoint_storage(ms->ejected[i], cp);
            checkpoint_embedded_end(cp);
        }
        image_close_clean(ms->ejected[i]);
    }
    free(ms->ejected);
    free(ms);
}

// === Restoring ==============================================================

// Whether the base image at `path` is there to open: through the same path
// opener the image itself is opened with, so a disk inside an archive
// (/opfs/upload/disks.zip/System.dsk) is found.  access() asks the host,
// which has no such file, and the restore then tried to create one inside
// the archive and printed a false "cannot recreate the missing base" over a
// restore that went on to succeed (S1018-32).
static bool base_present(const char *path) {
    int err = 0;
    source_t *s = source_open_path(path, GS_FORK_DATA, &err);
    if (!s)
        return false;
    source_release(s);
    return true;
}

// Open the image an entry names, as the kind it was saved as.  NULL (the
// checkpoint flagged) when it cannot be.  Its storage is restored by the
// caller.
static image_t *entry_open_medium(checkpoint_t *cp, const media_entry_t *e) {
    const char *name = e->name;
    uint8_t flags = e->flags;
    bool writable = (flags & IMAGE_CKPT_WRITABLE) != 0;
    uint8_t kind = e->kind;
    uint64_t raw_size = e->raw_size;
    const char *instance_path = e->instance;
    const char *saved_key = e->key;
    image_t *img = NULL;
    if (name) {
        // Consolidated checkpoints carry the raw image bytes inline; quick
        // checkpoints reference the on-disk file and just need it reopened.  The
        // base is reopened as the kind it was saved as, so a ProFile restores
        // at its 532-byte block and a CD read-only.
        bool consolidated = checkpoint_get_kind(cp) == CHECKPOINT_KIND_CONSOLIDATED;
        if (raw_size > 0 && consolidated && !base_present(name)) {
            // A consolidated checkpoint carries every block inline and the
            // restore below writes them all into a fresh delta, so the base
            // file's CONTENT is never read through — it only has to exist so
            // the opener can probe the geometry.  Materialise it only when
            // nothing is there: an existing file is left alone, whatever its
            // size (a DiskCopy base is legitimately 84 bytes larger than its
            // logical raw_size), and a mismatched geometry is caught by
            // storage_restore_from_checkpoint's own check.  A .dmg is
            // recreated as UDIF (a few KB of zero run).  raw_size is the
            // disk's data bytes; a ProFile's file holds its tags in-band too
            // (image_kind_file_bytes).
            uint64_t file_bytes = image_kind_file_bytes((image_kind_t)kind, raw_size);
            int rc = path_has_ext(name, ".dmg") ? image_create_empty_udif(name, file_bytes)
                                                : image_create_empty(name, file_bytes);
            // The open below then fails and flags the checkpoint; this says why.
            if (rc != 0)
                out_printf("Error: cannot recreate the missing base %s while restoring checkpoint\n", name);
        }
        image_open_opts_t o = {.kind = (image_kind_t)kind, .writable = writable};
        if (writable && !consolidated && instance_path && instance_path[0])
            o.instance = instance_path; // the same delta files
        else if (writable)
            o.delta_dir = checkpoint_machine_dir(); // a fresh instance
        img = image_open_kind(name, &o, NULL, 0);
        if (!img) {
            out_printf("Error: image_open failed for %s while restoring checkpoint\n", name);
            checkpoint_set_error(cp);
        } else if (!consolidated && saved_key && saved_key[0] && image_get_source_key(img) &&
                   !source_key_same_source(saved_key, image_get_source_key(img))) {
            // A quick checkpoint's disk is the base plus the saved delta: on
            // other base bytes the delta would apply to the wrong disk.  (A
            // consolidated one carries every block, so its base is not read.)
            out_printf("Error: %s is not the image the checkpoint was saved with (it was %s, it is now %s)\n", name,
                       saved_key, image_get_source_key(img));
            checkpoint_set_error(cp);
        }
    } else if (raw_size > 0 && !checkpoint_has_error(cp)) {
        // A blank image (no base file: a blank ProFile).  A quick checkpoint
        // reopens its delta; a consolidated one refills a fresh blank one.
        bool quick = checkpoint_get_kind(cp) != CHECKPOINT_KIND_CONSOLIDATED;
        if (kind != IMAGE_KIND_NONE && raw_size % 512 == 0)
            img = image_create_blank_kind((image_kind_t)kind, raw_size / 512,
                                          quick && instance_path && instance_path[0] ? instance_path : NULL);
        if (!img) {
            out_printf("Error: cannot recreate a blank %s image while restoring checkpoint\n",
                       image_kind_name((image_kind_t)kind));
            checkpoint_set_error(cp);
        }
    }
    return img;
}

// entry_open_medium, then its storage from the stream `cp` is positioned at,
// and the wrapper again (as the image object's load does: image_class.c).
static image_t *entry_open(checkpoint_t *cp, const media_entry_t *e) {
    image_t *img = entry_open_medium(cp, e);
    if (img && !checkpoint_has_error(cp) && storage_restore_from_checkpoint(image_get_storage(img), cp) != STATUS_OK) {
        out_printf("Error: storage_restore_from_checkpoint failed for %s\n", e->name ? e->name : "<unnamed>");
        checkpoint_set_error(cp);
    }
    if (img && (e->flags & IMAGE_CKPT_WRAPPED) && !checkpoint_has_error(cp) &&
        image_wrap_volume(img) <= IMAGE_WRAP_NONE) {
        out_printf("Error: cannot re-wrap volume %s while restoring checkpoint\n", e->name);
        checkpoint_set_error(cp);
    }
    return img;
}

image_t *mac_checkpoint_restore_one_image(checkpoint_t *cp) {
    // What image_checkpoint_header wrote, then the storage
    media_entry_t e = {0};
    e.name = checkpoint_read_string(cp, CHECKPOINT_MAX_PATH, "image path");
    system_read_checkpoint_data(cp, &e.flags, sizeof e.flags);
    system_read_checkpoint_data(cp, &e.kind, sizeof e.kind);
    if (e.kind >= IMAGE_KIND_COUNT) {
        out_printf("Error: image kind %u in the checkpoint is not one this build knows\n", (unsigned)e.kind);
        checkpoint_set_error(cp);
        e.kind = IMAGE_KIND_NONE;
    }
    system_read_checkpoint_data(cp, &e.raw_size, sizeof e.raw_size);
    e.instance = checkpoint_read_string(cp, CHECKPOINT_MAX_PATH, "image instance path");
    e.key = checkpoint_read_string(cp, CHECKPOINT_MAX_PATH, "image source key");
    system_read_checkpoint_data(cp, &e.capture_crc, sizeof e.capture_crc);
    image_t *img = checkpoint_has_error(cp) ? NULL : entry_open(cp, &e);
    entry_free(&e);
    return img;
}

void media_restore_hold(config_t *cfg, checkpoint_t *cp, const media_list_t *m) {
    if (!m)
        return;
    // The attached images: each opened as the description names it and handed
    // to the bay whose image node its entry names.  Its storage is that
    // node's block, loaded with the others (image_class.c).
    for (uint32_t i = 0; i < m->n_images && !checkpoint_has_error(cp); ++i) {
        const media_entry_t *e = &m->images[i];
        const char *path = e->block;
        struct object *node = image_object_at(path);
        if (!node) {
            out_printf("Error: the checkpoint's medium %s is in %s, which this machine does not have\n",
                       e->name ? e->name : "(blank)", path);
            checkpoint_set_error(cp);
            break;
        }
        image_t *img = entry_open_medium(cp, e);
        if (!img)
            break;
        image_set_restore_wrap(img, (e->flags & IMAGE_CKPT_WRAPPED) != 0);
        if (checkpoint_has_error(cp) || !image_node_hold(node, img)) {
            if (!checkpoint_has_error(cp))
                out_printf("Error: %s cannot take the checkpoint's medium %s\n", path, e->name ? e->name : "(blank)");
            checkpoint_set_error(cp);
            image_close(img);
            break;
        }
    }
    // The ejected media: each opened as an attached image is -- a quick
    // checkpoint's delta reopened and rolled back to the checkpoint's commit,
    // a consolidated one's built afresh from the base and the saved blocks --
    // then closed cleanly and listed on the machine, so an insert continues it.
    for (uint32_t i = 0; i < m->n_ejected && !checkpoint_has_error(cp); ++i) {
        char id[32];
        snprintf(id, sizeof id, "ejected.%u", i);
        if (!checkpoint_embedded_open(cp, id)) {
            out_printf("Error: the checkpoint does not carry the ejected disk %s\n",
                       m->ejected[i].name ? m->ejected[i].name : "(blank)");
            checkpoint_set_error(cp);
            break;
        }
        image_t *img = entry_open(cp, &m->ejected[i]);
        checkpoint_embedded_close(cp);
        if (!img)
            continue;
        if (!checkpoint_has_error(cp) &&
            !ejected_add(cfg, m->ejected[i].name, image_get_source_key(img), image_get_kind(img), image_path(img)))
            checkpoint_set_error(cp);
        image_close_clean(img);
    }
}

// === The probe ==============================================================

// Whether a file exists at "<stem><suffix>"
static bool file_exists(const char *stem, const char *suffix) {
    char path[CHECKPOINT_MAX_PATH + 16];
    snprintf(path, sizeof path, "%s%s", stem, suffix);
    FILE *f = fopen(path, "rb");
    if (f)
        fclose(f);
    return f != NULL;
}

// Probe one list of media
static bool probe_list(checkpoint_t *cp, const media_entry_t *list, uint32_t count) {
    bool quick = checkpoint_get_kind(cp) != CHECKPOINT_KIND_CONSOLIDATED;
    for (uint32_t i = 0; i < count && !checkpoint_has_error(cp); ++i) {
        const media_entry_t *e = &list[i];
        bool writable = (e->flags & IMAGE_CKPT_WRITABLE) != 0;
        bool reuses_delta = quick && writable && e->instance && e->instance[0];
        if (e->name && quick) {
            // A quick checkpoint's disk is the base plus the saved delta: the
            // base must be there and be the same bytes.  Opened read-only,
            // which touches no delta.
            image_t *img = image_open_kind(e->name, &(image_open_opts_t){.kind = (image_kind_t)e->kind}, NULL, 0);
            if (!img) {
                out_printf("Error: the checkpoint's image %s is gone\n", e->name);
                checkpoint_set_error(cp);
            } else if (e->key && e->key[0] && image_get_source_key(img) &&
                       !source_key_same_source(e->key, image_get_source_key(img))) {
                out_printf("Error: %s is not the image the checkpoint was saved with (it was %s, it is now %s)\n",
                           e->name, e->key, image_get_source_key(img));
                checkpoint_set_error(cp);
            } else if (e->capture_crc != image_capture_crc(image_capture(img))) {
                out_printf("Error: %s: the disk's bit-level capture is not the one the checkpoint was saved with "
                           "(CRC %08X, now %08X)\n",
                           e->name, e->capture_crc, image_capture_crc(image_capture(img)));
                checkpoint_set_error(cp);
            }
            image_close(img);
        }
        if (!checkpoint_has_error(cp) && reuses_delta &&
            (!file_exists(e->instance, ".delta") || !file_exists(e->instance, ".journal"))) {
            out_printf("Error: the changes the checkpoint made to %s (%s.delta) are gone\n",
                       e->name ? e->name : "a blank disk", e->instance);
            checkpoint_set_error(cp);
        }
    }
    return !checkpoint_has_error(cp);
}

bool mac_checkpoint_probe_images(checkpoint_t *cp, const media_list_t *m) {
    if (!m)
        return !checkpoint_has_error(cp);
    // The attached media, then the ejected ones
    return probe_list(cp, m->images, m->n_images) && probe_list(cp, m->ejected, m->n_ejected);
}
