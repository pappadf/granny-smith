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
#include "json_value.h"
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

// The id of the file a consolidated checkpoint carries a read-only medium in:
// the same for the same disk, so two bays holding one disk share it.
static void medium_file_id(const image_medium_t *m, char *out, size_t n) {
    const char *who = m->key ? m->key : m->instance ? m->instance : m->name ? m->name : "";
    uint64_t h = 0xcbf29ce484222325ull; // FNV-1a
    for (const char *p = who; *p; p++)
        h = (h ^ (uint8_t)*p) * 0x100000001b3ull;
    snprintf(out, n, "medium.%016llx.%llu", (unsigned long long)h, (unsigned long long)m->sectors);
}

// Every image entry of a description, with its path, in the tree's order.
typedef void (*image_entry_fn)(const char *path, desc_node_t *n, void *ud);
struct entries_walk {
    image_entry_fn fn;
    void *ud;
};
static void entries_visit(desc_node_t *n, const char *path, void *ud) {
    struct entries_walk *w = ud;
    if (strcmp(desc_class(n), "image") == 0)
        w->fn(path, n, w->ud);
}
static void image_entries_each(const machine_desc_t *d, image_entry_fn fn, void *ud) {
    struct entries_walk w = {.fn = fn, .ud = ud};
    desc_walk(d, entries_visit, &w);
}

// === Saving =================================================================

struct media_save {
    bool consolidated;
    bool failed;
    machine_desc_t *desc;
    int n_ejected;
    image_t **ejected; // consolidated: reopened for the save, closed cleanly after it
    int n_files;
    image_t **files; // consolidated: the read-only disks to carry, one per file id
    char (*file_ids)[64];
};

// One attached image: committed (a quick save), its entry brought up to
// date, and a read-only one noted for a consolidated checkpoint to carry.
static void attached_one(struct object *node, image_t *img, void *ud) {
    media_save_t *ms = ud;
    if (ms->failed)
        return;
    // A quick save commits the disk now, so its entry records the generation
    // its block names (the block's own commit is then empty).
    if (!ms->consolidated && image_is_writable(img) && storage_clear_rollback(image_get_storage(img)) != STATUS_OK) {
        out_printf("Error: cannot commit %s for the checkpoint\n",
                   image_get_filename(img) ? image_get_filename(img) : "(blank)");
        ms->failed = true;
        return;
    }
    image_medium_t m;
    if (!image_medium_of(img, &m)) {
        ms->failed = true;
        return;
    }
    char path[DESC_PATH_MAX];
    object_compute_path(node, path, sizeof path);
    desc_node_t *e = desc_ensure(ms->desc, path);
    if (!e) {
        image_medium_clear(&m);
        ms->failed = true;
        return;
    }
    desc_set_class(e, "image");
    desc_set_params(e, image_medium_value(&m));
    // A consolidated checkpoint carries a read-only disk once, as a file
    if (ms->consolidated && !m.writable) {
        char id[64];
        medium_file_id(&m, id, sizeof id);
        bool seen = false;
        for (int i = 0; i < ms->n_files && !seen; i++)
            seen = strcmp(ms->file_ids[i], id) == 0;
        if (!seen) {
            image_t **f = realloc(ms->files, (size_t)(ms->n_files + 1) * sizeof *f);
            if (f)
                ms->files = f;
            char(*ids)[64] = f ? realloc(ms->file_ids, (size_t)(ms->n_files + 1) * sizeof *ids) : NULL;
            if (ids)
                ms->file_ids = ids;
            if (!f || !ids)
                ms->failed = true;
            else {
                f[ms->n_files] = img;
                snprintf(ids[ms->n_files], sizeof ids[0], "%s", id);
                ms->n_files++;
            }
        }
    }
    image_medium_clear(&m);
}

struct paths {
    char (*path)[DESC_PATH_MAX];
    int n;
};
static void collect_path(const char *path, desc_node_t *n, void *ud) {
    (void)n;
    struct paths *p = ud;
    char(*q)[DESC_PATH_MAX] = realloc(p->path, (size_t)(p->n + 1) * sizeof *q);
    if (!q)
        return;
    p->path = q;
    snprintf(p->path[p->n++], DESC_PATH_MAX, "%s", path);
}

media_save_t *media_save_begin(config_t *cfg, checkpoint_t *cp) {
    media_save_t *ms = calloc(1, sizeof *ms);
    if (!ms)
        return NULL;
    ms->consolidated = checkpoint_get_kind(cp) == CHECKPOINT_KIND_CONSOLIDATED;
    ms->desc = cfg->desc;
    // The attached images, each with the bay that holds it, as entries
    // written now
    struct paths p = {0};
    image_entries_each(cfg->desc, collect_path, &p);
    for (int i = 0; i < p.n; i++)
        desc_remove(cfg->desc, p.path[i]);
    free(p.path);
    image_nodes_each(machine_object(), attached_one, ms);
    // The ejected media.  A quick save commits each one's delta (reopened at
    // its current state, committed, closed cleanly) and records the new
    // generation in its entry; a consolidated one keeps each open to carry
    // its disk (media_save_end).
    int n = ejected_count(cfg->desc);
    if (ms->consolidated && n) {
        ms->ejected = calloc((size_t)n, sizeof *ms->ejected);
        if (!ms->ejected)
            ms->failed = true;
    }
    for (int i = 0; i < n && !ms->failed; ++i) {
        image_medium_t e;
        image_t *img = ejected_get(cfg->desc, i, &e) ? ejected_open(cfg->desc, i) : NULL;
        if (!img) {
            out_printf("Error: the ejected disk %s (%s) will not reopen to be saved\n", e.name ? e.name : "?",
                       e.instance ? e.instance : "?");
            ms->failed = true;
        } else if (ms->consolidated) {
            ms->ejected[ms->n_ejected++] = img;
        } else {
            status_t rc = storage_clear_rollback(image_get_storage(img));
            e.generation = storage_generation(image_get_storage(img));
            image_close_clean(img);
            if (rc != STATUS_OK || !ejected_set(cfg->desc, i, &e)) {
                out_printf("Error: cannot commit the ejected disk %s for the checkpoint\n", e.name ? e.name : "?");
                ms->failed = true;
            }
        }
        image_medium_clear(&e);
    }
    if (ms->failed) {
        media_save_end(ms, NULL);
        return NULL;
    }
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
    // block): "ejected.<i>", as the list numbers them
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
    // What image_checkpoint_header wrote (the parameters as JSON), then the
    // storage
    uint32_t len = 0;
    char *data = (char *)checkpoint_read_blob(cp, 64 * 1024, &len, "image_medium");
    char *text = data ? malloc((size_t)len + 1) : NULL;
    value_t v = val_none();
    image_medium_t m;
    bool ok = false;
    if (text) {
        memcpy(text, data, len);
        text[len] = '\0';
        char why[128];
        ok = strlen(text) == len && json_value_parse(text, &v, why, sizeof why) && image_medium_from_value(&v, &m);
    }
    value_free(&v);
    free(text);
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

image_t *media_restore_image(checkpoint_t *cp, const image_medium_t *m, const char *path) {
    const char *what = m->name ? m->name : "(blank)";
    bool from_base = false;
    image_t *img = entry_open(cp, m, &from_base);
    if (!img)
        return NULL;
    // A read-only one rebuilt without its base is filled from the file the
    // checkpoint carries it in
    if (checkpoint_get_kind(cp) == CHECKPOINT_KIND_CONSOLIDATED && !m->writable && !from_base) {
        char id[64];
        medium_file_id(m, id, sizeof id);
        fill_from_file(cp, img, id, what);
    }
    if (checkpoint_has_error(cp)) {
        out_printf("Error: %s cannot take the checkpoint's medium %s\n", path, what);
        image_close(img);
        return NULL;
    }
    return img;
}

void media_restore_ejected(machine_desc_t *d, checkpoint_t *cp) {
    bool consolidated = checkpoint_get_kind(cp) == CHECKPOINT_KIND_CONSOLIDATED;
    int n = ejected_count(d);
    for (int i = 0; i < n && !checkpoint_has_error(cp); ++i) {
        image_medium_t e;
        if (!ejected_get(d, i, &e)) {
            checkpoint_set_error(cp);
            break;
        }
        bool from_base = false;
        image_t *img = entry_open(cp, &e, &from_base);
        if (img && consolidated) {
            char id[32];
            snprintf(id, sizeof id, "ejected.%d", i);
            fill_from_file(cp, img, id, e.name ? e.name : "(blank)");
            // The new instance and its generation.  A disk rebuilt without its
            // base is no longer that file plus a delta: no insert matches it.
            free(e.instance);
            e.instance = image_path(img) ? strdup(image_path(img)) : NULL;
            e.generation = storage_generation(image_get_storage(img));
            if (!from_base) {
                free(e.key);
                e.key = NULL;
            }
            if (!e.instance || !ejected_set(d, i, &e))
                checkpoint_set_error(cp);
        }
        image_medium_clear(&e);
        if (img)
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

struct probe_walk {
    checkpoint_t *cp;
    bool quick;
};

static void probe_entry(const char *path, desc_node_t *n, void *ud) {
    struct probe_walk *w = ud;
    image_medium_t m;
    if (checkpoint_has_error(w->cp))
        return;
    if (!image_medium_from_value(desc_params(n), &m)) {
        out_printf("Error: the checkpoint's medium at %s is malformed\n", path);
        checkpoint_set_error(w->cp);
        return;
    }
    if (w->quick)
        probe_one(w->cp, &m);
    image_medium_clear(&m);
}

bool media_probe(checkpoint_t *cp, const machine_desc_t *d) {
    struct probe_walk w = {.cp = cp, .quick = checkpoint_get_kind(cp) != CHECKPOINT_KIND_CONSOLIDATED};
    // The attached media (each must be well formed; a consolidated
    // checkpoint carries its disks), then the ejected ones
    image_entries_each(d, probe_entry, &w);
    for (int i = 0; i < ejected_count(d) && !checkpoint_has_error(cp); ++i) {
        image_medium_t m;
        if (!ejected_get(d, i, &m)) {
            out_printf("Error: the checkpoint's list of ejected media is malformed\n");
            checkpoint_set_error(cp);
            break;
        }
        if (w.quick)
            probe_one(cp, &m);
        image_medium_clear(&m);
    }
    return !checkpoint_has_error(cp);
}

struct hold_walk {
    checkpoint_t *cp;
};

static void hold_entry(const char *path, desc_node_t *n, void *ud) {
    struct hold_walk *w = ud;
    image_medium_t m;
    if (checkpoint_has_error(w->cp))
        return;
    struct object *node = image_object_at(path);
    if (!node || !image_medium_from_value(desc_params(n), &m)) {
        out_printf("Error: the checkpoint's medium is in %s, which this machine does not have\n", path);
        checkpoint_set_error(w->cp);
        return;
    }
    image_t *img = media_restore_image(w->cp, &m, path);
    image_medium_clear(&m);
    if (img && !image_node_hold(node, img)) {
        out_printf("Error: %s cannot take the checkpoint's medium\n", path);
        checkpoint_set_error(w->cp);
        image_close(img);
    }
}

void media_restore_hold(config_t *cfg, checkpoint_t *cp) {
    struct hold_walk w = {.cp = cp};
    image_entries_each(cfg->desc, hold_entry, &w);
}
