// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// chip_classes.c
// See chip_classes.h.

#include "chip_classes.h"

#include "checkpoint.h"
#include "dbdma.h"
#include "mace.h"
#include "machine.h"
#include "object.h"
#include "scsi.h"
#include "scsi_53c96.h"

// === dbdma ==================================================================

static void dbdma_life_save(void *self, checkpoint_t *cp) {
    dbdma_checkpoint((dbdma_t *)self, cp);
}
static void dbdma_life_load(void *self, checkpoint_t *cp) {
    dbdma_load((dbdma_t *)self, cp);
}
static const object_life_t dbdma_life = {.save = dbdma_life_save, .load = dbdma_life_load};

const class_desc_t dbdma_class = {
    .life = &dbdma_life,
    .name = "dbdma",
    .doc = "A DBDMA engine: its channel register blocks",
};

// === mace ===================================================================

static void mace_life_save(void *self, checkpoint_t *cp) {
    mace_checkpoint((const mace_t *)self, cp);
}
static void mace_life_load(void *self, checkpoint_t *cp) {
    mace_restore((mace_t *)self, cp);
}
static const object_life_t mace_life = {.save = mace_life_save, .load = mace_life_load};

const class_desc_t mace_class = {
    .life = &mace_life,
    .name = "mace",
    .role = "ethernet",
    .doc = "The MACE Ethernet controller",
};

// === ncr53c96 ===============================================================

static void ncr53c96_life_reset(void *self) {
    scsi_t *bus = scsi_53c96_bus((scsi_53c96_t *)self);
    if (bus)
        scsi_reset_pin(bus);
}
static const object_life_t ncr53c96_life = {.reset = ncr53c96_life_reset};

const class_desc_t ncr53c96_class = {
    .life = &ncr53c96_life,
    .name = "ncr53c96",
    .role = "scsi_controller",
    .doc = "The NCR 53C9x SCSI controller and the bus it drives",
};

// === i2c_bus ================================================================

// A bus with no state of its own: the node is its data.
static void *i2c_bus_construct(struct object *self, const void *params, struct config *cfg) {
    (void)params;
    (void)cfg;
    return self;
}
static const object_build_ops_t i2c_bus_build = {.construct = i2c_bus_construct};

const class_desc_t i2c_bus_class = {
    .build = &i2c_bus_build,
    .name = "i2c_bus",
    .doc = "Cuda's I2C bus: the node its targets hang under",
};
