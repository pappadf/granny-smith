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
    ejected_entry_t *items;
    int n;
    int cap;
};

// Free one entry's strings.
static void entry_clear(ejected_entry_t *e) {
    free(e->name);
    free(e->key);
    free(e->instance);
    memset(e, 0, sizeof *e);
}

bool ejected_add(config_t *cfg, const char *name, const char *key, image_kind_t kind, const char *instance) {
    if (!cfg || !name || !instance)
        return false;
    if (!cfg->ejected) {
        cfg->ejected = calloc(1, sizeof(*cfg->ejected));
        if (!cfg->ejected)
            return false;
    }
    struct ejected_list *l = cfg->ejected;
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 4;
        ejected_entry_t *p = realloc(l->items, (size_t)cap * sizeof(*p));
        if (!p)
            return false;
        l->items = p;
        l->cap = cap;
    }
    ejected_entry_t e = {strdup(name), strdup(key ? key : ""), kind, strdup(instance)};
    if (!e.name || !e.key || !e.instance) {
        entry_clear(&e);
        return false;
    }
    l->items[l->n++] = e;
    return true;
}

void ejected_release(config_t *cfg, image_t *image) {
    if (!image)
        return;
    const char *name = image_get_filename(image);
    const char *instance = image_path(image);
    if (cfg && image_is_writable(image) && name && *name && instance && *instance && image_has_blocks(image)) {
        if (ejected_add(cfg, name, image_get_source_key(image), image_get_kind(image), instance)) {
            LOG(1, "'%s' ejected with its writes; its delta %s is kept for a reinsertion", name, instance);
            image_close_clean(image);
            return;
        }
    }
    image_close(image);
}

int ejected_count(const config_t *cfg) {
    return cfg && cfg->ejected ? cfg->ejected->n : 0;
}

const ejected_entry_t *ejected_at(const config_t *cfg, int i) {
    return i >= 0 && i < ejected_count(cfg) ? &cfg->ejected->items[i] : NULL;
}

char *ejected_take(config_t *cfg, const char *key, image_kind_t kind) {
    if (!key || !*key)
        return NULL;
    for (int i = ejected_count(cfg) - 1; i >= 0; i--) {
        ejected_entry_t *e = &cfg->ejected->items[i];
        if (e->kind != kind || !source_key_same_source(e->key, key))
            continue;
        char *instance = e->instance;
        e->instance = NULL;
        entry_clear(e);
        memmove(e, e + 1, (size_t)(cfg->ejected->n - i - 1) * sizeof(*e));
        cfg->ejected->n--;
        return instance;
    }
    return NULL;
}

void ejected_free(config_t *cfg) {
    if (!cfg || !cfg->ejected)
        return;
    for (int i = 0; i < cfg->ejected->n; i++)
        entry_clear(&cfg->ejected->items[i]);
    free(cfg->ejected->items);
    free(cfg->ejected);
    cfg->ejected = NULL;
}

image_t *ejected_open(const config_t *cfg, int i) {
    const ejected_entry_t *e = ejected_at(cfg, i);
    if (!e)
        return NULL;
    image_open_opts_t o = {.kind = e->kind, .writable = true, .instance = e->instance, .resume = true};
    return image_open_kind(e->name, &o, NULL, 0);
}

// The insert hook: an entry of the running machine for this source and kind.
static char *lookup_running(const char *key, image_kind_t kind) {
    return ejected_take(system_running(), key, kind);
}

void ejected_install_lookup(void) {
    image_kind_set_ejected_lookup(lookup_running);
}
