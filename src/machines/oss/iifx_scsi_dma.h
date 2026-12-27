// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iifx_scsi_dma.h
// The Macintosh IIfx's SCSI DMA controller (Apple 343S0064-A), the wrapper
// around the 5380 cell: bus-master DMA, a FIFO byte-router, a watchdog and
// auto-arbitration.

#ifndef IIFX_SCSI_DMA_H
#define IIFX_SCSI_DMA_H

#include "line.h"
#include "reg_port.h"

#include <stdbool.h>

struct scsi;
struct class_desc;

typedef struct iifx_scsi_dma iifx_scsi_dma_t;

// The wrapper as the build engine makes it (machine_build.h): `scsi_dma`, a
// node of iifx_scsi_dma_class; its registers are its block.
extern const struct class_desc iifx_scsi_dma_class;

// Its register window as a register port: the register is the byte offset in
// the window ($000-$070 the embedded 53C80, $080-$1FF the wrapper's own).
extern const reg_port8_t iifx_scsi_dma_reg_port;

// The 53C80 cell it wraps: the 5380 driving `scsi` (the board's connect).
void iifx_scsi_dma_attach(iifx_scsi_dma_t *d, struct scsi *scsi);

// The receiver of the 5380's /IRQ and DRQ lines (line_connect with the
// wrapper as `rx`): /IRQ feeds the gated /INT, DRQ the bus-master pump.
void iifx_scsi_dma_chip_changed(void *dma, bool level);

// The gated /INT output (line.h), driven on every evaluation; the board
// routes it to the OSS.
line_t *iifx_scsi_dma_irq(iifx_scsi_dma_t *d);

#endif // IIFX_SCSI_DMA_H
