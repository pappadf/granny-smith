// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_class.h
// The object-model node of an image: `image`, the same class under every
// drive that holds one -- machine.floppy.drive[N].image, a SCSI or ATAPI
// device's, machine.ata.device[U].image, the Lisa's machine.hd.image -- and
// nothing else: there is no list of open images (docs/internals/core/storage/image_kind.md §3).
// What differs per drive is how to find its image: the
// drive hands it in as an op; every member is the class's.
//
// Its checkpoint block is the image's storage (its blocks, tags in-band);
// what the medium is -- its file, kind, delta -- is in the machine's
// description, from which a restore opens it and hands it to the bay
// (image_node_hold) before the blocks load.

#ifndef IMAGE_CLASS_H
#define IMAGE_CLASS_H

#include "object.h"

struct image;

// What a drive's eject answers.
#define IMAGE_EJECT_OK     0
#define IMAGE_EJECT_EMPTY  -1 // nothing to eject
#define IMAGE_EJECT_LOCKED -2 // the guest has locked the drive (PREVENT MEDIUM REMOVAL)

// How a drive's node finds its image.  The image has no eject of its own:
// the bay's `eject` is the one way to take it out.
typedef struct image_node_ops {
    struct image *(*image)(void *dev, unsigned slot); // the image shown, or NULL
    // The image this bay holds itself, where the node may show another bay's
    // (an ATA unit's disc is its ATAPI drive's): what its block saves and the
    // machine closes.  NULL: `image`.
    struct image *(*held)(void *dev, unsigned slot);
    // A restore, before the machine's blocks load: the bay takes `img`, the
    // medium the checkpoint's description names for it, silently -- no
    // insertion event, no line, no notice; the bay's own block, loaded next,
    // holds everything else.
    void (*hold)(void *dev, unsigned slot, struct image *img);
} image_node_ops_t;

// One node: the drive (`dev`, `slot`) and its ops; the object's data.
typedef struct image_node {
    const image_node_ops_t *ops;
    void *dev;
    unsigned slot;
} image_node_t;

// The image class (members in image_class.c).
extern const class_desc_t image_class;

// The image `self` (an image-class object) shows now, or NULL.
struct image *image_node_image(struct object *self);

// The image `self`'s bay holds itself (image_node_ops_t.held), or NULL.
struct image *image_node_held(struct object *self);

// Hand `img` to `self`'s bay on a restore (image_node_ops_t.hold); false when
// the bay cannot take one.
bool image_node_hold(struct object *self, struct image *img);

// A bay's image node (the object of `node`, named "image"), and its end.
// The bay shows it only while it holds a medium; a restore finds it by its
// path all the same (image_object_at), to hand it the medium.
struct object *image_object_new(image_node_t *node);
void image_object_delete(struct object **o);

// The image node whose path is `path`, shown or not (NULL: none).
struct object *image_object_at(const char *path);

// Every image a bay holds (image_node_held), with its node, shown or not: the
// images the machine closes when it goes.
void image_objects_each_held(void (*fn)(struct object *node, struct image *img, void *ud), void *ud);

// Every image a bay under `root` holds (image_node_held), with its node, in
// the tree's order.
void image_nodes_each(struct object *root, void (*fn)(struct object *node, struct image *img, void *ud), void *ud);

#endif // IMAGE_CLASS_H
