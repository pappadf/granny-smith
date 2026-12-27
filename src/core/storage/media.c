// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// media.c
// A machine's media in its checkpoint -- see media.h.

#include "media.h"
#include "out.h"

#include "checkpoint.h"
#include "checkpoint_machine.h"
#include "common.h"
#include "image.h"
#include "image_class.h"
#include "image_kind.h"
#include "image_moof.h"
#include "json_value.h"
#include "log.h"
#include "object.h"
#include "source.h"
#include "status.h"
#include "storage.h"
#include "system.h"
#include "system_internal.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

LOG_USE_CLASS(image);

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
    desc_node_t *e = desc_find(ms->desc, path);
    if (!e || strcmp(desc_class(e), "image") != 0) {
        out_printf("Error: the medium in %s is not in the machine's description\n", path);
        image_medium_clear(&m);
        ms->failed = true;
        return;
    }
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

media_save_t *media_save_begin(config_t *cfg, checkpoint_t *cp) {
    media_save_t *ms = calloc(1, sizeof *ms);
    if (!ms)
        return NULL;
    ms->consolidated = checkpoint_get_kind(cp) == CHECKPOINT_KIND_CONSOLIDATED;
    ms->desc = cfg->desc;
    // The attached images, each with the bay that holds it: its entry,
    // brought up to date (its delta's commit generation)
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
            // base is its delta alone, still the continuation of its source:
            // an insert of that file continues it.
            free(e.instance);
            e.instance = image_path(img) ? strdup(image_path(img)) : NULL;
            e.generation = storage_generation(image_get_storage(img));
            e.whole = e.whole || !from_base;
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
    if (e->key && e->name && !e->whole) {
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
    bool reuses_delta = e->writable || !e->key || e->whole;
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

// ============================================================================
// The ejected media
// ============================================================================

// The root's `ejected` list, made when absent (NULL: out of memory, or no
// description).
static value_t *list_of(machine_desc_t *d, bool make) {
    desc_node_t *root = desc_root(d);
    const value_t *v = desc_get(root, "ejected");
    if (!v && make && root) {
        desc_set(root, "ejected", val_list(NULL, 0));
        v = desc_get(root, "ejected");
    }
    return v && v->kind == VK_LIST ? (value_t *)v : NULL;
}

int ejected_count(const machine_desc_t *d) {
    value_t *l = list_of((machine_desc_t *)d, false);
    return l ? (int)l->list.len : 0;
}

bool ejected_get(const machine_desc_t *d, int i, image_medium_t *out) {
    value_t *l = list_of((machine_desc_t *)d, false);
    memset(out, 0, sizeof *out);
    if (!l || i < 0 || (size_t)i >= l->list.len)
        return false;
    return image_medium_from_value(&l->list.items[i], out);
}

bool ejected_add(machine_desc_t *d, const image_medium_t *m) {
    value_t *l = list_of(d, true);
    value_t v = l && m ? image_medium_value(m) : val_none();
    if (v.kind != VK_MAP) {
        value_free(&v);
        return false;
    }
    size_t cap = l->list.len; // the list holds exactly its entries
    return val_list_push(&l->list.items, &l->list.len, &cap, v);
}

// Delete an instance's files, "<stem>.delta" and "<stem>.journal".
static void remove_instance(const char *stem) {
    char path[4096];
    if (snprintf(path, sizeof path, "%s.delta", stem) < (int)sizeof path)
        unlink(path);
    if (snprintf(path, sizeof path, "%s.journal", stem) < (int)sizeof path)
        unlink(path);
}

bool ejected_set(machine_desc_t *d, int i, const image_medium_t *m) {
    value_t *l = list_of(d, false);
    if (!l || i < 0 || (size_t)i >= l->list.len)
        return false;
    value_t v = image_medium_value(m);
    if (v.kind != VK_MAP) {
        value_free(&v);
        return false;
    }
    value_free(&l->list.items[i]);
    l->list.items[i] = v;
    return true;
}

void ejected_remove(machine_desc_t *d, int i) {
    value_t *l = list_of(d, false);
    if (!l || i < 0 || (size_t)i >= l->list.len)
        return;
    value_free(&l->list.items[i]);
    memmove(&l->list.items[i], &l->list.items[i + 1], (l->list.len - (size_t)i - 1) * sizeof l->list.items[0]);
    l->list.len--;
}

void ejected_release(config_t *cfg, image_t *image) {
    if (!image)
        return;
    // The bay's `image` object and its description entry go; the image is
    // this function's to close
    image_unmounted(image);
    // A writable disk whose delta holds nothing leaves no entry, but its
    // instance files stay where they are: a quick checkpoint saved while it
    // was attached names that instance, and its restore needs both files.
    // They are its metadata only (7 KB for an 800K floppy), and they go
    // with the machine directory (clear_checkpoint_files).
    if (image_is_writable(image) && !image_has_blocks(image)) {
        image_close(image);
        return;
    }
    image_medium_t m;
    // Only a disk an insert can match again is kept: one with a base (its
    // source key) and a delta that holds something (a writable blank, with
    // no source key, is closed with its delta)
    if (cfg && image_is_writable(image) && image_has_blocks(image) && image_medium_of(image, &m)) {
        bool kept = m.key && *m.key && m.name && *m.name && m.instance && ejected_add(cfg->desc, &m);
        if (kept)
            LOG(2, "'%s' ejected with its writes; its delta %s is kept for a reinsertion", m.name, m.instance);
        image_medium_clear(&m);
        if (kept) {
            image_close_clean(image);
            return;
        }
    }
    image_close(image);
}

image_t *ejected_open(const machine_desc_t *d, int i) {
    image_medium_t m;
    if (!ejected_get(d, i, &m))
        return NULL;
    char err[256];
    image_t *img = image_medium_open(&m, IMAGE_MEDIUM_RESUME, NULL, NULL, err, sizeof err);
    if (!img)
        LOG(0, "the ejected disk %s will not reopen: %s", m.name ? m.name : "?", err);
    image_medium_clear(&m);
    return img;
}

image_t *media_insert_open(config_t *cfg, const char *path, const image_open_opts_t *o, char *err, size_t err_cap) {
    bool fresh = o && o->writable && !(o->instance && *o->instance) && !o->delta_dir;
    machine_desc_t *d = cfg ? cfg->desc : NULL;
    if (fresh && path && ejected_count(d)) {
        source_t *s = source_open_path(path, GS_FORK_DATA, NULL);
        char *key = s ? strdup(source_key(s)) : NULL;
        source_release(s);
        for (int i = ejected_count(d) - 1; key && i >= 0; i--) {
            image_medium_t e;
            if (!ejected_get(d, i, &e))
                continue;
            if (e.kind != (uint8_t)o->kind || !e.key || !source_key_same_source(e.key, key)) {
                image_medium_clear(&e);
                continue;
            }
            // The disk as it was ejected, under the path it is inserted by
            char *name = e.name;
            e.name = (char *)path;
            char why[256];
            image_t *img = image_medium_open(&e, IMAGE_MEDIUM_RESUME, NULL, NULL, why, sizeof why);
            if (!img) {
                LOG(0, "'%s': the delta it was ejected with (%s) will not reopen (%s); opening it afresh", path,
                    e.instance ? e.instance : "?", why);
                if (e.instance && *e.instance)
                    remove_instance(e.instance); // unusable: no restore could reopen it either
            }
            e.name = name;
            image_medium_clear(&e);
            ejected_remove(d, i);
            if (img) {
                free(key);
                return img;
            }
            break;
        }
        free(key);
    }
    return image_open_kind(path, o, err, err_cap);
}

// ============================================================================
// The drive-activity lights
// ============================================================================

// Advance the lights to `now_ms` from the current per-kind sums
unsigned drive_activity_update(drive_activity_t *a, const uint64_t reads[DRIVE_KIND_COUNT],
                               const uint64_t writes[DRIVE_KIND_COUNT], double now_ms) {
    unsigned changed = 0;
    for (int k = 0; k < DRIVE_KIND_COUNT; k++) {
        bool rd = a->primed && reads[k] > a->reads[k];
        bool wr = a->primed && writes[k] > a->writes[k];
        a->reads[k] = reads[k];
        a->writes[k] = writes[k];
        if (wr)
            a->write_until_ms[k] = now_ms + DRIVE_LIGHT_MIN_MS;
        if (wr || rd)
            a->lit_until_ms[k] = now_ms + DRIVE_LIGHT_MIN_MS;
        // A write shows as "write" for its minimum time even while reads
        // follow; then the reads show.
        drive_light_t next = now_ms < a->write_until_ms[k] ? DRIVE_LIGHT_WRITE
                             : now_ms < a->lit_until_ms[k] ? DRIVE_LIGHT_READ
                                                           : DRIVE_LIGHT_IDLE;
        if (next != a->light[k]) {
            a->light[k] = next;
            changed |= 1u << k;
        }
    }
    a->primed = true;
    return changed;
}
