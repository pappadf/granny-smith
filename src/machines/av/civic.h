// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// civic.h
// CIVIC (Cyclone Integrated Video Interfaces Controller, 343S1096) — the AV
// frame-buffer / video-timing controller — plus its downstream Sebastian
// RAMDAC/CLUT (343S0704) and the Endeavor/Clifton/PUMA pixel-clock
// synthesizer latches.  Contract: docs/internals/machines/av/civic.md.
//
// The one thing to get right first: CIVIC's register
// interface is BIT-SERIAL — one bit per longword, only D[0] meaningful,
// LSB at the lowest address, stride 4.  A 12-bit register at $380 occupies
// $380..$3AC.  Five 1-bit registers are also poked as plain longwords;
// modelling every longword slot as one stored bit serves both styles.

#ifndef GS_MACHINES_AV_CIVIC_H
#define GS_MACHINES_AV_CIVIC_H

#include "checkpoint.h"
#include "display.h"
#include "reg_port.h"
#include "system_internal.h"

#include <stdbool.h>
#include <stdint.h>

struct av_civic;
typedef struct av_civic av_civic_t;

// VRAM: up to 2 MB at $50100000 (the 'Nano' probe at base+2MB-8 sizes it).
// The store is always 2 MB: the video-in buffer lives at VRAM offset
// $100800 ($50200800, the ROM's csBaseAddr) whatever is fitted.  With 1 MB
// fitted the model backs the graphics aperture's first megabyte and the
// video-in buffer's 512 KB budget (AV_CIVIC_VIDIN_END), and leaves the rest
// of the second megabyte unbacked, so the probe at $502FFFF8 reads back
// wrong and the ROM sizes 1 MB.  No document states which array backs the
// second megabyte on a 1 MB board; this is the model every ROM-visible
// constraint allows (CivicCalcMaxHeight caps 16 bpp video-in at 512 KB there).
#define AV_CIVIC_VRAM_BASE 0x50100000u
#define AV_CIVIC_VRAM_SIZE 0x00200000u
#define AV_CIVIC_VIDIN_END 0x00181000u // VRAM offset: $100800 + 512 KB, to the page

// === Lifecycle ==============================================================

av_civic_t *av_civic_init(config_t *cfg, uint8_t sense, uint32_t vram_fitted);

// The display object (machine.board.display): CIVIC with its frame clock.
struct class_desc;
extern const struct class_desc av_civic_class;
// Load a saved CIVIC over one as built (av_civic_checkpoint's block).
void av_civic_load(av_civic_t *cv, checkpoint_t *cp);
// The size of the block's first record, the registers (av_civic_checkpoint);
// the VRAM, AV_CIVIC_VRAM_SIZE bytes, follows.
size_t av_civic_registers_size(void);
void av_civic_delete(av_civic_t *cv);
void av_civic_checkpoint(av_civic_t *cv, checkpoint_t *cp);

// Map VRAM (direct pages + bus-resolver host region) and the low CIVIC
// register alias at $50036000.  Called from build_devices after the bus
// resolver exists.
void av_civic_install_memory(config_t *cfg, av_civic_t *cv);

// Its peers (the board's connect): the PSC whose slot interrupt (bit 6, VBL
// and VDC field) it drives, and the digitizer its VDCClk gate clocks.
struct av_psc;
struct av_vdc;
void av_civic_connect(av_civic_t *cv, struct av_psc *psc, struct av_vdc *vdc);

// === Register ports (the board's island rows, board_io.h) ======================

// CIVIC serial registers (island $36000; also aliased at $50036000), `off`
// the window offset.
uint8_t av_civic_read(av_civic_t *cv, uint32_t off);
void av_civic_write(av_civic_t *cv, uint32_t off, uint8_t value);

// Sebastian RAMDAC (island $30800: index/data/PCBR, $10 stride).
uint8_t av_civic_seb_read(av_civic_t *cv, uint32_t off);
void av_civic_seb_write(av_civic_t *cv, uint32_t off, uint8_t value);

// Endeavor/Clifton/PUMA clock synthesizer (island $2E000).
uint8_t av_civic_clk_read(av_civic_t *cv, uint32_t off);
void av_civic_clk_write(av_civic_t *cv, uint32_t off, uint8_t value);

// The three as register ports, the register the window offset (reg_port.h).
extern const reg_port8_t av_civic_reg_port;
extern const reg_port8_t av_civic_seb_port;
extern const reg_port8_t av_civic_clk_port;

// === Video-in datapath hooks (consumed by vdc.c) ============================

// Gate states the frame engine consults each field.  (VDCEnb is deliberately
// not exposed: arming is CIVIC's own business, applied in av_civic_vdc_field.)
bool av_civic_vidin_clock_off(av_civic_t *cv); // VDCClk $018 (1 = clock OFF)
bool av_civic_vidin_stride_big(av_civic_t *cv); // VidInSize $014 (1 = 1536 B rows)
bool av_civic_bus64(av_civic_t *cv); // BusSize $04C (1 = graphics only)

// The 2 MB VRAM backing array (the video-in buffer lives at $100800).
uint8_t *av_civic_vram(av_civic_t *cv);

// Power-on (its class's): VRAM cleared, the scanned raster blanked and the
// frame clock running (a power cycle keeps its phase).
void av_civic_power_on(av_civic_t *cv);

// /RESET: VRAM survives, but the raster scans out black until the ROM sets
// CIVIC's Enable slot again.
void av_civic_reset(av_civic_t *cv);

// A captured field landed in VRAM: latch the VDC field interrupt if armed
// and assert the shared PSC-VIA2 slot line (bit 6, shared with VBL).
void av_civic_vdc_field(av_civic_t *cv);

// === Display ================================================================

// The scanout display (the civic class's display_role_ops_t).
display_t *av_civic_display(av_civic_t *cv);

#endif // GS_MACHINES_AV_CIVIC_H
