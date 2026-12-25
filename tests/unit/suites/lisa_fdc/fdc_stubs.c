// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Local stubs for the isolated lisa_fdc unit suite.
//
// lisa_fdc.c references a few symbols that belong to subsystems this suite does
// not link: the Sony GCR geometry helpers (floppy_gcr.c) and the guest-PC fetch
// used only by the level-1 floppy command trace (cpu.c).  None are reached on
// the command paths these tests exercise — the geometry stubs compute the real
// zone layout so the media tests address the right sectors, and the trace
// evaluates cpu_get_pc() only
// when the lisa_fdc class's log level is raised — so trivial stubs satisfy the linker
// without pulling in the CPU or the IWM.

#include "cpu.h"
#include "floppy_geometry.h"

#include <stddef.h>
#include <stdint.h>

uint32_t cpu_get_pc(cpu_t *restrict cpu) {
    (void)cpu;
    return 0;
}

// The Sony's five 16-track zones of 12 down to 8 sectors, the sides of a
// track stored together (the layout the real helpers implement).
int floppy_zone_sectors_per_track(int track) {
    return 12 - track / 16;
}

size_t floppy_zone_image_offset(int track, int side, int num_sides) {
    size_t off = 0;
    for (int t = 0; t < track; t++)
        off += (size_t)floppy_zone_sectors_per_track(t) * 512u * (size_t)num_sides;
    return off + (size_t)side * (size_t)floppy_zone_sectors_per_track(track) * 512u;
}

// The media tests create blank diskettes through image_create_blank_kind,
// which asks for the per-machine delta directory; no checkpoint runs here.
#include "checkpoint_machine.h"
const char *checkpoint_machine_dir(void) {
    return NULL;
}

// Nor is a medium rebuilt from recorded parameters, so none is wrapped again.
#include "image_wrap.h"
int image_wrap_apply(image_t *image, const image_wrap_params_t *params) {
    (void)image;
    (void)params;
    return -1;
}
