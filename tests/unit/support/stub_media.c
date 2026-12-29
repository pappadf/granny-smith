// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// stub_media.c -- weak fallbacks for what the running machine's media code
// in media.c reaches beyond the media layer (the floppy controller, the SCSI
// bus, the drive catalog, the machine's roles and its description), linked
// with the media layer (USE_MEDIA_LAYER).  A suite of the media record never
// reaches a drive, so each answers "nothing there"; a suite that links the
// real module gets the real symbol, which these never shadow.

#include "drive_catalog.h"
#include "floppy.h"
#include "image.h"
#include "image_class.h"
#include "image_wrap.h"
#include "machine_params.h"
#include "machine_profile.h"
#include "scheduler.h"
#include "scsi.h"
#include "system.h"

__attribute__((weak)) config_t *system_config(void) {
    return NULL;
}
__attribute__((weak)) uint64_t scheduler_instr_count(struct scheduler *s) {
    (void)s;
    return 0;
}
__attribute__((weak)) struct object *machine_find_role_node(const char *role, int nth) {
    (void)role;
    (void)nth;
    return NULL;
}
__attribute__((weak)) int profile_floppy_count(const hw_profile_t *p) {
    (void)p;
    return 0;
}
__attribute__((weak)) int machine_floppy_count(const struct config *cfg) {
    (void)cfg;
    return 0;
}
__attribute__((weak)) void machine_bay_label(const char *bay, char *label, size_t label_len, char *position,
                                             size_t position_len) {
    (void)bay;
    if (label_len)
        label[0] = '\0';
    if (position_len)
        position[0] = '\0';
}
__attribute__((weak)) bool machine_desc_add_bay(machine_desc_t *d, const machine_storage_dev_t *bay,
                                                const char *label) {
    (void)d;
    (void)bay;
    (void)label;
    return false;
}
__attribute__((weak)) int image_wrap_volume(image_t *image, bool cd) {
    (void)cd;
    (void)image;
    return -1;
}
__attribute__((weak)) int floppy_drive_count(const floppy_t *floppy) {
    (void)floppy;
    return 0;
}
__attribute__((weak)) floppy_t *floppy_from_object(struct object *o) {
    (void)o;
    return NULL;
}
__attribute__((weak)) const scsi_cd_drive_t *scsi_cd_drive_at(const scsi_t *bus, unsigned which) {
    (void)bus;
    (void)which;
    return NULL;
}
__attribute__((weak)) int scsi_eject_device(scsi_t *scsi, int id) {
    (void)scsi;
    (void)id;
    return -1;
}
__attribute__((weak)) bool scsi_device_is_cd_drive(const scsi_t *scsi, unsigned which) {
    (void)scsi;
    (void)which;
    return false;
}
__attribute__((weak)) struct image *scsi_device_image(const scsi_t *scsi, unsigned which) {
    (void)scsi;
    (void)which;
    return NULL;
}
__attribute__((weak)) void scsi_add_device(scsi_t *restrict scsi, int scsi_id, const char *vendor, const char *product,
                                           const char *revision, image_t *image, enum scsi_device_type type,
                                           uint16_t block_size, bool read_only) {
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
__attribute__((weak)) const struct drive_model *drive_catalog_find_closest(uint64_t size) {
    (void)size;
    return NULL;
}

__attribute__((weak)) bool image_wrap_needed(image_t *image, bool cd) {
    (void)image;
    (void)cd;
    return false;
}
