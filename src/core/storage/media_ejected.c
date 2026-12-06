// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// media_ejected.c
// The machine's ejected media -- see media_ejected.h.

#include "media_ejected.h"

#include "common.h"
#include "log.h"
#include "source.h"
#include "system.h"
#include "system_internal.h"

#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("image");

// The list a config owns.
struct ejected_list {
    image_medium_t *items;
    int n;
    int cap;
};

bool ejected_add(config_t *cfg, const image_medium_t *m) {
    if (!cfg || !m)
        return false;
    if (!cfg->ejected) {
        cfg->ejected = calloc(1, sizeof(*cfg->ejected));
        if (!cfg->ejected)
            return false;
    }
    struct ejected_list *l = cfg->ejected;
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 4;
        image_medium_t *p = realloc(l->items, (size_t)cap * sizeof(*p));
        if (!p)
            return false;
        l->items = p;
        l->cap = cap;
    }
    if (!image_medium_copy(&l->items[l->n], m))
        return false;
    l->n++;
    return true;
}

void ejected_release(config_t *cfg, image_t *image) {
    if (!image)
        return;
    image_medium_t m;
    // Only a disk an insert can match again is kept: one with a base (its
    // source key) and a delta that holds something.
    if (cfg && image_is_writable(image) && image_has_blocks(image) && image_medium_of(image, &m)) {
        bool kept = m.key && *m.key && m.name && *m.name && m.instance && ejected_add(cfg, &m);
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

int ejected_count(const config_t *cfg) {
    return cfg && cfg->ejected ? cfg->ejected->n : 0;
}

image_medium_t *ejected_at(const config_t *cfg, int i) {
    return i >= 0 && i < ejected_count(cfg) ? &cfg->ejected->items[i] : NULL;
}

// Remove entry `i`.
static void ejected_remove(config_t *cfg, int i) {
    struct ejected_list *l = cfg->ejected;
    image_medium_clear(&l->items[i]);
    memmove(&l->items[i], &l->items[i + 1], (size_t)(l->n - i - 1) * sizeof(l->items[0]));
    l->n--;
}

void ejected_free(config_t *cfg) {
    if (!cfg || !cfg->ejected)
        return;
    for (int i = 0; i < cfg->ejected->n; i++)
        image_medium_clear(&cfg->ejected->items[i]);
    free(cfg->ejected->items);
    free(cfg->ejected);
    cfg->ejected = NULL;
}

image_t *ejected_open(const config_t *cfg, int i) {
    const image_medium_t *m = ejected_at(cfg, i);
    char err[256];
    image_t *img = m ? image_medium_open(m, IMAGE_MEDIUM_RESUME, NULL, NULL, err, sizeof err) : NULL;
    if (m && !img)
        LOG(0, "the ejected disk %s will not reopen: %s", m->name ? m->name : "?", err);
    return img;
}

image_t *media_insert_open(config_t *cfg, const char *path, const image_open_opts_t *o, char *err, size_t err_cap) {
    bool fresh = o && o->writable && !(o->instance && *o->instance) && !o->delta_dir;
    if (fresh && path && ejected_count(cfg)) {
        source_t *s = source_open_path(path, GS_FORK_DATA, NULL);
        char *key = s ? strdup(source_key(s)) : NULL;
        source_release(s);
        for (int i = ejected_count(cfg) - 1; key && i >= 0; i--) {
            image_medium_t *e = ejected_at(cfg, i);
            if (e->kind != (uint8_t)o->kind || !e->key || !source_key_same_source(e->key, key))
                continue;
            // The disk as it was ejected, under the path it is inserted by
            image_medium_t m = *e;
            m.name = (char *)path;
            char why[256];
            image_t *img = image_medium_open(&m, IMAGE_MEDIUM_RESUME, NULL, NULL, why, sizeof why);
            if (!img)
                LOG(0, "'%s': the delta it was ejected with (%s) will not reopen (%s); opening it afresh", path,
                    e->instance ? e->instance : "?", why);
            ejected_remove(cfg, i);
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
