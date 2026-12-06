// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_class.c
// The `image` node -- see image_class.h.

#include "image_class.h"

#include "checkpoint.h"
#include "image.h"
#include "image_capture.h"
#include "image_kind.h"
#include "image_wrap.h"
#include "out.h"
#include "status.h"
#include "storage.h"
#include "value.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The export runs as an I/O job (io_leaf.h): the disk is snapshotted and
// write-locked here, streamed to the file on the I/O worker, and the answer
// comes when it is done.  Weak: a unit suite of one drive links no I/O
// leaves, and exports here and now.
value_t io_leaf_export_image(struct image *img, const char *dest, const char *codec, const char *what)
    __attribute__((weak));

// The block's storage I/O, weak for the same reason: a unit suite of one
// drive links no storage engine and saves no image node.
void image_checkpoint_storage(const struct image *image, checkpoint_t *checkpoint) __attribute__((weak));
status_t storage_restore_from_checkpoint(storage_t *storage, checkpoint_t *checkpoint) __attribute__((weak));
int image_wrap_volume(struct image *img) __attribute__((weak));

// The node an image-class object is.
static const image_node_t *node_of(struct object *self) {
    return (const image_node_t *)object_data(self);
}

struct image *image_node_image(struct object *self) {
    const image_node_t *n = node_of(self);
    return (n && n->ops && n->ops->image) ? n->ops->image(n->dev, n->slot) : NULL;
}

// The image the node's bay holds itself (see the header).
static struct image *node_held(const image_node_t *n) {
    if (!n || !n->ops)
        return NULL;
    if (n->ops->held)
        return n->ops->held(n->dev, n->slot);
    return n->ops->image ? n->ops->image(n->dev, n->slot) : NULL;
}

struct image *image_node_held(struct object *self) {
    return node_held(node_of(self));
}

bool image_node_hold(struct object *self, struct image *img) {
    const image_node_t *n = object_class(self) == &image_class ? node_of(self) : NULL;
    if (!n || !n->ops || !n->ops->hold)
        return false;
    n->ops->hold(n->dev, n->slot, img);
    return true;
}

// Every bay's image node, shown or not: what a restore hands a medium to.
static struct object **s_nodes;
static int s_n_nodes, s_cap_nodes;

struct object *image_object_new(image_node_t *node) {
    struct object *o = object_new(&image_class, node, "image");
    if (!o)
        return NULL;
    if (s_n_nodes == s_cap_nodes) {
        int cap = s_cap_nodes ? s_cap_nodes * 2 : 16;
        struct object **p = realloc(s_nodes, (size_t)cap * sizeof *p);
        if (!p) {
            object_delete(o);
            return NULL;
        }
        s_nodes = p;
        s_cap_nodes = cap;
    }
    s_nodes[s_n_nodes++] = o;
    return o;
}

void image_object_delete(struct object **o) {
    if (!o || !*o)
        return;
    for (int i = 0; i < s_n_nodes; i++)
        if (s_nodes[i] == *o) {
            s_nodes[i] = s_nodes[--s_n_nodes];
            break;
        }
    object_delete(*o);
    *o = NULL;
}

struct object *image_object_at(const char *path) {
    char p[OBJ_PATH_MAX];
    for (int i = 0; path && i < s_n_nodes; i++) {
        object_compute_path(s_nodes[i], p, sizeof p);
        if (strcmp(p, path) == 0)
            return s_nodes[i];
    }
    return NULL;
}

void image_objects_each_held(void (*fn)(struct object *node, struct image *img, void *ud), void *ud) {
    for (int i = 0; fn && i < s_n_nodes; i++) {
        struct image *img = image_node_held(s_nodes[i]);
        if (img)
            fn(s_nodes[i], img, ud);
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
        struct image *img = image_node_held(o);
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
// The storage of the image the bay holds (none when it holds none, or shows
// another bay's).  A restore opened the image from the description and
// handed it to the bay before the blocks load (image_node_hold), so a bay
// holds one here exactly when it held one when saved.

static void image_life_save(void *self, checkpoint_t *cp) {
    struct image *img = node_held(self);
    if (img)
        image_checkpoint_storage(img, cp);
}

static void image_life_load(void *self, checkpoint_t *cp) {
    struct image *img = node_held(self);
    if (!img)
        return;
    if (storage_restore_from_checkpoint(image_get_storage(img), cp) != STATUS_OK) {
        out_printf("Error: storage_restore_from_checkpoint failed for %s\n",
                   image_get_filename(img) ? image_get_filename(img) : "<unnamed>");
        checkpoint_set_error(cp);
        return;
    }
    // A volume that was attached through the wrapper is re-wrapped, so the
    // SCSI device that serves it sees the same disk.  After the blocks are
    // restored, not before: the wrapper is built from what the disk holds,
    // and a consolidated checkpoint whose image file was gone restores onto
    // a zero-filled placeholder, where a sniff finds no volume.  A volume
    // that was wrapped and cannot be again fails the restore rather than
    // coming back at the wrong offsets.
    if (image_restore_wrap(img)) {
        image_set_restore_wrap(img, false);
        if (image_wrap_volume(img) <= IMAGE_WRAP_NONE) {
            out_printf("Error: cannot re-wrap volume %s while restoring checkpoint\n", image_get_filename(img));
            checkpoint_set_error(cp);
        }
    }
}

static const object_life_t image_life = {.save = image_life_save, .load = image_life_load};

// The kind names, indexed by image_kind_t (image_kind_name spells them).
static const char *const IMAGE_KIND_NAMES[IMAGE_KIND_COUNT] = {
    [IMAGE_KIND_NONE] = "none", [IMAGE_KIND_FLOPPY] = "floppy",   [IMAGE_KIND_HD] = "hd",
    [IMAGE_KIND_CD] = "cd",     [IMAGE_KIND_PROFILE] = "profile",
};

static DEF_GETTER(image_attr_kind) {
    return val_enum((int)image_get_kind(image_node_image(self)), IMAGE_KIND_NAMES, IMAGE_KIND_COUNT);
}

static DEF_GETTER(image_attr_source) {
    const char *s = image_get_filename(image_node_image(self));
    return val_str(s ? s : "");
}

static DEF_GETTER(image_attr_encoding) {
    const char *s = image_get_format(image_node_image(self));
    return val_str(s ? s : "");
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
    if (io_leaf_export_image)
        return io_leaf_export_image(img, dest, codec, "image.export");
    if (image_export_to_codec(img, dest, codec) != 0)
        return val_err("image.export: failed to write '%s' (refuses to overwrite an existing file)", dest);
    return val_bool(true);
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
     .attr = {.type = VK_ENUM, .get = image_attr_kind, .set = NULL}                                             },
    {.kind = MK_ATTR,
     .name = "source",
     .doc = "The path the image was opened from (\"\" for a blank one)",
     .attr = {.type = VK_STRING, .get = image_attr_source, .set = NULL}                                         },
    {.kind = MK_ATTR,
     .name = "encoding",
     .doc = "Wrapper layers peeled to reach the disk, outermost first: raw, dc42, udif, bin+ndif, moof+dc42, ...",
     .attr = {.type = VK_STRING, .get = image_attr_encoding, .set = NULL}                                       },
    {.kind = MK_ATTR,
     .name = "size",
     .doc = "The disk's data bytes (512 per sector; tags not counted)",
     .attr = {.type = VK_UINT, .get = image_attr_size, .set = NULL}                                             },
    {.kind = MK_ATTR,
     .name = "sectors",
     .doc = "512-byte sectors",
     .attr = {.type = VK_UINT, .get = image_attr_sectors, .set = NULL}                                          },
    {.kind = MK_ATTR,
     .name = "tag_bytes",
     .doc = "Tag bytes beside each sector: 12 on a 400K/800K GCR floppy, 20 on a ProFile, else 0",
     .attr = {.type = VK_UINT, .get = image_attr_tag_bytes, .set = NULL}                                        },
    {.kind = MK_ATTR,
     .name = "writable",
     .doc = "True when the guest may write it (false: write-protected)",
     .attr = {.type = VK_BOOL, .get = image_attr_writable, .set = NULL}                                         },
    {.kind = MK_ATTR,
     .name = "capture",
     .doc = "True for a bit-level capture (a MOOF): a GCR drive reads its captured tracks, not only its sectors",
     .attr = {.type = VK_BOOL, .get = image_attr_capture, .set = NULL}                                          },
    {.kind = MK_ATTR,
     .name = "delta",
     .doc = "The delta+journal stem of a writable image (\"\" when read-only)",
     .attr = {.type = VK_STRING, .get = image_attr_delta, .set = NULL}                                          },
    {.kind = MK_ATTR,
     .name = "reads",
     .doc = "Drive reads served from the image since it was opened (what lights the activity light)",
     .attr = {.type = VK_UINT, .get = image_attr_reads, .set = NULL, .presentation_flags = VFLAG_VOLATILE}      },
    {.kind = MK_ATTR,
     .name = "writes",
     .doc = "Drive writes to the image since it was opened",
     .attr = {.type = VK_UINT, .get = image_attr_writes, .set = NULL, .presentation_flags = VFLAG_VOLATILE}     },
    {.kind = MK_ATTR,
     .name = "read_errors",
     .doc = "Reads the backing image could not serve (the guest saw a read error for each)",
     .attr = {.type = VK_UINT, .get = image_attr_read_errors, .set = NULL, .presentation_flags = VFLAG_VOLATILE}},
    {.kind = MK_METHOD,
     .name = "export",
     .doc = "Save the image as it is now to a new file (Save As)",
     .method = {.args = image_export_args,
                .nargs = 2,
                .result = VK_BOOL,
                .fn = image_method_export,
                .ui_flags = MM_MUTATE | MM_IO,
                .verb_label = "Save image…"}                                                                  },
};

const class_desc_t image_class = {
    .life = &image_life,
    .name = "image",
    .role = "image",
    .members = image_members,
    .n_members = sizeof(image_members) / sizeof(image_members[0]),
    .doc = "A disk image in a bay: its medium, which the bay's insert and eject change",
};
