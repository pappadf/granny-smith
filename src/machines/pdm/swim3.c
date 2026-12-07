// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// swim3.c
// The PDM's face of the shared SWIM3 model (core/peripherals/swim3.c):
// the AMIC island decodes the sixteen registers on $200 centres at
// $50F16000 (index = offset >> 9), the engine streams through the AMIC
// floppy DMA channel, and the IRQ pin lands in the pseudo-VIA2 device
// bank.  Everything the chip owns lives in the shared module; this file
// is the three movers and the interrupt sink the module is bound to, and
// the chip's object (machine.board.amic.floppy.fdc).

#include "pdm.h"

#include "checkpoint.h"
#include "machine_build.h"
#include "scheduler.h"
#include "swim3.h"

#include <stdlib.h>

static bool pdm_fd_dma_running(void *ctx) {
    return pdm_amic_fd_dma_running(ctx);
}

static bool pdm_fd_dma_get(void *ctx, uint8_t *out) {
    return pdm_amic_fd_dma_get(ctx, out);
}

static bool pdm_fd_dma_put(void *ctx, uint8_t value) {
    return pdm_amic_fd_dma_put(ctx, value);
}

static void pdm_fd_set_irq(void *ctx, bool level) {
    pdm_amic_set_fdc_irq(ctx, level);
}

void pdm_swim3_bind(pdm_amic_t *a) {
    const swim3_backend_t be = {
        .dma_running = pdm_fd_dma_running,
        .dma_get = pdm_fd_dma_get,
        .dma_put = pdm_fd_dma_put,
        .set_irq = pdm_fd_set_irq,
        .ctx = a,
    };
    swim3_bind(a->swim3, a->fd, a->sched, &be);
}

uint8_t pdm_swim3_read(pdm_amic_t *a, uint32_t off) {
    return swim3_read(a->swim3, (off >> 9) & 15u);
}

uint8_t pdm_swim3_peek(pdm_amic_t *a, uint32_t off) {
    return swim3_peek(a->swim3, (off >> 9) & 15u);
}

void pdm_swim3_write(pdm_amic_t *a, uint32_t off, uint8_t value) {
    swim3_write(a->swim3, (off >> 9) & 15u, value);
}

// ============================================================
// The object (machine_build.h)
// ============================================================

// The SWIM3's plain-data prefix (the bind wires the tail).
static void swim3_life_save(void *self, checkpoint_t *cp) {
    swim3_checkpoint(self, cp);
}
static void swim3_life_load(void *self, checkpoint_t *cp) {
    swim3_restore(self, cp);
}
static const object_life_t swim3_life = {.save = swim3_life_save, .load = swim3_life_load};

// The SWIM3 with its events; the AMIC binds it to the drive and its floppy
// DMA (pdm_swim3_bind).
static void *swim3_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    swim3_t *sw = calloc(1, sizeof *sw);
    if (!sw)
        return NULL;
    // Its scheduler now, for its events; the drive and the AMIC's movers once,
    // in the AMIC's connect (pdm_swim3_bind)
    sw->sched = cfg->scheduler;
    swim3_register_events(sw);
    swim3_xfer_register_events(sw);
    return sw;
}
static void swim3_destroy(void *state, config_t *cfg) {
    scheduler_forget_source(cfg->scheduler, state);
    free(state);
}
static const object_build_ops_t swim3_build = {.construct = swim3_construct, .destroy = swim3_destroy};
const class_desc_t pdm_swim3_class = {
    .events = swim3_events,
    .build = &swim3_build,
    .life = &swim3_life,
    .name = "amic_swim3",
    .role = "floppy_fdc",
    .doc = "The SWIM3 floppy controller, on the AMIC's floppy DMA channel",
};
