// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// media_ejected.c
// The machine's ejected media -- see media_ejected.h.

#include "media_ejected.h"

#include "common.h"
#include "image_class.h"
#include "log.h"
#include "source.h"
#include "system.h"
#include "system_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

LOG_USE_CATEGORY_NAME("image");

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
    value_t *items = realloc(l->list.items, (l->list.len + 1) * sizeof *items);
    if (!items) {
        value_free(&v);
        return false;
    }
    items[l->list.len++] = v;
    l->list.items = items;
    return true;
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
    // A writable disk whose delta holds nothing leaves no entry, and its
    // instance files go with it: nothing of the disk is in them.  A quick
    // checkpoint saved while it was attached names that instance; its probe
    // then finds the delta gone and refuses the checkpoint before the running
    // machine is touched, as it refuses one whose delta has moved on since
    // (the commit generation).
    if (image_is_writable(image) && !image_has_blocks(image)) {
        const char *instance = image_path(image);
        char *stem = instance && *instance ? strdup(instance) : NULL;
        image_close(image);
        if (stem) {
            remove_instance(stem);
            free(stem);
        }
        return;
    }
    image_medium_t m;
    // Only a disk an insert can match again is kept: one with a base (its
    // source key) and a delta that holds something (a writable blank, with
    // no source key, is closed with its delta)
    if (cfg && image_is_writable(image) && image_has_blocks(image) && image_medium_of(image, &m)) {
        bool kept = m.key && *m.key && m.name && *m.name && m.instance && ejected_add(cfg->desc, &m);
        if (kept)
            LOG(1, "'%s' ejected with its writes; its delta %s is kept for a reinsertion", m.name, m.instance);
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
            if (!img)
                LOG(0, "'%s': the delta it was ejected with (%s) will not reopen (%s); opening it afresh", path,
                    e.instance ? e.instance : "?", why);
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
