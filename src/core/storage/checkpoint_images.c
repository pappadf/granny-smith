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
#include "log.h"
#include "media_ejected.h"
#include "object.h"
#include "source.h"
#include "status.h"
#include "storage.h"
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

// The longest string a media entry carries (an object path)
#define MEDIA_STRING_MAX CHECKPOINT_MAX_PATH

// === The description's media list ==========================================
//
// After the fixed description, the media section:
//   uint32_t n_images, then per attached image: its medium (a uint32_t
//            length and image_medium_encode's bytes) and the path of the
//            object whose block its storage is (its bay's image node);
//   uint32_t n_ejected, then per ejected medium: its medium.
// A string is a uint32_t length (counting its NUL; 0 for none) and the bytes.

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

static void gb_medium(growbuf_t *b, const image_medium_t *m) {
    size_t len = 0;
    uint8_t *data = image_medium_encode(m, &len);
    if (!data) {
        b->failed = true;
        return;
    }
    gb_u32(b, (uint32_t)len);
    gb_put(b, data, len);
    free(data);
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

static void rd_medium(reader_t *r, image_medium_t *m) {
    uint32_t n = 0;
    rd_get(r, &n, sizeof n);
    if (r->bad || n > r->left || image_medium_decode(r->p, n, m) != n) {
        image_medium_clear(m);
        r->bad = true;
        return;
    }
    r->p += n;
    r->left -= n;
}

void media_list_free(media_list_t *m) {
    if (!m)
        return;
    for (uint32_t i = 0; i < m->n_images; i++) {
        image_medium_clear(&m->images[i].m);
        free(m->images[i].block);
    }
    for (uint32_t i = 0; i < m->n_ejected; i++)
        image_medium_clear(&m->ejected[i]);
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
        rd_medium(&r, &m->images[i].m);
        m->images[i].block = rd_string(&r);
        if (!m->images[i].block)
            r.bad = true; // an attached image is held by some bay's image node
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
        rd_medium(&r, &m->ejected[i]);
    if (r.bad || r.left) {
        media_list_free(m);
        return NULL;
    }
    return m;
}

// The id of the file a consolidated checkpoint carries a read-only medium in:
// the same for the same disk, so two bays holding one disk share it.
static void medium_file_id(const image_medium_t *m, char *out, size_t n) {
    const char *who = m->key ? m->key : m->instance ? m->instance : m->name ? m->name : "";
    uint64_t h = 0xcbf29ce484222325ull; // FNV-1a
    for (const char *p = who; *p; p++)
        h = (h ^ (uint8_t)*p) * 0x100000001b3ull;
    snprintf(out, n, "medium.%016llx.%llu", (unsigned long long)h, (unsigned long long)m->sectors);
}

// === Saving =================================================================

struct media_save {
    bool consolidated;
    int n_ejected;
    image_t **ejected; // consolidated: reopened for the save, closed cleanly after it
    int n_files;
    image_t **files; // consolidated: the read-only disks to carry, one per file id
    char (*file_ids)[64];
};

// The attached images, counted or described: each with the path of the image
// node of the bay that holds it.
typedef struct {
    growbuf_t *b; // NULL: count (and, for a quick save, commit) only
    media_save_t *ms;
    uint32_t count;
} attached_walk_t;

static void attached_one(struct object *node, image_t *img, void *ud) {
    attached_walk_t *w = ud;
    w->count++;
    if (!w->b) {
        // A quick save commits the disk now, so the description records the
        // generation its block names (the block's own commit is then empty).
        if (!w->ms->consolidated && image_is_writable(img) &&
            storage_clear_rollback(image_get_storage(img)) != STATUS_OK) {
            out_printf("Error: cannot commit %s for the checkpoint\n",
                       image_get_filename(img) ? image_get_filename(img) : "(blank)");
            w->ms->n_files = -1;
        }
        return;
    }
    image_medium_t m;
    if (!image_medium_of(img, &m)) {
        w->b->failed = true;
        return;
    }
    char key[CHECKPOINT_PART_NAME_MAX];
    object_compute_path(node, key, sizeof key);
    gb_medium(w->b, &m);
    gb_string(w->b, key);
    // A consolidated checkpoint carries a read-only disk once, as a file
    if (w->ms->consolidated && !m.writable && w->ms->n_files >= 0) {
        char id[64];
        medium_file_id(&m, id, sizeof id);
        bool seen = false;
        for (int i = 0; i < w->ms->n_files && !seen; i++)
            seen = strcmp(w->ms->file_ids[i], id) == 0;
        if (!seen) {
            image_t **f = realloc(w->ms->files, (size_t)(w->ms->n_files + 1) * sizeof *f);
            char(*ids)[64] = f ? realloc(w->ms->file_ids, (size_t)(w->ms->n_files + 1) * sizeof *ids) : NULL;
            if (f)
                w->ms->files = f;
            if (ids)
                w->ms->file_ids = ids;
            if (!f || !ids)
                w->b->failed = true;
            else {
                f[w->ms->n_files] = img;
                snprintf(ids[w->ms->n_files], sizeof ids[0], "%s", id);
                w->ms->n_files++;
            }
        }
    }
    image_medium_clear(&m);
}

media_save_t *media_save_begin(config_t *cfg, checkpoint_t *cp, uint8_t **tail, size_t *tail_len) {
    *tail = NULL;
    *tail_len = 0;
    media_save_t *ms = calloc(1, sizeof *ms);
    if (!ms)
        return NULL;
    ms->consolidated = checkpoint_get_kind(cp) == CHECKPOINT_KIND_CONSOLIDATED;
    growbuf_t b = {0};
    // The attached images, in the tree's order, each with the bay that holds
    // it: a restore builds each and hands it to that bay before the blocks
    // load (media_restore_hold).
    attached_walk_t w = {.ms = ms};
    image_nodes_each(machine_object(), attached_one, &w);
    if (ms->n_files < 0)
        b.failed = true;
    ms->n_files = 0;
    gb_u32(&b, w.count);
    w = (attached_walk_t){.b = &b, .ms = ms};
    image_nodes_each(machine_object(), attached_one, &w);
    // The ejected media.  A quick save commits each one's delta (reopened at
    // its current state, committed, closed cleanly) and records the new
    // generation in its entry; a consolidated one keeps each open to carry
    // its disk (media_save_end).
    int n = ejected_count(cfg);
    if (ms->consolidated && n) {
        ms->ejected = calloc((size_t)n, sizeof *ms->ejected);
        if (!ms->ejected)
            b.failed = true;
    }
    gb_u32(&b, (uint32_t)n);
    for (int i = 0; i < n && !b.failed; ++i) {
        image_medium_t *e = ejected_at(cfg, i);
        image_t *img = ejected_open(cfg, i);
        if (!img) {
            out_printf("Error: the ejected disk %s (%s) will not reopen to be saved\n", e->name ? e->name : "?",
                       e->instance ? e->instance : "?");
            b.failed = true;
            break;
        }
        if (ms->consolidated) {
            ms->ejected[ms->n_ejected++] = img;
        } else {
            status_t rc = storage_clear_rollback(image_get_storage(img));
            e->generation = storage_generation(image_get_storage(img));
            image_close_clean(img);
            if (rc != STATUS_OK) {
                out_printf("Error: cannot commit the ejected disk %s for the checkpoint\n", e->name ? e->name : "?");
                b.failed = true;
                break;
            }
        }
        gb_medium(&b, e);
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
    bool write = cp && !checkpoint_has_error(cp);
    // Each read-only disk once, as the stream an image block would carry
    for (int i = 0; i < ms->n_files && write; ++i) {
        checkpoint_embedded_begin(cp, ms->file_ids[i]);
        image_checkpoint_storage(ms->files[i], cp);
        checkpoint_embedded_end(cp);
    }
    // Each ejected disk, a file of the checkpoint's own (it is no object's
    // block): "ejected.<i>", as the list names them
    for (int i = 0; i < ms->n_ejected; ++i) {
        if (write && !checkpoint_has_error(cp)) {
            char id[32];
            snprintf(id, sizeof id, "ejected.%d", i);
            checkpoint_embedded_begin(cp, id);
            image_checkpoint_storage(ms->ejected[i], cp);
            checkpoint_embedded_end(cp);
        }
        image_close_clean(ms->ejected[i]);
    }
    free(ms->ejected);
    free(ms->files);
    free(ms->file_ids);
    free(ms);
}

// === Restoring ==============================================================

// Build the image a medium names: a quick checkpoint's over its delta at the
// commit the checkpoint recorded, a consolidated one's afresh (over its base
// when that is still the same disk, else over none: the checkpoint carries
// the disk).  NULL, the checkpoint flagged, when it cannot be.
static image_t *entry_open(checkpoint_t *cp, const image_medium_t *m, bool *from_base) {
    bool consolidated = checkpoint_get_kind(cp) == CHECKPOINT_KIND_CONSOLIDATED;
    char err[512];
    image_t *img = image_medium_open(m, consolidated ? IMAGE_MEDIUM_FRESH : IMAGE_MEDIUM_AT_COMMIT,
                                     checkpoint_machine_dir(), from_base, err, sizeof err);
    if (!img) {
        out_printf("Error: cannot restore %s: %s\n", m->name ? m->name : "a blank disk", err);
        checkpoint_set_error(cp);
    }
    return img;
}

// Fill `img` from the file `id` the checkpoint carries its disk in.
static void fill_from_file(checkpoint_t *cp, image_t *img, const char *id, const char *what) {
    if (!checkpoint_embedded_open(cp, id)) {
        out_printf("Error: the checkpoint does not carry the disk %s\n", what);
        checkpoint_set_error(cp);
        return;
    }
    if (storage_restore_from_checkpoint(image_get_storage(img), cp) != STATUS_OK) {
        out_printf("Error: cannot restore the disk %s from the checkpoint\n", what);
        checkpoint_set_error(cp);
    }
    checkpoint_embedded_close(cp);
}

image_t *mac_checkpoint_restore_one_image(checkpoint_t *cp) {
    // What image_checkpoint_header wrote, then the storage
    uint32_t len = 0;
    uint8_t *data = checkpoint_read_blob(cp, 64 * 1024, &len, "image_medium");
    image_medium_t m;
    bool ok = data && image_medium_decode(data, len, &m) == len;
    free(data);
    if (!ok) {
        out_printf("Error: the checkpoint's image parameters are corrupt\n");
        checkpoint_set_error(cp);
        return NULL;
    }
    image_t *img = checkpoint_has_error(cp) ? NULL : entry_open(cp, &m, NULL);
    if (img && storage_restore_from_checkpoint(image_get_storage(img), cp) != STATUS_OK) {
        out_printf("Error: storage_restore_from_checkpoint failed for %s\n", m.name ? m.name : "<unnamed>");
        checkpoint_set_error(cp);
    }
    image_medium_clear(&m);
    return img;
}

void media_restore_hold(config_t *cfg, checkpoint_t *cp, const media_list_t *ml) {
    if (!ml)
        return;
    bool consolidated = checkpoint_get_kind(cp) == CHECKPOINT_KIND_CONSOLIDATED;
    // The attached images: each built as the description names it and handed
    // to the bay whose image node its entry names.  A writable one's storage
    // is that node's block, loaded with the others (image_class.c); a
    // read-only one rebuilt without its base is filled here from the file
    // the checkpoint carries it in.
    for (uint32_t i = 0; i < ml->n_images && !checkpoint_has_error(cp); ++i) {
        const media_entry_t *e = &ml->images[i];
        const char *what = e->m.name ? e->m.name : "(blank)";
        struct object *node = image_object_at(e->block);
        if (!node) {
            out_printf("Error: the checkpoint's medium %s is in %s, which this machine does not have\n", what,
                       e->block);
            checkpoint_set_error(cp);
            break;
        }
        bool from_base = false;
        image_t *img = entry_open(cp, &e->m, &from_base);
        if (!img)
            break;
        if (consolidated && !e->m.writable && !from_base) {
            char id[64];
            medium_file_id(&e->m, id, sizeof id);
            fill_from_file(cp, img, id, what);
        }
        if (checkpoint_has_error(cp) || !image_node_hold(node, img)) {
            if (!checkpoint_has_error(cp))
                out_printf("Error: %s cannot take the checkpoint's medium %s\n", e->block, what);
            checkpoint_set_error(cp);
            image_close(img);
            break;
        }
    }
    // The ejected media, each brought to the checkpoint's state and listed on
    // the machine, so an insert continues it: a quick checkpoint's delta
    // rolled back to the commit it recorded, a consolidated one's built
    // afresh and filled from its file (a new instance, recorded in its entry).
    for (uint32_t i = 0; i < ml->n_ejected && !checkpoint_has_error(cp); ++i) {
        const image_medium_t *e = &ml->ejected[i];
        bool from_base = false;
        image_t *img = entry_open(cp, e, &from_base);
        if (!img)
            break;
        image_medium_t now;
        bool ok = image_medium_copy(&now, e);
        if (ok && consolidated) {
            char id[32];
            snprintf(id, sizeof id, "ejected.%u", i);
            fill_from_file(cp, img, id, e->name ? e->name : "(blank)");
            // The new instance and its generation.  A disk rebuilt without its
            // base is no longer that file plus a delta: no insert matches it.
            free(now.instance);
            now.instance = image_path(img) ? strdup(image_path(img)) : NULL;
            now.generation = storage_generation(image_get_storage(img));
            if (!from_base) {
                free(now.key);
                now.key = NULL;
            }
            ok = now.instance != NULL;
        }
        if (!checkpoint_has_error(cp) && (!ok || !ejected_add(cfg, &now)))
            checkpoint_set_error(cp);
        image_medium_clear(&now);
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

// Probe one medium of a quick checkpoint
static void probe_one(checkpoint_t *cp, const image_medium_t *e) {
    const char *what = e->name ? e->name : "a blank disk";
    if (e->key && e->name) {
        // The disk is the base plus the saved delta: the base must be there
        // and be the same bytes.  Opened read-only, which touches no delta.
        image_t *img = image_open_kind(e->name, &(image_open_opts_t){.kind = (image_kind_t)e->kind}, NULL, 0);
        if (!img) {
            out_printf("Error: the checkpoint's image %s is gone\n", e->name);
            checkpoint_set_error(cp);
        } else if (!image_get_source_key(img) || !source_key_same_source(e->key, image_get_source_key(img))) {
            out_printf("Error: %s is not the image the checkpoint was saved with (it was %s, it is now %s)\n", e->name,
                       e->key, image_get_source_key(img) ? image_get_source_key(img) : "?");
            checkpoint_set_error(cp);
        } else if (e->capture_crc != image_capture_crc(image_capture(img))) {
            out_printf("Error: %s: the disk's bit-level capture is not the one the checkpoint was saved with "
                       "(CRC %08X, now %08X)\n",
                       e->name, e->capture_crc, image_capture_crc(image_capture(img)));
            checkpoint_set_error(cp);
        }
        image_close(img);
    }
    bool reuses_delta = e->writable || !e->key;
    if (checkpoint_has_error(cp) || !reuses_delta)
        return;
    if (!e->instance || !file_exists(e->instance, ".delta") || !file_exists(e->instance, ".journal")) {
        out_printf("Error: the changes the checkpoint made to %s (%s.delta) are gone\n", what,
                   e->instance ? e->instance : "?");
        checkpoint_set_error(cp);
        return;
    }
    // The delta must still be at the commit the checkpoint made: a later
    // quick save has committed it since, or this one was never reached.
    char path[CHECKPOINT_MAX_PATH + 16];
    snprintf(path, sizeof path, "%s.delta", e->instance);
    uint64_t gen = 0;
    if (e->writable && (storage_peek_generation(path, &gen) != STATUS_OK || gen != e->generation)) {
        out_printf("Error: the checkpoint is stale: %s has been committed since it was saved (its delta is at commit "
                   "%llu, the checkpoint's is %llu)\n",
                   what, (unsigned long long)gen, (unsigned long long)e->generation);
        checkpoint_set_error(cp);
    }
}

bool mac_checkpoint_probe_images(checkpoint_t *cp, const media_list_t *m) {
    if (!m || checkpoint_get_kind(cp) == CHECKPOINT_KIND_CONSOLIDATED)
        return !checkpoint_has_error(cp); // a consolidated checkpoint carries its disks
    // The attached media, then the ejected ones
    for (uint32_t i = 0; i < m->n_images && !checkpoint_has_error(cp); ++i)
        probe_one(cp, &m->images[i].m);
    for (uint32_t i = 0; i < m->n_ejected && !checkpoint_has_error(cp); ++i)
        probe_one(cp, &m->ejected[i]);
    return !checkpoint_has_error(cp);
}
