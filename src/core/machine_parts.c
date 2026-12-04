// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_parts.c
// The list of a machine's checkpoint parts (machine_parts.h).

#include "machine_parts.h"

#include "checkpoint.h"
#include "gs_assert.h"
#include "log.h"
#include "system_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("ckpt");

#define PART_NAME_MAX 32

struct machine_part_entry {
    char name[PART_NAME_MAX];
    machine_part_save_fn save;
    machine_part_load_fn load; // NULL for a part its constructor reads itself
    void *obj;
};

void machine_part_begin(struct config *cfg, checkpoint_t *cp, const char *name) {
    GS_ASSERT(cfg && name && strlen(name) < PART_NAME_MAX);
    GS_ASSERTF(!cfg->part_open[0], "machine_part_begin('%s') while part '%s' is open", name, cfg->part_open);
    snprintf(cfg->part_open, sizeof cfg->part_open, "%s", name);
    if (cp)
        checkpoint_part_open(cp, name);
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
    e->obj = obj;
    return true;
}

void machine_part(struct config *cfg, checkpoint_t *cp, const char *name, machine_part_save_fn save, void *obj) {
    GS_ASSERT(cfg && name && save);
    GS_ASSERTF(strcmp(cfg->part_open, name) == 0, "machine_part('%s') closes part '%s'", name, cfg->part_open);
    cfg->part_open[0] = '\0';
    // A restore has read the part: every byte its save wrote
    if (cp)
        checkpoint_part_end(cp);
    part_add(cfg, cp, name, save, NULL, obj);
}

void machine_part_obj(struct config *cfg, checkpoint_t *cp, const char *name, machine_part_save_fn save,
                      machine_part_load_fn load, void *obj) {
    machine_part_device(cfg, cp, name, save, load, NULL, obj);
}

void machine_part_device(struct config *cfg, checkpoint_t *cp, const char *name, machine_part_save_fn save,
                         machine_part_load_fn load, machine_part_power_on_fn power_on, void *obj) {
    GS_ASSERT(cfg && name && strlen(name) < PART_NAME_MAX && save && load);
    GS_ASSERTF(!cfg->part_open[0], "machine_part_device('%s') while part '%s' is open", name, cfg->part_open);
    if (cp && obj) {
        checkpoint_part_open(cp, name);
        load(obj, cp);
        checkpoint_part_end(cp);
    } else if (!cp && obj && power_on) {
        power_on(obj); // a fresh machine: the volatile state's power-on values
    }
    part_add(cfg, cp, name, save, load, obj);
}

void machine_part_cancel(struct config *cfg) {
    cfg->part_open[0] = '\0';
}

void machine_parts_save(struct config *cfg, checkpoint_t *cp) {
    for (int i = 0; i < cfg->n_parts && !checkpoint_has_error(cp); i++) {
        struct machine_part_entry *e = &cfg->parts[i];
        checkpoint_part_begin(cp, e->name);
        e->save(e->obj, cp);
    }
}

void machine_parts_free(struct config *cfg) {
    free(cfg->parts);
    cfg->parts = NULL;
    cfg->n_parts = cfg->cap_parts = 0;
    cfg->part_open[0] = '\0';
}
