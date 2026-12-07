// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// chip_classes.h
// The classes of chips several families build, each one class however many
// boards carry the chip.  A family builds its object with its own ops
// (object_emit_with: what it hands the chip, and what it keeps around it);
// the class says what the object is and what its block is.

#ifndef CHIP_CLASSES_H
#define CHIP_CLASSES_H

struct class_desc;

// The DBDMA engine (Grand Central's, Heathrow's).  The node's data is the
// dbdma_t; its block is the engine's (dbdma_checkpoint).
extern const struct class_desc dbdma_class;

// The MACE Ethernet controller (TNT's, the AV Quadras').  The node's data is
// the mace_t; its block is the core's (mace_checkpoint).
extern const struct class_desc mace_class;

// Cuda's I2C bus (the AV Quadras', Gossamer's): the node its targets hang
// under.  Built by its own ops where the bus has no state of its own (the
// node is its data); a bus with state registers its own block.
extern const struct class_desc i2c_bus_class;

// The NCR 53C9x SCSI controller, on every board that has one.  The node's
// data is the scsi_53c96_t; its block is the bus it drives (when it has one)
// and the chip.  /RESET reaches the bus it drives; a chip with no bus has
// nothing on the net.
extern const struct class_desc ncr53c96_class;

// The MESH SCSI controller cell (Grand Central's, Heathrow's).  The node's
// data is the mesh_t; its block is the bus it drives and the chip.
extern const struct class_desc mesh_class;

#endif // CHIP_CLASSES_H
