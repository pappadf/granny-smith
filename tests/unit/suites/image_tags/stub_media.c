// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// stub_media.c -- what the running machine's media code in
// checkpoint_images.c reaches beyond the image layer (the floppy
// controller, the SCSI bus, the machine's roles and its description, the
// bay registry).  This suite exercises the media record, never a drive, so
// none of these is reached: each answers "nothing there".

#include "floppy.h"
#include "image.h"
#include "image_class.h"
#include "image_wrap.h"
#include "machine_params.h"
#include "machine_profile.h"
#include "scheduler.h"
#include "scsi.h"
#include "system.h"

config_t *system_config(void) {
    return NULL;
}
uint64_t scheduler_instr_count(struct scheduler *s) {
    (void)s;
    return 0;
}
struct object *machine_find_role_node(const char *role, int nth) {
    (void)role;
    (void)nth;
    return NULL;
}
int profile_floppy_count(const hw_profile_t *p) {
    (void)p;
    return 0;
}
int machine_floppy_count(const struct config *cfg) {
    (void)cfg;
    return 0;
}
void machine_bay_label(const char *bay, char *label, size_t label_len, char *position, size_t position_len) {
    (void)bay;
    if (label_len)
        label[0] = '\0';
    if (position_len)
        position[0] = '\0';
}
bool machine_desc_add_bay(machine_desc_t *d, const machine_storage_dev_t *bay, const char *label) {
    (void)d;
    (void)bay;
    (void)label;
    return false;
}
int image_wrap_volume(image_t *image) {
    (void)image;
    return -1;
}
void image_objects_each_held(void (*fn)(struct object *node, struct image *img, void *ud), void *ud) {
    (void)fn;
    (void)ud;
}
int floppy_drive_count(const floppy_t *floppy) {
    (void)floppy;
    return 0;
}
floppy_t *floppy_from_object(struct object *o) {
    (void)o;
    return NULL;
}
const scsi_cd_drive_t *scsi_cd_drive_at(const scsi_t *bus, unsigned which) {
    (void)bus;
    (void)which;
    return NULL;
}
int scsi_eject_device(scsi_t *scsi, int id) {
    (void)scsi;
    (void)id;
    return -1;
}
bool scsi_device_is_cd_drive(const scsi_t *scsi, unsigned which) {
    (void)scsi;
    (void)which;
    return false;
}
struct image *scsi_device_image(const scsi_t *scsi, unsigned which) {
    (void)scsi;
    (void)which;
    return NULL;
}
void scsi_add_device(scsi_t *restrict scsi, int scsi_id, const char *vendor, const char *product, const char *revision,
                     image_t *image, enum scsi_device_type type, uint16_t block_size, bool read_only) {
    (void)scsi;
    (void)scsi_id;
    (void)vendor;
    (void)product;
    (void)revision;
    (void)image;
    (void)type;
    (void)block_size;
    (void)read_only;
}
