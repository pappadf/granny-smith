// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Local stubs for the isolated floppy unit suite.
//
// floppy_gcr.c and floppy_swim.c reach the drive side (floppy.c) for the
// medium in a drive and its control lines; these tests drive the codec and
// the SWIM's write path directly, so the drive side is stubbed here.  The
// media are the real image layer over memory (fake_disk.h).

#include "image.h"
#include "scheduler.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// iwm_tach_signal derives its pulse phase from emulated time.  The codec tests
// never call it, but it is compiled in with the rest of floppy_gcr.c.
double scheduler_time_ns(struct scheduler *restrict scheduler) {
    (void)scheduler;
    return 0.0;
}

// floppy_media_current() consults the drive for the format its medium
// currently carries; these tests drive the geometry helpers directly with
// images they own, so the drive side is stubbed out.  The SWIM write tests
// put their medium in the drive through stub_drive_image.
struct floppy;
image_t *stub_drive_image;

image_t *floppy_drive_image(const struct floppy *floppy, unsigned drive) {
    (void)floppy;
    (void)drive;
    return stub_drive_image;
}

int floppy_drive_format(const struct floppy *floppy, unsigned drive) {
    (void)floppy;
    (void)drive;
    return -1;
}

// floppy_swim.c records the format a write lays down, and hands IWM-mode
// register accesses and the drive's control/status lines to floppy.c; the
// SWIM tests run in ISM mode only and drive neither.
void floppy_media_set_format(struct floppy *floppy, unsigned drive, int format) {
    (void)floppy;
    (void)drive;
    (void)format;
}

uint8_t floppy_iwm_read(struct floppy *floppy, uint32_t offset) {
    (void)floppy;
    (void)offset;
    return 0;
}

void floppy_iwm_write(struct floppy *floppy, uint32_t offset, uint8_t byte) {
    (void)floppy;
    (void)offset;
    (void)byte;
}

uint8_t floppy_iwm_peek(struct floppy *floppy, uint32_t offset) {
    (void)floppy;
    (void)offset;
    return 0;
}

int floppy_disk_status_at(struct floppy *floppy, int drv, uint8_t lines, bool peek) {
    (void)floppy;
    (void)drv;
    (void)lines;
    (void)peek;
    return 0;
}

void floppy_disk_control(struct floppy *floppy) {
    (void)floppy;
}

// The drive-enable tracker is floppy.c's: handed to the test's hook, so a
// test can see the controller state each report was made in.
void (*stub_enbl_hook)(struct floppy *floppy);
void floppy_enbl_update(struct floppy *floppy) {
    if (stub_enbl_hook)
        stub_enbl_hook(floppy);
}
