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

// iwm.c records the format a write lays down, and hands the drive's control
// and status lines to floppy.c's Sony drive protocol; the SWIM tests run in
// ISM mode and need no drive answer.
void floppy_media_set_format(struct floppy *floppy, unsigned drive, int format) {
    (void)floppy;
    (void)drive;
    (void)format;
}

int sony_drive_sense(struct floppy *floppy, int drv, unsigned addr, bool peek) {
    (void)floppy;
    (void)drv;
    (void)addr;
    (void)peek;
    return 0;
}

void sony_drive_strobe(struct floppy *floppy, int drv, unsigned addr) {
    (void)floppy;
    (void)drv;
    (void)addr;
}

void floppy_mech_set_side(struct floppy *floppy, unsigned drive, int side) {
    (void)floppy;
    (void)drive;
    (void)side;
}

// A drive whose /ENBL went high presets its latches (floppy.c): counted, so a
// test sees which drive the chip let go of.
int stub_preset_calls;
int stub_preset_last;
void floppy_drive_preset_latches(struct floppy *floppy, int drv) {
    (void)floppy;
    stub_preset_calls++;
    stub_preset_last = drv;
}
