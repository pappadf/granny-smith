// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_class.c
// The `image` node -- see image_class.h.

#include "image_class.h"

#include "checkpoint.h"
#include "image.h"
#include "image_kind.h"
#include "image_moof.h"
#include "log.h"
#include "machine_profile.h" // machine_build_child, machine_build_fail
#include "media.h"
#include "out.h"
#include "status.h"
#include "storage.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"
#include "vbuf.h"
#include "io/io_leaf.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(image);

// The image an image-class object is.
static struct image *obj_image(struct object *self) {
    const image_obj_t *o = self && object_class(self) == &image_class ? object_data(self) : NULL;
    return o ? o->img : NULL;
}

struct image *image_node_image(struct object *self) {
    return obj_image(self);
}

// The images destroyed image objects held: closed once the rest of the
// machine is gone (a bay's own teardown may still name its medium).
static struct image **s_released;
static int s_n_released, s_cap_released;

// Close `img` with the rest of the machine (image_objects_close_released)
static void image_obj_release(struct image *img) {
    if (!img)
        return;
    for (int i = 0; i < s_n_released; i++)
        if (s_released[i] == img)
            return; // two objects named one image: closed once
    if (s_n_released == s_cap_released) {
        struct image **p = gs_grow(s_released, &s_cap_released, (size_t)s_n_released + 1, sizeof *p, 8);
        if (!p) {
            image_close(img); // closed now rather than leaked
            return;
        }
        s_released = p;
    }
    s_released[s_n_released++] = img;
}

void image_objects_close_released(void) {
    for (int i = 0; i < s_n_released; i++)
        image_close(s_released[i]);
    s_n_released = 0;
}

// ============================================================================
// Building an image object
// ============================================================================
//
// How a medium comes to be an object: the build engine builds an `image`
// object from its entry in the machine's description, and a bay's run-time
// insert and eject edit the description and build or destroy the object
// through the same engine.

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

static void *image_construct(struct object *self, const void *params, config_t *cfg) {
    const image_params_t *p = params;
    struct object *bay = p->adopt ? p->bay : bay_of(p->path);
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
    checkpoint_t *restore = machine_build_restore();
    if (p->adopt) {
        // A run-time insert: the bay holds the image already
        o->img = p->adopt;
    } else {
        // A restore: the medium its entry names, handed to the bay silently
        image_medium_t m;
        if (!restore || !image_medium_from_value(desc_params(desc_find(cfg->desc, p->path)), &m)) {
            free(o);
            machine_build_fail("a medium's description is malformed");
            return NULL;
        }
        o->img = media_restore_image(restore, &m, p->path);
        image_medium_clear(&m);
        if (!o->img) {
            free(o);
            machine_build_fail("a medium cannot be restored");
            return NULL;
        }
        node->ops->hold(node->dev, node->slot, o->img);
    }
    o->node = object_claim(self, &image_class, o, "image", NULL);
    // The bay's `image` child, found by its lookup (image_object_in), as
    // every entry's child is: under it by path, not one of its attached
    // children (which would list it twice)
    object_detach(o->node);
    object_set_logical_parent(o->node, bay, "image", -1, NULL);
    image_bay_set_object(bay, o->node);
    return o;
}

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

static const object_build_ops_t image_build_ops = {.construct = image_construct, .destroy = image_destroy};

// A run-time insert: the bay's entry in the description, then its image
// object built through the engine over the image the bay took.
static bool image_build_mount(struct object *bay, struct image *img) {
    config_t *cfg = system_running();
    if (!cfg || !cfg->desc || !bay || !img)
        return true; // no machine is being run: the bay's medium is its own
    image_params_t p = {.adopt = img, .bay = bay};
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
    struct object *node = machine_build_child(cfg, bay, "image", &image_class, &p);
    if (!node) {
        desc_remove(cfg->desc, p.path);
        LOG(0, "Error: %s: the medium has no object", p.path);
        return false;
    }
    // The startup device's medium, before the first instruction: the
    // parameter memory's startup records follow it
    machine_startup_medium_inserted(cfg, path, img);
    return true;
}

// An eject: the image object and its entry go.
static void image_build_unmount(struct object *node) {
    config_t *cfg = system_running();
    if (!cfg || !node)
        return;
    char path[DESC_PATH_MAX];
    object_compute_path(node, path, sizeof path);
    machine_destroy_child(cfg, node);
    desc_remove(cfg->desc, path);
}

// === Bays ===================================================================

typedef struct {
    struct object *bay;
    const image_node_t *node;
    struct object *image; // the image object in it, or NULL
} bay_rec_t;

static bay_rec_t *s_bays;
static int s_n_bays, s_cap_bays;

static bay_rec_t *bay_find(struct object *bay) {
    for (int i = 0; bay && i < s_n_bays; i++)
        if (s_bays[i].bay == bay)
            return &s_bays[i];
    return NULL;
}

void image_bay_register(struct object *bay, const image_node_t *node) {
    if (!bay || bay_find(bay))
        return;
    if (s_n_bays == s_cap_bays) {
        bay_rec_t *p = gs_grow(s_bays, &s_cap_bays, (size_t)s_n_bays + 1, sizeof *p, 16);
        if (!p)
            return;
        s_bays = p;
    }
    s_bays[s_n_bays++] = (bay_rec_t){.bay = bay, .node = node};
}

void image_bay_unregister(struct object *bay) {
    bay_rec_t *r = bay_find(bay);
    if (r)
        *r = s_bays[--s_n_bays];
}

const image_node_t *image_bay_node(struct object *bay) {
    bay_rec_t *r = bay_find(bay);
    return r ? r->node : NULL;
}

struct object *image_bay_at(const char *path) {
    char p[OBJ_PATH_MAX];
    for (int i = 0; path && i < s_n_bays; i++) {
        object_compute_path(s_bays[i].bay, p, sizeof p);
        if (strcmp(p, path) == 0)
            return s_bays[i].bay;
    }
    return NULL;
}

struct object *image_object_in(struct object *bay) {
    bay_rec_t *r = bay_find(bay);
    return r ? r->image : NULL;
}

void image_bay_set_object(struct object *bay, struct object *node) {
    bay_rec_t *r = bay_find(bay);
    if (r)
        r->image = node;
}

bool image_mounted(struct object *bay, struct image *img) {
    return image_build_mount(bay, img);
}

void image_unmounted(struct image *img) {
    for (int i = 0; img && i < s_n_bays; i++) {
        if (!s_bays[i].image || obj_image(s_bays[i].image) != img)
            continue;
        image_obj_t *o = object_data(s_bays[i].image);
        o->img = NULL; // the caller's now
        image_build_unmount(s_bays[i].image);
        return;
    }
}

void image_objects_each_held(void (*fn)(struct object *node, struct image *img, void *ud), void *ud) {
    for (int i = 0; fn && i < s_n_bays; i++) {
        struct image *img = obj_image(s_bays[i].image);
        if (img)
            fn(s_bays[i].image, img, ud);
    }
}

struct nodes_each {
    void (*fn)(struct object *node, struct image *img, void *ud);
    void *ud;
};

static bool nodes_each_visit(struct object *o, const member_t *via, const char *path, bool basic, bool first,
                             void *ud) {
    (void)via, (void)path, (void)basic, (void)first;
    struct nodes_each *e = ud;
    if (object_class(o) == &image_class) {
        struct image *img = obj_image(o);
        if (img)
            e->fn(o, img, e->ud);
    }
    return true;
}

void image_nodes_each(struct object *root, void (*fn)(struct object *node, struct image *img, void *ud), void *ud) {
    struct nodes_each e = {.fn = fn, .ud = ud};
    if (root && fn)
        object_walk(root, &(object_visitor_t){.object = nodes_each_visit}, &e);
}

// === The block ===============================================================
//
// The storage of a writable image.  An image object of a read-only medium
// (its disk is its base, or a file of the checkpoint's own:
// media.h) has no block.  A restore built the image from the
// description and handed it to the bay before the blocks load, so an object
// has a block exactly when it had one when saved.

static bool image_life_has_block(void *self) {
    const image_obj_t *o = self;
    return o && o->img && image_is_writable(o->img);
}

static void image_life_save(void *self, checkpoint_t *cp) {
    const image_obj_t *o = self;
    image_checkpoint_storage(o->img, cp);
}

static void image_life_load(void *self, checkpoint_t *cp) {
    const image_obj_t *o = self;
    if (storage_restore_from_checkpoint(image_get_storage(o->img), cp) != STATUS_OK) {
        out_printf("Error: cannot restore the disk %s from the checkpoint\n",
                   image_get_filename(o->img) ? image_get_filename(o->img) : "<unnamed>");
        checkpoint_set_error(cp);
    }
}

// The block is the storage's snapshot: one the storage can read
static bool image_life_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)params, (void)facts;
    if (!storage_check_snapshot(cp, 0)) {
        out_printf("Error: the checkpoint's block '%s' is no disk snapshot this build reads\n", path);
        return false;
    }
    return true;
}

static const object_life_t image_life = {
    .save = image_life_save, .load = image_life_load, .has_block = image_life_has_block, .check = image_life_check};

// The kind names, indexed by image_kind_t (image_kind_name spells them).
static const char *const IMAGE_KIND_NAMES[IMAGE_KIND_COUNT] = IMAGE_KIND_NAME_LIST;

static DEF_GETTER(image_attr_kind) {
    return val_enum((int)image_get_kind(image_node_image(self)), IMAGE_KIND_NAMES, IMAGE_KIND_COUNT);
}

static DEF_GETTER(image_attr_source) {
    const char *s = image_get_filename(image_node_image(self));
    return val_str(s ? s : "");
}

static DEF_GETTER(image_attr_export_name) {
    char name[256];
    image_export_name(image_node_image(self), name, sizeof name);
    return val_str(name);
}

static DEF_GETTER(image_attr_encoding) {
    const char *s = image_get_format(image_node_image(self));
    return val_str(s ? s : "");
}

static DEF_GETTER(image_attr_notice) {
    return val_str(image_get_notice(image_node_image(self)));
}

static DEF_GETTER(image_attr_size) {
    return val_uint(8, disk_size(image_node_image(self)));
}

static DEF_GETTER(image_attr_sectors) {
    return val_uint(8, disk_size(image_node_image(self)) / 512u);
}

static DEF_GETTER(image_attr_tag_bytes) {
    return val_uint(4, image_get_tag_bytes(image_node_image(self)));
}

static DEF_GETTER(image_attr_writable) {
    return val_bool(image_is_writable(image_node_image(self)));
}

static DEF_GETTER(image_attr_capture) {
    return val_bool(image_has_capture(image_node_image(self)));
}

static DEF_GETTER(image_attr_delta) {
    const char *s = image_path(image_node_image(self));
    return val_str(s ? s : "");
}

static DEF_GETTER(image_attr_reads) {
    return val_uint(8, image_get_reads(image_node_image(self)));
}

static DEF_GETTER(image_attr_writes) {
    return val_uint(8, image_get_writes(image_node_image(self)));
}

static DEF_GETTER(image_attr_read_errors) {
    return val_uint(8, image_get_read_errors(image_node_image(self)));
}

// The export's work, on either thread
static int work_export_image(io_leaf_t *j) {
    return image_export_run((image_export_t *)j->ud, j->err, sizeof j->err);
}

// Release the export's snapshot and lock
static void cleanup_export_image(io_leaf_t *j) {
    image_export_end((image_export_t *)j->ud);
}

// The export of a device's live image (base + delta) to a new file as an
// I/O job (io_leaf.h): the disk is snapshotted here,
// streamed to the file on the I/O worker (image_export_begin/run/end,
// image.h), and the answer comes when it is done.  `codec` is a .dmg
// export's (image_export_set_codec; NULL: zlib), `what` names the leaf.
static value_t image_export_leaf(struct image *img, const char *dest, const char *codec, const char *what) {
    if (image_path_is_open_writable(dest))
        return val_err("%s: '%s' is attached to a device (E_BUSY)", what, dest);
    char err[256];
    image_export_t *e = image_export_begin(img, dest, err, sizeof err);
    if (!e)
        return val_err("%s: %s", what, err[0] ? err : "cannot export");
    image_export_set_progress(e, io_leaf_report_progress, NULL); // reported to the job, stopped by its cancel
    if (image_export_set_codec(e, codec, err, sizeof err) != 0) {
        image_export_end(e);
        return val_err("%s: %s", what, err);
    }
    io_leaf_t *j = io_leaf_new(dest, NULL);
    if (!j) {
        image_export_end(e);
        return val_err("%s: out of memory", what);
    }
    j->ud = e;
    j->work = work_export_image;
    j->cleanup = cleanup_export_image;
    return io_leaf_dispatch(j);
}

// `export(path, [codec])` -- write the image as it is now (base + delta, and
// the sector tags for a DiskCopy or MOOF destination) to a NEW file; the
// name picks the format (image_export_to), and a .dmg is compressed with
// `codec` (zlib or xz).  Never overwrites, never touches the source.
static DEF_METHOD(image_method_export) {
    struct image *img = image_node_image(self);
    if (!img)
        return val_err("image.export: no image");
    const char *dest = argv[0].s;
    const char *codec = argc > 1 && argv[1].kind == VK_STRING ? argv[1].s : NULL;
    return image_export_leaf(img, dest, codec, "image.export");
}

static const arg_decl_t image_export_args[] = {
    {.name = "path",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .validation_flags = OBJ_ARG_NONEMPTY,
     .doc = "New file: .dmg = UDIF, .dc42/.diskcopy/.image = DiskCopy 4.2 with tags (floppies), .moof = MOOF (GCR "
            "floppies), else raw"},
    {.name = "codec",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "A .dmg's compression: zlib (UDZO) or xz (ULMO: 14-16% smaller on system disks, decodes ~4x slower)",
     .default_doc = "zlib"       },
};

static const member_t image_members[] = {
    {.kind = MK_ATTR,
     .name = "kind",
     .doc = "What its drive presents it as: floppy, hd, cd or profile",
     .attr = {.type = VK_ENUM, .get = image_attr_kind, .set = NULL}         },
    {.kind = MK_ATTR,
     .name = "source",
     .doc = "The path the image was opened from (\"\" for a blank one)",
     .attr = {.type = VK_STRING, .get = image_attr_source, .set = NULL}     },
    {.kind = MK_ATTR,
     .name = "export_name",
     .doc = "The file name for an export of it: its source's, with the ending for what the export writes",
     .attr = {.type = VK_STRING, .get = image_attr_export_name, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "encoding",
     .doc = "Wrapper layers peeled to reach the disk, outermost first: raw, dc42, udif, bin+ndif, moof+dc42, ...",
     .attr = {.type = VK_STRING, .get = image_attr_encoding, .set = NULL}   },
    {.kind = MK_ATTR,
     .name = "notice",
     .doc = "What was repaired to use a damaged image, or why its system cannot start; \"\" for a sound one",
     .attr = {.type = VK_STRING, .get = image_attr_notice, .set = NULL}     },
    {.kind = MK_ATTR,
     .name = "size",
     .doc = "The disk's data bytes (512 per sector; tags not counted)",
     .attr = {.type = VK_UINT, .get = image_attr_size, .set = NULL}         },
    {.kind = MK_ATTR,
     .name = "sectors",
     .doc = "512-byte sectors",
     .attr = {.type = VK_UINT, .get = image_attr_sectors, .set = NULL}      },
    {.kind = MK_ATTR,
     .name = "tag_bytes",
     .doc = "Tag bytes beside each sector: 12 on a 400K/800K GCR floppy, 20 on a ProFile, else 0",
     .attr = {.type = VK_UINT, .get = image_attr_tag_bytes, .set = NULL}    },
    {.kind = MK_ATTR,
     .name = "writable",
     .doc = "True when the guest may write it (false: write-protected)",
     .attr = {.type = VK_BOOL, .get = image_attr_writable, .set = NULL}     },
    {.kind = MK_ATTR,
     .name = "capture",
     .doc = "True for a bit-level capture (a MOOF): a GCR drive reads its captured tracks, not only its sectors",
     .attr = {.type = VK_BOOL, .get = image_attr_capture, .set = NULL}      },
    {.kind = MK_ATTR,
     .name = "delta",
     .doc = "The delta+journal stem of a writable image (\"\" when read-only)",
     .attr = {.type = VK_STRING, .get = image_attr_delta, .set = NULL}      },
    {.kind = MK_ATTR,
     .name = "reads",
     .doc = "Drive reads served from the image since it was opened (what lights the activity light)",
     .attr = {.type = VK_UINT, .get = image_attr_reads, .set = NULL}        },
    {.kind = MK_ATTR,
     .name = "writes",
     .doc = "Drive writes to the image since it was opened",
     .attr = {.type = VK_UINT, .get = image_attr_writes, .set = NULL}       },
    {.kind = MK_ATTR,
     .name = "read_errors",
     .doc = "Reads the backing image could not serve (the guest saw a read error for each)",
     .attr = {.type = VK_UINT, .get = image_attr_read_errors, .set = NULL}  },
    {.kind = MK_METHOD,
     .name = "export",
     .doc = "Save the image as it is now to a new file (Save As)",
     .method = {.args = image_export_args,
                .nargs = 2,
                .result = VK_BOOL,
                .fn = image_method_export,
                .ui_flags = MM_MUTATE | MM_IO,
                .verb_label = "Save image…"}                              },
};

const class_desc_t image_class = {
    .life = &image_life,
    .build = &image_build_ops,
    .params_size = sizeof(image_params_t),
    .name = "image",
    .role = "image",
    .members = image_members,
    .n_members = sizeof(image_members) / sizeof(image_members[0]),
    .doc = "A disk image in a bay: its medium, which the bay's insert and eject change",
};
