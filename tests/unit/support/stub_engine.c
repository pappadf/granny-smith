// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// stub_engine.c
// Weak fallbacks for the build engine's and the machine's lookups, linked
// into every suite: a suite that builds a device on its own (its class's
// build operations and its constructor's object_claim are compiled in, never
// run by an engine) links without the engine, the role lookups or the
// classes a device's children() names.  A suite that links the real module
// gets the real symbol; these never shadow one.

// A suite built without the emulator core's include paths (the codecs, the
// archive peeler) links none of the modules these serve.
#if __has_include("object.h") && __has_include("dma_mem.h")
#include "checkpoint.h"
#include "dma_mem.h"
#include "object.h"
#include "io/io_leaf.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

struct config;
struct scsi;
struct av_singer;
struct av_psc;

// Without the engine a device's node is a plain new one (when the suite has
// object_new at all).
extern struct object *object_new(const class_desc_t *cls, void *instance_data, const char *name) __attribute__((weak));
__attribute__((weak)) struct object *object_claim(struct object *node, const class_desc_t *cls, void *instance_data,
                                                  const char *name, struct object *parent) {
    (void)node, (void)parent;
    return object_new ? object_new(cls, instance_data, name) : NULL;
}

__attribute__((weak)) void object_emit_child(struct object_emit *e, const char *name, const class_desc_t *cls,
                                             const void *params) {
    (void)e, (void)name, (void)cls, (void)params;
}
__attribute__((weak)) void object_emit_with(struct object_emit *e, const char *name, const class_desc_t *cls,
                                            const object_build_ops_t *ops, size_t params_size, const void *params) {
    (void)e, (void)name, (void)cls, (void)ops, (void)params_size, (void)params;
}

__attribute__((weak)) void *machine_built_state(struct config *cfg, struct object *node) {
    (void)cfg, (void)node;
    return NULL;
}
__attribute__((weak)) void *machine_built_child(struct config *cfg, struct object *parent, const char *name) {
    (void)cfg, (void)parent, (void)name;
    return NULL;
}

__attribute__((weak)) const class_desc_t *sound_class_named(const char *class_name) {
    (void)class_name;
    return NULL;
}

__attribute__((weak)) const dma_mem_port_t dma_mem_port_physical = {0};
__attribute__((weak)) const class_desc_t iw_printer_class = {.name = "iw_printer"};

// The AV PSC's sound engine, for a suite that builds the PSC alone.
__attribute__((weak)) const object_build_ops_t av_singer_build_ops = {0};
__attribute__((weak)) void av_singer_set_psc(struct av_singer *s, struct av_psc *psc) {
    (void)s, (void)psc;
}
__attribute__((weak)) void av_singer_start_frames(struct av_singer *s) {
    (void)s;
}
__attribute__((weak)) void av_singer_cadence_changed(struct av_singer *s) {
    (void)s;
}

// A CPU built by its class's construct attaches itself to the scheduler; a
// suite that builds a CPU without one never runs that construct.
struct scheduler;
struct sched_cpu_if;
__attribute__((weak)) void scheduler_attach_cpu(struct scheduler *s, const struct sched_cpu_if *cpu) {
    (void)s, (void)cpu;
}

// The NVRAM holders' constructs write the configuration's records with their
// family's seeding; a suite that builds the chip alone has no family.
struct machine_build_params;
__attribute__((weak)) void tnt_nvram_seed(uint8_t *nv, const struct machine_build_params *p) {
    (void)nv, (void)p;
}
__attribute__((weak)) void gos_nvram_seed(uint8_t *nv, const struct machine_build_params *p) {
    (void)nv, (void)p;
}
// The I/O-job leaf (io/io_leaf.c) runs its work on the I/O worker through
// the mailbox; a suite that links an object with an I/O method (the image
// node's export) but not the worker runs the work here and now.  The answer
// is built without the value module, which such a suite may not link.
__attribute__((weak)) io_leaf_t *io_leaf_new(const char *a, const char *b) {
    (void)a, (void)b;
    return (io_leaf_t *)calloc(1, sizeof(io_leaf_t));
}
__attribute__((weak)) void io_leaf_free(io_leaf_t *j) {
    if (j && j->cleanup)
        j->cleanup(j);
    free(j);
}
__attribute__((weak)) int io_leaf_report_progress(void *ctx, uint64_t done, uint64_t total) {
    (void)ctx, (void)done, (void)total;
    return 0;
}
__attribute__((weak)) value_t io_leaf_dispatch(io_leaf_t *j) {
    int rc = j->work(j);
    io_leaf_free(j);
    return (value_t){.kind = VK_BOOL, .b = rc == 0};
}
// The image layer's two links outward.  The bare-volume wrapper embeds the
// generated GSDisk driver (image_wrap.c, built by the m68k assembler), which
// unit suites do not link: an image here is never wrapped.  And a writable
// image keeps its delta beside the machine's checkpoints when there is a
// machine (checkpoint_machine_dir); a suite has none, so deltas go to the
// scratch root.
// (The storage headers are not included: a suite may build with an include
// path that has no peeler.h under them.)
struct image;
struct image_wrap_params;
struct image_medium;
__attribute__((weak)) int image_wrap_volume(struct image *image, bool cd) {
    (void)cd;
    (void)image;
    return 0; // IMAGE_WRAP_NONE
}
__attribute__((weak)) int image_wrap_apply(struct image *image, const struct image_wrap_params *params) {
    (void)image, (void)params;
    return -1;
}
__attribute__((weak)) const char *checkpoint_machine_dir(void) {
    return NULL;
}
// The media record's files in a checkpoint (media.c): a suite that links
// the media layer without checkpoint.c writes and reads none.
__attribute__((weak)) void checkpoint_embedded_begin(checkpoint_t *checkpoint, const char *id) {
    (void)checkpoint, (void)id;
}
__attribute__((weak)) void checkpoint_embedded_end(checkpoint_t *checkpoint) {
    (void)checkpoint;
}
__attribute__((weak)) bool checkpoint_embedded_open(checkpoint_t *checkpoint, const char *id) {
    (void)checkpoint, (void)id;
    return false;
}
__attribute__((weak)) bool checkpoint_embedded_close(checkpoint_t *checkpoint) {
    (void)checkpoint;
    return false;
}
// A bay's medium is built as an `image` object by the engine (image_class.c).
// A suite of one drive builds no machine: its media are its own, never
// built, mounted or restored as objects.
__attribute__((weak)) checkpoint_t *machine_build_restore(void) {
    return NULL;
}
__attribute__((weak)) void machine_build_fail(const char *why) {
    (void)why;
}
__attribute__((weak)) struct object *machine_build_child(struct config *cfg, struct object *parent, const char *name,
                                                         const class_desc_t *cls, const void *params) {
    (void)cfg, (void)parent, (void)name, (void)cls, (void)params;
    return NULL;
}
__attribute__((weak)) void machine_destroy_child(struct config *cfg, struct object *node) {
    (void)cfg, (void)node;
}
__attribute__((weak)) void machine_startup_medium_inserted(struct config *cfg, const char *bay) {
    (void)cfg, (void)bay;
}
__attribute__((weak)) struct image *media_restore_image(checkpoint_t *cp, const struct image_medium *m,
                                                        const char *path) {
    (void)cp, (void)m, (void)path;
    return NULL;
}
#endif
