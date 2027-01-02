// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// media.c
// A machine's media in its checkpoint -- see media.h.

#include "media.h"
#include "host_file.h"
#include "out.h"

#include "checkpoint.h"
#include "checkpoint_machine.h"
#include "codec.h"
#include "common.h"
#include "drive_catalog.h"
#include "floppy.h"
#include "image.h"
#include "image_class.h"
#include "image_internal.h"
#include "image_kind.h"
#include "image_moof.h"
#include "image_wrap.h"
#include "json_value.h"
#include "log.h"
#include "machine_profile.h"
#include "object.h"
#include "scsi.h"
#include "scsi_internal.h"
#include "source.h"
#include "status.h"
#include "storage.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"

#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

LOG_USE_CLASS(image);
LOG_DECLARE_GATE(machine);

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

// Whether the file an ejected medium continues is gone: nothing at its path,
// or another disk.  A disk that needs no file (a whole delta) never is, and
// any other failure to open it is an error, not an absence.
static bool ejected_base_gone(const image_medium_t *m) {
    if (!m->key || !*m->key || !m->name || !*m->name || m->whole)
        return false;
    int err = 0;
    source_t *s = source_open_path(m->name, GS_FORK_DATA, &err);
    if (!s)
        return err == -ENOENT || err == -ENOTDIR;
    bool same = source_key_same_source(m->key, source_key(s));
    source_release(s);
    return !same;
}

// Drop from the list every ejected medium whose file is gone.  Its delta
// stays in the machine directory: an earlier quick checkpoint may name it.
static void ejected_drop_gone(machine_desc_t *d) {
    for (int i = ejected_count(d) - 1; i >= 0; i--) {
        image_medium_t m;
        if (ejected_get(d, i, &m) && ejected_base_gone(&m)) {
            LOG(1, "the file of the ejected disk '%s' is gone; what the machine wrote to it is not kept", m.name);
            ejected_remove(d, i);
        }
        image_medium_clear(&m);
    }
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
    // its disk (media_save_end).  A disk whose file is gone is dropped: an
    // ejected disk's file is the user's to delete, rename or replace.
    ejected_drop_gone(cfg->desc);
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

// One attached image after a quick save's file is published
static void published_one(struct object *node, image_t *img, void *ud) {
    (void)node, (void)ud;
    if (image_is_writable(img))
        storage_published(image_get_storage(img));
}

void media_save_published(void) {
    struct object *machine = machine_object();
    if (machine)
        image_nodes_each(machine, published_one, NULL);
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
    // A quick checkpoint's ejected disk is its file plus the delta: without
    // the file the machine comes back without it.  A consolidated one carries
    // the disk.
    if (!consolidated)
        ejected_drop_gone(d);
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

// How much of a large file its fingerprint reads: its first part, where a
// volume keeps its dates and counts, its end, and samples between them.
#define FP_HEAD    (256 * 1024)
#define FP_SAMPLES 64

// A fingerprint of an image file's bytes, never 0; 0 when it cannot be read.
// A floppy's is of every byte; a larger medium's samples the file.
static uint64_t file_fingerprint(const char *path, image_kind_t kind) {
    source_t *s = source_open_path(path, GS_FORK_DATA, NULL);
    if (!s)
        return 0;
    uint64_t size = source_size(s), crc = codec_crc64(0, &size, sizeof size);
    uint8_t buf[4096];
    bool ok = true;
    bool whole = kind == IMAGE_KIND_FLOPPY || size <= FP_HEAD + FP_SAMPLES * sizeof buf;
    uint64_t head = whole ? size : FP_HEAD;
    for (uint64_t at = 0; ok && at < head; at += sizeof buf) {
        size_t n = head - at < sizeof buf ? (size_t)(head - at) : sizeof buf;
        ok = source_read_exact(s, at, buf, n) == 0;
        if (ok)
            crc = codec_crc64(crc, buf, n);
    }
    // Evenly spaced, the last one the end of the file
    for (uint64_t i = 1; ok && !whole && i <= FP_SAMPLES; i++) {
        uint64_t at = FP_HEAD + (size - FP_HEAD - sizeof buf) / FP_SAMPLES * i;
        ok = source_read_exact(s, i == FP_SAMPLES ? size - sizeof buf : at, buf, sizeof buf) == 0;
        if (ok)
            crc = codec_crc64(crc, buf, sizeof buf);
    }
    source_release(s);
    crc &= INT64_MAX; // a description's integers are signed
    return !ok ? 0 : crc ? crc : 1;
}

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
        } else if (e->base_crc && file_fingerprint(e->name, (image_kind_t)e->kind) != e->base_crc) {
            // The key can be the same: in the browser it is a path and a size
            out_printf(
                "Error: %s is not the image the checkpoint was saved with: another one is stored under its name\n",
                e->name);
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
    // The delta must still keep the commit the checkpoint made: later quick
    // saves have replaced it, or it was never reached.
    char delta[CHECKPOINT_MAX_PATH + 16], journal[CHECKPOINT_MAX_PATH + 16];
    snprintf(delta, sizeof delta, "%s.delta", e->instance);
    snprintf(journal, sizeof journal, "%s.journal", e->instance);
    uint64_t gen = 0;
    if (e->writable && storage_has_commit(delta, journal, e->generation, &gen) != STATUS_OK) {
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
        if (w.quick && !ejected_base_gone(&m)) // one that is gone is dropped by the restore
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

// Copy a floppy's every block into its delta, so the disk needs its file no
// more.  False, the disk as good as before, when a block cannot be read or
// written.
static bool make_whole(image_t *img) {
    uint8_t unit[STORAGE_MAX_BLOCK_SIZE];
    uint64_t n = disk_size(img) / STORAGE_BLOCK_SIZE;
    for (uint64_t b = 0; b < n; b++)
        if (!image_block_in_delta(img, b) && (!disk_read_units(img, b, unit, 1) || !disk_write_units(img, b, unit, 1)))
            return false;
    img->whole_in_delta = true;
    return true;
}

void ejected_moved(const char *from, const char *to) {
    config_t *cfg = system_config();
    machine_desc_t *d = cfg ? cfg->desc : NULL;
    size_t len = strlen(from);
    for (int i = d ? ejected_count(d) - 1 : -1; i >= 0; i--) {
        image_medium_t e;
        char path[CHECKPOINT_MAX_PATH];
        // The file itself, or one in the directory that moved
        bool hit = ejected_get(d, i, &e) && e.name && e.key && strncmp(e.name, from, len) == 0 &&
                   (e.name[len] == '\0' || e.name[len] == '/') &&
                   snprintf(path, sizeof path, "%s%s", to, e.name + len) < (int)sizeof path;
        // Another disk stored under its name since is not the one to follow
        hit = hit && (!e.base_crc || file_fingerprint(path, (image_kind_t)e.kind) == e.base_crc);
        source_t *s = hit ? source_open_path(path, GS_FORK_DATA, NULL) : NULL;
        char *name = s ? strdup(path) : NULL, *key = s ? strdup(source_key(s)) : NULL;
        source_release(s);
        if (name && key) {
            free(e.name);
            free(e.key);
            e.name = name;
            e.key = key;
            ejected_set(d, i, &e);
        } else {
            free(name);
            free(key);
        }
        image_medium_clear(&e);
    }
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
    // A floppy's file is the user's again once it is out: to delete, rename or
    // replace.  So the disk is kept whole.  A bit-level capture (MOOF) cannot
    // be: its tracks are read from the file wherever the delta holds nothing.
    if (cfg && image_is_writable(image) && image_get_kind(image) == IMAGE_KIND_FLOPPY && image->source_key &&
        !image_capture(image) && !make_whole(image))
        LOG(1, "'%s' could not be copied whole at its eject; it still needs its file", image->filename);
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
    bool no_delta = o && !(o->instance && *o->instance) && !o->delta_dir;
    bool fresh = no_delta && o->writable;
    machine_desc_t *d = cfg ? cfg->desc : NULL;
    uint64_t crc = no_delta && path ? file_fingerprint(path, o->kind) : 0;
    if (fresh && path && ejected_count(d)) {
        source_t *s = source_open_path(path, GS_FORK_DATA, NULL);
        char *key = s ? strdup(source_key(s)) : NULL;
        source_release(s);
        for (int i = ejected_count(d) - 1; key && i >= 0; i--) {
            image_medium_t e;
            if (!ejected_get(d, i, &e))
                continue;
            // The same file by its key, and by its bytes when both are known: a
            // different disk under that name opens as it is, and this one stays
            // listed
            if (e.kind != (uint8_t)o->kind || !e.key || !source_key_same_source(e.key, key) ||
                (e.base_crc && crc && e.base_crc != crc)) {
                image_medium_clear(&e);
                continue;
            }
            // The disk as it was ejected, under the path it is inserted by
            char *name = e.name;
            e.name = (char *)path;
            // Its file is there and proven: an ordinary disk over it again
            if (e.base_crc && e.base_crc == crc)
                e.whole = false;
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
    image_t *img = image_open_kind(path, o, err, err_cap);
    if (img)
        img->base_crc = crc;
    return img;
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

// === The running machine's media: drives, bays, attach and insert ============
//
// Putting a medium into the machine: the floppy drives through the machine's
// floppy controller, the SCSI buses' devices, any bay by its path; finding a
// medium in a directory; the drive-activity sums.

// One held image's counters into its kind's sums.
typedef struct {
    uint64_t *reads, *writes;
} io_counts_t;

static void io_count_one(struct object *node, image_t *img, void *ud) {
    (void)node;
    io_counts_t *c = ud;
    image_kind_t kind = image_get_kind(img);
    int k = kind == IMAGE_KIND_FLOPPY ? DRIVE_KIND_FD : kind == IMAGE_KIND_CD ? DRIVE_KIND_CD : DRIVE_KIND_HD;
    c->reads[k] += image_get_reads(img);
    c->writes[k] += image_get_writes(img);
}

// Per-kind sums of the I/O counters of the images the machine's bays hold;
// host-side browsing opens its own handles and never counts.  An ejected
// image does no I/O, so it never lights.
void system_drive_io_counts(uint64_t reads[DRIVE_KIND_COUNT], uint64_t writes[DRIVE_KIND_COUNT]) {
    for (int k = 0; k < DRIVE_KIND_COUNT; k++)
        reads[k] = writes[k] = 0;
    if (system_config()) {
        io_counts_t c = {reads, writes};
        image_objects_each_held(io_count_one, &c);
    }
}

// Floppy insertion through the machine's floppy controller: the first object
// with the role "floppy_controller" whose class carries floppy_role_ops_t (a
// Mac's IWM, SWIM, SWIM3 or New Age; the Lisa's parallel FDC), bounded by the
// configuration's drive count (machine_floppy_count): a drive the machine
// does not have refuses a disk and holds none.  With no controller nothing
// can be inserted, and every drive answers "occupied" so none is picked.
static const floppy_role_ops_t *fd_controller(void **self) {
    struct object *o;
    for (int n = 0; (o = machine_find_role_node("floppy_controller", n)) != NULL; n++) {
        const class_desc_t *cls = object_class(o);
        if (cls && cls->role_ops) {
            *self = object_data(o);
            return cls->role_ops;
        }
    }
    return NULL;
}

static bool sys_fd_is_inserted(config_t *cfg, int drive) {
    if (drive < 0 || drive >= machine_floppy_count(cfg))
        return false;
    void *self = NULL;
    const floppy_role_ops_t *ops = fd_controller(&self);
    return ops ? ops->present(self, drive) : true;
}

static int sys_fd_insert(config_t *cfg, int drive, image_t *disk) {
    if (drive < 0 || drive >= machine_floppy_count(cfg))
        return -EINVAL;
    void *self = NULL;
    const floppy_role_ops_t *ops = fd_controller(&self);
    return ops ? ops->insert(self, drive, disk) : -1;
}

// The running machine's floppy module (see the header).
floppy_t *system_floppy(void) {
    struct object *o;
    for (int n = 0; (o = machine_find_role_node("floppy_controller", n)) != NULL; n++) {
        floppy_t *f = floppy_from_object(o);
        if (f)
            return f;
    }
    return NULL;
}

static int sys_fd_count(config_t *cfg) {
    floppy_t *floppy = system_floppy();
    int n = floppy ? floppy_drive_count(floppy) : profile_floppy_count(cfg->machine);
    return n > FLOPPY_NUM_DRIVES ? FLOPPY_NUM_DRIVES : n;
}

// The drive to put a disk in: `preferred` when it exists and is free, else
// with preferred == -1 the first free one.  A negative errno with the reason printed when
// there is none.  An explicit drive is a request, not a hint: fail rather than
// silently load the disk into another drive (a caller feeding a guest that
// is waiting on drive 1 must never have its disk land in drive 0).
static int sys_fd_pick(config_t *cfg, int preferred, const char *who) {
    int n = sys_fd_count(cfg);
    if (preferred < -1 || preferred >= n) {
        out_printf("%s: no machine.floppy.drive[%d] (this machine has %d).\n", who, preferred, n);
        return -EINVAL;
    }
    if (preferred != -1) {
        if (sys_fd_is_inserted(cfg, preferred)) {
            out_printf("%s: machine.floppy.drive[%d] is already occupied.\n", who, preferred);
            return -EEXIST;
        }
        return preferred;
    }
    for (int d = 0; d < n; d++)
        if (!sys_fd_is_inserted(cfg, d))
            return d;
    if (n == 0)
        out_printf("%s: this machine has no floppy drive.\n", who);
    else
        out_printf("%s: no free floppy drive.\n", who);
    return -ENOSPC;
}

// Why floppy drive `drive` of `cfg` cannot read `disk`, or NULL when it can.
// A drive reads its own kind's disks and the smaller ones of its family
// (machine_profile.h: a 400K drive 400K disks, an 800K drive 400K and 800K
// GCR ones, a SuperDrive all four): a 1.4 MB disk in a Plus's 800K drive was
// taken, and the Mac ejected it.  Drive N is the profile's position
// N: positions fill in order (machine_config.c, "needs a drive first").
static const char *fd_fit_refusal(config_t *cfg, int drive, image_layout_t layout) {
    const floppy_slot_t *slots = cfg && cfg->machine ? cfg->machine->floppy_slots : NULL;
    for (int i = 0; slots && slots[i].label; i++) {
        if (i != drive)
            continue;
        switch (slots[i].kind) {
        case FLOPPY_400K:
            return layout == IMAGE_LAYOUT_GCR400 ? NULL : "this drive reads 400K disks only";
        case FLOPPY_800K:
            return layout == IMAGE_LAYOUT_GCR400 || layout == IMAGE_LAYOUT_GCR800
                       ? NULL
                       : "this drive reads 400K and 800K disks only";
        default:
            return NULL;
        }
    }
    return NULL; // a drive the profile does not describe: the drive decides
}

static int do_insert_fd(const char *path, int preferred, int writable_flag) {
    // Writable unless explicitly 0; by default a medium's own write
    // protection (a MOOF capture's INFO flag) still holds.
    bool writable = (writable_flag != 0);
    bool honour_lock = writable_flag == FD_WRITABLE_DEFAULT;

    config_t *config = system_config();
    if (!config) {
        out_printf("fd insert: emulator config not initialized.\n");
        return -EINVAL;
    }
    int target = sys_fd_pick(config, preferred, "fd insert");
    if (target < 0)
        return -EINVAL;

    char err[256];
    // The drive's insert: a disk this machine ejected with its writes
    // continues where it was (media.h).
    image_t *disk = media_insert_open(
        config, path,
        &(image_open_opts_t){.kind = IMAGE_KIND_FLOPPY, .writable = writable, .honour_media_lock = honour_lock}, err,
        sizeof err);
    if (!disk) {
        out_printf("fd insert: %s\n", err);
        return -EINVAL;
    }
    // A disk the drive cannot read is refused, not inserted to be ejected.
    const char *unfit = fd_fit_refusal(config, target, image_layout(disk));
    if (unfit) {
        out_printf("fd insert: %s: %s.\n", path, unfit);
        image_close(disk);
        return -EINVAL;
    }

    // Register the image only once the drive has taken it.  This ignored the
    // insert's result and printed "inserted" whatever the drive said, so a
    // drive that refused left an orphan on the image list and a success claim.
    if (sys_fd_insert(config, target, disk) != 0) {
        out_printf("fd insert: machine.floppy.drive[%d] refused %s.\n", target, path);
        image_close(disk);
        return -EINVAL;
    }
    // The drive by its object path, 0-based like the path: the page's own
    // messages number drives from 1, and a bare "drive 0" read as another one.
    out_printf("fd insert: inserted %s into machine.floppy.drive[%d].\n", path, target);
    media_announce(path, disk);
    return 0;
}

// Attach a SCSI hard disk image. Delegates to system_attach_scsi_hd().
// Returns 0 on success, a negative errno on error.
static int do_attach_hd_on(struct scsi *bus, const char *path, int scsi_id) {
    if (scsi_id < 0 || scsi_id > 6) { // 7 is the initiator on every Mac bus
        out_printf("hd attach: invalid SCSI ID %d (expected 0..6)\n", scsi_id);
        return -EINVAL;
    }
    config_t *config = system_config();
    if (!config) {
        out_printf("hd attach: emulator not initialized.\n");
        return -EINVAL;
    }
    // Report what actually happened.  This returned 0 unconditionally, so
    // `attach_hd` on an unopenable file printed "Failed to open image" and then
    // answered true -- and once insert() started reporting its attach result,
    // a test could assert on a lie.
    return system_attach_scsi_hd(config, bus, path, scsi_id) ? 0 : -1;
}

// Find a mountable media file in a directory: walks `dir_path`, picks the
// first regular file recognised as a floppy image, optionally copies it to
// `dest`, and prints its path.  Returns 0 on success, non-zero on "no media
// found" / IO error.  The web frontend runs it after an archive extraction
// (FS.readdir from the main thread is broken with WasmFS pthreads, so this
// runs on the worker).
int system_find_media(const char *dir_path, const char *dest) {
    DIR *dir = opendir(dir_path);
    if (!dir) {
        out_printf("find-media: cannot open '%s': %s\n", dir_path, strerror(errno));
        return 1;
    }

    struct dirent *entry;
    char found_path[1024] = {0};
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.')
            continue;
        char full[1024];
        if (!path_join(full, sizeof(full), dir_path, entry->d_name))
            continue; // too long to name exactly
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        // Try as floppy image
        image_t *img = image_open_readonly(full);
        if (img) {
            bool is_floppy = (image_layout(img) != IMAGE_LAYOUT_NONE);
            image_close(img);
            if (is_floppy) {
                snprintf(found_path, sizeof(found_path), "%s", full);
                break;
            }
        }
    }
    closedir(dir);

    if (!found_path[0])
        return 1;

    // Optionally copy to dest
    if (dest) {
        FILE *fin = fopen(found_path, "rb");
        if (!fin)
            return 1;
        FILE *fout = fopen(dest, "wb");
        if (!fout) {
            fclose(fin);
            return 1;
        }
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), fin)) > 0) {
            if (fwrite(buf, 1, n, fout) != n) {
                fclose(fin);
                fclose(fout);
                return 1;
            }
        }
        fclose(fin);
        fclose(fout);
    }

    out_printf("%s\n", found_path);
    return 0;
}

// Why a hard disk cannot leave its bay now (see the header).
const char *system_hd_eject_refusal(void) {
    config_t *cfg = system_config();
    if (!cfg || !scheduler_instr_count(cfg->scheduler))
        return NULL;
    return "the machine has started, and the guest may be using this disk: shut the machine down first";
}

// True when `path` is the delta or journal of an image the machine holds
// open: clearing must not pull a live file from under it.
typedef struct {
    const char *path;
    bool hit;
} in_use_t;

static void in_use_one(struct object *node, image_t *img, void *ud) {
    (void)node;
    in_use_t *u = ud;
    if ((image_get_delta_path(img) && strcmp(image_get_delta_path(img), u->path) == 0) ||
        (image_get_journal_path(img) && strcmp(image_get_journal_path(img), u->path) == 0))
        u->hit = true;
}

void media_announce(const char *path, const image_t *img) {
    const char *notice = image_get_notice(img);
    if (*notice)
        out_printf("%s: %s\n", path, notice);
}

bool media_file_in_use(const char *path) {
    in_use_t u = {.path = path};
    if (system_config())
        image_objects_each_held(in_use_one, &u);
    return u.hit;
}

// Open `path` as a medium of `kind` and fill in `slot` (see the header).
bool system_media_open(image_kind_t kind, const char *path, bool atapi, media_slot_t *slot) {
    *slot = (media_slot_t){0};
    if (!path || !*path) {
        out_printf("Cannot attach: no image path\n");
        return false;
    }
    char err[256];
    if (kind == IMAGE_KIND_PROFILE) {
        slot->img = media_insert_open(
            system_config(), path, &(image_open_opts_t){.kind = IMAGE_KIND_PROFILE, .writable = true}, err, sizeof err);
        if (!slot->img)
            out_printf("Failed to open ProFile image: %s\n", err);
        return slot->img != NULL;
    }
    if (kind == IMAGE_KIND_CD) {
        // The drive is the one the machine's profile declares for its CD bay.
        const struct scsi_cd_drive *drive = system_config() ? system_config()->machine->cdrom_drive : NULL;
        if (!drive) {
            out_printf("Cannot attach a CD-ROM: this machine takes no CD-ROM drive\n");
            return false;
        }
        // A CD-ROM medium is always read-only (image_open_kind).
        slot->img = image_open_kind(path, &(image_open_opts_t){.kind = IMAGE_KIND_CD}, err, sizeof err);
        if (!slot->img) {
            out_printf("Failed to open CD-ROM image: %s\n", err);
            return false;
        }
        // The attach names the medium a CD-ROM, whatever its size says.  Say
        // so when the size is a floppy's: the caller may have picked the
        // wrong file.
        bool floppy = image_layout(slot->img) != IMAGE_LAYOUT_NONE;
        if (floppy)
            LOG_CLASS_OBJ(machine, NULL, 1, "%s: floppy-sized image attached as a CD-ROM", path);
        // A CD-ROM drive presents 2048-byte logical blocks — that is the Mode 1
        // sector, not a property of the disc — so serve every disc at 2048 and let
        // the guest ask for anything else.  A host that wants 512-byte addressing
        // issues MODE SELECT with a block descriptor, which scsi_cdrom_mode_select
        // already honours; A/UX does exactly that when it mounts its install CD.
        //
        // Do NOT adopt the sbBlkSize the disc's Driver Descriptor Map records
        // (block 0, 'ER' signature, bytes 2-3).  That field is the unit the
        // PARTITION MAP is addressed in — 512 on an HFS disc, including a raw hard
        // disk image burned to CD — and not the drive's block length.  Conflating
        // the two hands the Apple CD-ROM driver a 512-byte device when it is
        // addressing 2048-byte sectors, so every sector number it computes lands a
        // quarter of the way into the disc: it reads byte 8192 looking for the
        // ISO 9660 descriptor at sector 16, never finds the partition map, and the
        // Finder offers to initialize the disc.  Mapping the map's 512-byte units
        // onto 2048-byte sectors is the driver's job, and it does it in software.
        //
        // A disc that could start a Macintosh but carries no driver for the
        // drive (a rebuilt or bare-volume image) gets the map and driver it lacks.
        // A floppy's image is served as it is: it is no CD's.
        if (atapi && !floppy) {
            if (image_wrap_needed(slot->img, true))
                image_add_notice(slot->img, "The CD has no driver for this Macintosh's ATAPI CD-ROM drive, so it "
                                            "cannot start the Macintosh from there. Attach the image as a hard disk "
                                            "instead.");
        } else if (!floppy && image_wrap_volume(slot->img, true) > IMAGE_WRAP_NONE) {
            image_add_notice(slot->img, "The CD can start a Macintosh but has no CD-ROM driver of its own; one is "
                                        "supplied, so that it can.");
        }
        media_announce(path, slot->img);
        slot->scsi_type = scsi_dev_cdrom;
        slot->block_size = drive->block_size;
        slot->read_only = true;
        snprintf(slot->vendor, sizeof(slot->vendor), "%s", drive->vendor);
        snprintf(slot->product, sizeof(slot->product), "%s", drive->product);
        snprintf(slot->revision, sizeof(slot->revision), "%s", drive->revision);
        // The drive it lands in may be a configured model other than the
        // profile's (system_media_attach_scsi_bus), so the line names the disc.
        out_printf("Attaching SCSI CD-ROM: %s (size: %llu bytes, %u-byte blocks)\n", path,
                   (unsigned long long)disk_size(slot->img), slot->block_size);
        return true;
    }
    // The bay's insert: a disk this machine ejected with its writes continues
    // where it was (media.h), wrapped as it was.
    slot->img = media_insert_open(system_config(), path, &(image_open_opts_t){.kind = IMAGE_KIND_HD, .writable = true},
                                  err, sizeof err);
    if (!slot->img) {
        out_printf("Failed to open image: %s\n", err);
        return false;
    }
    // An HFS volume with no driver in front of it (a bare volume, or a
    // partition map without a driver partition) is invisible to the ROM's
    // SCSI boot code; present it behind a synthesised map and the GSDisk
    // driver instead.  The file itself is untouched.
    int wrapped = image_wrap_volume(slot->img, false);
    if (wrapped < 0) {
        out_printf("Failed to wrap volume: %s\n", path);
        image_close(slot->img);
        slot->img = NULL;
        return false;
    }
    if (wrapped == IMAGE_WRAP_BARE)
        out_printf("%s: bare HFS volume — wrapped with a partition map and the GSDisk driver\n", path);
    else if (wrapped != IMAGE_WRAP_NONE)
        image_add_notice(slot->img, "The disk has no driver that a Macintosh can load from a hard disk; one is "
                                    "supplied, with a partition map of its own. That is normal for many images; "
                                    "the image file itself stays as it is.");
    media_announce(path, slot->img);
    uint64_t sz = disk_size(slot->img);
    // Find the closest drive model from the catalog
    const struct drive_model *best = drive_catalog_find_closest(sz);
    if (!best) {
        LOG_CLASS_OBJ(machine, NULL, 0, "system_media_open: drive catalog is empty; cannot attach %s", path);
        image_close(slot->img);
        slot->img = NULL;
        return false;
    }
    LOG_CLASS_OBJ(machine, NULL, 2, "Attaching SCSI drive: %s as %s %s (size: %llu bytes)", path, best->vendor,
                  best->product, (unsigned long long)sz);
    slot->scsi_type = scsi_dev_hd;
    slot->block_size = 512;
    slot->read_only = false;
    snprintf(slot->vendor, sizeof(slot->vendor), "%s", best->vendor);
    snprintf(slot->product, sizeof(slot->product), "%s", best->product);
    snprintf(slot->revision, sizeof(slot->revision), "%s", best->revision);
    return true;
}

// Add a SCSI hard disk to the configuration, on a NAMED bus.  Every
// Macintosh has exactly one SCSI bus a guest can see, so nearly every caller
// passes the machine's `scsi` bus.  The Apple Network Servers are the first machines
// with more than one:
// two fast/wide 53C825A channels carrying the backplane's bays between
// them, `machine.board.pci_bridge[0].scsi[0].bus` and `scsi[1].bus`.  Passing
// the bus explicitly is what lets the second bus's `attach_hd` mean what it
// says.
//
// A NULL bus is refused: the Lisa has no SCSI at all, and `hd=` on a Lisa
// must not hand NULL to scsi_add_device.
static bool attach_scsi_image(struct config *config, struct scsi *bus, image_kind_t kind, const char *what,
                              const char *filename, int scsi_id) {
    if (!bus) {
        out_printf("Cannot attach %s%s: this machine has no SCSI bus\n", what, filename);
        return false;
    }
    media_slot_t slot;
    if (!system_media_open(kind, filename, false, &slot))
        return false;
    slot.unit = scsi_id;
    if (system_media_attach_scsi_bus(config, bus, &slot) != 0) {
        image_close(slot.img);
        return false;
    }
    return true;
}

bool system_attach_scsi_hd(struct config *restrict config, struct scsi *bus, const char *filename, int scsi_id) {
    return attach_scsi_image(config, bus, IMAGE_KIND_HD, "", filename, scsi_id);
}

// Attach a SCSI CD-ROM on a named bus, in the drive the machine has there
// (the profile's model unless the configuration chose another); see
// system_attach_scsi_hd.
bool system_attach_scsi_cdrom(struct config *restrict config, struct scsi *bus, const char *filename, int scsi_id) {
    return attach_scsi_image(config, bus, IMAGE_KIND_CD, "CD-ROM ", filename, scsi_id);
}

// === Media attach ===========================================================

// Attach one opened medium to a SCSI bus (see the header): a machine may
// have more than one visible bus, and a SCSI id does not identify a device
// on its own there (the Network Servers' two fast/wide channels).
int system_media_attach_scsi_bus(config_t *cfg, struct scsi *bus, const media_slot_t *slot) {
    (void)cfg;
    if (!bus)
        return -EINVAL;
    // A CD-ROM drive is construction: a hard disk cannot replace one, or the
    // next checkpoint would hold a bus no restore of this machine can rebuild.
    if (slot->scsi_type != scsi_dev_cdrom && slot->unit >= 0 && scsi_device_is_cd_drive(bus, (unsigned)slot->unit)) {
        out_printf("Cannot attach %s at SCSI id %d: that is a CD-ROM drive (insert a CD there instead)\n",
                   slot->img ? image_get_filename(slot->img) : "the image", slot->unit);
        return -EINVAL;
    }
    // A disc goes into the drive that is there: a CD-ROM drive seated at power-on
    // keeps its own model (a storage entry's "model" may differ from the
    // profile's default that system_media_open filled in).
    const scsi_cd_drive_t *seated = NULL;
    if (slot->scsi_type == scsi_dev_cdrom && slot->unit >= 0)
        seated = scsi_cd_drive_at(bus, (unsigned)slot->unit);
    if (seated) {
        scsi_add_device(bus, slot->unit, seated->vendor, seated->product, seated->revision, slot->img, scsi_dev_cdrom,
                        seated->block_size, true);
        return 0;
    }
    scsi_add_device(bus, slot->unit, slot->vendor, slot->product, slot->revision, slot->img,
                    (enum scsi_device_type)slot->scsi_type, slot->block_size, slot->read_only);
    return 0;
}

// === Machine-level insert ===================================================
//
// One verb for "put this disk in that bay", whatever bus the bay is on: the
// bay object's own insert, found by the bay's path.

image_t *system_media_image_scsi_bus(struct scsi *bus, int unit) {
    return (bus && unit >= 0 && unit <= 6) ? scsi_device_image(bus, (unsigned)unit) : NULL;
}

bool system_media_present_scsi_bus(struct scsi *bus, int unit) {
    return system_media_image_scsi_bus(bus, unit) != NULL;
}

int system_media_eject_scsi_bus(struct scsi *bus, int unit) {
    if (!bus || unit < 0 || unit > 6)
        return -EINVAL;
    int rc = scsi_eject_device(bus, unit);
    return rc == 1 ? 0 : rc == -EBUSY ? -EBUSY : -ENOENT;
}

// Call method `name` of the object at `path` with `argc` arguments; the
// result is the method's (an error value when there is no such method).
static value_t bay_call(const char *path, const char *name, int argc, const value_t *argv) {
    char at[MACHINE_STORAGE_BAY_MAX + 32];
    snprintf(at, sizeof at, "%s.%s", path, name);
    node_t n = object_resolve(object_root(), at);
    if (!node_valid(n) || !n.member || n.member->kind != MK_METHOD)
        return val_err("%s has no %s", path, name);
    return node_call(n, argc, argv);
}

// Attribute `name` of the object at `path` (VK_NONE when it has none).
static value_t bay_attr(const char *path, const char *name) {
    char at[MACHINE_STORAGE_BAY_MAX + 32];
    snprintf(at, sizeof at, "%s.%s", path, name);
    node_t n = object_resolve(object_root(), at);
    if (!node_valid(n) || !n.member || n.member->kind != MK_ATTR)
        return val_none();
    return node_get(n);
}

// Whether a call's result says it did what it was asked: an error, or a
// false, is a refusal (a method with no result reports through its error).
static bool bay_call_ok(value_t r, char *err, size_t errlen, const char *who) {
    bool ok = r.kind != VK_ERROR && !(r.kind == VK_BOOL && !r.b);
    if (!ok)
        snprintf(err, errlen, "%s", r.kind == VK_ERROR && r.err ? r.err : who);
    value_free(&r);
    return ok;
}

struct object *system_bay_insert(config_t *cfg, const media_bay_t *bay, bool cdrom, const char *path, char *err,
                                 size_t errlen) {
    const char *who = bay->label ? bay->label : bay->path;
    if (!cfg || !cfg->machine) {
        snprintf(err, errlen, "no machine is running");
        return NULL;
    }
    if (!path || !*path) {
        snprintf(err, errlen, "cannot open '': no image path");
        return NULL;
    }
    struct object *o = object_at_path(bay->path);
    if (!o) {
        // No device in that bay yet: a SCSI bus adds one with its attach
        // verb, which makes the bay a bay of the description
        const char *dev = strstr(bay->path, ".device[");
        int unit = -1;
        if (!dev || sscanf(dev, ".device[%d]", &unit) != 1) {
            snprintf(err, errlen, "%s: no such bay", bay->path);
            return NULL;
        }
        char bus[MACHINE_STORAGE_BAY_MAX];
        snprintf(bus, sizeof bus, "%.*s", (int)(dev - bay->path), bay->path);
        value_t args[2] = {val_str(path), val_int(unit)};
        value_t r = bay_call(bus, cdrom ? "attach_cdrom" : "attach_hd", 2, args);
        value_free(&args[0]);
        char why[160];
        snprintf(why, sizeof why, "%s cannot take '%s'", who, path);
        if (!bay_call_ok(r, err, errlen, why))
            return NULL;
        o = object_at_path(bay->path);
        if (!o)
            snprintf(err, errlen, "%s: attached, but no bay holds the image", bay->path);
        return o;
    }
    value_t present = bay_attr(bay->path, "present");
    bool occupied = present.kind == VK_BOOL && present.b;
    value_free(&present);
    if (occupied) {
        snprintf(err, errlen, "%s is occupied; eject it first", who);
        return NULL;
    }
    // The bay takes what its configuration says: a hard disk or a CD-ROM
    value_t type = bay_attr(bay->path, "type");
    const char *t = type.kind == VK_STRING ? type.s
                    : type.kind == VK_ENUM && type.enm.idx >= 0 && (size_t)type.enm.idx < type.enm.n_table
                        ? type.enm.table[type.enm.idx]
                        : NULL;
    bool mismatch = t && ((cdrom && strcmp(t, "hd") == 0) || (!cdrom && strcmp(t, "cd") == 0));
    value_free(&type);
    if (mismatch) {
        snprintf(err, errlen, "%s takes %s", who, cdrom ? "a hard disk, not a CD-ROM" : "a CD-ROM, not a hard disk");
        return NULL;
    }
    value_t arg = val_str(path);
    value_t r = bay_call(bay->path, "insert", 1, &arg);
    value_free(&arg);
    char why[160];
    snprintf(why, sizeof why, "%s cannot take '%s'", who, path);
    return bay_call_ok(r, err, errlen, why) ? o : NULL;
}

// ===== Typed object-model entry points =====================================
// Thin wrappers the typed methods (floppy.drives[N].insert,
// scsi.attach_hd) call directly — no line
// re-tokenisation, no legacy command framework.

// Insert a floppy image into a drive (or the first free drive when
// drive < 0). Returns 0 on success, negative on error.
int system_fd_insert(const char *path, int drive, int writable) {
    return do_insert_fd(path, drive, writable);
}

// Attach a SCSI hard-disk image at `scsi_id` on `bus` (NULL: refused).
int system_hd_attach_on(struct scsi *bus, const char *path, int scsi_id) {
    return do_attach_hd_on(bus, path, scsi_id);
}

bool system_storage_add_bay(struct config *cfg, const char *bay, unsigned type) {
    if (!cfg || !bay || !*bay || strlen(bay) >= MACHINE_STORAGE_BAY_MAX)
        return false;
    machine_storage_dev_t d = {.type = type};
    snprintf(d.bay, sizeof d.bay, "%s", bay);
    char label[64], position[112];
    machine_bay_label(bay, label, sizeof label, position, sizeof position);
    if (!machine_desc_add_bay(cfg->desc, &d, label))
        return false;
    // The bay is an object: its entry names its class
    struct object *o = object_at_path(bay);
    const class_desc_t *cls = o ? object_class(o) : NULL;
    if (cls && cls->name)
        desc_set_class(desc_find(cfg->desc, bay), cls->name);
    return true;
}
