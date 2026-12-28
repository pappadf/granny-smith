// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// dafb.h
// DAFB built-in video (Direct Access Frame Buffer): the Quadra family's
// stand-alone video controller — DAFB core registers + Swatch CRTC (+$100)
// + AC842/AC842a RAMDAC (+$200) + DP8531 pixel clock (+$300), driving a
// dedicated VRAM aperture at $F9000000 with registers at $F9800000.
// Unknown registers stay accept-and-log with readback.

#ifndef GS_MACHINES_MCU_DAFB_H
#define GS_MACHINES_MCU_DAFB_H

#include "checkpoint.h"
#include "display.h"
#include "line.h"
#include "memory.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct config;

// Fixed CPU-visible apertures
#define DAFB_VRAM_BASE     0xF9000000u
#define DAFB_VRAM_APERTURE 0x00200000u // 2 MiB CPU window
#define DAFB_REG_BASE      0xF9800000u
#define DAFB_REG_APERTURE  0x00001000u // registers live in the low $400

// Number of longword register slots ($000-$3FF)
#define DAFB_REG_COUNT 256

struct scheduler;

typedef struct dafb dafb_t;

// Create the DAFB with `vram_size` bytes of installed VRAM (512 KiB / 1 MiB /
// 2 MiB; the CPU aperture is fixed at 2 MiB regardless) and the monitor
// `monitor` strapped to its port, an indexed sense code (below): what the
// monitor's sense pins read is hardware, so it is fixed when the chip is
// built -- from the boot document, or on a restore from the board's block.
dafb_t *dafb_init(uint32_t vram_size, uint8_t monitor);
// Load a saved DAFB over one as built (dafb_checkpoint's block).
void dafb_load(dafb_t *dafb, checkpoint_t *cp);
void dafb_delete(dafb_t *dafb);
void dafb_checkpoint(dafb_t *dafb, checkpoint_t *cp);

// Attach the scheduler and register the frame event: Swatch VBL/cursor
// events run from the programmed timing (a 60.15 Hz fallback covers the
// pre-mode-set window).
void dafb_attach_scheduler(dafb_t *dafb, struct scheduler *sched);

// Power-on: arm the frame event unless it is already pending (it re-arms
// itself, so a power cycle keeps its phase; a load brings it back with the
// event queue).
void dafb_start_frames(dafb_t *dafb);

// The video interrupt output, active high (line.h): VIA2 PA6 and the
// /SLOTIRQ aggregate.
line_t *dafb_irq(dafb_t *dafb);

// Monitor on the sense lines, in Apple's INDEXED numbering: 0..7 is the
// passive 3-bit code (6 = 13" 640×480 RGB, the default), and 8..14 name a
// monitor that answers the extended tie-matrix probe instead.  The extended
// range starting at 8 is Apple's own convention, not an invention of this
// emulator, and it lets one `video_sense=` knob address both.
#define DAFB_SENSE_INDEXED_VGA  8u // 640×480 VGA
#define DAFB_SENSE_INDEXED_PAL  9u
#define DAFB_SENSE_INDEXED_GF   10u // "GoldFish" — Apple 16", 832×624
#define DAFB_SENSE_INDEXED_19   11u // third-party 19"
#define DAFB_SENSE_INDEXED_MSB1 12u // multiscan band 1
#define DAFB_SENSE_INDEXED_MSB2 13u // multiscan band 2
#define DAFB_SENSE_INDEXED_MSB3 14u // multiscan band 3
#define DAFB_SENSE_INDEXED_MAX  15u

// The monitor strapped to the chip (dafb_init).
uint8_t dafb_monitor(const dafb_t *dafb);

// The strapped monitor is monochrome (the monitor catalog's `grays`): it
// shows the blue gun, where the driver loads its grays, as luminance.
void dafb_set_mono(dafb_t *dafb, bool mono);

// Board revision facts.  `version` is served in DAFB_Test bits
// 11:9 (Q700/Q900 = 0, Q950 "DAFB 3" = 3 — the driver's
// 16bpp-always-allowed check reads it on 33 MHz machines).  `ac842a`
// selects the AC842a RAMDAC model: a real PCBR1 behind AddrReg==1 (the
// PrimaryInit presence probe relies on PCBR1 writes NOT clobbering PCBR0)
// and the x555 16-bit direct mode when PCBR1's $C0 bits are set (the
// DAFB driver's setup of the AC842a).
void dafb_set_version(dafb_t *dafb, uint8_t version);
void dafb_set_ac842a(dafb_t *dafb, bool ac842a);
// The Antelope CLUT/DAC of the MEMC boards: an AC842a (set that too)
// whose PCBR1 mfg/rev nibble reads non-zero -- the driver's test for a
// linear 16 bpp CLUT.
void dafb_set_antelope(dafb_t *dafb, bool antelope);
// The ROM's video driver pre-corrects the 16" and 21" RGB with Apple's
// "Page-White Gamma": on those two the display carries the inverse
// (crt_response.h).  Set at construction, after the monitor.
void dafb_set_page_white(dafb_t *dafb, bool page_white);

// TurboSCSI DRQ observation: channel `chan` (0/1) control register reads
// present the controller's live DRQ in bit 9.  The slot for that
// controller's DREQ line (scsi_53c96_dreq_line); unconnected, it reads low.
const line_t **dafb_scsi_drq(dafb_t *dafb, int chan);

// Host pointer to the VRAM buffer (for page-table mapping).
// Power-on (a new machine, and a power cycle): VRAM cleared, the power-on
// raster blanked.
void dafb_power_on(dafb_t *dafb);

uint8_t *dafb_vram(dafb_t *dafb);
uint32_t dafb_vram_size(dafb_t *dafb);

// The scanout display (the dafb class's display_role_ops_t).
display_t *dafb_display(dafb_t *dafb);

// Attach machine.video{,.framebuffer} for this chip.  Called once the object
// tree exists; dafb_delete tears it down.
void dafb_attach_objects(dafb_t *dafb);

// Register-aperture memory interface (registered at DAFB_REG_BASE).
const memory_interface_t *dafb_reg_interface(dafb_t *dafb);

// Reset to power-on state (registers cleared; VRAM preserved).
void dafb_reset(dafb_t *dafb);

// === The board's built-in DAFB ==============================================

// What a board's DAFB is: its VRAM and variant.
typedef struct dafb_video {
    uint32_t vram_size; // VRAM fitted into the fixed 2 MiB aperture
    uint8_t version; // DAFB_Test bits 11:9 (3 on the Quadra 950's DAFB 3)
    bool ac842a; // AC842a-compatible RAMDAC (PCBR1, x555 16-bit mode)
    bool antelope; // the Antelope CLUT/DAC: PCBR1's mfg/rev nibble reads non-zero
    bool page_white; // the ROM's driver corrects the 16" and 21" RGB with "Page-White Gamma"
} dafb_video_t;

// The display object's parameters: the board's DAFB and the monitor
// strapped on its sense lines.
typedef struct dafb_params {
    dafb_video_t video;
    uint8_t sense;
} dafb_params_t;

// The display object (machine.board.display) the 040 boards build.
struct class_desc;
extern const struct class_desc dafb_node_class;

// The monitors the DAFB drives, as a built-in port offers them
// (builtin_video_desc_t): every row, or the passive codes only; and a row's
// strap.
bool dafb_monitor_any_at(size_t i, const char **id, const char **monitor);
bool dafb_monitor_passive_at(size_t i, const char **id, const char **monitor);
bool dafb_monitor_sense(const char *id, uint8_t *out);

#endif // GS_MACHINES_MCU_DAFB_H
