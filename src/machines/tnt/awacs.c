// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// awacs.c
// The TNT AWACS sound face: Grand Central's DAVbus cell at island
// +$14000 (the shared model in core/peripherals/davbus.c, AWACS codec
// variant) with its output on DBDMA channel 8 and its input on channel 9.
// This file is the family wiring; the register file, codec shadows and
// channel pacing live in the cell.

#include "tnt.h"

#include "chip_classes.h"
#include "davbus.h"
#include "machine_build.h"
#include "machine_irq.h"
#include "scheduler.h"

#include <stdlib.h>

// The cell's block: its register file and codec shadows.
static void awacs_life_save(void *self, checkpoint_t *cp) {
    CP_FIELD(system_write_checkpoint_data, cp, ((tnt_sound_t *)self)->regs);
}
static void awacs_life_load(void *self, checkpoint_t *cp) {
    CP_FIELD(system_read_checkpoint_data, cp, ((tnt_sound_t *)self)->regs);
}

// Built by the engine (machine_build.h): the cell over its register block,
// paced exactly against the CPU clock, its output on channel 8 and its
// record channel on 9 (silence: see davbus.c), and its sound node; the board
// connects it to the DBDMA engine (tnt_awacs_connect).
static void *awacs_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    tnt_sound_t *snd = calloc(1, sizeof *snd);
    if (!snd)
        return NULL;
    davbus_host_t *h = &snd->host;
    h->node = self; // davbus_init claims it for the sound object
    h->regs = &snd->regs;
    h->sched = cfg->scheduler;
    h->out_chan = 8;
    h->input = true;
    h->in_chan = 9;
    h->cpu_hz = cfg->machine->freq;
    h->screamer = false;
    davbus_register_events(h);
    davbus_init(h);
    davbus_reset(h);
    return snd;
}
static void awacs_build_destroy(void *state, config_t *cfg) {
    tnt_sound_t *snd = state;
    scheduler_forget_source(cfg->scheduler, &snd->host);
    davbus_teardown(&snd->host); // the sound node with it
    free(snd);
}
// Its node's class is the shared sound surface's: its block is these
// operations' (the register file).
static const object_life_t awacs_life = {.save = awacs_life_save, .load = awacs_life_load};
const object_build_ops_t tnt_awacs_build_ops = {
    .construct = awacs_build_construct, .destroy = awacs_build_destroy, .life = &awacs_life};

void tnt_awacs_connect(tnt_gc_t *gc) {
    gc->snd->host.dbdma = gc->dbdma;
    davbus_connect(&gc->snd->host);
}

void tnt_awacs_reset(tnt_sound_t *snd) {
    davbus_reset(&snd->host);
}

uint32_t tnt_awacs_read32(tnt_sound_t *snd, uint32_t offset) {
    return davbus_read32(&snd->host, offset);
}

void tnt_awacs_write32(tnt_sound_t *snd, uint32_t offset, uint32_t value) {
    davbus_write32(&snd->host, offset, value);
}
