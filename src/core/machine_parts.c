// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_parts.c
// The list of a machine's checkpoint parts (machine_parts.h).

#include "machine_parts.h"

#include "checkpoint.h"
#include "gs_assert.h"
#include "log.h"
#include "object.h"
#include "system_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("ckpt");

#define PART_NAME_MAX 64

struct machine_part_entry {
    char name[PART_NAME_MAX]; // "" for a step
    machine_part_save_fn save; // NULL for a step
    machine_part_load_fn load; // NULL for a part its constructor reads itself
    machine_part_step_fn step; // a step: what a restore runs, in order, among the loads
    void *obj;
    void *owned; // a step's copy of its context, freed with the list
    struct object *node; // a node's part: its key is the node's path when saved or loaded
    machine_part_key_fn key; // else a part whose key its owner computes when saved or loaded
    void *key_ctx;
    bool blocks; // a set of objects that writes and reads its own blocks (machine_part_blocks)
    bool pending; // a restore has yet to load this part
};

// The entry's key: a node's path as the tree stands now (a node may move
// to its canonical place after it registers), else the name it registered.
static const char *entry_key(struct machine_part_entry *e) {
    if (e->node) {
        object_compute_path(e->node, e->name, sizeof e->name);
        GS_ASSERTF(e->name[0], "a part's node has no path");
    } else if (e->key) {
        e->key(e->key_ctx, e->name, sizeof e->name);
        GS_ASSERTF(e->name[0], "a keyed part has no key");
    }
    return e->name;
}

// Append an entry to the part list; false (the checkpoint flagged) when out of memory.
static bool part_add(struct config *cfg, checkpoint_t *cp, const char *name, machine_part_save_fn save,
                     machine_part_load_fn load, void *obj) {
    if (cfg->n_parts == cfg->cap_parts) {
        int cap = cfg->cap_parts ? cfg->cap_parts * 2 : 32;
        struct machine_part_entry *p = realloc(cfg->parts, (size_t)cap * sizeof(*p));
        if (!p) {
            LOG(0, "Error: out of memory registering checkpoint part '%s'", name);
            if (cp)
                checkpoint_set_error(cp);
            return false;
        }
        cfg->parts = p;
        cfg->cap_parts = cap;
    }
    struct machine_part_entry *e = &cfg->parts[cfg->n_parts++];
    memset(e->name, 0, sizeof e->name);
    snprintf(e->name, sizeof e->name, "%s", name);
    e->save = save;
    e->load = load;
    e->step = NULL;
    e->obj = obj;
    e->owned = NULL;
    e->node = NULL;
    e->key = NULL;
    e->key_ctx = NULL;
    e->blocks = false;
    e->pending = false;
    return true;
}

void machine_part_obj(struct config *cfg, checkpoint_t *cp, const char *name, machine_part_save_fn save,
                      machine_part_load_fn load, void *obj) {
    machine_part_device(cfg, cp, name, save, load, NULL, obj);
}

void machine_part_device(struct config *cfg, checkpoint_t *cp, const char *name, machine_part_save_fn save,
                         machine_part_load_fn load, machine_part_power_on_fn power_on, void *obj) {
    GS_ASSERT(cfg && name && strlen(name) < PART_NAME_MAX && save && load);
    if (!cp && obj && power_on)
        power_on(obj); // a fresh machine: the volatile state's power-on values
    // A restore loads the part once the whole machine is built
    if (part_add(cfg, cp, name, save, load, obj) && cp && obj)
        cfg->parts[cfg->n_parts - 1].pending = true;
}

// Queue a step for machine_parts_load; false (the checkpoint flagged) when out of memory.
static struct machine_part_entry *step_add(struct config *cfg, checkpoint_t *cp, machine_part_step_fn fn, void *ctx) {
    if (!part_add(cfg, cp, "", NULL, NULL, ctx))
        return NULL;
    struct machine_part_entry *e = &cfg->parts[cfg->n_parts - 1];
    e->step = fn;
    e->pending = true;
    return e;
}

void machine_part_object(struct config *cfg, checkpoint_t *cp, struct object *o) {
    GS_ASSERT(cfg && o);
    const class_desc_t *cls = object_class(o);
    GS_ASSERTF(cls && cls->life && cls->life->save && cls->life->load, "machine_part_object: class '%s' saves nothing",
               cls && cls->name ? cls->name : "?");
    char path[PART_NAME_MAX];
    object_compute_path(o, path, sizeof path);
    GS_ASSERTF(path[0] && strlen(path) < PART_NAME_MAX - 1, "machine_part_object: no path for '%s'", object_name(o));
    machine_part_device(cfg, cp, path, (machine_part_save_fn)cls->life->save, (machine_part_load_fn)cls->life->load,
                        cls->life->power_on, object_data(o));
    if (cfg->n_parts > 0 && cfg->parts[cfg->n_parts - 1].obj == object_data(o))
        cfg->parts[cfg->n_parts - 1].node = o;
}

void machine_part_node(struct config *cfg, checkpoint_t *cp, struct object *node, machine_part_save_fn save,
                       machine_part_load_fn load, void *obj) {
    machine_part_node_device(cfg, cp, node, save, load, NULL, obj);
}

void machine_part_node_device(struct config *cfg, checkpoint_t *cp, struct object *node, machine_part_save_fn save,
                              machine_part_load_fn load, machine_part_power_on_fn power_on, void *obj) {
    GS_ASSERT(cfg && node && save && load);
    char path[PART_NAME_MAX];
    object_compute_path(node, path, sizeof path);
    GS_ASSERTF(path[0], "machine_part_node: no path for '%s'", object_name(node));
    machine_part_device(cfg, cp, path, save, load, power_on, obj);
    if (cfg->n_parts > 0 && cfg->parts[cfg->n_parts - 1].obj == obj)
        cfg->parts[cfg->n_parts - 1].node = node;
}

void machine_part_keyed(struct config *cfg, checkpoint_t *cp, machine_part_key_fn key, void *key_ctx,
                        machine_part_save_fn save, machine_part_load_fn load, void *obj) {
    GS_ASSERT(cfg && key && save && load);
    char name[PART_NAME_MAX];
    key(key_ctx, name, sizeof name);
    GS_ASSERTF(name[0], "machine_part_keyed: no key");
    machine_part_device(cfg, cp, name, save, load, NULL, obj);
    if (cfg->n_parts > 0 && cfg->parts[cfg->n_parts - 1].obj == obj) {
        cfg->parts[cfg->n_parts - 1].key = key;
        cfg->parts[cfg->n_parts - 1].key_ctx = key_ctx;
    }
}

void machine_part_blocks(struct config *cfg, checkpoint_t *cp, machine_part_save_fn save, machine_part_load_fn load,
                         void *obj) {
    GS_ASSERT(cfg && save && load);
    // The same set registered again is one registration: the build engine
    // registers the media first (machine_build), and a builder a converted
    // family shares with one that is not still registers them in its place.
    for (int i = 0; i < cfg->n_parts; i++)
        if (cfg->parts[i].blocks && cfg->parts[i].save == save && cfg->parts[i].load == load &&
            cfg->parts[i].obj == obj)
            return;
    if (part_add(cfg, cp, "", save, load, obj)) {
        cfg->parts[cfg->n_parts - 1].blocks = true;
        cfg->parts[cfg->n_parts - 1].pending = cp != NULL;
    }
}

void machine_part_rekey(struct config *cfg, struct object *from, struct object *to) {
    for (int i = 0; i < cfg->n_parts; i++)
        if (cfg->parts[i].node == from)
            cfg->parts[i].node = to;
}

void machine_part_step(struct config *cfg, checkpoint_t *cp, machine_part_step_fn fn, void *ctx) {
    GS_ASSERT(cfg && fn);
    if (!cp)
        fn(ctx);
    else
        step_add(cfg, cp, fn, ctx);
}

void machine_part_restored(struct config *cfg, checkpoint_t *cp, machine_part_step_fn fn, void *ctx) {
    GS_ASSERT(cfg && fn);
    if (cp)
        step_add(cfg, cp, fn, ctx);
}

void machine_part_restored_copy(struct config *cfg, checkpoint_t *cp, machine_part_step_fn fn, const void *data,
                                size_t size) {
    GS_ASSERT(cfg && fn && data && size);
    if (!cp)
        return;
    void *copy = malloc(size);
    if (!copy) {
        checkpoint_set_error(cp);
        return;
    }
    memcpy(copy, data, size);
    struct machine_part_entry *e = step_add(cfg, cp, fn, copy);
    if (e)
        e->owned = copy;
    else
        free(copy);
}

void machine_parts_load(struct config *cfg, checkpoint_t *cp) {
    for (int i = 0; i < cfg->n_parts && !checkpoint_has_error(cp); i++) {
        struct machine_part_entry *e = &cfg->parts[i];
        if (!e->pending)
            continue;
        e->pending = false;
        if (e->step) {
            e->step(e->obj);
            continue;
        }
        if (e->blocks) {
            e->load(e->obj, cp); // opens each of its blocks itself
            continue;
        }
        if (!checkpoint_part_open(cp, entry_key(e)))
            return; // the checkpoint has its error, naming the part
        e->load(e->obj, cp);
        checkpoint_part_end(cp);
    }
}

void machine_parts_save(struct config *cfg, checkpoint_t *cp) {
    for (int i = 0; i < cfg->n_parts && !checkpoint_has_error(cp); i++) {
        struct machine_part_entry *e = &cfg->parts[i];
        if (!e->save)
            continue; // a step
        if (!e->blocks)
            checkpoint_part_begin(cp, entry_key(e));
        e->save(e->obj, cp);
    }
}

void machine_parts_free(struct config *cfg) {
    for (int i = 0; i < cfg->n_parts; i++)
        free(cfg->parts[i].owned);
    free(cfg->parts);
    cfg->parts = NULL;
    cfg->n_parts = cfg->cap_parts = 0;
}

// The path of the one node part whose object is `obj` (see the header).
bool machine_part_source_key(void *ctx, void *obj, char *buf, size_t size) {
    struct config *cfg = ctx;
    struct machine_part_entry *found = NULL;
    for (int i = 0; cfg && obj && i < cfg->n_parts; i++) {
        struct machine_part_entry *e = &cfg->parts[i];
        if ((!e->node && !e->key) || e->obj != obj)
            continue;
        if (found &&
            ((e->node && e->node == found->node) || (e->key && e->key == found->key && e->key_ctx == found->key_ctx)))
            continue; // the same object's part, registered twice
        if (found)
            return false; // two parts share it: the type's name says which
        found = e;
    }
    if (!found)
        return false;
    snprintf(buf, size, "%s", entry_key(found));
    return buf[0] != '\0';
}
