// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_class.h
// The object-model node of a medium: `image`, the same class in every bay
// -- machine.floppy.drive[N].image, a SCSI or ATAPI device's,
// machine.board.grackle.heathrow.ata.channel[C].device[U].image, the Lisa's machine.disk.image -- and nothing
// else: there is no list of open images (docs/internals/core/storage/image_kind.md §3).
//
// A medium is a child of its bay, with parameters: its entry in the
// machine's description, "<bay>.image" (class image; the medium's
// parameters, image_medium_value).  It exists exactly while the bay holds a
// medium.  The build makes it from the description (a restore's medium is
// opened from its parameters and handed to its bay before any block loads);
// at run time a bay's insert adds the entry and builds it (image_mounted),
// and every eject removes both (ejected_release).  Its checkpoint block is
// the image's storage (its blocks, tags in-band).

#ifndef IMAGE_CLASS_H
#define IMAGE_CLASS_H

#include "description.h"
#include "object.h"

struct image;

// What a drive's eject answers.
#define IMAGE_EJECT_OK     0
#define IMAGE_EJECT_EMPTY  -1 // nothing to eject
#define IMAGE_EJECT_LOCKED -2 // the guest has locked the drive (PREVENT MEDIUM REMOVAL)

// How a bay holds its medium.  The image has no eject of its own: the bay's
// `eject` is the one way to take it out.
typedef struct image_node_ops {
    struct image *(*image)(void *dev, unsigned slot); // the image the bay shows, or NULL
    // The image this bay holds itself, where the bay may show another bay's
    // (an ATA unit's disc is its ATAPI drive's).  NULL: `image`.
    struct image *(*held)(void *dev, unsigned slot);
    // A restore's build: the bay takes `img`, the medium its description
    // names, silently -- no insertion event, no line, no notice; the bay's
    // own block, loaded after the build, holds everything else.
    void (*hold)(void *dev, unsigned slot, struct image *img);
} image_node_ops_t;

// One bay: the drive (`dev`, `slot`) and its ops.
typedef struct image_node {
    const image_node_ops_t *ops;
    void *dev;
    unsigned slot;
} image_node_t;

// The image class (members in image_class.c), and how the build engine
// builds one (image_build.c).
extern const class_desc_t image_class;

// An image object's parameters, as the build hands them to its construct:
// the path of its entry, from which it reads the medium.
typedef struct image_params {
    char path[DESC_PATH_MAX];
} image_params_t;

// An image object's state: the image, its node, and the bay it is in.
typedef struct image_obj {
    struct image *img;
    struct object *node;
    struct object *bay;
} image_obj_t;

// --- Bays -------------------------------------------------------------------

// A bay owner declares each of its bays (the drive[n] / device[n] object and
// how it holds a medium) when it makes it, and withdraws it when it goes.
void image_bay_register(struct object *bay, const image_node_t *node);
void image_bay_unregister(struct object *bay);
// The bay `bay` declared (NULL: none).
const image_node_t *image_bay_node(struct object *bay);
// The bay registered at canonical path `path` (NULL: none).
struct object *image_bay_at(const char *path);
// The image object in `bay` (its `image` child), or NULL when it holds none.
struct object *image_object_in(struct object *bay);
// Record `node` (NULL: none) as the image object in `bay` (the build's).
void image_bay_set_object(struct object *bay, struct object *node);

// A bay took `img` at run time (an insert, or a bus's attach): its entry in
// the description and its image object follow.  False (the image still the
// bay's) when they cannot be made.
bool image_mounted(struct object *bay, struct image *img);
// The bay that held `img` gave it up (ejected_release): its entry and image
// object go; the image is the caller's.
void image_unmounted(struct image *img);

// --- Images ------------------------------------------------------------------

// The image `self` (an image-class object) is, or NULL.
struct image *image_node_image(struct object *self);

// Every image object under `root`, with its image, in the tree's order.
void image_nodes_each(struct object *root, void (*fn)(struct object *node, struct image *img, void *ud), void *ud);
// Every image a bay holds, with its object.
void image_objects_each_held(void (*fn)(struct object *node, struct image *img, void *ud), void *ud);

// The images the machine's destroyed image objects held, closed now that
// nothing else is left of the machine (system_destroy).
void image_objects_close_released(void);

// The restore whose description the build makes media from (NULL: none,
// a boot).  Set by system_create around the build (image_build.c).
struct checkpoint;
void image_build_restore_from(struct checkpoint *cp);

#endif // IMAGE_CLASS_H
