// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// glue_io.c
// The GLUE family's dispatch tables for the I/O engine (board_io.c).  GLUE
// (here) and MDU+RBV (mdu_io.c) each install their own table + mirror +
// device set through the board descriptor (m68k_board_io.c).  The decode and
// per-window bus penalties are the SE/30 / IIcx logic verbatim (those were
// byte- and behaviour-identical); only the dispatch is table-driven.

#include "glue_io.h"
#include "glue.h"

#include "m68k_board.h" // m68k_board_desc_t + m68k_board_io_install

#include "asc.h"
#include "floppy.h"
#include "scc.h"
#include "scsi.h"
#include "via.h"

#include <stdbool.h>

// ============================================================
// GLUE family tables
// ============================================================

// Per-window access penalties (cycles): VIA syncs to the E-clock (~16),
// everything else costs ~2 on top of the ~4 baseline.
#define GLUE_VIA_IO_PENALTY  16
#define GLUE_SCC_IO_PENALTY  2
#define GLUE_SCSI_IO_PENALTY 2
#define GLUE_ASC_IO_PENALTY  2
#define GLUE_SWIM_IO_PENALTY 2

// The canonical GLUE $50Fxxxxx decode, expressed as data.  Windows are
// half-open [base, end); the gap [$08000,$10000) and anything past $18000 are
// unmapped (read 0 / write ignored).  SCSI {DRQ,BLIND} are the pseudo-DMA
// windows: every access is a /DACK cycle of the 5380, whatever the byte
// offset within the window (BOARD_IO_DACK).  The two VIA windows are register-port
// rows: RS3..RS0 on A12..A9, and the chip answers both byte lanes (the
// board ignores A0 for it).
//
//   base     end      device            penalty               xform               rd  wr     name
const board_io_range_t glue_io_ranges_tbl[] = {
    {0x00000, 0x02000, BOARD_DEV_VIA1, GLUE_VIA_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "via1", .esync = 1,
     .reg_shift = 9, .reg_mask = 15},
    {0x02000, 0x04000, BOARD_DEV_VIA2, GLUE_VIA_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "via2", .esync = 1,
     .reg_shift = 9, .reg_mask = 15},
    {0x04000, 0x06000, BOARD_DEV_SCC, GLUE_SCC_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "scc", .reg_shift = 1,
     .reg_mask = 3},
    {0x06000, 0x08000, BOARD_DEV_SCSI, GLUE_SCSI_IO_PENALTY, BOARD_IO_DACK, NULL, NULL, "scsi_drq"},
    {0x10000, 0x12000, BOARD_DEV_SCSI, GLUE_SCSI_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "scsi_reg", .reg_shift = 4,
     .reg_mask = 7},
    {0x12000, 0x14000, BOARD_DEV_SCSI, GLUE_SCSI_IO_PENALTY, BOARD_IO_DACK, NULL, NULL, "scsi_blind"},
    {0x14000, 0x16000, BOARD_DEV_ASC, GLUE_ASC_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "asc", .reg_mask = 0xFFF},
    {0x16000, 0x18000, BOARD_DEV_FLOPPY, GLUE_SWIM_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "swim", .reg_shift = 9,
     .reg_mask = 15},
    {0}, // sentinel: end == 0
};

const board_io_range_t *glue_io_ranges(void) {
    return glue_io_ranges_tbl;
}

void glue_io_bind(board_io_t *io, config_t *cfg, const struct m68k_board_desc *desc, const struct m68k_core *core,
                  void *scsi, void *asc, void *floppy) {
    m68k_board_io_install(io, cfg, desc);
    board_io_bind_port(io, BOARD_DEV_VIA1, core->via1, &via_reg_port);
    board_io_bind_port(io, BOARD_DEV_VIA2, core->via2, &via_reg_port);
    board_io_bind_port(io, BOARD_DEV_SCC, core->scc, &scc_reg_port);
    board_io_bind_port(io, BOARD_DEV_SCSI, scsi, &ncr5380_reg_port);
    board_io_bind_port(io, BOARD_DEV_ASC, asc, &asc_reg_port);
    board_io_bind_port(io, BOARD_DEV_FLOPPY, floppy, &floppy_reg_port);
}
