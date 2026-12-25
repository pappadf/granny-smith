// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_build.c
// How a medium comes to be an object (image_class.h): the build engine
// builds an `image` object from its entry in the machine's description, and
// a bay's run-time insert and eject edit the description and build or
// destroy the object through the same engine.

#include "image_class.h"

#include "checkpoint_images.h"
#include "image.h"
#include "log.h"
#include "machine_profile.h" // machine_build_child, machine_build_fail
#include "system.h"
#include "system_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(image);

// A run-time insert: the image the bay already opened (to learn its
// parameters) and took, which the construct adopts rather than opening the
// medium a second time.  Set only around machine_build_child.
static struct image *s_adopt;

// The restore the build is part of (image_build_restore_from), whose
// consolidated files a read-only medium is filled from.
static checkpoint_t *s_restore;

void image_build_restore_from(checkpoint_t *cp) {
    s_restore = cp;
}

// The bay an entry at `path` ("<bay>.image") is the medium of: the bay
// registered at that path (image_bay_at), whether or not its controller
// shows it yet (a restore's device records load after the build).
static struct object *bay_of(const char *path) {
    char bay[DESC_PATH_MAX];
    const char *dot = strrchr(path, '.');
    if (!dot || strcmp(dot, ".image") != 0 || (size_t)(dot - path) >= sizeof bay)
        return NULL;
    memcpy(bay, path, (size_t)(dot - path));
    bay[dot - path] = '\0';
    return image_bay_at(bay);
}

// A run-time insert's bay: the one that took the image.
static struct object *s_adopt_bay;

static void *image_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self; // claimed below (object_claim)
    const image_params_t *p = params;
    struct object *bay = s_adopt ? s_adopt_bay : bay_of(p->path);
    const image_node_t *node = image_bay_node(bay);
    if (!node) {
        char why[DESC_PATH_MAX + 48];
        snprintf(why, sizeof why, "the medium %s is in no bay this machine has", p->path);
        machine_build_fail(why);
        return NULL;
    }
    image_obj_t *o = calloc(1, sizeof *o);
    if (!o)
        return NULL;
    o->bay = bay;
    if (s_adopt) {
        // A run-time insert: the bay holds the image already
        o->img = s_adopt;
        s_adopt = NULL;
    } else {
        // A restore: the medium its entry names, handed to the bay silently
        image_medium_t m;
        if (!s_restore || !image_medium_from_value(desc_params(desc_find(cfg->desc, p->path)), &m)) {
            free(o);
            machine_build_fail("a medium's description is malformed");
            return NULL;
        }
        o->img = media_restore_image(s_restore, &m, p->path);
        image_medium_clear(&m);
        if (!o->img) {
            free(o);
            machine_build_fail("a medium cannot be restored");
            return NULL;
        }
        node->ops->hold(node->dev, node->slot, o->img);
    }
    o->node = object_claim(&image_class, o, "image", NULL);
    // The bay's `image` child, found by its lookup (image_object_in), as
    // every entry's child is: under it by path, not one of its attached
    // children (which would list it twice)
    object_detach(o->node);
    object_set_logical_parent(o->node, bay, "image", -1, NULL);
    image_bay_set_object(bay, o->node);
    return o;
}

void image_obj_release(struct image *img);

// An image object goes with its machine (its image closed once the rest of
// the machine is gone) or with an eject (its image already the eject's).
static void image_destroy(void *state, config_t *cfg) {
    (void)cfg;
    image_obj_t *o = state;
    if (image_object_in(o->bay) == o->node)
        image_bay_set_object(o->bay, NULL);
    image_obj_release(o->img);
    object_delete(o->node);
    free(o);
}

const object_build_ops_t image_build_ops = {.construct = image_construct, .destroy = image_destroy};

bool image_build_mount(struct object *bay, struct image *img) {
    config_t *cfg = system_running();
    if (!cfg || !cfg->desc || !bay || !img)
        return true; // no machine is being run: the bay's medium is its own
    image_params_t p;
    char path[DESC_PATH_MAX];
    object_compute_path(bay, path, sizeof path);
    if (!path[0] || snprintf(p.path, sizeof p.path, "%s.image", path) >= (int)sizeof p.path)
        return false;
    image_medium_t m;
    if (!image_medium_of(img, &m))
        return false;
    // The entry first: the build reads its parameters from it
    desc_node_t *e = desc_ensure(cfg->desc, p.path);
    if (e) {
        desc_set_class(e, "image");
        desc_set_params(e, image_medium_value(&m));
    }
    image_medium_clear(&m);
    if (!e)
        return false;
    s_adopt = img;
    s_adopt_bay = bay;
    struct object *node = machine_build_child(cfg, bay, "image", &image_class, &p);
    s_adopt = NULL;
    s_adopt_bay = NULL;
    if (!node) {
        desc_remove(cfg->desc, p.path);
        LOG(0, "Error: %s: the medium has no object", p.path);
        return false;
    }
    // The startup device's medium, before the first instruction: the
    // parameter memory's startup-drive wait follows it
    machine_startup_medium_inserted(cfg, path);
    return true;
}

void image_build_unmount(struct object *node) {
    config_t *cfg = system_running();
    if (!cfg || !node)
        return;
    char path[DESC_PATH_MAX];
    object_compute_path(node, path, sizeof path);
    machine_destroy_child(cfg, node);
    desc_remove(cfg->desc, path);
}
