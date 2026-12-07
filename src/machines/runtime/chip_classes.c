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
#include "scsi_mesh.h"

// === dbdma ==================================================================

static void dbdma_life_save(void *self, checkpoint_t *cp) {
    dbdma_checkpoint((dbdma_t *)self, cp);
}
static void dbdma_life_load(void *self, checkpoint_t *cp) {
    dbdma_load((dbdma_t *)self, cp);
}
// On its board's /RESET: every channel's registers to power-on.
static void dbdma_life_reset(void *self) {
    dbdma_reset((dbdma_t *)self);
}
static const object_life_t dbdma_life = {.save = dbdma_life_save, .load = dbdma_life_load, .reset = dbdma_life_reset};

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

// The receive and transmit engines, where the board paces them (each saved)
static const event_decl_t mace_events[] = {
    {"rx", true },
    {"tx", true },
    {NULL, false}
};

const class_desc_t mace_class = {
    .events = mace_events,
    .life = &mace_life,
    .name = "mace",
    .role = "ethernet",
    .doc = "The MACE Ethernet controller",
};

// === ncr53c96 ===============================================================

// On every board that has one the chip is on /RESET: its configuration and
// FIFO clear, then the bus it drives is reset.
static void ncr53c96_life_reset(void *self) {
    scsi_53c96_reset((scsi_53c96_t *)self);
    scsi_t *bus = scsi_53c96_bus((scsi_53c96_t *)self);
    if (bus)
        scsi_reset_pin(bus);
}
// The bus it drives (its targets, the selection), then the chip: one block,
// as the 5380's holds its bus.  A chip with no bus saves itself alone.
static void ncr53c96_life_save(void *self, checkpoint_t *cp) {
    scsi_t *bus = scsi_53c96_bus((scsi_53c96_t *)self);
    if (bus)
        scsi_checkpoint(bus, cp);
    scsi_53c96_checkpoint((scsi_53c96_t *)self, cp);
}
static void ncr53c96_life_load(void *self, checkpoint_t *cp) {
    scsi_t *bus = scsi_53c96_bus((scsi_53c96_t *)self);
    if (bus)
        scsi_load(bus, cp);
    scsi_53c96_load((scsi_53c96_t *)self, cp);
}
static const object_life_t ncr53c96_life = {
    .save = ncr53c96_life_save, .load = ncr53c96_life_load, .reset = ncr53c96_life_reset};

const class_desc_t ncr53c96_class = {
    .life = &ncr53c96_life,
    .name = "ncr53c96",
    .role = "scsi_controller",
    .doc = "The NCR 53C9x SCSI controller and the bus it drives",
};

// === mesh ===================================================================

// The node's data is the mesh_t: its block is the bus it drives and then the
// chip, as a 5380's holds its bus.  The cell and its bus are on the board's
// /RESET net.
static void mesh_life_save(void *self, checkpoint_t *cp) {
    mesh_t *m = self;
    if (m->bus)
        scsi_checkpoint(m->bus, cp);
    mesh_checkpoint(m, cp);
}
static void mesh_life_load(void *self, checkpoint_t *cp) {
    mesh_t *m = self;
    if (m->bus)
        scsi_load(m->bus, cp);
    mesh_load(m, cp);
}
static void mesh_life_reset(void *self) {
    mesh_t *m = self;
    mesh_reset(m); // the cell, then the bus it drives
    if (m->bus)
        scsi_reset_pin(m->bus);
}
static const object_life_t mesh_life = {.save = mesh_life_save, .load = mesh_life_load, .reset = mesh_life_reset};

const class_desc_t mesh_class = {
    .life = &mesh_life,
    .name = "mesh",
    .role = "scsi_controller",
    .doc = "The MESH SCSI controller cell and the bus it drives",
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
