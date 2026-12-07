// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// swim3.c
// The TNT family's face of the shared SWIM3 model (core/peripherals/
// swim3.c): sixteen byte-wide registers on $10 centres at Grand Central
// +$15000 (index = offset >> 4), the IRQ pin on Grand Central interrupt 19,
// and the data path on DBDMA channel 1.
//
// The byte ring between the engine and the channel, and the DBDMA device
// port over it, are the shared runtime/swim3_dbdma.c (Heathrow feeds its
// SWIM3 the same way); this file names Grand Central's channel and
// interrupt, decodes the register window, and is the controller's object
// (machine.board.pci_bridge[0].gc.floppy.fdc).
//
// Sources: Apple, SWIM3 ERS v1.2; the Grand Central register map (Linux
// drivers/block/swim3.c, `struct swim3` at 16-byte stride, DBDMA channel 1
// for the floppy; NetBSD macppc); Open Firmware's own `swim3` package,
// which allocates its buffers with dma-alloc/dma-map-in — the DBDMA path.

#include "tnt.h"

#include "machine_build.h"
#include "scheduler.h"
#include "swim3.h"
#include "swim3_dbdma.h"

#include <stdlib.h>

#define FD_CHAN 1 // Grand Central DBDMA channel 1: the floppy

// The chip's IRQ pin: Grand Central interrupt 19
static void fd_set_irq(void *ctx, bool level) {
    tnt_gc_set_source(ctx, TNT_INT_SWIM3, level);
}

// The controller on the SuperDrive and on channel 1 (Grand Central's
// connect): once.
void tnt_swim3_connect(tnt_gc_t *gc) {
    swim3_dbdma_bind(&gc->fdc->fdport, &gc->fdc->swim3, gc->floppy, gc->fdc->swim3.sched);
    swim3_dbdma_init(&gc->fdc->fdport, gc->dbdma, FD_CHAN, fd_set_irq, gc);
}

uint8_t tnt_swim3_read(tnt_fdc_t *fdc, uint32_t off) {
    return swim3_read(&fdc->swim3, (off >> 4) & 15u);
}

uint8_t tnt_swim3_peek(tnt_fdc_t *fdc, uint32_t off) {
    return swim3_peek(&fdc->swim3, (off >> 4) & 15u);
}

void tnt_swim3_write(tnt_fdc_t *fdc, uint32_t off, uint8_t value) {
    swim3_write(&fdc->swim3, (off >> 4) & 15u, value);
}

// ============================================================
// The object (machine_build.h)
// ============================================================

// The floppy controller (its plain-data prefix) with its DBDMA byte ring.
#define TNT_SWIM3_CP_FIELDS(OP, cp, fdc)                                                                               \
    SWIM3_CP(OP, cp, &(fdc)->swim3);                                                                                   \
    CP_FIELD(OP, cp, (fdc)->fdport.ring)

static void fdc_life_save(void *self, checkpoint_t *cp) {
    tnt_fdc_t *fdc = self;
    TNT_SWIM3_CP_FIELDS(system_write_checkpoint_data, cp, fdc);
}
static void fdc_life_load(void *self, checkpoint_t *cp) {
    tnt_fdc_t *fdc = self;
    TNT_SWIM3_CP_FIELDS(system_read_checkpoint_data, cp, fdc);
}
static const object_life_t fdc_life = {.save = fdc_life_save, .load = fdc_life_load};

// The SWIM3 with its scheduler, for its events.
static void *fdc_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    tnt_fdc_t *fdc = calloc(1, sizeof *fdc);
    if (!fdc)
        return NULL;
    fdc->swim3.sched = cfg->scheduler;
    swim3_register_events(&fdc->swim3);
    swim3_xfer_register_events(&fdc->swim3);
    return fdc;
}
static void fdc_destroy(void *state, config_t *cfg) {
    scheduler_forget_source(cfg->scheduler, &((tnt_fdc_t *)state)->swim3);
    free(state);
}
static const object_build_ops_t fdc_build = {.construct = fdc_construct, .destroy = fdc_destroy};
const class_desc_t tnt_fdc_class = {
    .events = swim3_events,
    .build = &fdc_build,
    .life = &fdc_life,
    .name = "grand_central_swim3",
    .role = "floppy_fdc",
    .doc = "The SWIM3 floppy controller, on Grand Central's DBDMA channel 1",
};
