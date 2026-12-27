// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// rgb514.c
// The IBM RGB514 RAMDAC on the mach64 GX card: its index/data protocol, the
// palette, the cursor and pixel-format registers, as the mach64 core reaches
// them through DAC_REGS (mach64_priv.h).

#include "mach64_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_SHARED(mach64);

// The RAMDAC — an IBM RGB514
// ============================================================
//
// The DAC presents eight cells selected by RS[2:0] (datasheet table 9).
// The mach64 reaches all eight through DAC_REGS' four byte cells crossed
// with DAC_CNTL's DAC_EXT_SEL, which supplies RS[2]:
//
//   RS 000 palette address (write mode)   RS 100 index low
//   RS 001 palette data                   RS 101 index high
//   RS 010 pixel mask                     RS 110 index data
//   RS 011 palette address (read mode)    RS 111 index control
//
// The card's FCode writes nine indexed registers at bring-up and sets the
// pixel mask to $FF; the ndrv adds the palette.  The PLL's actual
// frequency is deliberately not modelled — nothing in this pipeline
// consumes a pixel clock, the raster is produced at the host frame rate —
// so the F0-F15 M/N registers latch and read back for the debugger's
// benefit and no more.

// Which of the eight cells a DAC_REGS byte lane currently selects.
static uint32_t mach64_dac_rs(const mach64_t *m, uint32_t lane) {
    uint32_t ext = (m->reg[DW_DAC_CNTL] & DAC_EXT_SEL) ? 4u : 0u;
    return ext | (lane & 3u);
}

// The indexed register file, including the 64x64 2-bpp cursor array the
// datasheet maps at $0100-$04FF.
static uint8_t mach64_dac_indexed_read(mach64_t *m) {
    uint16_t idx = m->dac_index;
    if (idx >= sizeof(m->dac_indexed)) {
        LOG_OBJ(m->dev->object, 1, "Mach64: RGB514 indexed read past the file: $%04X", idx);
        return 0;
    }
    switch (idx) {
    case 0x00:
        return 0x00; // Revision (read-only)
    case 0x01:
        return 0x01; // ID (read-only, reset $01)
    case 0x82:
        // DAC Sense: a genuine read-only comparator.  The monitor detection
        // that matters here runs through the mach64's own pins (above), not
        // this, so return a stable value and log anyone who looks.
        LOG_OBJ(m->dev->object, 4, "Mach64: RGB514 DAC Sense read");
        return 0x00;
    default:
        return m->dac_indexed[idx];
    }
}

static void mach64_dac_indexed_write(mach64_t *m, uint8_t value) {
    uint16_t idx = m->dac_index;
    if (idx >= sizeof(m->dac_indexed)) {
        LOG_OBJ(m->dev->object, 1, "Mach64: RGB514 indexed write past the file: $%04X = $%02X", idx, value);
        return;
    }
    m->dac_indexed[idx] = value;
    LOG_OBJ(m->dev->object, 4, "Mach64: RGB514[$%04X] = $%02X", idx, value);
}

// DAC_REGS is one 32-bit register whose four BYTE lanes are separate DAC
// cells, so it is read and written a lane at a time; the dword paths below
// assemble and dissect around these.

// The palette data cell: the current entry's R, G or B byte; the guest's read
// (`peek` false) then steps the cursor, and after B moves to the next entry.
uint8_t rgb514_palette_data_read(mach64_t *m, bool peek) {
    uint8_t comp;
    uint8_t idx = ramdac_seq_read(&m->pal, peek, &comp);
    return m->clut[idx][comp];
}

// The palette data cell written: R, G, B latch, and the entry is stored on B
// (display_ramdac.h) before the index moves on.  Both DACs' cell.
void rgb514_palette_data_write(mach64_t *m, uint8_t value) {
    uint8_t idx;
    if (!ramdac_seq_write(&m->pal, value, &idx))
        return;
    memcpy(m->clut[idx], m->pal.pending, 3);
    LOG_OBJ(m->dev->object, 5, "Mach64: CLUT[$%02X] = %02X %02X %02X", idx, m->clut[idx][0], m->clut[idx][1],
            m->clut[idx][2]);
    mach64_clut_changed(m);
}

uint8_t mach64_dac_read_lane(mach64_t *m, uint32_t lane, bool peek) {
    if (m->gp)
        return gp_dac_read_lane(m, lane, peek);
    switch (mach64_dac_rs(m, lane)) {
    case 0: // palette address (write mode)
    case 3: // palette address (read mode)
        return ramdac_seq_addr(&m->pal);
    case 1: // palette data — R, G, B, then the entry auto-advances
        return rgb514_palette_data_read(m, peek);
    case 2:
        return m->dac_pixel_mask;
    case 4:
        return (uint8_t)(m->dac_index & 0xFFu);
    case 5:
        return (uint8_t)(m->dac_index >> 8);
    case 6:
        return mach64_dac_indexed_read(m);
    default: // RS 111 — index control (auto-increment)
        return m->dac_indexed[0x07];
    }
}

void mach64_dac_write_lane(mach64_t *m, uint32_t lane, uint8_t value) {
    if (m->gp) {
        gp_dac_write_lane(m, lane, value);
        return;
    }
    LOG_OBJ(m->dev->object, 5, "Mach64: DAC cell RS=%u (lane %u) = $%02X", mach64_dac_rs(m, lane), lane, value);
    switch (mach64_dac_rs(m, lane)) {
    case 0:
    case 3:
        ramdac_seq_set_waddr(&m->pal, value);
        return;
    case 1:
        rgb514_palette_data_write(m, value);
        return;
    case 2:
        // The card's FCode sets this to $FF (no masking) at bring-up.
        m->dac_pixel_mask = value;
        return;
    case 4:
        m->dac_index_lo = value;
        m->dac_index = (uint16_t)((m->dac_index & 0xFF00u) | value);
        return;
    case 5:
        m->dac_index = (uint16_t)(((uint16_t)value << 8) | m->dac_index_lo);
        return;
    case 6:
        mach64_dac_indexed_write(m, value);
        return;
    default:
        m->dac_indexed[0x07] = value;
        return;
    }
}

// The four cells in lane order.  The guest's read steps the palette cursor
// at lane 1 (palette data) before lane 3 reads it back (the read-mode
// address, RS 011, or the Rage Pro's read index), so a peek, which leaves
// the cursor alone, reports lane 3 as that read would: one entry on when the
// data read finishes an entry.
uint32_t mach64_dac_read(mach64_t *m, bool peek) {
    uint32_t v = 0;
    for (uint32_t lane = 0; lane < 4; lane++)
        v |= (uint32_t)mach64_dac_read_lane(m, lane, peek) << (8u * lane);
    bool data_at_1 = m->gp || mach64_dac_rs(m, 1) == 1;
    bool addr_at_3 = m->gp || mach64_dac_rs(m, 3) == 3;
    if (peek && data_at_1 && addr_at_3 && m->pal.phase == 2)
        v = (v & 0x00FFFFFFu) | ((uint32_t)(uint8_t)(ramdac_seq_addr(&m->pal) + 1u) << 24);
    return v;
}

void mach64_dac_write(mach64_t *m, uint32_t value) {
    for (uint32_t lane = 0; lane < 4; lane++)
        mach64_dac_write_lane(m, lane, (uint8_t)(value >> (8u * lane)));
}

// ============================================================
